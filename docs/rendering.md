# native 集中渲染器契约

状态：确定的目标设计，当前源码尚未实现。本页定义新模块所有权与 C ABI 边界。

## 1. RenderPipeline

RenderPipeline 是唯一组装入口，创建业务模块、编译资源图并安排提交；不实现材质解码、遍历算法、SDK 参数换算或 LoD 编码。
模块声明读写、格式/尺寸、队列、history key 与外部 SDK 状态影响；集中编译依赖、barrier、资源别名和 fence。
外部 SDK 的 context、descriptor heap 恢复和输入寿命归对应 adapter，不散落在 device、surface 与 JVM 调用点。

| 模块 | 业务输出 | 独占状态与边界 |
| --- | --- | --- |
| SceneDatabase | SceneView、变更集和几何源数据 | 世界/对象/region/level 身份、内容版本、持久化 LoD 中间数据；不依赖 SDK 格式 |
| GeometryManager | GeometryView、SceneQuery、缺页请求 | 分层 DDA 驻留、BVH/MG、覆盖版本、OMM/RTXMU；不复制世界注册表 |
| MaterialSystem | MaterialView、MediumDefinitions | labPBR/光谱语义、NTC/RTXTF/RTXTS、动画、资产/模型版本；不决定曝光和光照缓存 |
| AtmosphereModule | EnvironmentView、有限区间 L/T | LUT、云/雾、天气与环境历史；不独立合成或 Present |
| TransportModule | LightingSignals 与各项 guides | BuiltinWG、RTXDI、NRC/FSR-RC/SHaRC、轨迹/介质/光谱输运；不调用重建或呈现 |
| ReconstructionModule | 显示尺寸 FrameOutput | NRD+SR / RR、分层恢复/合成、guide 转换和对应历史；不改场景 |
| PresentationModule | Present 与显示统计 | UI、FG/Reflex/XeLL、显示变换、交换链与资源租约；不重做世界光照 |

Work Graph 是内置光影生产调度；BVH 通过 inline RayQuery、简单实心块通过 DDA，共用最近命中规则。
精确域内不按距离把简单块转 BLAS；MG 表示精确域外的远景聚合，并保留屏外阴影/反射/GI 所需内容。
Cooperative Vector/LinAlg 为 RTXNS/NTC 和光谱网络提供真实推理；SDK 的 host 调用在图边界执行。

<a id="encapsulation"></a>
### 1.1 依赖和业务入口

`contracts` 定义版本化值/句柄/视图，不能依赖 Minecraft、D3D12、SDK 或业务实现。
模块只依赖公共契约、自己的私有实现与显式注入的最小资源/任务服务；业务间传值、只读视图和图资源，禁止取得对方可变 manager。
RenderPipeline 负责把这些入口接起来；模块不能反向取出整个 pipeline，也不使用全局 service locator 或装有所有业务的 RenderContext。
SDK adapter 接业务输入并返回声明输出，SDK 类型不出 adapter；通用 GPU/推理服务不决定训练目标、材质语义和缓存模式。
SceneView/MaterialView 分别由场景/材质发布；Geometry 消费场景与材质的只读几何/opacity 描述，Atmosphere 消费介质/帧/光源参数。
Transport 消费几何/材质/环境视图，Reconstruction 消费信号，Presentation 消费 FrameOutput/UI；下游不反向修改上游状态。

每个模块明确配置/能力、输入输出、增量更新、图声明、历史失效、退休、统计/错误入口。
SceneDatabase 和 MaterialSystem 分别是本域唯一写者；世界/材质更新经不可变变更集发布，帧使用冻结视图。
后台构建结果带 worldEpoch、内容/配置版本，过期结果不能发布；冻结视图通过版本和寿命实现，不每帧复制整份场景。
跨帧反馈经 previous/history 资源或下一批请求传递，不形成循环调用和循环编译依赖。

创建时验证配置与依赖；重配/重载先准备完整候选图，再在帧边界发布；未提交候选失败时只释放候选并报告错误。
旧图在显式替换前仍属于原配置，不能把新配置标为生效；关闭/切世界停止新提交、取消未发布任务，按实际 fence 退休资源。
需要停机重建的交换链/SDK 切换明确报告停止状态；资源销毁不得回调已销毁的业务模块。
业务错误保留模块、操作、输入版本和原因，统一向上报告；禁止吞错后偷偷更换 provider。

图运行时管理物理分配、预算、fence 和 HistoryController；业务模块管理逻辑资源与失效语义，SDK adapter 管内部 context。

异步提交与呈现共用的线程启动时请求 `THREAD_PRIORITY_ABOVE_NORMAL`，失败时记录警告并沿用系统分配的优先级。资源释放线程使用 `THREAD_PRIORITY_BELOW_NORMAL`。

SDR 子窗口使用 `QueryDisplayConfig` 确认显示源与渲染设备的 LUID。跨适配器、原生交换链且未选帧生成时，独立 DIRECT 队列使用三槽可等待交换链。每槽保留中转纹理、后缓冲和预录的复制命令。呈现队列等待主提交 fence，复制时中转纹理由 COMMON 转 COPY_SOURCE，后缓冲由 PRESENT 转 COPY_DEST，复制后各自转回。取消的帧不消耗 DXGI 帧许可。

`bindSurfaceImages` 成功绑定整组纹理后，从首槽更新 `backBufferDesc`。呈现和读回只在当前缓冲有效时使用该描述。

SDR 最终输出与目标同为 RGBA8_UNORM、尺寸、层数、mip 与采样参数一致且没有打开的 render pass 时，`blitSurface` 直接复制，源资源经 COPY_SOURCE 回到 COMMON。缩放和 HDR 走全屏绘制。槽位再次用于录制前，`acquireSurface` 等待该槽上一次呈现信号。

`presentQueueFenceValue` 来自执行 Present 的队列。独立队列的值只保护该交换链的资源，主队列提交值决定普通资源的退休。呈现信号失败时回执标为 `UNKNOWN` 并保留资源。读回、重配、切换帧生成与销毁前排空两条队列。

`DeviceRetirement` 优先处理已满足录制引用和队列 fence 条件的释放批次。通用缓冲池上限 96 MiB，每 60 帧检查一次，按检查轮次回收约 1200 帧未取用的缓冲。原始顶点使用 DEFAULT 页，不预建 CUSTOM 页。地形 raw SRV 上传缓冲入池时保留映射，后台实际释放时解除映射。新句柄总是分配新 generation。创建和释放 COM 资源均在锁外执行。设备关闭时停止补页，等当前任务结束，将两个缓冲池交给同一线程释放并等待线程退出。
命令列表选择上一次提交 fence 最小的 allocator 槽，等该槽及调用方指定的 fence 完成后重置。
同一槽对每个录制资源和 PSO 只保留一次引用。已占用槽索引随录制维护，回收直接遍历这些索引。

D3D12 profiling 打开后，显示命令列表在同一队列记录 GPU 时间戳，列表关闭前写入该 allocator 槽的常驻读回区。设备只发布 fence 已完成的样本，读取接口返回纳秒。阶段 0 是显示列表的总时长，阶段 2 到 6 是该列表内相邻标记的时差。缺标记、未采集或关闭 profiling 时对应结果为 0。DXGI Present 和独立呈现队列的复制各自处于这个区间之外。

缓冲创建时记录 backing resource 的 GPU 地址和 flags。从池中复用时沿用资源属性，重新分配句柄世代。纹理创建后按实际资源描述记录 flags、mip、层、平面数与子资源总数。整张纹理状态一致时，按范围校验一次；状态分裂时逐子资源处理。光栅 pass 先批量转换颜色和深度附件再清屏。世界帧以原生尺寸、100% 比例录制且关闭抗锯齿、重建和帧生成、未登记运动附件时，已声明的颜色、追加颜色和深度附件在 pass 末分别校验 `RENDER_TARGET` 或 `DEPTH_WRITE`。下一消费者按实际子资源状态转换，列表关闭时统一回到 `COMMON`。其余 pass 在结束时将附件转回 `COMMON`。

光栅绘制合并绑定、顶点、索引和间接参数的读状态并保活。多绘制中途覆盖绑定后重新应用读状态并集，pass 结束校验退出状态。

普通绘制在当前录制中按根签名、绑定布局与逐槽资源复用 SRV 索引块。CBV 在同一缓冲内换范围时仍校验长度、偏移和 256 B 地址对齐，并按当前状态重查读范围。根绑定失效时完整重放。收尾先合并分裂的子资源，再按 shader 读取资源优先的顺序转回 COMMON，每批最多 64 条转换。

Reflex 和 PCL 只在 Streamline 绑定设备成功后解析函数入口，借用设备持有的 interposer。帧标记和 Present 只访问本设备的入口。设备关闭时清除入口并保留用户的模式与限帧设置。

`FrameStorage` 为嵌套 pass 的每一层保留独立的声明计划。每次领取 4096 个连续的唯一 token，发给调用者的 token 只作身份比较。计划复用时旧 token 失效。帧内按资源保存首个声明位置，只在同一 pass 内检查该资源先前声明的范围。排程用 64 位掩码过滤首次出现的资源，碰撞时核对完整资源身份和子资源范围。资源版本和子资源读写依赖按帧维护。普通绘制对同一视图内连续且初态相同的只读 mip 按范围申报。排程逐子资源记录转换和写入依赖。录制时沿用本帧校验过的子资源总数，按顺序合并同一资源、同一前后状态的连续范围。全范围且初态统一时使用 `ALL_SUBRESOURCES`，有分离状态时按实际的 mip 状态转换。每批最多 64 条 barrier，在下一条绘制、派发或复制前提交。结束时逐子资源核对状态。重置移除引用和依赖，只缓存空闲 CPU 容器。raw 资源按录制成组交给对应槽位的租约。地形间接层共享录制身份、fence、资源版本和全局常量地址，每页独立验证范围并持有输出缓冲。

地形程序按深度纹理的句柄世代复用 D32 复制布局和金字塔字节数。每次仍校验视口，并按录制身份、图层作用域和深度写入版本判断能否沿用已有内容。地形 Hi-Z 的 D32 复制从 512 B 开始。第一次归约在前 512 B 写入尺寸与各 mip 的字节偏移和行距，目录从字节 16 起，每级占 8 B。WG 按投影范围的最高有效位选级，跨越三个采样点时再升一级。相邻归约派发之间用 UAV barrier，末次归约后直接转为 `NON_PIXEL_SHADER_RESOURCE`。

`mcdr_dx12WaitForFence` 返回 `1` 表示目标已完成，`0`
表示目标尚未完成或等待出错，错误走 ABI 诊断。FSR-FG 有未完成的输入读取时，下一帧等最后一次读取完成再释放租约。
显示回执的 `commandFenceValue` 对应此显示序号实际关联的提交。取消显示帧时，`mcdr_dx12AbortDisplayFrame` 可能提交尚未关闭的命令列表并等待其完成。
这会推进 `mcdr_dx12GetFenceValue` 返回的 context 序号。正常呈现用提交时保存的 fence 核对回执，取消路径只结算回执结果。
共用 Streamline 会话由 pipeline 专属服务管理，重建和呈现只取得各自功能句柄；不分别创建相互争用的全局会话。

### 1.2 目标布局

公开模块接口放 `src/module/render/<domain>/`，实现放 `src/render/<domain>/`；domain 包含 contracts、pipeline、scene、
geometry、material、atmosphere、transport、reconstruction、presentation。SDK 实现归所属 domain 的 `adapters/<provider>/`。
RadianceCache 归 transport，TextureStreaming 归 material；WG node record/队列布局留在 transport 内部。
这些是目标目录，尚未创建对应源码。不要将新业务平铺到 device/surface、ABI 桥或无边界的 manager/helper/util 集合。
封装必须承担业务不变式、生命周期或 SDK 隔离，避免只有逐层转发的接口；热路径按图/模式特化，配置检查不进入逐光线循环。

## 2. 两条重建模式

`LightingSignals → NRD → 分项重调制/合成 → DLSS SR / FSR SR / XeSS SR → WorldColor`。
`LightingSignals + Guides → DLSS RR → WorldColor`。
RR 与 NRD 互斥，RR 不再叠另一轮 SR；世界 HDR 输出只有一个 owner。
查询 unknown 与显示估计分离，有效光照项独立保留；不把缺样本写成真实黑值，也不整像素读原版颜色掩盖缺口。
信号携带辐射域/单位、估计来源、置信度和 guide/history 引用；表面、透射、体积与 Kerr 贡献可使用不同重投影描述。
SDK adapter 只产生其公开 API 支持的输入；特殊层的独立恢复和合成位置写入支持组合表，不能假装首表面运动描述了所有贡献。
HistoryController 按 worldEpoch、view ID、内容/驻留/覆盖、材质/模型、光照、相机和尺寸变化通知真实消费者。
SDK 历史只经其公开 reset/confidence/disocclusion 接口失效；无局部协议时执行合法 reset，不修改 SDK 私有布局。

## 3. ABI 与资源

公开 ABI 采用 size/version、固定枚举/单位的 POD 描述和不透明句柄，保持 C linkage；C++ 模块私有类型不跨 ABI。
扩展记录声明类型/大小和是否必需，未知必需扩展报错；公共场景 schema 不包含 SDK 结构、GPU 地址、descriptor 或 cluster 索引。
JVM 调用聚合为创建/销毁、增量场景、图配置、帧执行和统计；低层 Blaze3D ABI 继续服务原版渲染抽象。
光栅命令流在 replay 调用返回前读完，执行到 GPU 的资源继续由命令上下文按 fence 持有。空命令流可以用空指针提交结束模式，native 仍关闭已打开的 Pass 并完成它的资源声明。
SceneDelta 在接收时取得完整所有权；异步任务不能持有已经关闭的 Java Arena。
geometry、AS、texture、frame、SDK history 共用实际分配预算，按最后使用 fence 回收；未提交与取消分别处理。
账本包含 AS scratch、上传、训练缓冲、重载/流送新旧副本和 SDK in-flight 资源；共享资源只计一次，另列每帧上传/构建/训练工作预算。
不会每帧重新扫描/排序所有来源、构造全量 FFM 描述或复制整份几何镜像。

### 3.1 可重建资产和查询边界

LoD 数据库保存几何中间表示、材质映射、误差界、来源和生成配方；MG cluster/AS 仅为派生缓存。
材质保留原图、颜色空间、通道/动画和授权；NTC/GPU 布局不能替代源资产。模型保存训练配方、归一化、谱基、支持域与版本。
缓存键包含源内容、schema、生成器和工具链；格式变化从中间数据重建，不要求玩家重新探索世界。

SceneQuery 返回稳定表面/材质 ID、距离、法线与覆盖/unknown 事实；内部 DDA 页号和 cluster 地址不得泄漏给着色消费者。
DDA 的页/跳空/压缩/任务组织在本模块优化，不能改变简单实心块的归属。
Transport 的 TrajectoryIntegrator 生成有限段和误差界，Geometry 查询段内交点；累计路径长度、局部段参数与屏幕 viewZ 分开。

## 4. 神经光谱和环境

路径状态包含 wavelength/PDF/throughput/medium；观察输出使用 380–780 nm，可见结果在声明的输出边界积成 XYZ/线性 RGB。
源发射/介质谱声明独立有效范围、单位、谱基和范围外规则，覆盖所选 Kerr 频移域，不把发射数据硬裁成观察波段。
光谱材质与 guiding 网络有训练配方、谱基、归一化、版本与 RTXNS 推理；RGB cache 不冒充波长辐亮度。
光谱来源标记 measured/authored/inferred；RGB 推断记录参考照明和模型域，不当成唯一真实光谱。
光谱域、RGB 缓存域和显示域的转换各有 owner、单位和版本；范围外访问需可诊断，不能静默延用错误模型。
大气/云使用共同有限区间 L/T，MG 与精确域共享世界单位；黑洞使用专用 Kerr 曲线路径节点和光谱频移。

## 5. 错误和构建

优先使用 SM6.9、WG/CoopVec；每个模块声明实际 shader profile、设备能力和资产要求，图编译聚合所选组合的硬门槛。
WG/CoopVec/MG 分别验证，锁定 Agility/DXC/Slang/SDK/驱动；SM6.9 编译成功不能代替设备验证。
支持组合表规定输运域、轨迹、缓存、重建和呈现的合法连接，不承诺任意开关组合可用。
只创建活跃图需要的 SDK context 和历史；缺能力、运行库或图编译失败时明确报错，不创建自动低 SM、无 WG 或换 provider 路径。
SDK include 留在模块全局片段或适当 TU；构建继续使用项目定义的 MSBuild/C++ 最新标准。
所有新实现同步更新 ABI 和对应模块文档；设计文档不代替构建、资源寿命和完整场景检查。

## 6. 变更与验证

公共语义、业务所有权、DDA/BVH/MG 分工和生产模式是不变式；内部页布局、节点拆分、SDK 编码和网络结构可在所属模块调整。
ABI/单位/寿命、持久格式、信号语义或支持设备集合改变时，更新契约、消费者、迁移和检查；不只增加版本号。
升级 NRD 不要求修改 Minecraft 采集，升级 MG 不要求重写材质源数据，替换光谱网络不要求修改 Present。

保留确定性采样、带版本/hash 的场景增量回放、分项光照/历史拒绝输出、关闭缓存的参考积分；不承诺跨 GPU 位级一致。
光栅 GPU 计时复用录制槽和提交 fence。开启 `[debug] profiling` 与 `frameCallCounters` 后，通过 `DXEGP.D3D12.FrameWork` 采集 ETW。保留 QPC 时钟并启用关键字 `0x2`。按 PID、`QueueId`、`QueueFence` 配对 `GpuDirectSubmit` 和 `GpuDirectTiming`，用 `GpuDirectPresent` 关联实际 DXGI 调用，`GpuDirectDependency` 记录队列依赖。若缺失时间戳、校准对或结束 fence，保留缺测状态。按 GPU tick 和同队列频率计算时间跨度，跨队列比较前检查校准误差。跨度含调度和同步空档，单独统计可确认的引擎执行与等待。

主渲染与混合呈现均用 DIRECT 队列。混合呈现为每个交换链图像保留独立的计时复制列表，仅在采集时使用，等原有呈现 fence 完成后读取时间戳。普通列表保留无查询路径。`DisplayCopyBytes` 和 `HybridCopyBytes` 分别计显示目标复制和混合呈现的第二次复制，按像素与格式记录逻辑字节。对照显示间隔用 PresentMon 或 DxgKrnl 事件结合前台状态，禁止用调用次数代替显示帧数。

正常完成的无超分帧仅失效超分历史。帧生成保留上次成功呈现的相机，取消或失败时一并失效。只有 SDK 接受当帧历史且 Present 成功时才计入额外输出帧。XeSS-FG 使用 HUDLess 与 UI 纹理，在标记资源后设置 Present ID。

显示运动合并时，覆盖值 1 表示有表面但缺少逐像素历史。层历史有效且深度和运动合法时，在 3×3 邻域优先取同层、深度差不超过 `max(0.02 * depth, 1e-6)` 的有效运动。没有合适邻居时保留重投影估计。缺少层历史或最终运动无效时跳过当帧插帧。
检查真实 ABI/扩展、资源租约/退休、坐标/单位/PDF、历史失效及无环依赖/SDK 隔离，不能以源码字符串匹配证明行为正确。
模块交付同时包含这些诊断和契约检查，不按每个小步骤建立最小出图门槛；画面质量由实际场景和用户目视确认。
