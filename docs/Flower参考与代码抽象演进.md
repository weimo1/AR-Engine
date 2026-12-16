# Flower 参考与引擎代码抽象演进建议

修订 2，2026-11-26。架构建议稿。用户要求核对 Flower 的 Render 与 CPU/Shader 共享定义，并汇总 RHI、assets、Jobs、runtime 的演进方向。当前 AR Engine 输入为 HEAD `4daa1ce` 及同一工作区源码；参考基线是本地 Flower 文件，未运行该引擎。关键接口与迁移取舍由用户最终确认。

用户已确认“GLSL 构建期编译 + 共享 GPU DTO + 最终 SPIR-V 反射核验 + 按 ShaderId 加载”的工程方向，先做 MaterialGpu 纵切，再扩大生成元数据。PSO 管理是本轮补充建议，确认范围和设计见[Shader 与 PSO 管理](第二阶段/Shader与PSO管理.md)。其余跨模块重构保留候选状态。

本文补充[第二阶段总纲](archive/2026-12-05/路线规划/第二阶段架构与开发计划.md)与[六份详细设计](第二阶段/架构接口与诊断.md)。已确认约束继续采用[ADR-0002](adr/0002-Shader采用GLSL与SPIR-V.md)、[ADR-0007](adr/0007-基础构建与第三方依赖选型.md)、[代码架构规范](standards/代码架构规范.md)。阶段进度维护于 TASK.md，实施行为与验收进入相应 OpenSpec proposal。

## 1. 推荐方向

建立可表达 GPU 命令、资源使用与完成条件的薄 RHI，让 render 既声明效果资源又组织效果执行。把 CPU/GPU 数据结构放到可双向编译验证的共享定义，把资产请求和任务结果变成调用方可以直接观察的类型。runtime 保留统一入口，内部按状态所有权组合对象。

| 模块 | 调用方只需表达什么 | 模块内部承担什么 |
| --- | --- | --- |
| render | 效果参数、输入资源和输出，执行条件与绘制列表 | Pass 声明、顺序、管线规格、稳定渲染数据和每视图状态 |
| rhi | 创建资源/管线、绑定、draw/dispatch、提交与完成标识 | Vulkan 编码、上传暂存、引用保活、帧槽复用、描述符及资源退役 |
| assets | 稳定资产引用、导入选项、请求结果与版本 | 解析、解码、依赖、缓存、同请求去重和 CPU 数据保活 |
| core/jobs | 工作、依赖、取消、结果与任务名称 | 队列调度、终态发布、等待规则和关闭汇合 |
| runtime | 打开场景、操作对象/参数、请求环境、推进一帧 | 跨模块组合、场景代数、CPU 修改与 GPU 发布一致性 |
| 应用/editor | 选择、输入捕获、显式参数操作和布局 | 面板、快捷键和交互状态 |

复杂度放到拥有对应知识的层。core 的调度器处理通用任务，资产服务定义解码成功，render 定义 GBuffer 含义，RHI 定义 GPU 执行与最后使用完成。抽象是否有效，用调用方是否仍须反复维护同一套状态和清理规则来评估。

## 2. Flower 的 Render 实际怎样组织

| 源码证据 | 实际职责 | 建议借鉴 |
| --- | --- | --- |
| [RendererManager::tick](<F:/cpp project/flower/source/engine/renderer/renderer.cpp>) | 准备图形命令，更新 RenderScene，并调用渲染回调 | 场景收集与具体视口绘制之间有明确交接点 |
| [DeferredRenderer](<F:/cpp project/flower/source/engine/renderer/deferred_renderer.h>) 与 [tick](<F:/cpp project/flower/source/engine/renderer/deferred_renderer.cpp>) | 每视口的尺寸配置、效果调用顺序和历史图像；主渲染与输出尺寸分开 | 每视图状态/历史独立，能够顺着 tick 阅读整帧 |
| [PassInterface / PassCollector](<F:/cpp project/flower/source/engine/graphics/pass.h>) | 按类型延迟创建并初始化 Pass，持有 ShaderVariant/计算管线，按效果更新和释放 | 效果相关的变体、管线与重建条件集中管理 |
| [StaticMeshPass](<F:/cpp project/flower/source/engine/renderer/pass/staticmesh_pass.cpp>) | 初始化 prepass/GBuffer 变体与管线，执行剔除、绑定与绘制 | 读一个效果文件能追到其 Shader 与命令 |
| [ScopeRenderCmdObject](<F:/cpp project/flower/source/engine/graphics/graphics.h>) | 包住渲染区间、标记和计时，配合附件构建辅助 | 通用编码和成对操作可由 helper/作用域对象维护 |

Flower 的 renderer/pass 中直接使用 VkRenderingAttachmentInfo、vkCmdFillBuffer、VkBufferMemoryBarrier2 等 Vulkan 类型。PassInterface 持有 VulkanContext，管线资源包含 VkPipeline/VkPipelineLayout。本地这个 Render 组织方案具有 Vulkan 绑定特征。其效果组织、资源辅助和调试命名适合借鉴，AR Engine 按当前已确认的 render→rhi 边界提供命令接口。

PassCollector 的虚接口和类型注册服务于它自己的生命周期。AR Engine 当前效果集合闭合，可以继续具体类型/具名函数组合。需要持有管线与历史时使用具体类，纯声明/数学用自由函数，公共接口只承载实际跨模块调用。

### 当前 AR Engine 的缺口

旧版 `engine/render/src/passes/geometry/GBufferPass.cpp` 与 `engine/rhi/src/vulkan/passes/GBufferPass.cpp` 曾分别承担资源声明与 `Presentation::recordGeometryPass` 录制（已于 Phase 4c-2 清退并迁入自治 `GBufferPassNode.cpp`）。当前按效果拆文件提高了可定位性，但多个录制函数仍共同访问 Presentation 的效果状态。

`Presentation`（已于 T102 清退）同时持有灯光、天空、阴影的管线/布局和资源，createGraphicsPipeline 等入口仍按 PipelineKind 识别效果。新增 Pass 容易同时修改 render 规划器、RHI 效果枚举、Presentation 字段及录制分支。建议以新增一个全屏效果时需要改动的文件集合衡量本次收口效果。

## 3. 目标命令与资源边界

```mermaid
flowchart TD
    PASS["render Pass 声明 + execute"] --> GRAPH["Graph 资源与执行计划"]
    PASS --> CMD["rhi CommandContext"]
    GRAPH --> EXEC["render 执行计划 / runtime 驱动"]
    EXEC --> CMD
    CMD --> VK["Vulkan 命令、状态校验与资源保活"]
    VK --> SUB["提交完成 / 退役"]
    SW["Presentation 交换链与帧槽"] --> CMD
```

Graph 的 CPU 规划与 GPU 执行依赖分开表示。RHI 执行 Graph 计划中的用途转换，常规 Pass 不自行另算屏障。独立上传路径明确初末状态和交接点，下一次 Graph 将其作为已初始化导入资源。既有计划回调仍可作为渐进迁移入口。

### 推荐公开契约

以下是语义签名草案，复用现有 handle/error/descriptor 类型后定稿。

```cpp
struct RenderingDesc;       // 资源视图、load/store、clear、extent、layer
struct GraphicsPipelineDesc;
struct GraphicsBindings;
struct IndirectDrawDesc;
struct SubmissionToken;

class CommandContext {
public:
    expected<void, core::Error> beginRendering(const RenderingDesc&);
    void bindPipeline(GraphicsPipelineHandle);
    void bindResources(const GraphicsBindings&);
    void setViewport(const Viewport&);
    void drawIndexedIndirectCount(const IndirectDrawDesc&);
    void endRendering();
};
```

CommandContext 借用单个录制上下文，创建者明确线程/帧槽；一次 begin/end 成对，失败返回后不产生可误提交的半有效区域。提交时持有本次所有引用，包含已录制尚未提交和已提交资源；SubmissionToken 用于判定最后使用完成。弃录释放 CPU 引用，提交失败/设备丢失沿现有安全关闭策略处理。

RenderingDesc 不携带场景物体或 ImGui 类型；附件使用已解析视图句柄，Graph 资源 ID 到后端视图的转换由执行期上下文提供。GraphicsPipelineDesc 由 render 决定格式、Shader、depth/blend/cull，RHI 创建/缓存实际管线，缓存键包括 Shader 产物身份和附件兼容参数。

Set 与 Heap 的物理绑定封装于 RHI。能力查询与 Shader 映射仍可显式表达后端要求，既有 Descriptor Heap 验收继续覆盖。参考 NVRHI/IGL 的职责而采用自有接口，若未来评估直接替换库，应先查验当前 Heap 扩展、SPIR-V 映射和退役协议的实际支持。

- IGL 把 RenderCommandEncoder 与 CommandBuffer 分开，图形 encoder 提供 viewport、pipeline 和资源绑定。适合参考录制范围与接口粒度。[IGL 接口](https://github.com/meta/igl/blob/main/src/igl/RenderCommandEncoder.h)
- NVRHI 提供命令列表、状态跟踪选项、资源使用跟踪与延迟释放。适合参考调用方交付引用后由后端保障存活的契约；状态缓存使用原生 API 绕行后也需要恢复一致。[NVRHI](https://github.com/NVIDIA-RTX/NVRHI)

### 推荐目录与性能约束

```text
engine/render/src/passes/       效果声明、execute 与私有状态
engine/render/include/render/  跨模块使用的视图/场景值契约
engine/rhi/include/rhi/         CommandContext、RenderingDesc、PipelineDesc、句柄
engine/rhi/src/vulkan/          编码、资源、绑定、管线缓存、提交与退役
engine/runtime/src/            场景/资产请求/帧推进的组合对象
shaders/shared/                双向数据与常量定义（候选目录）
shaders/common/                GLSL 算法公共函数
```

先以具体 CommandContext 实现单 Vulkan 路径。抽象成本按 CPU 录制实测，避免每 draw 动态分配、字符串查找、重复绑定表构造和重复引用计数。批次输入用 span/稳定句柄，校验放在入口、发布和 Debug 录制边界。多线程录制进一步使用 worker 专属上下文和命令池，其调度粒度须由测量决定。

## 4. Flower 的 C++ 与 GLSL 共享定义

证据入口是 [install/shader/common_header.h](<F:/cpp project/flower/install/shader/common_header.h>)。它通过 __cplusplus 分支把 vec2/vec3/vec4、mat4 等映射到 GLM，uint 映射到 uint32_t，声明 namespace engine；GLSL 分支保留语言原生类型并适配 constexpr/序列化宏。

C++ 的 [render_scene.h](<F:/cpp project/flower/source/engine/renderer/render_scene.h>) 和 gpu_asset.h 包含该头。GLSL 的 static_mesh.glsl 包含 common_shader.glsl，后者包含 common_header.h。PerFrameData、PerObjectInfo、StaticMeshDrawCommand、常量和枚举数值因而可以由同一份声明维护。

这是通过预处理共享数据定义的工程技术，当前 glslc 流程已经可以使用。C++ 路径与 GLSL 路径分别编译各自可接受的分支，CPU 执行算法与 GPU Shader 仍各有执行入口。Slang 等带泛型/模块能力的 Shader 语言属于另一项语言与工具链选择，当前 GLSL ADR 继续作为实施依据。[Slang 文档](https://docs.shader-slang.org/en/latest/) · [ADR-0002](adr/0002-Shader采用GLSL与SPIR-V.md)

Flower 的 CHECK_SIZE_GPU_SAFE 检查 sizeof 是否为 16 字节倍数。这个检查不能覆盖成员 offset、数组 stride、矩阵 stride 或 bool/vec3 差异。AR Engine 采用共享定义时，需要完整验证编译后的 SPIR-V 接口。[Khronos Shader 内存布局](https://docs.vulkan.org/guide/latest/shader_memory_layout.html)

### 对我们的建议

当前 [static_scene_types.glsl](../shaders/common/static_scene_types.glsl) 与 C++ 的 GPU struct 分别维护字段。推荐先用 MaterialGpu 或 LightingFrameGpu 做一项共享定义试验，再迁移其他稳定 GPU DTO。

1. GPU 数据从 scene/CPU 业务对象中独立。共享文件仅含固定宽标量、明确布局的向量/矩阵、定长数组与常量。
2. CPU 包装层提供 GpuFloat4/GpuUint4/GpuMat4 等存储类型，明确 16B 对齐和列主序；GLSL 分支映射 vec4/uvec4/mat4。单个类型别名不足以保证任意组合布局。
3. 避免共享 std::vector/string、虚函数、原生指针和 C++ bool。标志使用 uint32_t，GPU 索引与 CPU ObjectId 的宽度明确区分。CPU 数组、UBO std140、SSBO std430 与 push constant 分别核验。
4. 两种预处理路径均纳入当前 Shader 输入身份和 C++ 构建依赖。GPU DTO 使用 trivially_copyable/sizeof/alignof/offsetof 检查；每个实际使用的 Shader block 检查 array/matrix stride 与偏移。
5. 加一项已知值 compute 读回，读取至少第二个数组元素、矩阵变换结果和 flags，覆盖只测 sizeof 容易漏掉的 stride 错误。

候选小型共享头形状如下，实际 compatibility 定义与布局验证在实施 change 定稿。

```cpp
// MaterialFactors.shared.h，由各自 compatibility 包装后包含
struct GPU_ALIGN16 MaterialFactors {
    GpuFloat4 baseColorFactor;
    GpuFloat4 metallicRoughnessAoCutoff;
};
```

GLSL 显式指定该 block 的布局，CPU 检查成员 0/16、总大小与数组步长 32。共享头按材质、帧、光源拆成小文件，维护前后清理兼容宏，防止类型宏污染第三方头或其他 shader。共享存储结构和共享算法分别评估，后者需额外验证 CPU/GPU 精度及内建函数差异。

可选的 SPIRV-Reflect 放在构建/测试工具侧，核对 descriptor、push constants 和 block 布局；原始 Shader 反射不能单独证明 Heap 重映射或动态索引正确，仍用双路径 GPU 数值测试。[SPIRV-Reflect](https://github.com/KhronosGroup/SPIRV-Reflect)

### ShaderVariant 与构建工具怎样借鉴

Flower 的 [ShaderVariant](<F:/cpp project/flower/source/engine/graphics/shader.h>) 封装路径、阶段、宏、整数/布尔定义，ShaderCache 缓存模块。[shader.cpp](<F:/cpp project/flower/source/engine/graphics/shader.cpp>) 在运行时调用 glslc，调试选项可加 -g，构造变体输出路径并支持强制重编。效果初始化直接声明其变体，便于从 Pass 找到 Shader。

AR Engine 已有 shaders.json、构建期 glslc/spirv-val、内容身份与配置隔离。建议让 Pass 使用逻辑 ShaderId 和验证过的管线规格，保留现有产物名兼容，再逐项让运行时查找与管线缓存使用 manifest 身份。运行时热重载若立项，需要候选模块/管线验证、布局兼容判断、帧边界发布与旧管线退役。文件存在、单个 variant hash 或弹窗重试都不足以替代这些契约。

### 新能力的采用顺序

| 优先级 | 工程或 GPU 能力 | 采用条件 |
| --- | --- | --- |
| 先做 | CPU/GLSL 共享 DTO、布局核验、按 ShaderId 加载、稳定 debug 信息 | 先完成一个材质/光照数据纵切与 GPU 读回 |
| 按效果需要 | Specialization constants、subgroup 操作、buffer device address 等 | 核对当前 feature/limits、Shader 目标及性能，保留可验证路径；已有能力复用 |
| 已有路径继续演进 | Descriptor Set Bindless / Descriptor Heap | 共用场景语义，独立检查绑定编码、容量、最后使用与工具支持 |
| 研究阶段 | Mesh Shader、硬件光追、Shader 新语言/编译器 | 在 E5 或独立实验中给设备要求、输出真值、构建/抓帧覆盖与迁移成本 |

共享头、宏变体与具体 GPU 扩展分别记录，避免用“支持新 Shader”笼统覆盖工具链、设备和数据布局。

## 5. assets、Jobs 与 runtime 同步收口

### 资产服务

现有 [StaticAssetCache](../engine/assets/include/assets/StaticAssetCache.h) 提供同步解析与不可变共享 StaticMesh，数据同时包含几何、材质与贴图像素。先复用当前 CPU 数据和导入器，沿真实的重复解码/贴图复用需求再拆内部 MeshData/MaterialData/ImageData。

推荐逐步引入 AssetRef（持久引用）、AssetRequest（异步状态）和 AssetHandle（已发布版本保活）。运行时请求身份、CPU 数据版本与 GPU 资源句柄分别表达，加载线程不直接操作 RHI。加载、上传就绪与 GPU 使用完成是不同终态。失败与取消要返回可消费结果，不能让 UI 只等一个永不成功的 loading 标志。

```mermaid
sequenceDiagram
    participant UI as editor
    participant RT as runtime 协调
    participant AS as assets
    participant J as Jobs
    participant VK as render/rhi
    UI->>RT: 请求资产引用
    RT->>AS: 请求解码版本
    AS->>J: 解码工作与依赖
    J-->>AS: 成功/错误/取消
    AS-->>RT: 拥有数据的候选
    RT->>RT: 核对场景代数
    RT->>VK: 上传、ready 后发布映射
    VK-->>RT: 当前可用资源版本
```

同 AssetRef+导入选项的并发请求合并工作，不同订阅者可独立放弃结果；单订阅取消不误取消其他用户。引用归零的 CPU 数据可回收，GPU 副本等最后提交完成再退役。请求/缓存内存有预算，失败可重试；资产内容变化后生成新版本并明确失效范围。

Unity Addressables 的请求句柄与 UE Streamable Handle 可参考结果保活、依赖和释放语义。AR Engine 的实现仍围绕本地静态资产及实际异步需求。[Addressables](https://docs.unity3d.com/Packages/com.unity.addressables@1.21/manual/AddressableAssetsAsyncOperationHandle.html) · [UE 资产管理](https://dev.epicgames.com/documentation/en-us/unreal-engine/asset-management-in-unreal-engine)

### Jobs

现有 [JobSystem](../engine/core/include/core/JobSystem.h) 有固定池、有限队列、CancelToken、JobHandle 和同步 parallelFor。下一步根据资产流水线扩展依赖和结果，候选 TaskOutcome<T> 使用 Success/Failed/Cancelled，JobHandle 的“已结束”不隐含业务成功。

调度器在 prerequisites 完成后入 ready 队列，失败依赖默认使后继跳过并给出原因。CPU 解码结果在主线程消费，普通帧不立即阻塞 wait。worker 内等待后继任务须有明确限制或 helping/continuation 机制，避免全部 worker 阻塞等待同池排队任务。队列满的提交返回可处理错误；串行参考与 worker 版本具有一致的结果、取消和错误语义。

先给环境请求与一个模型请求共用结果/代数交接，再按真实任务链增加 continuation/依赖。UE Tasks 的结果/前置依赖和 Unity JobHandle 的依赖组合可参考。[UE Tasks](https://dev.epicgames.com/documentation/en-us/unreal-engine/tasks-systems-in-unreal-engine) · [Unity Jobs 依赖](https://docs.unity3d.com/2023.2/Documentation/Manual/JobSystemJobDependencies.html)

### runtime、scene 与编辑器

RuntimeSession 继续提供组合入口，私有对象按 SceneSession、AssetRequestCoordinator、FrameCoordinator 的状态所有权渐进拆分。生命周期由顶层 session 明确管理，共享 worker 池是否由 runtime 持有按实际服务数决定。

scene 保存稳定 ID、层级和组件，提供校验后的修改入口；runtime 保证场景事务与 GPU 发布一致，render 持每视图快照与缓存。UI 保存 ID 和场景 generation，数值框、Gizmo 与后续 Undo/Redo 共用同一编辑操作。资产和任务的结果 API 可以改善调用方体验，不引入反向依赖以取得“自动化”。

## 6. Profiler、日志和稳定性

CPU 与 GPU 使用不同的完成事实。Tracy 的 Record/Submit 区间表示 CPU 调用成本，GPU 时间戳保留提交帧号。逐帧性能导出关联场景/资源版本、实际绑定模式及 profile 开关。默认路径不执行逐对象日志、全图回读或每帧 waitIdle。

| 模块 | 应能定位的问题 | 代表验证 |
| --- | --- | --- |
| 命令与 Graph | 非法录制状态、未声明读写、布局/格式不匹配、过期 handle | 小型绘制/compute、无效句柄、子资源冲突、取消录制 |
| 生命周期 | 上传中切场景、部分绑定失败、录制后未提交、两帧在途更新 | 旧帧见旧版本，新帧见新版本；失败后保留有效旧资源 |
| 资产 | 无效路径、数量乘法溢出、无效图片、重复解码、预算耗尽 | 共享请求、一个订阅取消、内容版本失效及失败重试 |
| Jobs | 异常吞掉业务结果、依赖死锁、关闭等待不收敛 | 单 worker 和串行模式、失败依赖、取消/队列满与嵌套行为 |
| Shader | 成员错位、第二元素 stride 错、旧模块误复用 | static_assert、SPIR-V 布局核对、compute 已知值与 Set/Heap 读回 |

Tracy scope 使用静态名称，在请求日志里记录动态 assetId/requestId/sceneGeneration。环形日志按事件复制并有字节/条目上限；Profiler 打开、Validation 打开与正式基准分别记录成本。正式基准用 OFF 优化构建，关闭 UI/截图/捕获并跑多轮比较。抽象迁移记录 CPU 录制、GPU 各 Pass、中位数/P95、分配数和峰值显存，先采旧基线再采新代码。

## 7. 迁移切片与用户待决定项

| 顺序 | 可独立评审的交付 | 验收方法 |
| --- | --- | --- |
| 1 | Display 经 CommandContext 正式接口执行，Graph 仍规划同样资源 | Set/Heap 同图、Resize、隐藏截图、GPU 完成和关闭；CPU 录制与原路径对照 |
| 2 | GBuffer/Lighting/Shadow 渐进移出 Presentation 的效果决策 | 实例/材质/环境不变，探针、帧槽及 descriptor 退役回归；新增效果无需在 Presentation 加效果分支 |
| 3 | 一份 MaterialGpu 或 LightingFrameGpu 共享头试验 | 两端编译、offset/stride 核验、已知值 readback、变体身份变化与安装包校验 |
| 4 | 环境与模型使用同一资产请求/结果交接协议 | 去重、失败、取消、切场景晚到结果、shutdown、两任务共享解码 |
| 5 | 按真实链路加 Jobs 依赖/结果，拆 runtime 私有协调对象 | 单 worker/串行对照，无永久 loading，任务等待可观察，保持当前交付回归 |

建议把 1–3 作为 E1b/E1c 大量增加效果前的有界收口，4–5 根据当前资产调用方拆批。已通过的 E1a 作为回归输入，进度仍由 TASK.md 唯一维护。上述是建议实施顺序，未新建任务或把阶段标记为已完成。

需要用户最终选择的差异为：是否采用命令接口使效果执行迁回 render；共享 GPU DTO 是否先用双语言头；是否先统一资产请求再扩 Jobs 依赖。推荐均从上述最小纵切验证。直接采用 IGL/NVRHI 或改用新 Shader 语言需要另行评估设备、Heap、构建与迁移成本。

## 8. 输入与验证范围

Flower 本地目录没有可读取的 Git 元数据，以下 SHA-256 用于区分本次查到的源码版本：

| 文件 | SHA-256 |
| --- | --- |
| install/shader/common_header.h | 16684c509070b987a7133d73379b06cc021cb472590d4fe5c7bf7ae2c97ced76 |
| source/engine/graphics/shader.cpp | 039d2f9ba84a4919495eca4a28515901f3421e85a16a64587478b3d2864b2f0e |
| source/engine/graphics/pass.h | fa6e30bd98d3093e847e50c0613ded806c0c83a2acd043cd203093eb7c5b1db0 |

IGL/NVRHI/Unity/UE 引用为官方当前或指定版本资料，未据网页推定本机已经集成或兼容。本文共享头、CommandContext 和请求句柄都是设计示意，尚未编译这些建议。实施 change 接手时读取当前源码和相应模块方案，落实被采用的接口与测试后再交独立评审。

## 9. GitHub 与 CppCon 的进一步方案核查

2026-11-26 补充。以下按官方仓库/文档及演讲材料静态核查；项目是否适合本机 VS/MSVC、Descriptor Heap 与发布流程仍需小型实验。研究结果提高了“从 Shader 生成接口”的优先级，既有语言与工具选型继续按 ADR 执行。

### 9.1 值得逐项阅读的项目

| 来源 | 已核实的能力 | AR Engine 建议借鉴与边界 |
| --- | --- | --- |
| NVIDIA nvpro_core 的 dh_scn_desc.h | C++/GLSL 双包含头，CPU 映射 GLM 类型，保存场景、材质和 buffer address 数据 | 适合对照共享 GPU DTO 的组织及显式字段布局。按其实际 Shader block 布局、feature 与 GLM 配置判断，示例中的偏移不能直接搬到自己的 std140/std430 |
| Sokol-shdc | 从带注解的 GLSL 生成 C uniform/SSBO 结构、绑定常量和 Shader 描述，支持显式 padding、类型映射与可选运行时反射 | 说明构建时生成接口可以减少重复声明。其注解、类型子集、绑定空间及生成 API 与 Sokol 相配，优先借鉴生成策略 |
| SPIRV-Reflect | 从实际 SPIR-V 提取描述符、push constant 和 block 布局 | 当前 glslc 流程可增加布局报告和一致性检查。它提供反射数据，C++ 代码生成仍需要明确的生成器和支持子集 |
| Granite | SPIR-V 反射参与 program/pipeline layout 构建，另有 Shader manager、重编与管线缓存/预热组织 | 适合学习 Shader、Program、Pipeline 三者关系，以及 Graph 与命令层的同步职责分工；平台文件监视方式需自行适配 |
| Slang 官方编译/CPU 示例 | 编译 API 具有显式目标/profile，官方示例演示 CPU 可调用入口 | 若未来研究共享算法和模块编译，可独立验证。迁移会涉及 Shader 源码、布局、反射、构建身份和工具链 |
| SlangWebGPU | 以 CMake 和 Slang 反射生成 C++ kernel 绑定接口 | 可读其生成器和依赖接线；作者将其定位为原型，纹理绑定等能力列有缺口，不能据此推定完整 Vulkan 渲染器可直接使用 |

项目原始入口如下：

- [nvpro_core 共享场景描述](https://github.com/nvpro-samples/nvpro_core/blob/master/nvvkhl/shaders/dh_scn_desc.h)
- [Sokol-shdc 文档与类型映射](https://github.com/floooh/sokol-tools/blob/master/docs/sokol-shdc.md)
- [SPIRV-Reflect](https://github.com/KhronosGroup/SPIRV-Reflect)
- [Granite 架构概览](https://github.com/Themaister/Granite/blob/master/OVERVIEW.md)
- [Slang 编译系统](https://github.com/shader-slang/slang/blob/master/docs/user-guide/08-compiling.md)及 [CPU 官方示例](https://github.com/shader-slang/slang/blob/master/examples/cpu-hello-world/main.cpp)
- [SlangWebGPU](https://github.com/eliemichel/SlangWebGPU)

Sokol 文档里的 slang 变量也用于表示 shader language 目标名，阅读时按上下文识别。其 GLSL uniform/SSBO 到 C 的生成路线本身已可作为工具设计参考。

### 9.2 CppCon 2025 的受限 C++ → Compute 路线

演讲为 Koen Samyn 的 *From Pure ISO C++20 To Compute Shaders*。CppCon 官方材料仓库列有该演讲，已读取其 67 页幻灯片。第 8 页展示 C++ 设计、Clang AST 校验/转译、GLSLangValidator 与 CPU/GPU backend；第 25–29 页展示 CMake 调用 Clang 工具、kernel 注解、禁止 new 的校验和生成 GLSL。

这条路线支持研究用 C++ 表达受限计算 kernel，同时在 CPU 上运行以便检查算法。标准 C++ 语法检查、允许的 kernel 子集和 GPU 行为适配仍由工具链负责。workgroup、barrier、图像格式和浮点精度需要独立验证，CPU 调试成功不能直接当作 GPU 并发正确性的证据。

对 AR Engine 的价值是未来可选取剔除或图像滤波做“CPU 同源参考与 GPU 输出”实验。本轮只确认演讲和材料，尚未确认可直接采用的完整工具仓库、MSVC/Windows 支持或图形阶段覆盖。候选试验单独核对源代码、许可、编译工具版本与适用 kernel 集合。[官方材料](https://github.com/CppCon/CppCon2025/blob/main/Presentations/From_Pure_ISO_Cpp20_to_Compute_Shaders.pdf) · [官方演讲视频](https://www.youtube.com/watch?v=hdzhhqvYExE)

### 9.3 推荐的三步工程路线

**第一步采用共享 DTO 与最终产物反射核对。** 先选已稳定的 MaterialGpu，从当前布局提取小型双语言定义，继续由 glslc 编译。增加 actual SPIR-V 的 offset/stride/binding 报告，并以小型 C++ 布局描述与之比较。这一步直接利用现有 Shader 清单、内容身份和 GPU 读回。

**第二步试生成接口元数据。** 借鉴 Sokol-shdc，在构建中从最终 SPIR-V 生成 ShaderInterface.generated.h/.json，包含逻辑 ShaderId、入口/阶段、描述符类型/数量、push constant、成员 offset、array/matrix stride。先生成绑定常量与校验描述。若以后直接生成 CPU struct，就选定 Shader/IR 为该结构的编辑源，停止手工维护同结构的另一份声明，避免多个编辑源互相覆盖。复杂嵌套/运行时数组/矩阵转置等由显式支持子集处理，无法生成时给定位错误。

**第三步再实验同源算法。** 选一个有 CPU 真值的 compute 用例，对比 Slang 或 CppCon 路线的源码表达、生成接口、CPU 调试、SPIR-V 质量和抓帧。完整渲染语言迁移依据实验收益另行决定。

生成物位于 build/generated/<CONFIG>/ 下，由 CMake target 依赖控制；build identity 包含生成器源码/版本和反射输入。产物清单保持工具、配置、输入与最终字节一致。反射图形阶段的活动资源可能受优化影响，共享布局核验应选实际使用待测字段的专用 kernel；不能用被优化掉的成员作“缺字段”的正常路径判断。

### 9.4 最小实验怎样验收

| 实验 | 输入 | 通过依据 |
| --- | --- | --- |
| 共享定义 | 当前 128B MaterialGpu 的两个数组元素、非对称矩阵和 uint 标志 | C++ sizeof/offset、SPIR-V stride、GPU 返回的第二元素/变换/标志相符 |
| 反射元数据 | 相同逻辑 ShaderId 的 Debug/优化产物 | 每配置报告和哈希可对应，生成/校验失败不发布新接口 |
| 绑定适配 | 当前 Set/Heap 共享 SPIR-V 与实际映射 | 逻辑 binding 反射正确，Heap 物理映射和动态索引以两路径 GPU 数值验证 |
| 变更传播 | 改一个共享字段并重编，另用旧产物尝试配置 | 相关变体与 C++ 目标正确重建，旧身份被识别，错误 offset 在编译/验证阶段报出 |
| 管线重建 | Shader 字节变化、接口变化各一次 | 缓存身份更新，布局不兼容时明确拒绝或重建依赖，旧提交的管线存活到完成 |
| 算法语言试验 | 小型剔除或滤波 kernel | 已知输入与边界、CPU/GPU 容差、编译诊断/工具覆盖、构建耗时均有证据 |

共享 DTO、反射驱动接口校验和先生成元数据的工程方向已由用户确认。直接引入整套 Sokol、Slang 或 Clang 转译工具仍需评估工程边界。当前仓库尚未接入本轮反射工具和共享定义试点，表中的实验待实施；细化接口与语言迁移保留候选状态。
