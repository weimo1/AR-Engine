# render 模块

## 一帧的世界与视图

从 [RenderFrame](../../../engine/render/include/render/frame/RenderFrame.h) 和 [帧实现](../../../engine/render/src/frame/RenderFrame.cpp) 阅读产品入口。Renderer 和 RenderWorld 由调用方持有，必须比借用它们的帧活得久。

1. `RenderFrame::begin(renderer)` 取得帧槽和图代次。成功后由这个只可移动的作用域负责提交或取消。自定义图仍可单独使用 Renderer 的手动接口。作用域活跃时，手动 endFrame 与 close 返回错误，手动 cancelFrame 无效。不要手动重置当前图。
2. `prepareWorld(world, firstView)` 等待该槽可写，上传世界资源，持有一个 WorldFrame。每帧只允许一次。只合成 UI 的帧可跳过世界准备。
3. `prepareView(input)` 生成独立的 [PreparedView](../../../engine/render/include/render/frame/PreparedView.h)，拥有输入、绘制列表和统计。多个视图共享世界资源，各自剔除和排序。共享要求打包后的光照字节一致。旧视空间方向光可能因相机旋转产生不同的光照，遇到这种组合显式拒绝。
4. Direct 模式取得交换链图像后，`resizeProjection` 可以按新尺寸重建投影相关的列表。位姿或裁剪面改变会被拒绝，失败保留原视图。截图使用最终相机。
5. `appendSceneView(target, view, overlay)` 检查图代次、帧号、槽位和场景快照，拒绝过期或已移走的视图。调用返回后图持有录制所需数据。
6. `submit()` 成功后立即用实际完成点登记世界资源的 GPU 使用。后续呈现失败仍保留该事实。提交前退出会取消图与世界借用，已完成的上传不会撤销。交换链重建和截图票据由 Runtime 处理；[FrameCapture](../../../engine/render/include/render/frame/FrameCapture.h) 对已提交票据单次绑定 `SyncPoint`（拒绝无效完成点或重复覆写），呈现异常时经 `discardSubmitted()` 交由 `RetireQueue` 按提交完成点延迟退役，不提前销毁在途读回缓冲。

### 后处理接口

[View.h](../../../engine/render/include/render/View.h) 中的 PostProcessSettings 按 `gtao`、`bloom`、`fxaa`、`toneMapping` 和 `shaderLab` 分组。配置字段由编辑器映射，GPU 参数按各效果的共享布局打包。新增配置无需改变已有 INI 键或显存布局。

GTAO、Bloom、Shader Lab 和 FXAA 接收具体纹理、缓冲及必要的采样器或代次。效果只返回结果，由管线决定下一步使用哪一版资源。GTAO 与 Bloom 关闭时没有输出纹理，Shader Lab 关闭时返回原 HDR。每个图节点仍须独立声明读写令牌。

## 阅读和扩展渲染管线

从 [RenderPipeline.cpp](../../../engine/render/src/RenderPipeline.cpp) 的 `addToGraph` 阅读单视图路径。入口校验配置，栈上的 `ViewBuilder` 顺序组织几何、光照、透明、后处理和输出。每个视图独占一份黑板。准备好的管线与采样器由更长寿的 `RenderPipeline` 持有。录制回调不能捕获构图期间的栈对象。

- 新效果在 `src/passes/<领域>/` 放置私有头和实现。先确定输入、输出、关闭条件与失败语义，再接入对应阶段。只有创建或释放设备资源时才增加准备和逆序释放步骤。
- 私有共享基础设施位于 `src/passes/common/` 与 `src/passes/geometry/`：[RenderContext](../../../engine/render/src/passes/common/RenderContext.h) 统一只读视图/唯一可写游标/一次性写入意图与编译期成员指针绑定，[FullscreenPipeline](../../../engine/render/src/passes/common/FullscreenPipeline.h) 与 [ComputePipeline](../../../engine/render/src/passes/common/ComputePipeline.h) 统一事务式多管线准备，[FullscreenPass](../../../engine/render/src/passes/common/FullscreenPass.h) 提供 `PassSamplerSlot` 事务采样器，[PassInputContracts](../../../engine/render/src/passes/common/PassInputContracts.h) 统一纹理/Cube/缓冲契约校验与字段级失败定位（成功路径零堆分配），[CheckedGraphPass](../../../engine/render/src/passes/common/CheckedGraphPass.h) 统一 Raster/Compute/Transfer 首错短路与注册收敛，[RasterViewport](../../../engine/render/src/passes/common/RasterViewport.h) 统一含 `renderArea.offset` 的正/负高度视口，[GeometryDrawPlan](../../../engine/render/src/passes/geometry/GeometryDrawPlan.h) 统一 `PackedStaticVertex` 顶点布局及 GBuffer/Shadow 的 Direct/BatchedIndirect/IndirectCount 决策、声明与录制。
- [GTAO](../../../engine/render/src/passes/lighting/GtaoPass.cpp) 展示主计算与保边滤波如何通过 `RenderContext` + `FullscreenDraw<Push>` 线性交接纹理。开启深度 Mip 时，[GtaoDepthPass](../../../engine/render/src/passes/lighting/GtaoDepthPass.cpp) 先写一张最多五层的 R32Float 瞬态链，逐层声明前一层读取和本层写入，主计算读取整条链。它们与延迟光照均通过 `SurfaceInput` 与 `bindDepth`/`bindTexture`/`bindBuffer` 显式绑定共享 Push 字段（如 `&Eval::normalSlot`），录制时再从当前上下文解析槽位。只读其中一张纹理的效果应单独声明，避免错误保活其他生产者。
- 资源声明写在实际消费节点。禁止跨节点缓存访问令牌，禁止将可选资源无条件加入读集。每个效果在 `tests/render/` 对应领域验证开关、图依赖和像素结果。

## 编辑中的实例快照

[RenderWorld](../../../engine/render/src/world/RenderWorld.cpp) 按主视图、不透明投影、镂空投影和透明四条流管理编辑。每条流首次发生实际改变才复制实例表，发布前按紧凑行顺序冻结记录和对象 ID。未变化的流与旧快照共享只读数据。失败时销毁候选，旧快照继续服务在途帧。改变的流仍需要线性复制，共享材质变更也可能遍历兄弟实例。[WorldEditCostStats](../../../engine/render/include/render/scene/WorldUploadStats.h) 与 `RenderWorld::lastEditCost()` 零堆分配记录每次 `applyDelta` 的绑定数、变更行、实际 fork 流集合、候选表复制字节、冻结快照新分配字节及 CPU 耗时，供 T134 性能基线量化后再决定是否改造存储结构。


## Bindless与GPU效果验证（2026-11-06）

用户要求记录GPU/Bindless调试方式，并确认继续按总体架构推进。本节明确后续渲染功能需要的验证方向，具体接口、图像容差和采样预算随相应切片设计。

render负责把场景对象、材质和pass的语义ID关联到rhi资源/槽位及提交证据。提供可复现的固定相机和场景、资源ID/材质ID等必要调试视图，并能按pass隔离问题。资源生命周期和工具接入职责见[rhi调试方案](../rhi/README.md#gpu与bindless调试方案2026-11-06)。

首次Bindless验证使用少量已知颜色纹理及确定的材质索引，比较实际采样结果与预期，并覆盖有效边界、容量限制、缺失资源、多帧更新和退役后复用。索引合法却读取错误纹理时，通过材质→Shader索引→槽位→资源映射查找原因。A/B绑定使用相同场景和材质语义，图像比较及适用数值检查共同提供证据。

GPU Driven阶段将可见对象与间接参数同CPU参考结果对照，分别验证空集合、全可见和容量边界。Shader布局、坐标、深度和颜色错误通过专用小场景及数值性质检查定位。截图存在、日志无错误和进程成功退出均不足以判画面通过。

必要时采用诊断Shader和有界调试Buffer记录选定pass、对象或少量异常访问，在关联提交完成后回读。容量、溢出计数、读取时机和结果解释由该切片明确，避免逐像素printf或常驻全量回读。高成本诊断和正式性能测量分别记录配置。

实现每项渲染能力时同步准备对应复现场景、调试视图和检查，运行产物关联构建、Shader变体、绑定模式、资源版本及帧/pass身份。测试输出位置遵循项目build/约定，正式长期文档保留有效结果和复现方法。

状态：2026-10-23数据与扩展边界已确认；尚未实现。确认来源A2—A5及主契约见[总体架构确认记录](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-23-架构确认记录)，当前文档任务见[范围](../../../openspec/changes/architecture-record-confirmed-boundaries/proposal.md)。

render持有自身渲染记录、GPU资产映射、视图数据与效果缓存。场景权威与render派生边界保持A2/A4原确认；相机参数/变换及派生矩阵/历史的具体归属见R2待确认建议。执行几何、材质、光照及后处理，向rhi表达资源使用意图。它不直接依赖EnTT或编辑器，也不持有scene组件地址。

## 数据寿命与扩展边界

- 持久RenderScene与每视图可见性分开；阴影、表面捕获和GI不能仅依赖主相机可见列表。
- 每视图及效果历史、表面属性缓存和光照缓存分别管理；按变化事实决定失效，旧GPU资源仍按完成条件退役。具体更新预算与粒度待定。
- 材质求值与主视图输出分开；允许后续辅助捕获复用适用逻辑。虚拟几何和追踪表示保留接入边界，不预先实现Nanite、Lumen或ReSTIR GI。
- 几何前端与光照通过表面语义衔接；第一版GBuffer不等于永久固定唯一几何绘制路径。

图ARCH-DATA-02、确认原文与待讨论项统一在总体架构维护，不重复完整契约。资产/材质详细设计、GPU数据布局、Render Graph实现、同步、追踪和GI算法均待专项方案。

## 诊断与验证

中间输出和检查按能力提供，正常路径避免无界日志、持续回读或诊断性GPU等待。后续验证主视图外捕获、历史失效、数值/图像性质、在途回收和诊断成本；GI还需动态变化与收敛验证。未规定统一容差、性能预算或工具覆盖，尚无运行结果；不扩大[P0范围](../../../openspec/changes/bootstrap-engine-p0/proposal.md)。

## GPU Driven主路径与执行组织

2026-10-24用户明确GPU Driven为核心方向；基础GPU Scene、视锥剔除和间接绘制闭环前移；P6毕设硬性验收及具体里程碑仍待讨论，与P6扩展/四配置实验的具体关系见R3待确认建议。CPU绘制用于原型及正确性对照；具体里程碑、GPU布局与首批几何/材质范围待定，资产细节继续延期。

支持worker并行录制，实际任务粒度按负载测量；GPU可见性、变化上传、视图准备与命令录制分别考虑。自有图形pass以Dynamic Rendering执行，Compute和间接绘制之间明确资源依赖；它不替代Render Graph。每视图可见性和GI历史仍独立管理，不按交换链图像数机械复制。确认来源、图ARCH-GPU-03及参考证据见[总体架构B1—B3](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-24-gpu-driven并行录制与dynamic-rendering确认记录)。未执行功能或性能验收。

## Graph、Shader与绑定契约

2026-10-26补记来源C3—C5见[总体架构](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-26-tick生命周期graphshader与绑定确认补记)。轻量Graph位于render，规划资源依赖/同步/录制任务；持久资源由功能系统持有并导入，声明访问用途、子资源和Bindless集合。最小绘制原型显式执行，扩展多视图/阴影/GI前接入Graph。自动别名与多队列优化后置。

GLSL构建期并行编译，使用有限具名变体并拒绝非法组合；逻辑变体与产物身份分开，缓存覆盖include内容及工具/目标/选项。GPU专用数据核验字段偏移、对齐、步长和矩阵约定，反射工具/schema/生成方式待定。资源句柄、视图及后端绑定分开；不将资产详细设计、额外GPU间接层或接口字段提前定案。主契约与图ARCH-BIND-04统一在总体架构维护，无功能或性能测试结果。

2026-10-27的R1/R2职责细化、R3与P6关系、R4长期数值维护规则均为architect建议，待用户确认，见[待确认建议](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-27-待确认的职责澄清建议)。本入口仅引用B节原数值及候选状态，不增加新的默认值或批准。

## P3c 材质与基础画面

render 管理材质映射、几何阶段的表面输出及光照和显示变换，RHI 管理附件、队列与资源完成。GBuffer 和 HDR 中间颜色随帧槽与视口尺寸管理，环境光资源按设备共享。首版阶段、候选格式、提交时序和验收见 [P3c 技术方案](../../../openspec/changes/p3c-materials-lighting/design.md)，实现待 T26–T29。

## Graph 同帧物理复用的访问边界

编译器为图像的每个 mip/layer 保存尚待保护的访问前沿：当前写者阶段与 access，以及尚未被后续依赖收拢的读取阶段。兼容连续读取合并阶段；读写转换后用新前沿替换旧历史。缓冲沿用当前全资源粒度。布局仍由子资源规划器单独推导，不能把某个 mip 的最后布局当作整张图的状态。

执行器在物理图像换虚拟所有者时继承各子资源前沿。每个子资源第一次真正使用的屏障合并并消费其继承源范围；首次访问可以发生在后续 Pass。新所有者完全未访问的子资源继续把前沿传给下一任，直到对应范围获得同步。discard 允许丢弃内容，但不能丢弃此前访问的依赖。缓冲首次复用时，无论虚拟屏障已存在还是需要补充，都合并前驱源范围。

textureReuseSources / bufferReuseSource 提供只读编译结果核对，不提供物理句柄。图像跨度按 mip * arrayLayers + layer 排列；编译前或无效句柄返回空结果，借用跨度在重新编译、修改或 reset 前使用完毕。上述机制限于既有单队列、单图执行域；跨提交完成检查仍由 RHI 池与调用方负责。具体回归见 R4 技术方案的 T79 补充。

## 自治阴影生产者

ShadowPass 由 render 决定标准深度、光源矩阵、投影体集合和分辨率，通过 Graph 声明实例/几何/间接读及 D32 写入。PSO 由设备缓存持有，附件由 Graph 管理；Pass 不拥有采样器或物理图像。白边比较采样与 PCF 属于光照消费者，投影体的 castShadows 筛选属调用方，光源视锥剔除与主相机剔除分开。正高度阴影视口与未翻转光源矩阵配对，不能沿用主视图的负高度设置。阶段接口与具体数值见 R4 design 的 T76 Shadow 纵切。

## 自治光照消费者

DeferredLightingPass 声明五张 GBuffer、FrameGpu/LightGpu 以及启用的阴影/IBL 读取，由 Graph 生成同步并解析绑定索引。输出是未曝光的线性 RGBA16F；曝光与显示编码由 DisplayPass 负责。主视图负高度约定用于世界位置重建，GBuffer 法线保留视空间；相机 view 必须为刚体变换。

标准 Z 阴影由白边 ClampToBorder/LessOrEqual 比较采样与 3×3 PCF 消费，D32 不能线性过滤时使用 nearest 比较。IBL 使用 LinearMipClamp，避免 LinearClamp 的 maxLod=0 将粗糙度采样锁在首级。Pass 的采样器绑定在 Prepare 中事务式登记，在 BindingSystem 关闭前显式 release；实际 sampler 和 PSO 仍由设备缓存拥有。全部资源槽由 Graph 令牌提供，不读取 LightGpu 的旧固定槽字段。关闭功能不声明对应读集，以允许裁剪生产者；产品入口迁移仍属 T77。

## 自治天空盒合成

SkyboxPass 读取主深度、同帧 FrameGpu 与环境 cube，通过 Load/Store 和预乘 alpha-over 更新已有线性 HDR；只覆盖 Reverse-Z 清值 0 的背景，前景 RGB 与 alpha 保持不变。使用近面齐次点减 cameraPos*w 还原射线，匹配主视图负高度约定，忽略透视相机平移并保留旋转；环境采样为 lod0，不参与曝光。没有天空时由调用方省略该 Pass。PSO/sampler 由设备缓存持有，Pass 只登记一个采样器绑定并在设备绑定系统关闭前 release；HDR/深度/cube 的访问与存活由 Graph 管理。当前只支持已有透视相机，FrameGpu 的位置和逆视图投影矩阵必须一致。完整产品调用链仍随 T77 接入。


## R4 组合管线与帧资源所有权

自治效果由 [RenderPipeline](../../../engine/render/include/render/RenderPipeline.h) 组合，
[Renderer](../../../engine/render/include/render/Renderer.h) 借用公开 `rhi::Device`，负责帧槽、视图上传、Graph 和提交。
窗口、编辑器输入和场景权威仍归上层。当前组合根已进入集成 GPU 验证；真实 Runtime 入口切换和旧 Vulkan 效果删除按 T77 单独核对，不能用本节接口存在代替迁移完成。

| 持有者 | 拥有的状态 | 关闭及失败边界 |
| --- | --- | --- |
| `Renderer` | 每槽命令上下文、arena、每视图 FrameGpu；按输出格式缓存的组合管线 | 槽复用前等待其完成点；先清理 Graph 回调，再 reset arena。关闭先收敛提交，再注销绑定；Device 必须晚于 Renderer 销毁。 |
| `RenderPipeline` | Cull/Shadow/GBuffer/Lighting/Skybox/Display/Overlay 的 PSO 引用与效果采样器绑定 | 编排主相机和光源独立可见集合；不拥有物理附件；`release` 在 BindingSystem 关闭前执行。 |
| `RenderWorld` / `WorldSceneSnapshot` | CPU 候选、逐槽 GPU 表与不可变捕获快照 | 候选失败保旧；各表差分同次提交成功后确认版本；槽复用等待上传和渲染读者。几何与纹理租约由快照保活。 |
| `RenderGraph` | 本帧虚拟资源、声明、回调与同步计划 | `clear()` 释放回调捕获并使句柄失效，必须早于绑定 arena 的 reset/销毁；提交成功才发布外部终态。 |
| RHI stores/RetireQueue | 原生资源、录制借用、提交完成点 | 外层析构只使句柄退役，物理释放仍受录制借用和实际队列完成点保护。 |

[多 mip 演示](../../../engine/render/src/passes/common/MipChainPass.h) 只消费 Graph 原语，不改变 RHI；每级声明上一 mip 的读取和本级写入，消费者只需首级时其余节点应裁剪。奇数尺寸覆盖尾行和尾列，启停及每级数值由 CPU 参考与 Heap/Set 整图对照验证。具体布局、时序和本批验收见 [R4 设计](../../../openspec/changes/r4-render-graph-and-passes/design.md)。


## R5a 实例增量版本边界

当前 R5a 首批是 [InstanceTable](../../../engine/render/src/world/InstanceTable.h) CPU 契约，已通过双配置 174/174 与 DSH 独立评审 7e811047；GPU 帧槽由 T81 实现，产品接线仍属 T83；工程与独立评审状态分别记录。它按对象 ID 查找 core 代数句柄，以 SoA 保存变换、法线、局部包围盒及绘制字段；上传快照打包既有 160B InstanceGpu，不改 Shader ABI。

InstanceUploadPlan 拥有只读数据快照、范围、有效实例数、表身份和槽基线。prepare 不确认任何变更；commit 只表示调用方已成功提交此计划，对应槽尚未接收的新编辑继续保留。计划不能跨表或跨已改变的槽基线使用。表和调用方均按 owner thread 操作，读出的值是副本，plan 的 span 只借用至计划移动或销毁。

删除走紧凑 swap-and-pop，移动位置重新标脏；旧句柄失效，对象 ID 不等于紧凑索引。各帧槽分别确认版本，不能以任一槽更新清除全部脏记录。CPU 计划生成暂为 O(N) 版本扫描；输出量仅为脏记录，无帧耗时或零分配收益声明。

后续 GPU 持有者必须等槽旧读者完成、validate 计划，再录制上传，提交成功后才 commit；失败不确认，扩容该槽强制全量补传，旧缓冲由 RHI 完成条件退役。CPU 测试不能证明 GPU 在途安全。依赖、类图、时序与切片边界见 [R5a 方案](../../../openspec/changes/r5a-render-world-incremental/design.md)。

T81 新增 [InstanceBuffers](../../../engine/render/src/world/InstanceBuffers.h) 逐槽 GPU 镜像（本批待独立评审）：借用表与 Device，独占表提交确认；槽完成后按脏区间复制至 DeviceLocal SSBO，增长候选成功提交才发布。消费者提交点必须 recordUse，Graph/跨队列消费需遵守 R5a §7 状态与等待契约。产品接线仍属 T83。

R5a T82 新增 [MeshPool](../../../engine/render/src/world/MeshPool.h) 与 [MaterialPool](../../../engine/render/src/world/MaterialPool.h)：前者按不可变资产 ID/版本分配 Mega Buffer 范围，租约持有资源，首版固定容量且不复用已发布范围；后者以稳定材质索引维护 128B 分槽版本及纹理租约，clone 明确建立独立覆盖。两种记录缓冲共用私有 GpuRecordSlots，RHI 不增加业务接口。T81–T83 已集中提交并由 DSH 评审 PASS（范围 27857af..d30e852，树 7bf7dba6）；T84 用户验收通过。


T83 产品入口已迁至 [RenderWorld](../../../engine/render/include/render/RenderWorld.h)，旧 SceneResources 调用及实现删除。Runtime 只协调候选、槽完成等待、准备与消费者提交；LightPool/EnvironmentPool 是 RenderWorld 内部实现。捕获持有不可变 WorldSceneSnapshot；分槽 GPU 缓冲借用到该槽复用前，Device 必须长于全部世界和帧。取消不撤销已提交的上传，waitForSlot 同时保护上传与渲染消费者。WorldUploadStats 统计成功路径逻辑复制字节，不作为带宽或帧时性能结论。工程验收与集中 DSH 评审分别记录于 TASK.md。


R5b T87 已通过独立评审（0cf79183），提供 StaticSceneDelta 与 RenderWorld::applyDelta：对已知不可变资源身份更新参数/移除实例；隐藏保留绑定，恢复复用几何/纹理。CPU 表和冻结快照作为候选，失败保留旧表/句柄，成功再发布；活跃准备帧内拒绝编辑。未知对象或资产身份替换由 Runtime 走完整 create。资产内容变化必须完整替换，局部入口不比较原始网格全部字节。CPU 表 fork/冻结数组仍有 O(N) 成本，不承诺整链零分配或帧时收益；GPU 分槽组合提交协议不变。

### 延迟光照具名资源映射

DeferredLighting 的五个固定 GBuffer 输入由效果私有的 `LightingGBufferBinding` 表定义：每行关联 `GBufferOutputs` 成员、预期格式、颜色或深度 aspect 与 `RenderLightingPushParams` 槽成员。输入校验、Graph 读取声明及录制时的槽解析共用这张表；访问令牌只在当前 PassData 内保留。阴影和环境的可选读取仍按输入显式声明，不为复用整组资源而扩大其他 Pass 的读集。

该试点保持 Shader ABI、采样策略及 RHI 公开接口不变，不引入绑定 DSL 或公共 Pass 基类。验证除 Set/Heap 对照外，分别固定材质改变法线、固定法线改变粗糙度，与独立 CPU BRDF 参考核对。工程与统一评审状态见 TASK 的 T98，不据结构调整宣称性能收益。

### 兼容静态 Unlit 预览

StaticPreviewPass 独立组织 Shader、PSO 与图访问，复用 RenderWorld 镜像及 Renderer::prepareViewFrame 的安全帧槽相机数据；不使用深度、PBR 因子、光照或色调映射。Pass 按调用方的 Direct 列表顺序绘制；Runtime 适配器按 StaticSceneSession 的稳定对象 ID 顺序恢复该列表，不能用紧凑存储行顺序代替。空输入可只声明输出清屏。材质/实例/相机缓冲和贴图组通过 Graph 声明，PointRepeat 采样器由 Pass 注册并在 BindingSystem 关闭前归还。

该入口只迁移与项目原版静态 Shader 对匹配且具备预览产物的会话，自定义 Shader 和其余演示仍保留旧消费者。状态见 TASK 的 T100；该切片不代表旧 RHI 全部清退。
