# 地形 Work Graph 与 meshlet 驻留

批量上传先逐条校验并保留录制引用，再按原顺序录制非空的 `CopyBufferRegion`。

不透明、镂空和 OIT 地形在 Resource Binding Tier 3 使用 `mcdr_dx12PrepareTerrainWorkGraphLayerV3`。
`MCDR_PASS_TERRAIN_LAYER_V1` 携带 8 B 的非零图层句柄，回放时调用 `mcdr_dx12DrawTerrainWorkGraphLayer`。每个非空图层提交一个句柄，由 GPU 追加非空页的 dispatch 命令。
JVM 按压缩顶点页发布 section 范围。Resource Binding Tier 3 通过页表把同一地形层的驻留页交给一次
`DispatchGraph`。V6 模式 2 在 backing buffer 创建时写入持久 SRV/UAV。根 SRV `t18` 指向本次录制的页元数据。
每页 56 B，按候选、atlas、BFS 和可见输出的顺序存四个堆索引、四个字节偏移、四个长度，末尾为 section 数和 meshlet 容量。
模式 3 和 4 的记录在同一布局后追加顶点 SRV 索引、顶点起始偏移、顶点字节数和可见表 SRV 索引，
每页共 72 B。WG 通过 `ResourceDescriptorHeap` 读取各页切片，空图层直接返回。输入、输出和元数据随提交租约保活至 Fence 完成。
`SectionEntry` 跳过 BFS 位图为空的 region，再用视锥和可用的同帧 Hi-Z 筛选。`SectionRange` 只读取命中的 section，
`MeshletRange` 按 wave 汇总可见 meshlet。低于 Tier 3 时，按根签名可用槽位分组，每组最多四页。
模式 3 和 4 为整层生成一份间接参数和计数，调用一次 `ExecuteIndirect`。普通有序混合管线保持 indexed indirect 顺序。

无深度输入的 V6 模式 3 和 4 程序可以用非零 `layerScope` 标记一份可见输出。调用方确认完整的驻留选择、相机和剔除设置相同后，用 `mcdr_dx12TryReuseTerrainLayerV1` 传入原 scope、当次 globals 和所有顶点切片。程序只保留最近一次准备的结果，重新准备前释放缓存引用。必须在同一 Fence 上已提交，原录制的取消标记有效，各页对象世代、描述符世代、索引和范围均须匹配。

命中时，每个录制槽持有同一份只读页表、可见列表和间接命令，获得带本次资源版本和录制身份的新句柄。当前选择的顶点由提交租约保活。MS 直接读取可见条目中的顶点基址，绘制只声明当次顶点、常量、图形输入及可见输出和间接参数。跨录制按实际读用途从 COMMON 进入 SRV 和 INDIRECT_ARGUMENT。源录制的 atlas、候选和掩码允许按原 Fence 退休。

## 资源布局

每个 encoder 的 JVM 地形 owner 维护 DEFAULT heap 静态 atlas。checked buffer-copy ABI 上传新观察到的
不可变几何，全部拷贝录制成功后才发布新 atlas 与偏移。每个静态描述符为 16 B：量化最小边界/quad 数、
量化最大边界/方向位、局部顶点偏移和保留 uint；不包含临时 section 下标。

模式 3 和 4 先给整层间接参数预留预算，再将同层各页的可见表顺序放进一块缓冲。每页的 `offsets.w` 从块首计，`lengths.w` 只覆盖本页，超过 `INT_MAX` 前在页边界切换到下一块。每块共享一对持久 raw UAV/SRV，清零表头、追加及读取均使用本页偏移。顶点对象、对象世代、描述符世代、索引及字节范围仍按页核对。

程序从仅有池引用的缓冲中选择能容纳请求的最小块。预算不足时只释放空闲块。
`D3D12_OPTIONS16` 的 `GPUUploadHeapSupported` 为真时，地形页元数据和 Tier 3 专用的 `MAP_WRITE | COPY_SRC | 0x10000` 输入使用 `GPU_UPLOAD`，其余设备使用 `UPLOAD`。两种堆均在 `GENERIC_READ` 下持久映射，池按堆类型区分。

原始 28 B 顶点写入 DEFAULT，保留 COPY_DST。回收线程按需预建一个 16 MiB DEFAULT 压缩页。另为地形输入预建最多两个 512 KiB 持久映射页。按用法、大小及堆类型取页。在锁外创建资源、绑定 raw SRV 并按需映射，分配时优先取回相同规格的退休页，再取预建页。每次交付创建新的对象身份。设备排空时先停补页，等正在创建的页交回，再释放库存并等待回收线程退出。

每份录制租约独占一张持久映射的上传页表。按本次非空页数乘记录步长申请，页表和整层间接参数各按 64 KiB 向上取整。
仅在租约回到空闲池后复用或扩容。命令预算按已保留的最大切片数加计数器计算，写入和执行的上限取本次切片数。

每批候选为 40 B/section，GPU 输出为 32 B 表头 + 实例表（模式 4 每段 16 B，其余每段 32 B） + 8 B/可见 meshlet。
V6 按空间分组，在驻留 section 行后追加每组一个 32 B region 记录。前四个 32 位字为最小 section 原点和首行下标，
后四个字为最大 section 原点和组内行数。行数最高位为整体剔除许可，每组最多 64 行。驻留行不随 BFS 或 fade 改写。
每次派发单独上传 12 B/region 的 BFS 记录，依次为两个 32 位位图和 fade 起始下标，后接所有命中位的 float fade。
GPU 用位图计算组内排序，读取 fade 并写回原 section 可见行的相同字段。失效的范围或越界的 fade 不产生工作。
V6 模式 3 和 4 的 V3 入口只传一份 uniforms 和 globals。其后每页依次追加驻留表、atlas、BFS 数据，范围总数为 `uniformCount + 1 + 3 × pageCount`。校验共享前缀长度与程序一致，页数为 1 到 65,535。V2 入口逐页接收完整绑定。两个入口都逐页校验顶点切片、驻留行数和本帧命中项的 meshlet 容量。
V5 在 40 B 的 section 行后追加每 64 行一个 32 B 的 region 记录。记录由最小 section 原点、
可剔除位、最大 section 原点和保留字组成。JVM 按已冻结的页内候选顺序缓存该范围，保留原 section 下标。
不足 16 个 section 或包含越界几何的 region 跳过整体剔除。GPU 测试覆盖最后一行的 16 格边界。
region 被遮挡时不写对应输出 section 行，可见 meshlet 只引用本次已写的行。
整层 mesh root bindings 使用 `t18` 页元数据、`b8` globals 和 `b9` 的页号与可见切片起点。
外部根签名的 binding type/register 顺序与 push constants 大小必须匹配管线。
一条整层间接命令为 20 B，最多派发 `256 × 16383` 个 meshlet。尾组在 MS 中检查 GPU 可见数。
非空页才追加命令。有容量错误的页跳过。整层参数缓冲偏移 0 存计数，偏移 4 存命令记录。
native 在计算切片数量前拒绝会使 `uint32_t` 向上取整加法回绕的容量，避免生成零长度间接参数。

## 录制与寿命

prepare/draw 在 native 内通过 `beginDeclaredPass`/`finishDeclaredPass` 导入资源，继承实际附件的父 token。
整层 prepare 声明公共 uniform 和 globals、各页候选范围、atlas、BFS 数据、顶点范围和可见表，以及整层参数缓冲。WG 将顶点基址写入可见条目。只有逐页绘制的批次保留 atlas 对象和地址，整层 draw 直接读取可见条目。
初始化清零计数和可见表头，UAV barrier 后派发 WG。WG 的 UAV barrier 保护随后的参数生成，参数生成后批量将各可见表缓冲转成 `NON_PIXEL_SHADER_RESOURCE`，
计数和命令一起转成 `INDIRECT_ARGUMENT`，在结束 prepare 前提交完这些转换。
draw 同时导入几何读取和
当前 mesh pipeline 实际绑定的材质 CBV/SRV，纹理保留真实 subresource 范围。mesh descriptor 与
root signature 必须传递同一组常规 binding 类型与顺序；JVM `Prepared.draw` 将 Tier 3 图层和绑定同段回放，返回前完成录制。命令流借用图层句柄，外部句柄必须存活到回放结束。

通用 graphics command 采集的 VBO 读取范围使用实际 vertex offset 到 buffer 末尾的可读区间；已有 terrain capture 时沿用经过 metadata 校验的精确 vertex 区间。候选 section 表长度只描述候选输入，不能代替顶点字节范围。范围声明用于输入保活与内容检查，缺少完整事件的 packet 仍不可重放。

mesh PSO 的颜色附件依次为原 pass 附件、可选 OIT additional 附件、可选 raster motion 附件。
motion 必须位于最后，格式为完整写入的 `RGBA32_FLOAT`；`setPipeline` 校验 PSO 与当前附件数量一致。
切换 additional 附件保留已选中的 motion；解除 motion 注册保留 additional 附件。
motion 仅在单颜色 pass 的颜色、深度和 mip 与注册的 world 附件完全匹配时激活，
OIT accumulate pass 不会因存在 additional 附件而自动取得 world motion。

mesh PSO 按 motion 前各颜色附件的格式与写掩码计算是否写世界颜色。
Work Graph draw 仅在该标记有效时记录原 pass 的颜色写入；只写 motion 的 PSO 不更新该标记。

wrapped 与私有 raw 资源共用 `PassResourceUse`，同一 resource/subresource 的兼容只读状态统一合并。
`UPLOAD` 与 `GPU_UPLOAD` 保持 `GENERIC_READ`，私有输出创建于 `COMMON`，基准初态仍经 context tracker 查询。
列表结束回到 `COMMON`，batch 不保存跨列表状态。prepare 只接受有效 Recording 帧的冻结版本，
draw 还校验 batch 的资源版本、context fence 和录制序号；祖先附件与子输入重叠时终止录制。

OIT 三道可以复用透明地形的可见列表和间接参数。复用前检查同一录制、页序列、剔除参数、相机输入及活动深度的遮挡版本，
各道仍绑定自己的图形管线。反向 Z 下，只能写入更近深度的绘制保留原有遮挡。清除、覆盖式复制及可能写入更远深度的绘制使旧版本失效。

Hi-Z 从当前 D32 深度附件复制第 0 级，后续各级按 2×2 取反向 Z 最小值。页表 ABI 的 `ReduceTerrainDepthMips` 每次派发归约最多四级，
线程组之间的层级依赖用 UAV 屏障同步。根描述符分组 ABI 使用 `ReduceTerrainDepth` 逐级派发。两种入口生成相同字节布局。
同一层的各页共享首次取得的深度。Tier 3 跨层复用还要求同一录制、同一 D32 资源、完整视口、相同的非零遮挡版本和逐字节相同的归约 DXIL。
在反向 Z 下，后续绘制只写入更近的深度时，旧层级的最小值仍能保守判断遮挡。线程局部记录只持有弱引用，实际金字塔随创建它的录制槽位保留到 Fence 完成。

`TerrainRecordingLease` 把元数据、整层间接参数和所有可见表缓冲保留到当前 context slot 的 Fence 完成。
普通 Bindless、整层材质 SRV 表和驻留地形 SRV/UAV 共用一个 shader-visible 堆。Tier 3 从计数器清零、DispatchGraph、生成参数到 ExecuteIndirect 连续使用该堆。下一条传统管线按需换堆，外部 SDK 返回后按当前管线恢复根绑定。每个 context 的三个材质分段分别在对应 Fence 完成后复用。
图形管线持有与其根签名配套的整层间接命令签名。
声明入口为整个录制列表保活地形输入和 vertex，设置图形管线时为同一列表保活 PSO 和 root signature。
JVM 关闭 Prepared 仅释放外部 batch 句柄，frame reset 不撤销 context 中尚未完成的录制租约。

atlas 替换和上传失败的 buffer 先登记到当前 encoder 的提交退休队列，只有对应 fence 完成后才释放；
这层 JVM 退休与 native 的录制租约同时生效。`flushPendingDeletes` 必须同时满足 queue fence/open-list
条件和 `recordingReferences == 0`；强制清理也不回收有录制引用的对象。slot 租约只在对应 per-context
fence 等待成功并 Reset 后清空。

encoder 的 `retainUntilCommandsClosed` 负责最终 atlas owner 的关闭；它不是扩容旧 atlas 的唯一保护。
关闭 encoder 时先等待 fence、销毁 context，再关闭 owner；等待失败保留资源。

## 能力与容量

JVM 接受原版按设备限制拆分的连续 indirect command 子范围：同 GPU buffer owner、完整位于采集范围内且按 20 B 对齐，原 command、geometry 与 primitive 顺序保持一致。prepared facts 在申请 native batch 前构建。JVM 的 FFM 参数分配按实际目标布局和大小选择缓存或调用内内存；上传资源仍按真实 context fence 退休。

terrain draw receipt 与 tile binning/replay 录制失败使用 `recordingFailed`，不把尚未提交的失败标成 `submissionFailed`；Work Graph draw 通过入口参数检查后，执行准备和 GPU 录制阶段的失败同时完成 graphics observer 的 `Failed` 回执。旧 `BatchV2/V3` 无法表达完整原版 OIT 事件顺序，公开准备入口返回 `UnsupportedContent`；低层三阶段 binning/replay 不作为完整四 lane executor 的成功结果。

JVM 在地形开启时检查 mesh shader、Work Graph Tier 1.0 和 SM 6.9，缺失即拒绝设备初始化。
原版 terrain 路由选择 MDI：D3D12 地形开启时不能被临时的 MDI=false 绕过，原版间接绘制能力缺失明确报错。

`quadsPerMeshlet` 支持 16/32/64，仅影响新捕获几何。生产编译三个 visible MS PSO，
批次按不可变记录的实际最大 quadCount 选择容量；64 档用 128 线程循环写最多 256 顶点与 128 图元。
方向/空间聚类仍须同步重排顶点流或引入 quad 索引流，单独排序描述符不会改善组内布局。
