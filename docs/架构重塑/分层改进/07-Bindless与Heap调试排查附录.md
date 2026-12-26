# Bindless 与 Descriptor Heap 调试技术方案

[总索引](README.md) · [Profiler 与编辑器](06-Profiler与编辑器.md) · [执行队列](../../../TASK.md) · [已有追踪设计](../效果开发接口技术方案.md)

本方案沿用 T118 排查手册的路径。以 `8804b4a` 为源码基线，D1–D6 为待开发项。首批只做 D1、D2。用例是开发者在 Sponza 中看到 GTAO 异常，选中一次 `GtaoMain`，能查到该次录制的 `depthSlot`、资源名、视图和提交结果。后续再回答该纹理当时有什么内容、某个片元实际取了哪个索引。

## 现状与证据边界

| 已有实现 | 今天能回答的问题 | 还缺什么 |
|---|---|---|
| [BindingSystem](../../../engine/rhi/src/vulkan/binding/BindingSystem.cpp) 与 [公开查询](../../../engine/rhi/include/rhi/Binding.h) | 当前注册句柄的类别、代次、索引，录制引用和退役完成条件 | 按历史帧反查某一代槽位，见 D4 |
| [Set 写入](../../../engine/rhi/src/vulkan/binding/SetBindingBackend.cpp) 与 [Heap 映射和写入](../../../engine/rhi/src/vulkan/binding/DescriptorHeapBackend.cpp) | 两条路径如何把同一个 Shader 接口映射到描述符 | 按设备计划展示偏移与步长，见 D4 |
| [BindingTrace 数据](../../../engine/render/include/render/graph/BindingTrace.h) 与 [实现](../../../engine/render/src/graph/BindingTrace.cpp) | 按帧、帧槽、Pass 子串过滤，记录变体、原始推送字节、摘要、字段、图资源版本、子资源、物理句柄值和提交事实，可格式化报告 | 目前主要由测试挂接，缺 Runtime 单帧请求与 Editor 入口，见 D1、D2 |
| [GTAO 反查用例](../../../tests/render/test_gtao_passes_gpu.cpp) 与 [RHI 对照用例](../../../tests/rhi/test_rhi_binding.cpp) | 验证已录制的索引与参数字节一致，比较两后端的语义和像素，覆盖取消、保守退役等路径 | 测试样例不等于任意产品帧。动态材质组未逐纹理展开，无 Shader 的 Transfer 也不在绑定列表中 |
| [帧捕获](../../../engine/render/src/frame/FrameCapture.cpp) 与 [遥测](../../../engine/render/src/frame/FrameTelemetry.cpp) | 复用已有提交、回读、帧号关联经验 | 任意中间纹理及指定片元的访问证据分别由 D3、D6 提供 |

**三种证据分别保存。** 录制快照说明 CPU 写入了哪些参数。纹理快照说明指定资源版本的内容。Shader 插桩或受支持的单步调试才说明某次调用实际选择了哪个索引。即使索引合法且格式正确，主深度也可能错绑为阴影深度。用资源来源、子资源及确定性像素共同判定。

## 必须保持的正确性约束

- 句柄按设备会话、资源类别、索引和代次验证。CPU 句柄、Shader 索引和 Heap 字节偏移分别显示。不同类别可以有相同索引。槽 0 有合法默认含义，必需输入失效不能静默改成默认资源。
- 注销后拒绝新解析。旧录制在取消时解除引用，提交时记录真实完成点。确认所有相关队列完成、录制引用释放，且未来提交不会再通过持久材质记录引用旧索引后才允许复用。只增 CPU 代次无法阻止旧 GPU 索引采到新图。
- 绑定、屏障、保活来自同一份图访问声明。动态材质通过已声明的资源组保护。追踪遗漏或截断不能影响依赖、裁剪和退役。
- Set 和 Heap 依据各自设备布局解释槽位。Heap 写入、管线映射与诊断共用既有布局计划，检查区域、对齐、边界、可见性与实际绑定的堆。采样器堆独立处理，禁止硬编码设备描述符大小。

## 一、如何判断先查哪一层

Bindless 表示 Shader 用索引选择资源。项目有两种承载方式，Set 用描述符数组，Heap 将描述符放在按设备计划排列的内存中。资源本体、访问视图、CPU 注册句柄、Shader 索引、描述符存放地址是五个不同概念。贴图错误时先查逻辑选择，再看实现。

| 症状 | 最省事的第一步 | 要排除的其他原因 |
|---|---|---|
| 两条路径都把木头画成金属 | 确认同一物体的 `materialIndex` 和 `MaterialGpu` 字段 | 资产打包、UV、颜色空间、LOD、着色器变体 |
| 仅 Set 错 | 检查当前绑定集合、binding 和数组下标 | 管线布局、更新时机、错误表版本 |
| 仅 Heap 错 | 比对槽位写入和管线映射的基址、步长和实际绑定范围 | 对齐、刷新、资源与采样器堆混用、push data |
| 静止正常，换贴图或隔帧闪烁 | 比较同一提交号的材质版本、槽位代次及最后 GPU 使用点 | 旧帧仍在读、取消录制未释放、跨帧延迟、图像布局 |
| 一片默认色 | 从绑定 info 和材质上传值查是否写入槽 0 | 0 是每个类别的合法默认资源，不自动等同故障 |
| Validation 没报错但画面不对 | 用不同色块与采样模式构造可判定结果 | 合法索引指向错误资源通常不会触发 API 违规 |

对照只用于缩小范围。两个后端都错或都对不代表已经定位根因。不要在产品运行中静默切换。

## 二、沿一个像素反查

例子使用假设值。GBuffer 某个物体应该读红图却变成蓝图。先固定相机、曝光、物体、材质和后端，排除光照，切到 BaseColor。取同一帧同一 draw 的证据。

1. 查 [gbuffer.glsl](../../../shaders/geometry/gbuffer.glsl#L73-L77)。`materialsSlot` 先选材质缓冲，`materialIndex` 再选记录。[material_alpha.glsl](../../../shaders/common/material_alpha.glsl#L15-L16) 中 `textureSlots0.x` 选底色，`samplerSlot` 独立选采样器。先分清这四个数字。还要考虑颜色因子、UV 与 alpha discard。
2. 查 [Binding.h](../../../engine/rhi/include/rhi/Binding.h)。设备所有者线程用 `BindingSystem::info(handle)` 查 kind、`shaderIndex` 和句柄，`resolve` 只给当前有效索引。`activeSlotCount` 和 `retiredPendingCount` 用于看压力。旧句柄注销后不能靠今天的 `info` 还原昨天的映射。不要把 handle 数值直接传 Shader。
3. 假设 `SampledImage=37`、`Sampler=3`。Set 应写 set 0、binding 0 的元素 37，以及 binding 4 的元素 3。见 [SetBindingBackend.cpp](../../../engine/rhi/src/vulkan/binding/SetBindingBackend.cpp#L306)。注意 `BindlessKind` 枚举序号与 binding 号并不完全一致，尤其 `UniformBuffer` 和 `StorageBuffer`。用命名常量。
4. Heap 在 [DescriptorHeapBackend.cpp](../../../engine/rhi/src/vulkan/binding/DescriptorHeapBackend.cpp#L455) 分别检查 resource heap 内的 `sampledImageBaseOffset + 37 * imageStride`，以及 sampler heap 内的 `3 * samplerStride`。两者是各自堆内的字节偏移。核对实际写入的 view、格式、mip/layer、布局、对应的 Shader 映射、范围及绑定。不可把描述符字节当纹理数据。
5. 对照 CPU 想写的索引、实际交给 GPU 的材质记录、Shader 实际选择和对应视图。前三者必须区分。仅有 CPU 日志不能证明 GPU 取到了哪个索引。先以确定性探针检查已知像素；必要时才在测试变体对一个目标像素输出真实索引，等完成点后读取。
6. 若换图才错，记录录制引用、受影响的提交与最后使用完成点。注销后 CPU 句柄可失效，旧 GPU 工作仍需保留原映射。确认所有相关录制解除、队列完成后才重置并复用。禁止靠每帧 `waitIdle` 掩盖问题。

## 三、RenderDoc 与 Nsight 抓帧

1. 固定场景、相机、帧设置和问题像素，记录构建、驱动、工具版本及实际后端。Set 用 `ar_engine.exe`，Heap 用 `ar_engine.exe --descriptor-heap`。先验证最小场景能启动、捕获并回放，再排查产品画面。不能依靠启动参数推断设备最终选择。
2. Set 优先用 RenderDoc。定位首次出现错误的附件及写入它的事件，必要时用 Pixel History。按 Pass Marker 找 draw/dispatch，查看 Pipeline State、推送参数和 Buffer Viewer。间接绘制先核对命令与 firstInstance，再查实例行、材质行、纹理数组元素与独立采样器。Texture Viewer 检查目标子资源、通道与颜色空间。动态访问反馈与像素单步能否使用取决于工具和 Shader。只看到数组元素已经绑定不足以证明片元读了它。
3. Heap 先查 [RenderDoc #3781](https://github.com/baldurk/renderdoc/issues/3781) 与安装版本的扩展支持，不能假设能回放。`VK_EXT_descriptor_heap` 捕获与回放已列入 [Nsight Graphics 2026.2 发布说明](https://developer.nvidia.com/nsight-graphics/getting-started/release-note-v2026.2)。在支持的设备上核对实际绑定的堆、资源区域和采样器区域，再比对写入位置与管线映射。Set 回放只能帮助检查共享逻辑。
4. 无法抓帧时，先对照 [RHI 测试](../../../tests/rhi/test_rhi_binding.cpp) 与 [材质探针](../../../tests/CMakeLists.txt)，再按需插桩。若仅开启捕获后故障消失，保留无捕获下的提交和退役证据，排查新增等待、图裁剪和复用改变。区分工具不支持、初始化失败、回放差异和产品错误。

## 四、模块边界与单帧时序

仅打印日志无法保留槽位复用前的事实。重写绑定系统又会引入第二套生命周期管理。沿用已有追踪，在 Runtime 增加一次性请求和只读快照，Editor 只负责展示。D1–D2 不新增全局管理器、RHI 后端、Shader 变体或 GPU 读回。

```mermaid
sequenceDiagram
    participant E as Editor
    participant R as Runtime
    participant G as RenderGraph
    participant B as BindingTraceSession
    E->>R: 请求下一次录制，附 Pass 过滤条件
    R->>G: 帧槽确定后挂接会话
    R->>B: 设置实际录制编号和帧槽
    G->>B: 记录匹配的 Pass 和绑定
    G->>B: 回执确认提交、取消或保守退役
    R->>R: 复制结果并解除挂接
    R-->>E: 按请求号交付不可变快照
```

### D1　单帧捕获与交付

1. Editor 发起请求，Runtime 分配请求 ID，记录设备会话、过滤条件和状态。首版仅允许一个待处理请求，重复请求返回忙并保留原请求。暂停、最小化且未开始录制时保持待处理，可主动取消。重建设备或关闭时取消待处理请求。
2. 在 [Renderer 帧槽选定和图重置](../../../engine/render/src/Renderer.cpp) 后、图执行前，调用 `setFilter`、`setNextFrameContext`、`graph.setBindingTrace(&session)`。Runtime 持有会话直到回执处理完毕。帧槽会循环，另记单调录制编号；提交成功后才关联提交帧与完成点。按 [RuntimeRenderer](../../../engine/runtime/src/RuntimeRenderer.cpp) 的提交边界处理，禁止用呈现计数猜测。
3. `Recorded` 只代表已录制。`Submitted` 携带真实 SyncPoint，呈现重试不能改写它，也不表示 GPU 已完成。`Aborted` 对应显式放弃。`ConservativelyRetired` 表示回执未明确结算。执行前失败独立记录原因，没有快照时不能套用上一帧。零匹配返回空结果，显示过滤条件。
4. `latestSnapshot()` 返回借用引用。只在捕获时复制为独立拥有的数据，先完成回执处理再复制，解绑后允许下一帧覆盖内部记录。所有成功、报错和取消出口都要清理挂接。保留最近一次结果，默认每次最多 64 个 Pass、每 Pass 32 条，显示两个丢弃计数。禁止把 Graph 令牌、裸设备对象、临时 span 或可变表交给 UI。
5. 验收覆盖关闭追踪、连续两帧只捕一次、空匹配、重复请求、提交前取消、提交后呈现重试、会话关闭。确认正常画面与关闭追踪时一致，失败不改变渲染结果。禁用时无新增逐绘制分配、字符串格式化、提交、等待或读回。复用现有构图期的名称拷贝。

### D2　Pass Inspector

- 在 Editor 的 View 菜单提供 Render Debugger。面板关闭不启动捕获。显示实际后端、请求号、录制号、帧槽、状态、提交点与截断提示。列表保留录制顺序，同名 Pass 用变体与出现序号区分。定时结果只有在提交帧匹配时才显示，缺失显示未知。
- 选中后展示 Shader ID、变体、推送参数摘要与原始字节。绑定表按字段显示用途、图资源名及 ID/版本、Mip/Layer 范围、格式尺寸或 Buffer 范围、物理资源与 View 的不透明标识、CPU 索引/代次、Shader 索引。复用 `formatReport()` 提供复制报告。无法解析的参数保留原始值，不凭偏移猜测。
- 验收用真实 GBuffer → GTAO 路径。选 `GtaoMain.depthSlot`，应追到 `GBuffer.Depth`、D32、Mip 0，Shader 索引等于捕获的推送字段。开关深度 Mip 检查变体与 `mipDepthSlot`，再选同名 Shadow 变体。检查无匹配、截断与资源已退役时面板仍可读。跨后端比较语义与像素，不要求句柄、索引、代次或字节偏移相同。

## 五、后续工具及验收

### D3　Texture Viewer，先覆盖 GTAO

选中语义字段后，下一次构图按视图、Pass、变体、出现序号与字段重新选择。面板显示实际捕获帧，不把后捕获的图标成原帧。若资源已被裁剪、尺寸改变或找不到变体，明确提示重新选择。不能跨帧持有 `RgTexture`。

在目标版本写完且物理存储尚未复用时，声明对应子资源的调试读取，按格式复制或转换到独立目标，按真实完成点异步交付与退役。取消时释放未提交候选，关闭窗口不能提前销毁在途目标。首版只捕一张指定子资源，限定尺寸和字节预算。支持主深度原值与使用捕获相机线性化、法线、Raw/Filtered AO、深度 Mip 和像素值。验证奇数尺寸、背景 0、错误 Mip、同帧别名覆写、切场景与关闭。捕获可能改变图裁剪和池复用，正式性能对比关闭捕获。

### D4　Bindless Inspector 与槽位历史

在设备所有者线程按类别、索引和代次过滤，用有界环形记录保存注册、写入、注销、退役、复用事件与丢弃数。区分描述符写入时间和实际使用提交，缺少历史时标为未知。展示 Set 的 binding/数组元素或 Heap 的区域基址、stride、偏移及范围，复用后端计划。用同索引不同类别、旧代次、取消录制、两个在途提交与完成后复用测试，确保历史不会指向新资源。

### D5　Graph Viewer

从已编译图按需复制逻辑版本、生产者、消费者、子资源、屏障、裁剪原因和物理复用区间。展示包含 Transfer 的依赖链。用 GTAO 关闭裁剪、深度 Mip 跨级访问及同帧不同资源复用反查，区分声明依赖和实际执行。仅查看现有图时不得新增消费者。

### D6　动态材质与 GPU 访问诊断

仅在测试或显式诊断变体中对选定 Pass、像素、实例记录实际的实例号、材质行、纹理和采样器索引。访问前校验每一级范围，越界时先阻止读取。用有界原子预约、丢弃计数和异步回读，禁止全屏无界写日志。验证代次需独立传入期望代次和与该提交相符的槽表，单个索引无法恢复旧身份。GPU-AV 先核对本机支持，不能识别所有合法错绑。

使用颜色编码纹理和打乱的索引，覆盖同一 draw 中非一致访问、换图、槽位复用、越界与合法错图。按资源身份验证实际像素并记录丢弃情况。正式 Shader 不保留诊断写入。诊断失败或工具不可用时保留正常渲染，回到 D1–D2 与确定性像素探针。

## 六、验证与交付

先用已有二进制复核基线，代码修改后按受影响配置重编再执行。以下命令在仓库根目录运行。

```powershell
ctest --test-dir build/Debug -C Debug -R "rhi-binding-set-and-heap-parity|rhi-binding-slot-retire-no-hazard|render-gtao-parity|sample-bindless-material-probes|sample-editor-workbench" --output-on-failure
```

RelWithDebInfo 同步替换目录与配置名。新增测试按仓库规则登记。记录实际后端、输入版本、通过与跳过、已验证和未验证项。手工验收固定场景、视图、分辨率与设置，比较关闭、捕获一帧、再次关闭这三段的结果和开销。测试夹具、产品帧和工具回放分开报告。出现回归先禁用捕获，确认原路径可独立运行。
