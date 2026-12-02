# MCDR 原生后端现代化计划（草案）

先在当前版本量出热帧和加载帧的成本，再统一命令提交与资源回收，随后分别优化绑定和纹理传输。第一批只改 MCDR 后端内部，保留现有 C ABI、FFM 调用方式和各渲染模块的输出。目标是让 GPU 对象有明确的最后使用点，让重复绘制少做驱动调用，并能用同一场景确认收益。

## 考察范围

本次核对的 native 提交为 `ce907bd`，分支为 `rebuild/rtx-pipeline`。项目注明部分代码修改自 DirectXMod。本地能追到的早期实现是 `969f99e:src/dx12/dx12_device.cpp`，已经包含全局待释放队列、按打开列表数延迟删除、命令录制和描述符绑定。可用 `git log --follow -- src/backend/device/d3d12_device.cpp` 查看后续改动。具体函数的上游原始提交仍缺少对应记录。MSBuild、C++ 模块、`/std:c++latest` 和 C ABI 已经在用，本次沿用这些基础。[项目来源说明](README_ZH.MD) · [现有模块职责](organization.md)

上次世界抓帧记录了 OIT 逐批重放和大量 D3D12 调用。当前生产代码已经移除了那条分块重放入口，透明重建使用 fragment records、compact 和 Resolve V3。旧帧的调用次数只用于决定这次该测什么。当前后端各项占整帧多少、有多少来自驱动或抓帧层，仍待同版本测量。[当前 OIT 路径](oit-records.md)

## 实施顺序

### 1. 建立可重复的帧时间对照

固定 DLL/JAR 版本、驱动、电源模式、同一存档和视角，记录实际内部与输出分辨率、视距、SR/FG、VSync、帧率上限和日志级别。选三个场景：静止看同一片地形和透明物体，沿固定路线触发区块上传，重载同一资源包。前两个场景把首次编译和区块加载单列；第三个场景分别测冷缓存与热缓存。

每个稳态场景按相同设置采三轮，每轮至少 300 个真实渲染帧。先在关闭捕获层、详细日志和 GPU 验证的 Release 客户端记录帧时间 P50/P95；再用 PIX Timing 看录制线程、队列提交空档和 GPU 执行。Nsight Graphics 用于核对相同视角的一帧创建了多少资源、SRV 和 PSO，复制了多少描述符。按普通绘制、地形、OIT 和 SDK 标记归属。记录捕获层开销；回放失败的帧只引用能直接读取的事件，不填写缺失的 GPU 耗时。

### 2. 统一提交结果和资源最后使用点

现状：`submitCommandList`、`deviceWaitIdle` 与异步呈现涉及同一设备队列；两个诊断读回函数也能直接提交、递增 fence。`flushAndWait` 在执行命令列表后创建专用 fence，后续创建、发信号或等待失败时，调用方已不能假定列表尚未执行。`flushPendingDeletes` 则扫描整张待释放表；有任意列表打开时，部分对象的释放会等待所有列表关闭。录制槽已经有 `recordingLeases` 和 `slotFence`，可以从这里接入实际使用关系。[提交、读回与回收实现](../src/backend/device/d3d12_device.cpp) · [命令上下文](../src/module/backend/device/mcdr_device.cppm)

先让设备直连队列的提交、序号分配和 Signal 由同一处负责。区分尚未提交、已取得完成凭据、已执行但结果未知。提交后 Signal 失败或等待超时时，保留在途资源并将错误传回现有 ABI；禁止再次执行同一批命令。保持同步读回的返回语义，分别处理取消录制、异步线程交接、Present 失败和设备移除。

第一处迁移选 `readbackSamples36`。当前 Close 失败后仍继续 Execute，Signal 的返回值也未检查。这条路径同时服务纹理和 back buffer 的 3×3 读回，可用已知图案验证。随后接入查询、SMAA LUT 上传和共用设备队列的异步 executor。在主帧路径分别记录 GPU 提交和显示结果：当前 `fgQueueDisplayFrame` 在提交成功后仍可返回错误，调用方会丢失已取得的 fence。覆盖“命令已提交、显示失败”的分支，确认 encoder 按实际 fence 回收且该帧的显示历史未发布。[读回入口](../src/c_abi/abi_surface.cpp) · [SMAA 上传](../src/render/antialiasing/d3d12_postprocess.cpp) · [异步执行器](../src/module/backend/command/d3d12_async_executor.cppm)

再按资源类型迁移回收。先迁移有录制租约的页和临时对象，随后处理普通 buffer、texture、view 和描述符槽。记录所有引用该对象的录制槽，取消时解除该槽的引用，提交时绑定对应的 fence。覆盖全部使用者后才移除这一类对象的全局等待条件。设备关闭由拥有队列的一方完成清理；Present 驱动的历史发布仍由呈现模块负责。

完成条件：两个 encoder 同时开着时，A 用过的对象可在 A 完成后回收，B 用过的对象在 B 完成前保持有效。覆盖丢弃未提交列表、延迟提交、连续切世界、调整窗口和退出。记录回收扫描用时、待释放峰值及切世界后的剩余量。抽查设备队列的直接提交与 Signal 调用点，确保诊断读回也经过同一所有者。

### 3. 降低重复绑定的录制成本

`pushDescriptors` 已能复用上一组相同的纹理 SRV，CBV 已走 root GPU 地址。遇到 texel buffer 时会退出表复用；纹理逐个调用 `CopyDescriptorsSimple`，buffer 视图通过 `bufferSrvDescription` 计算描述并创建 SRV。优先测重复材质、相同纹理配不同常量、相同 buffer 配不同范围这三种输入。[绑定与堆分配](../src/backend/device/d3d12_device.cpp) · [RAW 与格式契约](shader-bindings.md)

从一个录制槽内的 buffer SRV 开始复用。键包含资源身份及其有效期、格式、RAW/typed、偏移和长度；表的位置另受 heap 和录制代次约束。常量地址仍逐 draw 更新。换 heap、重置命令列表、切换 root layout 或从外部 SDK 返回时，按真实绑定状态重新绑定。把描述符页回收接到第 2 项的 fence，继续使用现有分配入口。

完成条件：重复材质场景的 SRV 创建或复制次数下降，录制耗时改善超过三轮对照的波动；同一 buffer 的两个不同切片、RAW 与 typed 视图、堆扩容和 SDK 调用后的首个 draw 均采到正确资源。缓存峰值按在途槽统计。

### 4. 复用非对齐纹理传输的中转空间

`copyBufferToTexture` 与 `copyTextureToBuffer` 已区分直接拷贝和需要调整行距的拷贝。非对齐分支创建 DEFAULT heap 中转 buffer，并把资源保留到录制结束后的安全时点。先按方向统计调用数、字节数和每帧中转资源创建次数，确定区块流式加载和资源包重载是否频繁命中。[双向拷贝实现](../src/backend/device/d3d12_device.cpp)

保留直接拷贝路径。对反复出现的非对齐尺寸，按录制槽复用中转页，使用对齐的子区间；落实 footprint placement 512 B 和行距 256 B，按实际格式处理压缩块、mip、layer 和深度整面拷贝。单个 buffer 的 D3D12 状态对整个资源生效，分别安排 COPY_SOURCE / COPY_DEST 和状态转换；跨列表、跨帧复用由第 2 项的完成凭据决定。超大单次传输单独计费和回收，避免它抬高常驻预算。

完成条件：对齐与非对齐上传后读回的有效行/块逐字节一致，含小 mip、数组层和非零偏移；连续加载时中转资源创建次数下降，记录上传字节、GPU 拷贝时间、显存峰值与 P95 慢帧，确认页复用没有增加等待。

### 5. 按加载数据决定是否复用根签名与 PSO

`compileHlslToDxil` 已有 DXIL 缓存。`createGraphicsPipeline` 仍负责序列化根签名并创建 PSO。先在资源包重载和首次进世界时分开测 DXC、根签名创建、驱动 PSO 创建和缓存命中。只有相同描述反复创建、且成本在多轮运行中可见时，才引入设备内共享。[DXIL 缓存](../src/backend/shader/d3d12_shader.cpp) · [图形管线创建](../src/backend/device/d3d12_device.cpp)

先复用相同布局的根签名，再按测量决定是否共享 PSO。键取完整有效描述，包括 shader 字节码身份、根签名布局、RTV/DSV 格式、混合、深度与采样状态；设备重建时失效。重载时验证实际新 shader 生效，统计冷启动与热重载各自的 P50/P95、命中率及内存。若主要耗时来自不同管线的首次创建，就保留现有创建逻辑。

## 模块边界与交付

命令提交及其完成状态归 `backend/command`，录制槽保有正在使用的引用；描述符页和中转空间分配归 `backend/memory`。设备负责创建、装配和关闭这些所有者。shader 编译继续归 `backend/shader`，透明重建、世界输出和呈现策略留在各自的 `render/` 域。随上述工作迁移对应的状态和调用点，使设备文件逐步变小。内部用现有 `mcdr::Result`、`ComPtr` 与作用域所有权表达失败和释放；跨 C ABI 继续传现有句柄和已定义的结果。

新增实现单元同步登记到 MSBuild 工程和 filters，通过模块 import 约束依赖方向。在改动对应的提交中检查 Release/x64 编译链接、公开导出及 ABI 布局，使用 `copyNative` 装入同一次构建的 DLL。用 D3D12 debug layer 或可用的 GPU 验证单独复查资源状态和寿命，再在正常配置下比较性能。涉及屏幕输出时请玩家确认透明边缘、深度遮挡、切窗与 SR/FG 热切换。每项保留可独立比较或撤回的提交；性能目标用当前版本取得的对照值填写。[构建与资源寿命约束](organization.md) · [渲染业务边界](rendering.md)
