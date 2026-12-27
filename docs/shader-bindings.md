# 着色器资源绑定

当前原版 GLSL 由 JVM 的 naga 转换器生成 HLSL 与 manifest，native 使用 DXC 创建 DXIL 和 PSO。
`mcdr_pipeline_desc` 的资源寄存器与 JVM 最终绑定表下标一致；native 不重新解释 GLSL 资源名。

原生内置着色器和普通图形 bindless 前置声明放在 `shaders/`，由 `shaders/shaders.rc` 编入 `MCDR.dll`。DXC 从 DLL 资源取得源码。

## 并行创建管线

后台可以创建未绑定的图形和 DXIL 计算管线。共享的 `IDxcUtils` 与 `IDxcCompiler3` 在编译和反射期间由 `DxcRuntime::interfacesMutex` 串行保护，DXIL 磁盘缓存命中无需取锁。设备关闭时停止受理新管线，等待所有 `PipelineCreationLease` 归还后再释放设备。创建期间不持有设备初始化锁。

## DXIL 磁盘缓存

默认在 `MCDR.dll` 同级的 `MCDR_dxil_cache/` 保存编译产物。每个 DXIL 以自身字节的 SHA-1 命名。
索引按源码、入口、profile、编译参数版本以及 `dxcompiler.dll` 和 `dxil.dll` 的 SHA-256 查找对应 DXIL。
移动或重新解包同一份 DXC 后仍可使用原索引。基于 DLL 时间戳生成的旧索引会逐步清理，更新后的首次编译会生成新索引。

每次成功编译或命中缓存都可派发后台清理，同一进程两次清理至少间隔一分钟。
清理删除七天未使用的索引和旧格式 DXIL，再删除未被索引引用且至少一分钟前写入的 SHA-1 文件。
编译调用直接返回 DXIL，后台线程独立扫描和删除文件。

## Buffer SRV

`mcdr_binding_slot` 的 `type=2` 表示 buffer SRV，`texelFormat` 为原版 GpuFormat ordinal，或 `-1` 表示 RAW。
RAW 用于转换后的 R8_SINT 字节 texel buffer：HLSL 是 ByteAddressBuffer，`Load` 读取一个 DWORD 再提取并符号扩展目标字节。
必须使用 `DXGI_FORMAT_R32_TYPELESS`、`D3D12_BUFFER_SRV_FLAG_RAW`；不能提供 R8_SINT typed view。

`pushDescriptors` 和 `writeBufferSRVToDrawHeap` 共用 `bufferSrvDescription`：

- 验证 offset 非负、length 正数且切片不超过逻辑 buffer size。
- RAW offset 必须 4 字节对齐，NumElements 为 `ceil(length / 4)`；最后不足 4 字节的内容由 shader 按字节提取。
- typed view 的 offset/length 必须按元素宽度对齐。
- 验证 NumElements 不溢出，以及包含尾部填充的视图不超过物理 allocation。

`createBuffer` 按 256 字节对齐分配物理资源，逻辑 size 仍为调用方长度；RAW 尾部填充不改变逻辑可读字节数。
地形 mesh 专用 t14/t15/t16 的 RAW 描述符由独立 mesh 录制路径维护，其资源契约保持不变。

## 普通图形无绑定资源

设置或恢复普通图形管线时，一起绑定设备的 CBV/SRV/UAV 堆和采样器堆。带地形间接命令签名的 Mesh 管线使用共享 CBV/SRV/UAV 堆，无需绑定采样器堆。切回临时绘制堆时，同时清除这两种绑定状态。

普通 graphics 管线使用持久化 SRV 和 sampler 索引。`mcdr_binding_slot` 的 `type=1` 同时携带
`view` 与 `sampler`，两者都由资源对象的持久化描述符槽标识。采样器从 `SamplerDescriptorHeap`
按索引读取，默认槽 0 保留 point-wrap 采样器。

普通绘制和后处理共用录制槽的材质页。每页 64 KiB，按 `ordinary_bindless.hlsli` 的数组上限写入 120 条 528 B 记录。只写页优先使用 GPU_UPLOAD，设备不支持时使用 UPLOAD。槽 fence 完成后从第一页复用，超过 120 次本槽录制未用的尾页逐页释放。

每个录制上下文按帧追加 `GpuMaterialRecord`。记录保存 64 个 SRV 索引和 64 个 sampler 索引，
上传页以 `b0, space2` 的 CBV 绑定，绘制只更新 `b1, space2` 的材质记录下标。资源索引在资源销毁
完成后才回收，普通 graphics 不会为每个 SRV 重新创建 transient descriptor。普通 graphics 与
Blit、SMAA、TAA、锐化都启用 CBV/SRV heap 和 sampler heap 直接索引，后处理输入由持久化 SRV
索引写入材质表，采样器使用持久化 linear-clamp sampler。后处理仍保留各自的 root signature、
常量布局和 shader 契约。terrain work graph、GL/VK 路径保持原契约。

全屏后处理统一用 `bindPostprocessRoot`：先绑定资源堆和采样器堆，再设置直接索引的根签名，之后才写材质表和常量。新命令列表和恢复临时绘制堆后的第一次绘制都要遵守这个顺序，否则世界颜色可能读成全零。

## 光影包 DXIL

使用 `mcdr_dx12ReflectShaderDxil` 校验包含反射数据的 DXIL 容器。返回阶段、Shader Model、输入输出语义、资源寄存器及常量缓冲区成员偏移。根签名由宿主生成，包内嵌入的根签名会被拒绝。

`instructionCount` 是 DXIL 反射给出的静态指令数。`textureInstructions` 累加普通纹理采样、加载、比较、偏移和梯度采样的指令数。动态分支、循环次数和硬件执行时间需在实际绘制时测量。

`mcdr_dx12CreateGraphicsPipelineDxil` 接收已校验的 VS 和 PS DXIL。只写深度的程序可以省略 PS。`mcdr_dx12CreateComputePipelineDxil` 使用同一个描述结构，CS DXIL 放入 `vsData/vsLen`，其余着色器与图形附件留空。两类管线统一调用 `mcdr_dx12DestroyPipeline` 释放。

资源使用 `space0`，CBV、SRV 和 UAV 的寄存器分别编号，稀疏编号可直接绑定。采样器使用对应纹理的寄存器号，根签名最多占 64 DWORD。按创建管线时声明的顺序传入 `mcdr_binding_slot`，同一资源不得同时绑定为 UAV 和其他输入或附件。

光影包的顶点和索引缓冲可用 `0x20000` 配合 MAP_WRITE 请求 GPU_UPLOAD。持久地形在设备不支持时用 COPY_DST 创建 DEFAULT 缓冲，再从临时页复制。

已声明布局的 DXIL 图形管线在根签名与资源都未变时，先校验所有改变的 CBV 范围，再更新对应的根参数和重播记录。纹理 SRV 与采样器各占一个根参数。完整绑定失败可能已改写部分根参数，下一次使用前须恢复完整绑定。

图形管线按顶点槽保存声明的 stride。带范围的顶点绑定取管线声明与调用方步长的较大值，调用方可传 0 至 2,048 B。地形切换期间，普通管线能以 68 B 步长读取光影包顶点的前 28 B。未指定范围的绑定仍优先使用管线声明。绑定时仍校验新的顶点缓冲范围并转换资源状态。同一录制的同一槽继续使用同一个缓冲时，沿用已有的保留引用，并按新的范围更新 IA 视图。

同一录制中，缓存的资源范围与已应用的资源状态分别跟踪。区段间只改变同一缓冲的 CBV 偏移时，已应用的范围可跳过重复保留和状态查询。实际状态转换、接入外部状态、切换 pass 或绑定缓存失效后重新检查。UAV 屏障仍按 pass 与派发发出。纹理读回和调试读回使用设备持有的命令列表与暂存缓冲，销毁设备时一起释放。

在已打开的 render pass 上为注册图形管线调用 `mcdr_dx12DrawIndexedBatchV1`。每条记录提供槽 0 的顶点缓冲和字节范围、`R32_UINT` 索引缓冲及首索引和数量。整批使用同一个 vertex stride，按记录顺序绘制，每条绘制一个实例，base vertex 和 first instance 均为 0。用 `constantSlots` 指定逐条更新的 CBV 槽位，常量范围按绘制顺序排列，每条记录内沿用同一槽位顺序。其余绑定从同一包共享。

在改变根参数或发出屏障前，校验整批的槽位、资源、字节范围和共享 UAV 冲突。按实际缓冲合并 VB、IB、CBV 和 SRV 的读状态，保留同一录制中仍兼容的读位。录制循环只更新变化的 IA 视图和根 CBV，成功后保留最后一条记录的绑定。调用方可在兼容管线之间复用同一份宿主记录。录制同步读取数组，资源由录制持有到 fence 退休。

支持 GPU_UPLOAD 的设备在每次录制中最多为一个有序批次使用 `ExecuteIndirect`。管线须写存储资源、声明槽 0 的顶点步长，整批共用索引缓冲，逐条常量只更新 b2。至少 4,096 条且参数不超过 8 MiB 时，按原序写入每条 44 B 的参数，依次为槽 0 的 VBV、根 CBV 地址及 DRAW_INDEXED。执行后重新绑定末条 VBV 和 CBV。其他批次逐条调用 `DrawIndexedInstanced`。`Draws` 按实际记录条数累计，`IndirectCalls` 计间接调用次数。

每个命令上下文最多缓存三份参数。复用前逐条核对地址、范围、步长和绘制参数，禁止从 GPU_UPLOAD 读回。记录槽持有参数至其 fence 完成，仍有读者时只可复用相同内容。找不到可写页时逐条录制。闲置超过 120 次提交且已无读者时释放该页及 CPU 副本。命令签名按录制槽、根签名和根参数索引复用。

调度器将整批视为一次资源访问，批内各条绘制之间没有 UAV 屏障。相互依赖的普通 UAV 读写必须分批并按相应 pass 的同步规则排序。ROV 仅保证相交像素的访问顺序。参数校验失败可以在原录制内修正后重提。录制阶段失败时，`mcdr_dx12CommandRecordingStatusV1` 返回拒绝状态，调用方必须丢弃命令列表。

| type | 资源 | 绑定字段 |
| --- | --- | --- |
| 0 | CBV | `buffer`、`offset`、`length`，起始地址按 256 B 对齐 |
| 1 | 纹理 SRV | `view` 传纹理视图，`sampler` 传采样器 |
| 2 | Texel buffer SRV | `buffer`、`offset`、`length` 和 `texelFormat` |
| 3 | 纹理 UAV | `view` 传带 usage 位 32 的纹理本身，写入 mip 0 |
| 4、5 | Raw buffer UAV、SRV | `buffer` 带 usage 位 1024，`offset` 为 0，`length` 为创建时的字节数且是 4 的倍数 |

用 `mcdr_dx12CreateTexture3DV1` 创建单 mip 的 3D 纹理，usage 取 36。用 `mcdr_dx12CreateTextureView` 创建整张体积纹理的 SRV。在渲染 pass 外调用 `mcdr_dx12ClearStorageV1`，将单层 2D 或整个 3D 纹理的 mip 0 清零，或将整个 raw buffer 清零。3D 创建与清零支持 R8_UINT、R16_UINT、R32_UINT、RGBA8_UNORM 和 RGBA16_FLOAT。

NVIDIA 设备上，支持渲染目标的 3D 存储格式额外使用 `D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET` 创建，以降低稀疏体积的读写开销。该标记只参与原生纹理布局选择，调用方仍使用 SRV、UAV 和原有的 usage 36。二维纹理和其他厂商沿用各自的 usage。

在渲染 pass 外调用 `mcdr_dx12DispatchComputeDxil`，每个轴传入 1–65535 个工作组。清零、带写入的图形 pass 结束和计算派发结束时发出 UAV 屏障。管线与资源一直保留到命令执行完成。

需要阴影比较时，用 `mcdr_dx12CreateComparisonSampler` 创建采样器，随纹理视图提交。比较函数使用 D3D12 的 1–8 枚举值，纹理和采样器的描述符随命令提交保留到 GPU 完成。

在渲染 pass 外调用 `mcdr_dx12GenerateTextureMips`，用第 0 级生成当前颜色纹理的其余 mip。纹理须为单采样、单层的 2D 颜色目标，格式须支持渲染、读取和过滤。每次绘制仅读上一层、写下一层，奇数尺寸按覆盖面积平均。命令使用当前录制持有的 SRV，返回时整张纹理处于像素着色器可读状态。

## Mesh 派发契约

`drawMeshlets` 的 `meshletCount` 参数表示本次 `DispatchMesh` 的组数：MS-only 为 meshlet 数，
AS/MS 为 `ceil(meshlet 数 / 32)`。有效范围为 `[1, 4194304]`（`2^22`）；超限返回错误。

不超过 65535 组时使用一维派发；更大时使用 `256 × ceil(count / 256)`，满足每轴与总组数限制。
JVM 生成的 AS 与 MS-only 必须同步使用 `gid.x + gid.y * 256` 还原线性组号，
尾部填充组不能读取超出 `gMeshletCount` 的描述符。MS 在统一控制流中仅调用一次 `SetMeshOutputCounts`。

`b8` 的 `MeshletGlobals` 固定为 32 B：meshlet 数在 offset 0，剔除开关在 offset 4，
offset 8/12 为填充，距离带 VRS 的 `float4` 从 offset 16 开始。CBV 分配尺寸按 256 B 对齐。

## 文件

| 文件 | 职责 |
| --- | --- |
| `include/mcdr_abi.h` | JVM/native 的 binding slot 契约 |
| `src/backend/device/d3d12_device.cpp` | buffer 范围校验、资源视图、根签名/PSO |
| `src/backend/shader/d3d12_shader.cpp` | DXC 与 DXIL 缓存 |
