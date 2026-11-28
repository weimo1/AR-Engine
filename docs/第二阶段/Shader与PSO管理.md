# Shader 与 PSO 管理设计

修订 1，2026-11-26。用户已确认本轮 Shader 工程方向。PSO（Pipeline State Object）管理为本轮补充的 architect 推荐，接口和缓存策略在实施 change 中定稿。依据为[抽象演进调研](../Flower参考与代码抽象演进.md)、[第二阶段总纲](../第二阶段架构与开发计划.md)与当前 HEAD `4daa1ce` 的源码。

## 1. 已确认 Shader 路线与实际实现

采用 GLSL 编写效果，构建期 glslc → spirv-val → 最终 SPIR-V 接口反射核验，形成 SPIR-V、接口元数据与内容身份清单。CPU/GLSL 的稳定 GPU DTO 使用小型共享定义，先验证 MaterialGpu，再迁移光照/实例。Pass 通过逻辑 ShaderId 选择产物，render 给管线规格，RHI 创建和缓存 Vulkan 管线。

当前已有 shaders.json、compile_shader.py 和按配置隔离的构建产物；SPIRV-Reflect、共享 GPU DTO 试点和生成接口元数据尚待接入。反射校验已确定为方向，工具版本、target 名、支持类型子集与接口报告格式由实现阶段固定。生成元数据先包含 ShaderId、阶段、入口、资源类型/数量、push constant 和 block 布局。C++ struct 若由共享头维护，生成器只生成校验描述；未来改成从 Shader 生成 struct 时，需指定该结构的新编辑源。

依赖链为 GPU 共享声明/GLSL/变体表 → 编译 → 验证 → 接口核对 → 内容身份 → 部署/安装 → ShaderLibrary。生成器代码、编译选项、工具版本、传递输入、接口报告与 SPIR-V 字节均关联身份。生成失败保持旧有效版本，构建失败对调用方返回非零，防止把旧产物当成新版本通过验收。

## 2. 当前 PSO 管理的起点

现有 [Presentation::createGraphicsPipeline](../../engine/rhi/src/vulkan/PresentationPasses.cpp) 按 PipelineKind 构建效果管线；[ShadowPass](../../engine/rhi/src/vulkan/passes/ShadowPass.cpp) 与 [OverlayDraw](../../engine/rhi/src/vulkan/OverlayDraw.cpp) 各有创建入口。图形创建调用传入 VK_NULL_HANDLE 作为 pipelineCache。当前有实际 VkPipeline 对象与重建/关闭处理，但本轮未发现统一的管线对象查找和磁盘 VkPipelineCache 管理。

PSO 表达 Shader 阶段及其绘制或计算所需状态。在 Vulkan 中对应图形、计算等 VkPipeline。本文首批覆盖现有 Graphics 与 Compute，后续 Mesh/RayTracing 用独立描述扩展。

## 3. 所有权与模式

```mermaid
flowchart LR
    BUILD["构建产物 + interface + identity"] --> SL["ShaderLibrary"]
    PASS["render Pass / PipelineDesc"] --> PM["rhi PipelineManager"]
    SL --> PM
    PM --> MAP["内存 PSO 表"]
    PM --> DRIVER["Vulkan 创建 / VkPipelineCache"]
    PM --> CMD["CommandContext 取得稳定句柄"]
    CMD --> SUB["录制保活与提交"]
    SUB --> RET["完成后退役"]
```

| 对象（候选） | 代码位置 | 职责与有效期 |
| --- | --- | --- |
| ShaderLibrary | rhi/include/rhi/ShaderLibrary.h，私有文件加载/模块实现 | 通过 ShaderId + variant + artifactIdentity 取得 ShaderArtifactHandle；拥有字节/接口元数据，按 device 创建模块 |
| Graphics/ComputePipelineDesc | rhi/include/rhi/PipelineDesc.h | 可比较的值描述，render 按效果填规格，公开描述不暴露 Vk 指针 |
| PipelineManager | rhi/src/vulkan/PipelineManager.h/.cpp | device 内统一查找、去重、创建、失败回滚和句柄退役；不按 GBuffer/Skybox 名称决定效果算法 |
| PipelineRecord | RHI 私有 | 持有 key、状态、VkPipeline、需要保留的布局/绑定元数据、使用引用和诊断身份 |
| DriverPipelineCache | RHI 私有 | 持有 VkPipelineCache 与可选磁盘数据，管理同步、加载和保存 |
| render Pass | render/src/passes/ | 拥有逻辑管线需求及句柄引用；效果参数、变体选择和附件语义在此定义 |
| CommandContext | RHI 公开录制契约 | 借用一轮录制上下文，绑定 PipelineHandle，记录实际资源引用 |

采用描述值、device-scoped 缓存和事务式候选发布。相同 key 复用同一记录，hash 命中后仍比较归一化完整描述以防碰撞。句柄带代数或等价稳定引用，设备销毁使本 device 句柄整体失效。CPU 最后引用释放和 GPU 最后使用完成分别判定。

建议 ShaderLibrary 的逻辑索引与文件 identity 管理由普通私有对象完成，VkShaderModule/VkPipeline 由 RHI 持有。命令与管线公开边界使用同一套 handle，不让调用方在 map 外另持需要手工销毁的 VkPipeline。

## 4. 缓存键

键由规范化字段序列生成。不能直接 hash C++ struct 内存、指针、padding、unordered_map 遍历结果或 VkHandle。公共字段变化需更新 key schema 版本。

| Graphics 键字段 | 为什么需要 |
| --- | --- |
| 所有阶段的 artifactIdentity、入口、阶段和 specialization 数据 | 相同 ShaderId 可生成不同字节、入口与特化组合 |
| 逻辑 binding layout/interface identity 和实际 Set/Heap mapping identity | 相同 SPIR-V 可具有不同的物理绑定与创建链 |
| 顶点 binding/attribute、输入拓扑及适用状态 | 顶点解释与几何装配影响结果 |
| depth/stencil、raster、multisample、各颜色槽 blend/writeMask | 结果或创建兼容性不同需要独立 PSO |
| Dynamic Rendering 的颜色格式列表、depth/stencil 格式、viewMask | 与实际附件兼容，保留未使用 location 的占位和顺序 |
| 动态状态集合和实际启用能力/profile | 动态值可由命令设置，但“哪些状态是动态的”影响 PSO |
| 有语义的创建 flags/pNext 参数 | 包括 Heap 管线创建标志与阶段 binding mapping |

Compute 键至少覆盖实际 compute Shader、入口、特化、绑定接口/映射、创建 flags 与 profile。device 内缓存本身隔离设备，磁盘配方另记录所需 feature profile。

当 viewport/scissor 是动态状态，Resize 的尺寸变化通常无需新 PSO；附件格式、sample count 或绑定布局变化时则查新 key。clear/load/store 和资源当前 layout 通常由 rendering/Graph 描述承载，不能无差别放进管线 key。动态状态选择按当前已启用 feature 定义，不能遗漏静态值。

Dynamic Rendering 格式和 viewMask 按实际设备与管线规则核对。[VkPipelineRenderingCreateInfo](https://docs.vulkan.org/refpages/latest/refpages/source/VkPipelineRenderingCreateInfo.html)

## 5. 推荐接口与创建时机

```cpp
// 候选语义签名，最终命名复用已有 handle/error 约定
expected<ShaderArtifactHandle, core::Error>
loadShader(ShaderId id, VariantKey variant);

expected<GraphicsPipelineHandle, core::Error>
getOrCreateGraphicsPipeline(const GraphicsPipelineDesc& desc);

expected<ComputePipelineHandle, core::Error>
getOrCreateComputePipeline(const ComputePipelineDesc& desc);
```

首批在场景/效果候选准备阶段同步创建或预热，draw 路径只绑定 Ready 句柄。编译 Shader、读取磁盘缓存和昂贵创建不进入常规逐 draw 路径。Shader 接口先校验，再创建实际管线；若驱动创建失败，错误携带 key、ShaderId、artifactIdentity 和 VkResult。

状态设计为 Missing → Creating → Ready/Failed。首批可串行创建，后续异步创建必须合并同 key 的 in-flight 请求，并提供业务失败结果。锁保护记录状态，创建耗时在锁外；每个 device 的缓存并发访问遵守实际 Vulkan flags 的同步契约。异步化仅在有主线程创建卡顿证据时引入。

预热清单记录逻辑管线配方及其版本，用现有变体表约束允许组合。预热覆盖已选场景实际使用的配方，避免把全部宏维度做笛卡尔积。未 Ready 的新效果显式保持旧效果或报告暂不可用，不能把不兼容旧 PSO 绑定到新资源布局。

## 6. 三种缓存的职责

| 缓存 | 何时使用 | 有效性 |
| --- | --- | --- |
| Shader 产物缓存 | GLSL/共享头变更后决定重编 | 源码/传递输入/工具/profile/interface/最终字节身份 |
| 内存 PipelineManager | 当前 device 内对相同描述复用 VkPipeline | 完整 PSO key，device 和资源引用有效 |
| 驱动 VkPipelineCache | 加速同类管线在本次或后续运行的创建 | 驱动数据兼容性及完整磁盘封装检查 |

VkPipelineCache 提供驱动编译复用数据，应用仍根据配方创建 VkPipeline，并维护自己的 key→handle 表。[Vulkan Pipeline Cache](https://docs.vulkan.org/guide/latest/pipeline_cache.html)

推荐先实现内存 PSO 表和统一创建，再加可选磁盘驱动缓存。磁盘文件放用户可写缓存目录，封装 schema、vendorID/deviceID、pipelineCacheUUID、driverVersion、应用 profile、payload 长度和校验值。只将完整合法且通过本地封装验证的原始 vkGetPipelineCacheData 数据作为 initialData。截断/损坏/不匹配文件丢弃后以空缓存继续；设备内存不足等真实创建错误单独返回，避免把所有 VkResult 都当成可忽略缓存错误。

保存时创建唯一临时文件再替换，只在所有相关创建/序列化操作已同步后写快照。多进程可采用各自文件，或用显式文件锁合并/替换，不能同时覆写一个不受保护的最终文件。常规帧不保存。缓存目录不可写记录一次事件并继续内存缓存。[VkPipelineCacheCreateInfo](https://docs.vulkan.org/refpages/latest/refpages/source/VkPipelineCacheCreateInfo.html)

## 7. 热更新与资源退役

已确认 Shader 主线先完成离线编译、接口核验和按 ID 加载。热更新是后续依赖这些身份的能力。其过程为编译候选 → 接口比较 → 准备关联布局/绑定/PSO → 帧边界切换引用。

相同接口、不同 Shader 字节生成新 key 并创建新 PSO；接口变化时先核对 descriptor 类型/数量、push constant、vertex input 和附件输出。需要连带更新资源/绑定时形成同一候选发布包，准备失败保留旧有效包。

录制开始后保留该次使用的 PSO 版本，跨帧替换不改已录制的引用。旧 PSO 及其依赖按最后使用完成后退役。弃录和未提交上下文释放录制引用。关闭先停止新的创建工作并汇合，再收敛 GPU，最后释放管线和 driver cache/device；设备丢失沿现有资源放弃路径。失败替换不销毁 active 版本。

## 8. Profiler、失败定位和验收

Tracy 记录 Shader.Load、Shader.InterfaceCheck、Pipeline.Lookup、Pipeline.Create、Pipeline.Prewarm、Pipeline.CacheRead/Write。动态 ID 通过消息/事件关联，scope 名保持稳定。计数包括请求数、内存命中、唯一管线数、创建失败、CPU 创建累计/最大耗时和冷暖启动时长。磁盘数据存在不等于驱动内部命中，未有实际反馈时报告“已加载缓存”，不伪报 hit。

GPU timestamp 保持 Pass 的执行耗时口径。同一场景比较改造前后的启动、首帧、Resize、CPU 录制中位数/P95 和峰值内存。常规连续帧应无新增管线创建。

| 用例（候选） | 验收 |
| --- | --- |
| pipeline-key-and-reuse | 相同描述复用；改 Shader 字节、blend、格式、mapping 或特化均得到正确不同记录；动态 viewport 值不产生多余记录 |
| shader-interface-validation | 成员/stride 不一致、缺/错 binding 与不支持映射在候选发布前识别 |
| pipeline-cache-persistence | 冷启动、暖启动、不同 device/profile、截断文件、不可写目录均有明确结果 |
| pipeline-reload-retirement | 两帧在途换 PSO，旧提交保持旧版本；失败候选不影响 active，最后使用后安全释放 |
| sample-pipeline-manager-parity | Display 先迁移，随后 GBuffer/Lighting/Shadow/Overlay 与 compute；Set/Heap 同图和数值，Resize/隐藏基准/关闭回归 |

这些用例在实施 change proposal 中固定具体断言和测试 ID。文档自检与源码存在不替代其构建、GPU 和独立评审证据。

## 9. 实施取舍

推荐依次完成 MaterialGpu 共享定义/反射核对、ShaderLibrary、统一 PSO 值描述与内存表、驱动磁盘缓存、按证据引入异步预热与热更新。CommandContext 收口可与 Display 管线迁移组成同一纵切。各层选型以现有 Vulkan/Set/Heap 为基线。

公共 PSO 管理是本轮新增建议，需确认的关键选择是 device-scoped 统一持有、首批准备阶段同步创建、后续可选磁盘缓存。Graphics Pipeline Library、Shader Object 等机制按后续创建耗时/能力实验再决定。核心验收是新效果通过规格创建管线，并在拥有正确旧版本的同时安全发布新版本。
