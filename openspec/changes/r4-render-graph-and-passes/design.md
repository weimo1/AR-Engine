# R4 技术方案：动态 `RenderGraph`、窄上下文门面与自治效果 Pass 迁移

> 对应变更：`r4-render-graph-and-passes` · 覆盖队列：`T74`（P4a）–`T77`（P4c-2） · 上位架构：[04-render与RenderGraph](../../../docs/架构重塑/04-render与RenderGraph.md) · Pass 边界规范：[渲染 Pass 设计规范](../../../docs/standards/渲染Pass设计规范.md)

## 1. 模块边界与依赖图

```mermaid
flowchart TD
    PASS["engine/render/src/passes/*\n(自治效果 Pass：Prepare / Setup / Record)"]
    VIEW["render/View.h & OverlayData.h"]
    RG["render/RenderGraph\n(RgResources / RgCompiler / RgExecutor)"]
    CTX["render/PassContext.h\n(PassPrepareContext + 3 窄 Builder/Context)"]
    CORE["ar_core\n(FrameLinearArena / NameId / Error / Math)"]
    RHI["ar_rhi 公开头\n(Device / CommandContext / BindingSystem / TransientPool / PipelineCache)"]
    SH["shaders/shared/* + bindless_access.glsl\n(统一分离 Bindless，默认优先 Heap 1.4)"]

    PASS --> VIEW
    PASS --> CTX
    PASS --> RG
    PASS --> SH
    RG --> CTX
    RG --> CORE
    RG --> RHI
    CTX --> RHI
```

- **硬约束**：`engine/render/` 严禁 `#include <vulkan/vulkan.h>`、`vk_mem_alloc.h`、任何 `rhi/src/vulkan/` 私有头、EnTT 或 ImGui 头；效果 Pass 仅接触 `PassPrepareContext` 与 3 类窄上下文，**拿不到 `rhi::CommandContext&`**。
- **绑定策略**：默认 `BindingBackendPreference::Auto` 在 Vulkan 1.4 支持 `VK_EXT_descriptor_heap` 时优先走纯双堆 + Push Data 路径，`Set 1.3` 保留于 `BindingSystem` 私有层静默回退；上层 Pass 与 Shader 零后端分支。

## 2. 核心类型与所有权设计

```mermaid
classDiagram
    class RenderGraph {
        +reset(arena)
        +createTexture(name, RgTextureDesc) RgTexture
        +createBuffer(name, RgBufferDesc) RgBuffer
        +importTexture(name, ImageHandle, finalLayout) RgTexture
        +importBuffer(name, BufferHandle, initialAccess, finalAccess) RgBuffer
        +importBindlessGroup(name, images, stage) RgBindlessGroup
        +addRasterPass~Data~(name, setup, record, flags)
        +addComputePass~Data~(name, setup, record, flags)
        +addTransferPass~Data~(name, setup, record, flags)
        +compile() expected~RgCompileStats, Error~
        +executeAndSubmit(device, cmd, cache, waits, swapchain) expected~SyncPoint, Error~
    }
    class TransientBindingCache {
        +resolveSampled(device, view) expected~uint32, Error~
        +resolveStorage(device, view) expected~uint32, Error~
        +pruneInvalid(images)
        +clear(binding)
    }
    class RasterPassBuilder {
        +writeColor(slot, tex, loadOp, storeOp, clear, range) RgTexture
        +writeDepth(tex, loadOp, storeOp, clear, range) RgTexture
        +readDepthAttachment(tex, range) RgTexture
        +readTexture(tex, aspect, range) RgSampledTexture
        +readBuffer(buf, stage) RgBufferRead
        +useVertexBuffer(buf) RgVertexBuffer
        +useIndexBuffer(buf) RgIndexBuffer
        +useIndirectBuffer(buf) RgIndirectBuffer
        +readBindlessGroup(group)
    }
    class RasterContext {
        +bindPipeline(PipelineHandle)
        +pushConstants~T~(value, offset)
        +setViewport(Viewport)
        +setScissor(Rect2D)
        +setDepthBias(c, clamp, slope)
        +bindVertexBuffer(slot, RgVertexBuffer, offset)
        +bindIndexBuffer(RgIndexBuffer, offset, indexType)
        +draw(...) / drawIndexed(...) / drawIndexedIndirectCount(...)
        +sampledSlot(RgSampledTexture) uint32
        +bufferView(RgBufferRead) BufferView
        +deviceAddress(RgBufferRead) uint64
        +renderExtent() Extent2D
    }
    RenderGraph --> RasterPassBuilder : Setup 期借用
    RenderGraph --> RasterContext : Record 期借用
    RenderGraph ..> TransientBindingCache : 稳态复用视图槽
```

### 2.1 两层强类型句柄（根治“两份账”）

1. **跨 Pass 资源句柄（8B 值类型）**：
   - `RgTexture{ uint16_t id; uint16_t version; uint32_t graphGen; }`
   - `RgBuffer{ uint16_t id; uint16_t version; uint32_t graphGen; }`
   - `RgBindlessGroup{ uint16_t id; uint16_t reserved; uint32_t graphGen; }`
   - 每次写入递增 `version` 并返回新句柄；使用过期 `graphGen` 或已覆盖的非法句柄在编译期/构图期直接报错。
2. **Pass 局部访问令牌（仅私有友元可构造）**：
   - `RgSampledTexture`、`RgStorageTexture`、`RgBufferRead`、`RgBufferWrite`、`RgIndirectBuffer`、`RgVertexBuffer`、`RgIndexBuffer` 内部携带 `{ uint16_t passId; uint16_t accessIndex; uint32_t graphGen; }`，构造函数仅向 `RenderGraph` / Builder 开放。
   - `RasterContext`/`ComputeContext`/`TransferContext` 的解析方法严格校验 `token.graphGen == currentGraphGen && token.passId == currentPassId`，确保 Pass 只能解析本 Pass Setup 明确声明过的资源。

### 2.2 编译器 5 步流水线（`RgCompiler.cpp`）

1. **输入与句柄校验**：检查越界 ID、过期 `graphGen`、重复或非法颜色附件槽（>=8）、附件尺寸不一致、跨 Pass 访问令牌、单 Pass 内同一子资源（`(aspect, mip, layer)`）读写/双写冲突、以及对未初始化瞬态资源的首次读取。
2. **子资源依赖 DAG 与环检测**：为每个图像按 `mipLevels * arrayLayers`（支持每 mip/layer 独立状态，导入图按 `snapshotStates()` 初始化，离线编译可显式传入初始子资源状态表）追踪写者与读者；检测依赖环并返回包含精确 `PassName` 与 `ResourceName` 的 `core::Error`。
3. **反向可达性死 Pass 裁剪**：
   - 根节点 = 标有 `RgPassFlags::SideEffect` 的 Pass + 写入任何导出外部资源（带 `requiredFinalLayout` / `requiredFinalAccess` 或显式 `export`）最终版本的 Pass。
   - `LoadOp::Load` 附件写与 `ReadWrite` 访问同时依赖前驱写者并产生新版本，保证不误裁前驱。
4. **Usage 自动反推与物理生命周期区间**：
   - 对每张存活瞬态图/缓冲汇总所有存活 Pass 的访问，自动 OR 推导出最小 `rhi::ImageUsage` / `rhi::BufferUsage`（同时保留必要 `Sampled`/`Storage`/`ColorAttachment`/`DepthStencilAttachment`/`TransferSrc`/`TransferDst`/`IndirectBuffer`/`VertexBuffer`/`IndexBuffer` 位）。
   - 记录 `[firstAlivePass, lastAlivePass]` 区间；首次全覆盖写（非 `Load`、非 `ReadWrite`）标记 `discardContents = true`（`oldLayout = Undefined`）。
5. **子资源级 Sync2 屏障推导与合批**：
   - 按拓扑序维护 `(resource, aspect, mip, layer)` 与 `Buffer` 状态机，精确生成 `srcStage`/`srcAccess`/`dstStage`/`dstAccess`/`oldLayout`/`newLayout`；连续只读且布局一致时不发冗余屏障；相同布局的 WAW/RAW/WAR 发精确内存/执行屏障；按 Pass 合批为连续切片；帧尾对需要终态过渡的导入资源生成 `epilogueBarriers`。

### 2.3 执行器、瞬态复用同步防护与零污染回滚（`RgExecutor.cpp`）

```mermaid
sequenceDiagram
    participant App as Caller / Renderer
    participant RG as RenderGraph
    participant Pool as rhi::TransientPools
    participant Cache as TransientBindingCache
    participant Cmd as rhi::CommandContext

    App->>RG: compile()
    App->>RG: executeAndSubmit(device, cmd, cache)
    RG->>Cmd: begin()
    loop 按存活拓扑序遍历 Pass i
        RG->>Pool: acquire(firstAlivePass == i 的瞬态资源)
        Note over RG: 若同帧复用旧物理图，按 mip/layer 在各自首次使用屏障合并前驱访问范围
        RG->>Cache: 按 (ImageViewHandle, BindlessKind) 获取或缓存 Bindless 槽
        RG->>Cmd: barrier(passBufBarriers, passImgBarriers)
        RG->>Cmd: ScopedDebugLabel + ScopedGpuPass + (Raster 时自动 ScopedRendering + 默认 Viewport/Scissor)
        RG->>RG: 调用 Arena 托管的 Pass Record 回调(窄上下文, PassData)
        RG->>Pool: release(lastAlivePass == i 的物理资源, SyncPoint{}) 开放同帧后续复用
    end
    RG->>Cmd: barrier(epilogueBufBarriers, epilogueImgBarriers)
    RG->>Cmd: submit(waits, presentSwapchain)
    alt submit 成功返回 SyncPoint
        RG->>Pool: 对本帧全部唯一物理瞬态句柄调用 release(h, submitPoint) 写入真实 inUseUntil
    else 录制失败或 submit 失败
        RG->>Cmd: discard()（自动丢弃 pendingImageDeltas 与释放 Pin）
        RG->>Pool: 对所有未归还借用调用 release(h, SyncPoint{})
    end
```

- **稳态零堆分配**：`RenderGraph` 全部节点、访问列表、子资源表、屏障列表与 `ArenaCallable` 回调均从 `core::FrameLinearArena` 分配；`TransientBindingCache` 在预热稳态帧仅做哈希查找零插入、零描述符更新。
- **物理同帧复用防冒险**：编译器导出每个子资源的当前访问前沿，执行器按实际物理图像传递该范围。新虚拟所有者在每个子资源自己的首次使用屏障合并 srcStage/srcAccess，未访问范围继续传给下一任。即使 oldLayout 为 Undefined 也保留此前依赖；缓冲在首次复用时合并全资源前沿。具体边界见 T79 补充。

## 3. 纵切迁移与清退计划

1. **T74（P4a）**：完整交付动态 `RenderGraph` 内核、3 类窄上下文、`PassPrepareContext`、`TransientBindingCache` 与 5 项验收用例（4 纯 CPU + 1 真机 GPU），零破坏既有 152 项回归。
2. **T75（P4b）**：交付 `View.h`、`OverlayData.h` 与新版自治 `DisplayPass` + `OverlayPass`（新 R3 分离 Bindless Shader），通过 `render-display-and-overlay-set-heap-parity`。
3. **T76（P4c-1）**：逐一交付自治 `GpuCullPass` + `CpuCullReference`、`ShadowPass`、`GBufferPass`、`DeferredLightingPass`、`SkyboxPass` 与一个多级 Mip 演示 Pass，通过 3 项 GPU 验收用例。
4. **T77（P4c-2）**：将产品运行入口切到新 `render::Renderer` / `RenderPipeline`，复核展示室、漫游阴影、编辑器离屏视口、便携包与四配置基准全绿后彻底删除 `engine/rhi/src/vulkan/passes/`、旧 `PresentationGraph` 与旧 `planRenderGraph` 兼容段，执行全量双配置门禁与 DSH 独立评审。


## 4. T76 GBuffer 纵切的具体接口与边界

当前纵切在 `render/ScenePasses.h` 定义 `SceneGeometryInputs`、`GBufferOutputs` 与 `GBufferPass`，声明和录制集中于 `passes/GBufferPassNode.cpp`。Prepare 通过 R3 ShaderLibrary 与 PipelineCache 准备同一套 Set/Heap Shader 和四附件 PSO，取得 PointRepeat 采样器。设备缓存持有管线，Pass 释放自己的采样器绑定；调用方保证设备和 Pass 生命周期覆盖录制。

输入复用 48B PackedStaticVertex，以及共享的 InstanceGpu、MaterialGpu、FrameGpu。位置与法线在顶点 Shader 中按四分量读取，只使用 xyz，匹配现有 RHI 格式集合及原顶点步长。FrameGpu 使用未翻转投影，GBuffer 在光栅边界设置负高度 viewport，沿用既有坐标约定。材质图片按颜色或数据用途选择格式，材质引用和索引值由 CPU 打包阶段校验。

Graph 的 `bufferSize(RgBuffer)` 只查询当前图的逻辑描述，拒绝过期句柄。GBuffer 在新增节点前校验实例、材质、顶点、索引与帧数据的有效字节前缀，检查 Direct 绘制范围及间接命令容量。运行时仍由访问令牌解析物理资源。

四张瞬态附件依次为 RGBA8 UNORM 基础色、RGBA16F 视空间法线、RG8 UNORM 金属度/粗糙度、RGBA16F 自发光/AO。颜色全部清零，D32 深度清零并采用 GreaterOrEqual。Graph 持有附件借用并生成写入、读回等依赖。材料贴图集合经 `readBindlessGroup` 声明，实例与帧数据属于顶点读取，材质属于片元读取。

Direct 消费 CPU 命令，Indirect 消费 GpuCull 输出。DrawIndexedIndirectCount 从计数偏移 4 读取 emitted，以生产者 capacity 和设备 maxDrawIndirectCount 的较小值作为最大条数。测试另构造 visible=2、emitted=1 的哨兵流验证偏移，避免两类计数相等时掩盖错误。

补充验收 `render-gbuffer-input-validation` 与 `render-gbuffer-direct-indirect-parity`。覆盖全部附件与深度的 Direct/Indirect 整图对照、实际 Heap 1.4 与 Set 1.3 对照、非均匀缩放法线、上下不对称探针、颜色/数据纹理、自发光与 AO、零容量及非法范围拒绝。产品入口切换仍按 T77 实施。

## 5. T79：物理复用源范围修复

复用源范围由编译器现有的 per-subresource 写者/读者状态机生成，不再由执行器逐声明覆盖。RgReuseSourceScope 只表达阶段与源 access，不携带布局：

| 状态 | 来源与处理 |
| --- | --- |
| 连续兼容读取 | 保留所有尚未被后续依赖收拢的读阶段，源 access 不重新带入已消费的旧写入。 |
| 写入或布局转换收拢前驱 | 用状态机的新前沿替换旧历史，不把全部历史按位累加。 |
| 图像物理复用 | 按 mip * arrayLayers + layer 继承前一虚拟所有者的结束前沿；屏障触及某个子资源时才合并并清除继承范围。 |
| 中间所有者未访问某个范围 | 该范围不能消失，继续随同一物理图像传给下一虚拟所有者。 |
| 缓冲物理复用 | 当前仍以全缓冲为同步单位；补充或增强首次访问屏障，不能因已有虚拟屏障而略过物理前驱。 |

编译结果和执行临时数组都借用帧 Arena，不新增全局分配器或 RHI 原语。新增只读 textureReuseSources / bufferReuseSource 用于核对编译前沿，借用结果随图修改、编译或 reset 失效。布局转换仍消费原有 Graph 屏障，不增加跨队列或跨图的复用许可。

```mermaid
sequenceDiagram
    participant C as Compiler
    participant E as Executor
    participant P as TransientPool
    C->>E: 按子资源导出结束访问前沿
    E->>P: 归还 Owner A 的物理图像
    E->>P: Owner B 取得同一物理图像
    E->>E: B 首次触及 mip0：合并 A 对应源范围
    E->>E: B 后续 Pass 首次触及 mip1：再合并该源范围
    E->>P: 归还 B，保留其未访问范围的继承依赖
    E->>P: Owner C 复用，继续处理各范围首次触及
```

回归沿用 render-graph-subresource-sync2-barriers 和 render-graph-gpu-exec-and-rollback，不新增用例 ID。CPU 核对同 Pass 多阶段、跨 Pass 连续读取、写入后旧读阶段移除以及 mip/layer 隔离。真机用四任虚拟图像共享一个物理图像，断言池仅一次 miss、三次 hit，延后访问 mip/layer、跨任未访问范围传递及逐字节读回；另核对缓冲复用与 Set/Heap 两后端。测试必须启用同步验证。旧执行器在该真机回归产生布局转换 WRITE_AFTER_WRITE；不得仅以像素一致代替同步断言。性能没有量化，本批不声称帧时改善。

同步语义参考 [Vulkan 同步规范](https://docs.vulkan.org/spec/latest/chapters/synchronization.html)，布局丢弃不免除此前访问的同步要求。

## 6. T76 Shadow 纵切：生产者、资源与采样边界

本批只交付不透明几何的 ShadowPass 深度生产者，旧产品路径保留到 T77。公开入口沿用 SceneGeometryInputs（只消费顶点、索引、实例、绘制列表/间接流）与 DirectionalShadowView（只消费有限的 lightViewProj 和 64–4096 分辨率）。materials、主相机 frame 与材质纹理组不进入声明或 Shader。调用方提供 castShadows 筛选后的投影体集合；如使用 GpuCullPass，必须传光源视图而非主相机视图，禁止拿主相机的可见集合当完整投影体集合。本批不新增实例 flags 或 AlphaMask 阴影语义。

```mermaid
flowchart LR
    C["调用方：投影体集合 + DirectionalShadowView"] --> S["render::ShadowPass"]
    C --> L["光源视图 GpuCullPass（可选）"]
    L --> S
    S --> G["RenderGraph：顶点/实例读、间接读、深度写"]
    G --> D["D32 ShadowDepth"]
    S --> V["render_scene_shadow.vert
InstanceGpu + 80B RenderShadowPushParams"]
    D --> F["后续 DeferredLighting：比较采样 + PCF"]
```

ShadowPass Prepare 只取得设备缓存拥有的深度 PSO，不登记采样器，不持有物理附件。Graph 为每次调用管理瞬态 D32 图像；实例槽与矩阵通过共享的 80B Push DTO 传给同一套 Set/Heap Shader，编译期与反射核对 size、offset 和矩阵 stride。调用方保证 CPU directDraws 的借用活到录制结束，并在打包时验证索引加 vertexOffset；Pass 验证元数据前缀、draw 范围和间接容量。

| 边界 | 本批规则 |
| --- | --- |
| 深度 | 标准 Z，清值显式 1，LessOrEqual，开启深度写；主视图 Reverse-Z 不影响该 Pass。 |
| 屏幕方向 | 沿用旧阴影路径的正高度 viewport 和未翻转光源投影，匹配消费者 lightNdc.xy * 0.5 + 0.5。主视图的负高度 viewport 不复制到阴影路径。 |
| Direct / Indirect | 复用相同实例布局；IndirectCount 读取 emitted（byte offset 4），stride 20；超设备上限或缓冲不足明确拒绝，capacity=0 跳过绘制。 |
| 无效输入 | 未 Prepare 返回 InvalidState；无效分辨率、非有限矩阵、过期/不足缓冲和非法绘制范围返回 InvalidArguments；无间接能力时显式返回能力错误。 |
| 无投影体 | 仍生成清值为 1 的可消费深度图，避免返回无效纹理要求下游猜测。 |
| 比较采样与偏置 | 由后续光照消费者负责白边 ClampToBorder、LessOrEqual 与 PCF/receiver bias；深度生产者沿用旧路径的光栅偏置 constant=1.5、slope=2；receiver bias 不充当光栅偏置。本批不把采样器塞到深度写入者。 |

验收新增 render-shadow-input-validation（CPU）与 render-shadow-depth-parity（GPU），登记 expected/gpu 清单。真机覆盖 Direct/光源视图 Indirect 的 D32 整图逐字节一致、Set/Heap 一致、0.2/0.6 重叠近深度、背景 1、上下不对称探针、主相机外但光源内的投影体、emitted=1/0、capacity=0、空场景与 Direct 筛选。后续光照消费者上线时再成对核对受光/遮挡/边界/白边及 PCF，本批不能冒充整个 T76 已完成。

## 7. T76 光照消费者纵切

DeferredLightingPass 消费五张 GBuffer、FrameGpu/LightGpu 缓冲，可选 ShadowDepth 和 IBL 的 irradiance/specular cube/BRDF LUT，输出线性 RGBA16F HDR。屏幕坐标按主视图负高度约定转为 (2u-1,1-2v)，用 FrameGpu.invViewProj 重建世界位置，再以 view 得到视空间位置；法线仍为视空间，用刚体相机旋转的转置还原世界法线。方向光方向在 LightGpu 中为世界空间朝向光源的单位向量，变换到视空间用于 BRDF。

沿用现有 GGX/Smith/Schlick、IBL split-sum、AO 仅作用间接漫反射、自发光独立与 65504 限幅。曝光不参与 HDR 计算。阴影沿用标准深度、接收者偏置及 3×3 PCF，比较采样器优先 Linear（D32 无线性过滤能力时 Nearest）/ClampToBorder/FloatOpaqueWhite/LessOrEqual；投影范围外不遮挡。FrameGpu/LightGpu 保持既有布局，LightGpu 的资源槽字段不用于解析新 Graph：全部图像、缓冲和采样器索引来自访问令牌和绑定注册，统一放入 80B 共享 Push DTO。LightGpu.envParams.z/w 分别为高光最大 mip 和环境强度，CPU 调用方验证实际上传的灯光数值及最大 mip。

```mermaid
flowchart LR
    G["GBuffer：base/normal/material/emissiveAO/depth"] --> L["DeferredLightingPass"]
    F["FrameGpu + LightGpu"] --> L
    S["可选 ShadowPass 输出"] --> L
    E["可选 IBL cube + LUT"] --> L
    L --> R["Graph 声明全部实际读取"]
    R --> H["线性 HDR RGBA16F"]
    H --> D["DisplayPass：曝光与输出变换"]
```

IBL 使用 LinearMipClamp，允许跨 mip 线性插值；不使用 maxLod=0 的 LinearClamp。Prepare 事务式登记 linear/shadow 两个采样器绑定，失败撤销本次已登记槽，设备库继续拥有 sampler/PSO；release 在 BindingSystem 关闭前注销。Pass 不可复制。addToGraph 验证 Prepare、frame/light 字节前缀、当代纹理句柄、输出尺寸和有限非负 PCF/receiver-bias 参数；GPU 缓冲内灯光值由上传者负责。可选阴影/环境关闭时不声明对应读取，允许裁去不再使用的生产者。黑色背景留给后续 Skybox，不在本批实现天空盒或切换产品入口。

本批 CPU 用例 render-deferred-input-validation 与 GPU render-deferred-lighting-parity：固定已知 GBuffer 验直接光 CPU BRDF 参考；真实 ShadowPass 生产半幅遮挡验证受光、遮挡、PCF 边界、白边、receiver bias 与视锥外；常量分面/分 mip cubemap 和 LUT 验 IBL、粗糙度 LOD、环境旋转、AO 和自发光分工；核对曝光改变不影响 HDR、背景黑、Set/Heap 整图一致、Sync Validation 零错误。仅完成光照消费者，不代表 T76 的 Skybox/多 mip 演示或 T77 入口迁移已完成。

## 8. T76 Skybox 纵切

SkyboxPass 消费已初始化的 RGBA16F HDR、同尺寸 D32 主深度、FrameGpu 与六面环境 cubemap，返回 HDR 的新版本。writeColor 显式 Load/Store，使前序光照保活；depth 与环境只声明采样读取，不绑定深度附件或写深度。全屏三角使用预乘 alpha-over（One / OneMinusSrcAlpha）：depth 非零时输出全零保留 HDR 的 RGB 和 alpha，depth 为零时输出天空 RGB 与 alpha=1。没有天空时由调用方省略整个 Pass。

沿用主视图负高度坐标约定。用 invViewProj 在 Reverse-Z 近面 z=1 重建世界齐次点，再计算 xyz-cameraPos*w 得到射线，避免无限远面除零并消除相机平移；输入限定现有透视相机，正交相机不在本批。环境按既有 Y 旋转规则、lod0 与有限非负强度采样，线性 HDR 限幅 65504，不读取曝光。FrameGpu 相机位置和 invViewProj 必须来自同一帧同一相机。

```mermaid
flowchart LR
    L["Lighting HDR"] -->|Load 保留| S["SkyboxPass"]
    D["主深度 D32"] --> S
    F["FrameGpu"] --> S
    E["环境 cube"] --> S
    S --> H["HDR 新版本"]
    H --> O["DisplayPass"]
```

Pass 只保留设备缓存 PSO 与一个 sampler 的 BindlessHandle；prepare 成功才发布句柄，release 在 BindingSystem 关闭前注销。图像由 Graph 管理，访问索引来自令牌，采用共享 32B RenderSkyboxPushParams；Set/Heap 无分叉。校验 Prepare、FrameGpu 字节前缀、HDR/Depth 类型格式与尺寸、cube 类型/层数/采样数，以及有限非负强度和有限旋转。CPU 用例 render-skybox-input-validation 与 GPU 用例 render-skybox-background-parity 覆盖混合前景/背景、六方向颜色、平移不变、相机/环境旋转、强度/曝光、HDR alpha 保留、Load 保活和 Set/Heap 整图一致。仅做 Skybox，T76 多 mip 演示和 T77 产品入口仍待完成。

## 9. 多 mip 演示与 T77 连续推进

本批连续实现剩余多 mip 演示、T76 组合验收及 T77 产品迁移，完成后统一门禁与独立评审；开发中按受影响目标增量验证，不在每个小纵切间停止。T76/T77 未满足各自验收前不勾选，不以新 Pass 的孤立测试代替产品入口迁移。

MipChainPass 是独立后处理演示，不把演示开关塞进 RHI。输入为单 mip、单层、单采样线性 RGBA16F 二维纹理，输出为同尺寸完整或指定级数的 RGBA16F 金字塔。第 0 级逐像素复制；后续级以目标像素对应的整数源区间求平均：begin=floor(p*src/dst)，end=floor((p+1)*src/dst)。Vulkan mip 尺寸按 floor 减半并钳到 1，奇数边界分配至最后区间，避免丢弃尾行/尾列；每区间至多 3×3，RGBA 一并平均。关闭时返回原输入及一级，不创建后处理节点。

每级独立 Raster Pass 只声明上一 mip 采样读和当前 mip 颜色写，Graph 管理视图与依赖，Shader 用访问令牌对应的单 mip view 在 lod0 texelFetch。无固定绑定槽、无原生屏障、无 Set/Heap 分支、无 sampler 注册；PSO 由缓存持有。仅消费首级时，后续 mip Pass 应被裁剪。Prepare 与输入错误返回 expected；过期纹理、类型/格式/维度/层/采样/多 mip 输入、超出自然链长的指定级数拒绝。

```mermaid
flowchart LR
    I["线性输入"] --> M0["copy mip0"]
    M0 --> M1["reduce mip1"]
    M1 --> M2["reduce mip2 … 1×1"]
    M0 --> C["按消费者读集裁剪"]
    M2 --> R["每 mip 数值读回"]
```

验收 render-mip-chain-input-validation（CPU）和 render-new-pass-zero-rhi-edit（GPU）：已知非对称输入、偶数/奇数/单行列/1×1、全链/指定级数/关闭、逐 mip CPU 参考、首级消费者裁剪、尺寸变化和 Set/Heap 逐字节一致。T76 的组合管线验收与 T77 产品入口随后连续执行；保留已有基线直到真实调用迁移且回归通过。

## 10. 组合管线与产品迁移的状态归属

RenderPipeline 只组合既有自治 Pass，输入为同帧 Graph 几何/灯光/环境引用及 ViewDesc，输出 GBuffer/HDR/阴影/可见命令及最终颜色版本。主视图与投影体分别提供 FrameGpu 和实例集合，不能复用主相机剔除结果画阴影；能力不足时沿用调用方直接命令。Display 的读集决定光照/天空/阴影分支存活，Overlay 在最终颜色之后合成。多 mip 演示独立接入 Graph，不引入产品默认画面变化。

Renderer 是借用 rhi::Device 的执行组合根：prepareFrame 取得帧槽并 reset 对应 arena/Graph；renderView 调用按目标格式缓存的 RenderPipeline；endFrame 编译并事务提交，成功后记录 SyncPoint。各帧槽的命令上下文仅在完成后复用，close 等待已提交点再注销 Pass 绑定和缓存；Device 始终由上层运行会话拥有，必须晚于 Renderer 关闭。业务资源上传/替换与帧编排分开，导入资源保留实际 Image/Buffer 身份与状态。

```mermaid
flowchart TD
    RT["Runtime：窗口/输入/场景 Extract"] --> RE["Renderer：帧槽/Graph/提交"]
    RE --> RP["RenderPipeline：Pass 编排"]
    RP --> PS["Cull → Shadow/GBuffer → Lighting → Skybox → Display → Overlay"]
    PS --> G["动态 RenderGraph"]
    G --> D["公开 rhi::Device / CommandContext / Swapchain"]
```

迁移核对表：每帧视图由 Renderer/帧资源负责，静态网格/材质与环境由 render 资源持有者负责；窗口和 UI 输入仍归 runtime/platform/editor；WSI 只在公开 Swapchain；GPU 探针、截图和时间戳必须有新路径实测，不能仅移动旧 Vulkan 文件或留下 runtime→旧 Presentation 的默认调用。先在组合 GPU 用例证明相同输入下 Direct/Indirect、Heap/Set 像素与可见集一致，再切产品调用，最后在功能对照通过后删除旧业务实现。未迁完的入口明确留在 TASK，不提前宣称 T77 完成。

## 11. 组合读回发现的可见性来源修正

红例为 Clear 写计数 → Compute ReadWrite 条件更新 → DrawIndirect 读 → Copy 读回，Sync Validation 报 READ_AFTER_WRITE，指出原 Clear 写只对 Compute/Indirect 可见，对 Copy 不可见。另一个 CPU 红例为 ColorWrite → FragmentSample → ComputeSample（同布局）：后续读阶段必须仍看到最初写入，不能以兼容布局为由省略可见性扩展。

编译器区分两类信息：用于 WAR/物理复用的未完成访问前沿，和用于新读作用域的写入来源/已可见作用域。第一次读不能删除后者；相同读取作用域复用可见性，新阶段或新 access 增加从写者到新读者的内存依赖。ReadWrite 可能只更新部分数据，保留旧写入来源与新写入来源；显式 Write 才建立新的内容定义并替换来源。每子资源分别跟踪，导出终态也按同样规则扩展。T79 复用前沿仍按原职责输出，不把全部历史机械并入每条屏障。


## 12. 组合根生命周期与验证检查点

Graph 回调可捕获非平凡对象，其析构链也放在帧 arena 中。Renderer 在重新使用帧 arena 前调用 `RenderGraph::clear()`，取消帧或关闭时同样释放回调；成员排列确保 Graph 先于 arena 析构。否则 arena reset 的 Debug 填充或 arena 销毁会使回调析构链悬空。回归用例连续取消四帧，核对捕获所有者随取消/关闭释放，并实际销毁 Renderer；旧顺序已经由失败断言和 SIGSEGV 复现。设备借用约定始终要求 Device 晚于 Renderer，底层资源退役继续由 RHI 录制借用与提交完成点保护。

```mermaid
classDiagram
    class Renderer {
        prepareFrame()
        renderView()
        endFrame()
        cancelFrame()
        close()
    }
    class RenderPipeline {
        prepare()
        addToGraph()
        release()
    }
    class SceneResources {
        create()
        import()
    }
    class RenderGraph {
        reset()
        clear()
        executeAndSubmit()
    }
    Renderer *-- RenderPipeline : 按格式缓存
    Renderer *-- RenderGraph : 每帧声明与执行
    Renderer --> Device : 借用
    SceneResources --> Device : 借用 stores 与退役
    RenderPipeline --> RenderGraph : 声明效果
    SceneResources --> RenderGraph : 导入不可变资源
```

```mermaid
sequenceDiagram
    participant Caller as 调用方
    participant R as Renderer
    participant G as RenderGraph
    participant D as Device
    Caller->>R: prepareFrame
    R->>D: beginFrame（等待将复用槽）
    R->>G: clear 旧回调，随后 reset 槽 arena/Graph
    Caller->>R: renderView（场景资源导入 + 本视图参数）
    R->>G: Cull/Shadow/GBuffer/Lighting/Skybox/Display 声明
    Caller->>R: endFrame
    R->>G: compile + executeAndSubmit
    G->>D: 通用命令录制与提交
    D-->>R: SyncPoint
    R->>D: endFrame(SyncPoint)
    Note over R,G: 取消时 clear 回调，不提交也不发布外部状态
```

组合 GPU 用例使用实际 `StaticRenderInput → pack → SceneResources → Graph` 上传路径，分别以主相机和光源矩阵构造 CPU 参考。验证完整 HDR/SDR、Direct/Indirect、Heap/Set、零容量、调试视图裁剪、曝光只影响 SDR、天空 π/2 旋转；候选资源回滚要断言具体注入错误及可重试，不能把未启用测试钩子的参数拒绝算作上传失败。测试钩子仅在 `AR_ENABLE_TEST_HOOKS` 配置下编译。

T76 的完整效果与组合验证是 T77 的前置证据；Runtime、编辑器视口、UI、截图和基准入口尚未迁移时，T77 保持未完成，旧实现保留供入口对照。每个开发任务仍须独立评审通过后提交，不以自测代替 DSH。


可见性必须按 `(destination stage, access)` 对跟踪，不能分别累计两个掩码后取笛卡尔积。例如 TransferWrite → Fragment UniformRead → Vertex StorageRead → Fragment StorageRead，最后一步仍须补依赖。CPU 红例已证明独立掩码累计会少一条屏障；当前按 access bit 保存实际覆盖阶段，未知新增 access bit 保守要求依赖。同一对阶段/访问的重复读取仍不重复发屏障，跟踪元数据来自 arena，无新增全局堆分配。
