# 04 — `ar_render` 模块重构：并行 `RenderWorld`、动态 `RenderGraph` 与自治效果 Pass

版本：v1.0（严格遵循 [00-引擎抽象与封装规范](00-引擎抽象与封装规范.md)） · 更新：2026-11-28 · 上位总纲：[全引擎架构重塑总方案](全引擎架构重塑总方案.md) · 依赖基础：[01-core](01-core与内存并发.md)、[02-rhi](02-rhi六层架构.md)、[03-shader与PSO](03-shader与PSO管理.md)

本文是全引擎架构重塑的第 4 份分模块详细设计，面向 [engine/render](../../engine/render/CMakeLists.txt) 进行彻底重塑。核心目标是：**把渲染业务全部从 `ar_rhi` 回收至 `ar_render`，落地 `Extract -> Prepare -> Execute` 三段式数据流、零堆分配动态 `RenderGraph`、分帧槽增量同步的 `RenderWorld`，以及声明与录制完全内聚的自治效果 Pass 体系——实现“已有硬件原语覆盖的效果零修改 `ar_rhi`”。**

---

## 1. 现状审计与重构目标

| 现存问题 | 实测代码位置 | 重构目标 |
| --- | --- | --- |
| **Render Pass 退化为枚举壳** | [GBufferPass.cpp](../../engine/render/src/passes/GBufferPass.cpp)（53 行）仅填写硬编码 `rhi::PresentationImage` 枚举，真实录制却困在 `engine/rhi/src/vulkan/passes/` | 全部效果 Pass 回归 `engine/render/src/passes/`，在同一 `.h/.cpp` 内自主声明 `RenderGraph` 资源并直接调用 `rhi::CommandContext` 录制 |
| **静态 `RenderGraph` 无执行权** | [RenderGraph.h](../../engine/render/include/render/RenderGraph.h) 只能对写死的图像索引表做屏障检查，不支持 Buffer 节点、动态瞬态资源申请、死 Pass 裁剪与回调执行 | 升级为运行在 `core::FrameLinearArena` 上的**动态 `RenderGraph`**：支持 Image + Buffer、瞬态池自动借还、死 Pass 裁剪、子资源级 Sync2 屏障自动推导与顺序执行 |
| **GPU 场景数据错留 RHI 且全量上传** | `engine/rhi/src/vulkan/resources/StaticSceneDraw.cpp`（889 行）、`StaticSceneIndirect.cpp`（809 行）、`GpuCull.cpp`（359 行） | 整体迁入 `ar_render`，拆解为独立子池组成的 `render::RenderWorld`，基于 `SceneDelta` 实现**分帧槽（Per-Frame-Slot）局部脏块增量上传** |
| **视图与 UI 概念混在 RHI** | `rhi/Overlay.h`、`rhi/PresentationSpec.h` 与视口管理全部在 RHI 内 | 回收 `ViewDesc`（支持主视口/阴影/缩略图/离线抓帧多视图）与 `OverlayDrawList` 值类型至 `ar_render` |

### 严格边界（遵守 `00` 规范）

- `ar_render` 依赖 `ar_core`、`ar_rhi`、`ar_assets`（只读 CPU 资产数据）与 `shaders/shared/`；**严禁依赖 `ar_scene`（不碰 EnTT）、`platform`（不碰窗口）、`editor`（不碰 ImGui）或任何原生 `Vk*` 头**。
- `ar_render` 与 `ar_scene` 之间通过纯值增量包 **`SceneDelta`** 解耦（由 `runtime::SceneCoordinator` 在 Extract 阶段产出）。

---

## 2. 目录与状态所有权

杜绝制造新的“千行 `Renderer.cpp`”或“千行 `RenderWorld.cpp`”。公开契约与私有实现按概念独立拆分为小文件（单 `.cpp` 目标 <400 行），`RenderWorld` 与 `Renderer` 均作为极薄组合根存在：

```text
engine/render/include/render/            # 公开契约（纯句柄、值快照与薄组合根，零 Vk* / EnTT / ImGui）
├── Handles.h                            # 8B core::Handle<Tag>：RenderMesh/Material/Instance/Light/Env + RgImage/RgBuffer
├── View.h                               # ViewDesc（多视图统一契约）、CameraData、DebugViewMode、RenderOutputTarget
├── SceneDelta.h                         # Extract -> Prepare 最小增量变更包（Upsert / Remove / DirtyRange）
├── OverlayData.h                        # 引擎无关的 UI 顶点/索引/裁剪矩形绘制列表值结构
├── RenderWorld.h                        # 极薄场景 GPU 镜像组合根：meshes() / materials() / instances() / lights() / env()
├── RenderGraphTypes.h                   # 强类型句柄（RgTexture/RgBuffer/RgBindlessGroup）、访问令牌与声明描述
├── PassContext.h                        # PassPrepareContext 与按类型窄上下文（Raster/Compute/Transfer Builder+Context）
├── RenderGraph.h                        # 动态 RenderGraph、TransientBindingCache、compile() / execute() / 事务提交
├── RenderPipeline.h                     # 可组合的帧管线配置与 Pass 开关（取代旧 QueryConfig 业务开关）
└── Renderer.h                           # 极薄渲染执行组合根：prepareFrame() / renderView() / endFrame()

engine/render/src/
├── world/                               # 【Prepare 层】RenderWorld 独立子池（一池一文件）
│   ├── MeshPool.h/.cpp                  # 静态几何顶点/索引 Mega-Buffer（依托 rhi::SpanAllocator 子分配）
│   ├── MaterialPool.h/.cpp              # MaterialGpu 128B SSBO + 纹理 BindlessHandle 管理与局部脏更新
│   ├── InstanceTable.h/.cpp             # core::DenseSlotMap SoA 实例表 + 分帧槽 Per-Frame-Slot 脏区间上传
│   ├── LightPool.h/.cpp                 # 方向光 / 点光 / 聚光紧凑 GPU 缓冲
│   ├── EnvironmentPool.h/.cpp           # HDR 天空 / Irradiance / Specular / BRDF LUT 事务式替换与延迟退役
│   └── RenderWorld.cpp                  # 薄组合根：消费 SceneDelta 路由到 5 个子池并汇总脏上传
├── graph/                               # 【Execute 核心】零堆分配动态 RenderGraph（跑在 FrameLinearArena 上）
│   ├── RgResources.h/.cpp               # 瞬态资源描述符表与外部资源导入表（自动衔接 rhi::TrackedResourceState）
│   ├── RgCompiler.h/.cpp                # 依赖边构建、反向可达性死 Pass 裁剪、生命周期区间与 Sync2 屏障编译
│   └── RgExecutor.h/.cpp                # 瞬态池借还、自动屏障下发、ScopedGpuPass + Pass 回调录制与终态回写
├── passes/                              # 【自治效果 Pass】声明与录制完全内聚（一效果一文件）
│   ├── PassCommon.h                     # 轻量公共辅助（全屏三角形、Viewport 推导、共享 FrameGpu 打包）
│   ├── GpuCullPass.h/.cpp               # Compute 视锥剔除 + IndirectCommand/Count 生成（含 CpuCullReference 独立对照）
│   ├── CpuCullReference.h/.cpp          # 确定性 CPU 视锥剔除参考路径（复用 core::Frustum，与 GPU 剔除数值对照）
│   ├── ShadowPass.h/.cpp                # 标准深度方向光阴影（清值 1.0，LessOrEqual，预留 CSM）
│   ├── GBufferPass.h/.cpp               # Direct / IndirectCount 双路径，写 Albedo/Normal/Material/EmissiveAo/Depth
│   ├── DeferredLightingPass.h/.cpp      # 直接光 + IBL + Shadow PCF，输出线性 RGBA16F HDR
│   ├── SkyboxPass.h/.cpp                # Reverse-Z 深度=0 背景采样环境立方图，加载已有 HDR
│   ├── TransparentPass.h/.cpp           # [E1b] Alpha Blend 排序前向 Pass 预留位
│   ├── post/
│   │   ├── BloomPass.h/.cpp             # [E1c] 多级 Mip 降采样/升采样链预留位
│   │   ├── GtaoPass.h/.cpp              # [E1c] 屏幕空间环境光遮蔽预留位
│   │   └── DisplayPass.h/.cpp           # HDR -> ACES/FilmACES ToneMap -> sRGB + DebugView 输出
│   ├── DebugLinePass.h/.cpp             # [E3] 线框/包围盒/拾取高亮调试绘制
│   └── OverlayPass.h/.cpp               # 编辑器/UI 绘制（支持多离屏视口纹理 BindlessHandle）
└── Renderer.cpp                         # 薄组合根：串联 FrameGpu 更新、按 ViewDesc 编排 Graph 并执行
```

---

## 3. 子系统 1：`RenderWorld`（Prepare 阶段与分帧槽增量同步）

`RenderWorld` 是权威 CPU 场景（`ar_scene`）在渲染侧的**紧凑 GPU 友好镜像**，由 5 个职责单一的子池组成：

```mermaid
flowchart LR
    DELTA["SceneDelta\n(来自 runtime Extract)"] --> RW["render::RenderWorld (薄组合根)"]
    RW --> MP["MeshPool\n(Mega-Buffer + SpanAllocator)"]
    RW --> MAT["MaterialPool\n(MaterialGpu SSBO + Bindless)"]
    RW --> INS["InstanceTable\n(DenseSlotMap SoA + 分帧槽脏上传)"]
    RW --> LGT["LightPool\n(Directional / Point / Spot)"]
    RW --> ENV["EnvironmentPool\n(IBL / Skybox 事务式替换)"]

    MP & MAT & INS & LGT & ENV --> RHI["rhi::FrameStagingRing / AsyncUploader\n& rhi::BindingSystem"]
```

### 3.1 `InstanceTable`：SoA 紧凑布局 + 分帧槽局部增量上传

彻底终结旧代码中“编辑器拖动一个物体平移 1 毫米就重建并重传整张静态场景”的瓶颈，同时根治多帧在途写竞争：

1. **CPU 侧紧凑 SoA 存储（依托 `core::DenseSlotMap<..., RenderInstanceTag>`）**：
   - `worldMatrices[]`、`normalMatrices[]`、`worldAabbs[]`、`meshHandles[]`、`materialIndices[]`、`flags[]` 按连续索引紧密排列，CPU 视锥剔除（`CpuCullReference`）与遍历天然缓存友好；删除实例走 O(1) swap-and-pop，并自动同步记录被交换槽位为脏。
2. **分帧槽（Per-Frame-Slot）GPU SSBO + 增量脏区间追踪**：
   - 为在途帧窗口（`kFramesInFlight = 2` 或 `3`）各自维护一份持久化映射或 DeviceLocal 实例 SSBO 槽位（`instanceBuffers[slot]`）。
   - `InstanceTable` 维护轻量脏位图/脏区间队列（每个脏槽记录 `dirtyFrameMask` 覆盖全部在途帧槽，确保即使 2 帧前某槽未同步也会补齐）。
   - 当前帧槽的最后读者已完成后，合并待同步区间并上传，以提交成功为该槽消费版本的依据。当前 [实例 ABI](../../engine/rhi/src/vulkan/resources/StaticSceneIndirect.cpp) 为 160B，包含变换、法线、世界包围盒和绘制索引；一个移动操作可能同时改变多个区间。记录上传区间与字节数，按实际 DTO 验收。
   - 当实例数超过当前缓冲容量时，按 2× 几何扩容创建新 SSBO 并全量同步一次，旧缓冲经 `rhi::RetireQueue` 在安全帧后回收。

### 3.2 `MeshPool`、`MaterialPool` 与 `EnvironmentPool`

- **`MeshPool`**：使用大块静态顶点/索引 Mega-Buffer + `rhi::SpanAllocator` 分配连续 `vertexOffset` / `firstIndex`，配合 `rhi::AsyncUploader` 后台 DMA 上传；所有静态实例得以用**一次 `drawIndexedIndirectCount`（Multi-Draw Indirect）**完成整场景几何提交。
- **`MaterialPool`**：128B `MaterialGpu` 使用逐帧槽版本，替换贴图时先准备新绑定，再把索引发布给可写帧槽。仍引用旧材质的录制和提交继续持有旧绑定。编辑只标记有关记录；槽位扩容或实例 swap-and-pop 时一起更新受影响的索引、可见数量和脏区间。
- **`EnvironmentPool`**：沿用并升级已验证的**事务式候选发布**：后台烘焙完新 HDR/Irradiance/Specular/BRDF LUT 后经 `AsyncUploader` 上传至候选图像并拿 `SyncPoint`，帧边界就绪后原子切换活跃 `EnvironmentBindlessSet`，旧环境纹理与槽位打包进入 `RetireQueue`。

---

## 4. 子系统 2：动态 `RenderGraph`（零堆分配、死 Pass 裁剪、自动 Sync2 屏障）

### 4.1 为什么重写旧 `RenderGraph`？

图的节点、资源访问、回调任务与屏障列表全部运行在 `core::FrameLinearArena` 上（采用 `std::pmr` 与 Arena 放置构造回调，不依赖会触发堆分配的 `std::function`）。预热后的堆分配预算见 §8，峰值扩容单列。

1. **Image、Buffer 与 Bindless 资源组一等公民**：
   - 同时追踪 `RgTexture`（细到 `aspect / mipRange / layerRange`）、`RgBuffer`（细到 `ComputeWrite` / `IndirectRead` / `StorageRead` / `VertexRead` / `IndexRead` / `TransferSrc/Dst`）以及 `RgBindlessGroup`（版本化间接只读资源组，如材质贴图集与 IBL 三图）。
   - GPU-Driven 剔除与 GBuffer/Shadow 间接绘制屏障全自动生成，彻底消灭旧版手写 `planGBufferIndirectBarriers`。
2. **两层强类型句柄（SSA 资源句柄 + Pass 局部访问令牌），从机制上消灭“两份账”**：
   - 跨 Pass 传递 8B 值句柄 `RgTexture` / `RgBuffer`（含 `resourceId`、`version` 与防跨帧误用的 `graphGen`），每次写入返回新版本句柄。
   - Pass 在 Setup 阶段声明访问后，Builder 返回仅属于当前 Pass 的强类型访问令牌（`RgSampledTexture`、`RgStorageTexture`、`RgBufferRead`、`RgBufferWrite`、`RgIndirectBuffer`、`RgVertexBuffer`、`RgIndexBuffer`，绑定 `passId` + `accessIndex`）。
   - 录制期 `ctx.sampledSlot(token)` / `ctx.storageSlot(token)` / `ctx.bufferView(token)` **仅接受本 Pass 产出的访问令牌**，未声明的资源在编译期和运行期均无法解析为 Bindless 槽或物理缓冲视图。
3. **三类窄上下文 + Graph 接管 `ScopedRendering` / `DebugLabel` / `GpuPass`（零 `UnsafePass` 后门）**：
   - 按操作种类拆分 `addRasterPass<Data>`、`addComputePass<Data>`、`addTransferPass<Data>`，回调分别只接收极薄的 `RasterContext`、`ComputeContext`、`TransferContext`，**禁止暴露完整 `rhi::CommandContext&`**，从编译期阻断 Pass 越权调用 `begin`/`submit`/`discard`/`barrier` 或手工开关 `beginRendering`。
   - `RasterPass` 的 `ScopedDebugLabel`、`ScopedGpuPass`、前置屏障合批、`ScopedRendering`（根据声明的颜色/深度附件自动构建 `RenderingInfo`）以及默认 Viewport/Scissor 全部由 `RgExecutor` 统一代管。
   - Pass 生命周期明确划分为三阶段：**`Prepare(PassPrepareContext&)`**（初始化/Resize/热重载期查询 `formatFeatures`、构建与预热 PSO、获取采样器）、**`Setup(Builder&, Data&)`**（每帧构图声明依赖与附件）、**`Record(NarrowContext&, const Data&)`**（仅存活 Pass 执行绘制/计算/传输）。
4. **导入/导出资源 + 瞬态 `ImageUsage`/`BufferUsage` 自动反推 + 视图槽缓存**：
   - `importTexture(name, rhi::ImageHandle, optional<ImageLayout> requiredFinalLayout)` 按 `(aspect, mip, layer)` 从 `ImageStore::snapshotStates()` 自动拉取 RHI 已提交状态；指定 `requiredFinalLayout`（如 `PresentSrc` 或离屏视口 `ShaderReadOnly`）即自动登记为 Export 根节点并生成帧尾过渡屏障。
   - `createTexture(name, RgTextureDesc)` / `createBuffer(name, RgBufferDesc)` **无需手写 `ImageUsage`/`BufferUsage`**，由 `RgCompiler` 在死 Pass 裁剪后汇总所有存活 Pass 的访问自动反推最小物理用途；首次全覆盖写自动标记 `discardContents = true`（`oldLayout = Undefined`）。
   - `RgExecutor` 配合 `TransientBindingCache` 按 `(ImageViewHandle, BindlessKind)` 复用瞬态子视图的 Bindless 槽（稳态帧零描述符写入、池 TTL 淘汰时由 R2 `ImageStore` 级联注销）；物理瞬态图同帧复用时自动插入覆盖前驱访问的同步屏障；提交成功才按 `SyncPoint` 归还瞬态池与发布 `ImageStateDelta`，录制中止或提交失败则 `discard()` 全量回滚、零状态污染。
5. **反向可达性死 Pass 裁剪（Dead-Pass Culling）与子资源级 Sync2 屏障**：
   - 从 `SideEffect` Pass 与带导出终态/外部写入目标的最终版本反向追踪实际使用的资源版本；颜色/深度附件 `LoadOp::Load` 同时消费前一版本并产生新版本，保证保留上一写者；调试视图仅声明实际读取的附件时自动裁掉无消费者的光照链。
   - 编译器维护 `(resource, aspect, mip, layer)` 状态机，精准推导 RAW/WAR/WAW 屏障并按 Pass 合批下发；未初始化读、同 Pass 子资源读写冲突、跨帧/跨 Pass 非法令牌或依赖环在 `compile()` 期立即返回带 `PassName` 与 `ResourceName` 的 `core::Error`。

### 4.2 声明与执行 API 范式

```cpp
// 以 SkyboxPass 为例：声明与录制内聚，零 Vk*、零手写 ScopedRendering/DebugLabel/GpuPass、零两份账
// 绑定默认优先 Vulkan 1.4 VK_EXT_descriptor_heap，RHI 底层保留 Set 1.3 自动兜底，上层零分支
RgTexture SkyboxPass::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    RgTexture hdrColor,
    RgTexture depth,
    RgTexture envCube) const
{
    struct PassData {
        RgSampledTexture depth;
        RgSampledTexture envCube;
    };

    RgTexture outHdr{};
    graph.addRasterPass<PassData>(
        core::NameId::fromLiteral("SkyboxPass"),
        // 1. Setup 阶段：声明附件与读写依赖（运行在 FrameLinearArena 上）
        [&] (RasterPassBuilder& builder, PassData& data) {
            outHdr       = builder.writeColor(0u, hdrColor, rhi::LoadOp::Load, rhi::StoreOp::Store);
            data.depth   = builder.readTexture(depth, rhi::ImageAspect::Depth);
            data.envCube = builder.readTexture(envCube);
        },
        // 2. Record 阶段：窄上下文自动包裹 DebugLabel + GpuPass + ScopedRendering + 默认 Viewport/Scissor
        [this, view] (RasterContext& ctx, const PassData& data) {
            SkyboxPushParams params{};
            params.depthSlot   = ctx.sampledSlot(data.depth);   // 仅接受本 Pass 访问令牌
            params.envCubeSlot = ctx.sampledSlot(data.envCube);
            params.samplerSlot = m_linearSamplerSlot;           // Prepare 阶段预缓存
            params.invViewProj = view.camera.invViewProj;

            ctx.bindPipeline(m_pipeline); // R3 已自动幂等绑定全局 Heap/Set
            ctx.pushConstants(params);
            ctx.draw(3u);
        });
    return outHdr;
}
```

> Bloom 降采样先读有效的源 mip，再逐级读 mip `i`、写 mip `i+1`（按子资源范围分别获取对应 `RgSampledTexture` / 附件视图）。升采样若需要累加，必须声明目标原值的读取（`LoadOp::Load` 或显式 `readTexture`）。

---

## 5. 子系统 3：多视图统一抽象（`ViewDesc`）与端到端帧执行流

彻底摆脱旧版“全局只有一个相机、只认一张主交换链”的单视图局限：

- **`ViewDesc` 值结构**：包含 `viewId`、`CameraData`（位置、View/Proj/InvViewProj、Reverse-Z near/far、Frustum 6 平面）、`Extent2D renderExtent`、`RenderOutputTarget`（可指向 Swapchain 图像、编辑器离屏视口图像、未来资产缩略图 RT 或离线抓帧目标）、`DebugViewMode` 与 `RenderPipelineConfig`（启停 Shadow/IBL/Skybox/Bloom/GTAO/Overlay 等）。
- **单帧多视图自然支持**：同一帧内可对主编辑器视口运行完整 Deferred + PostProcess 链，同时对独立缩略图或预览窗口调用 `renderer.renderView(thumbView)`，共享同一份 `RenderWorld` 零额外场景拷贝。

### `Extract -> Prepare -> Execute` 单帧渲染时序

```mermaid
sequenceDiagram
    participant RT as runtime::FrameCoordinator
    participant RW as render::RenderWorld
    participant RG as render::RenderGraph (FrameLinearArena)
    participant PASS as 自治效果 Passes
    participant RHI as rhi::Device & CommandContext

    RT->>RW: prepareFrame(frameSlot, sceneDelta)
    RW->>RHI: 仅通过 FrameStagingRing 局部拷贝脏 Instance/Material/Light 槽
    RT->>RG: reset(frameArena) & importImage(outputTarget)
    RT->>PASS: 按 ViewDesc 依次 addToGraph(GpuCull -> Shadow -> GBuffer -> Lighting -> Skybox -> Display -> Overlay)
    RG->>RG: compile(): 反向死 Pass 裁剪 -> 瞬态生命周期区间 -> Sync2 Barrier 编译
    RG->>RHI: 向 TransientImagePool / TransientBufferPool 借用存活瞬态物理句柄
    loop 按拓扑序遍历每个存活 Pass
        RG->>RHI: 下发编译好的 ImageBarrier + BufferBarrier
        RG->>PASS: 调用 Execute 回调 -> ScopedGpuPass + ScopedRendering + bindPipeline + draw/dispatch
    end
    RG->>RHI: 交付命令、资源借用与本次提交的终态差量
    alt 提交成功
        RHI->>RHI: 登记使用点并发布终态，按完成点回收
    else 放弃录制或提交失败
        RHI->>RHI: 丢弃本次终态差量，解除未提交借用
    end
```

---

## 6. 自治效果 Pass 标准矩阵与规范更新

效果的资源声明与命令录制统一归属 `engine/render/src/passes/`。Pass 直接调用公开 RHI；Shader 的逻辑绑定由管线布局映射到 Set 或 Heap。旧 Vulkan 效果目录按迁移进度清退。阴影的 Direct 录制示例、比较采样器、既有组合描述符适配与像素验收见[渲染 Pass 设计规范](../standards/渲染Pass设计规范.md#从现有阴影代码迁移)。

| 效果 Pass | 队列/类型 | 核心输入（Read） | 核心输出（Write） | 关键实现要点 |
| --- | --- | --- | --- | --- |
| **`GpuCullPass`** | Compute | `InstanceSSBO`、`Frustum`、`MeshTable` | `IndirectDrawBuf`、`DrawCountBuf` | 清理计数 + Compute 视锥剔除；支持切换 `CpuCullReference` 做确定性数值对照 |
| **`ShadowPass`** | Graphics | `InstanceSSBO`、`IndirectBuf`（或 Direct） | `ShadowDepth`（沿用 P4b 标准深度） | 无 Fragment Shader（深度-only PSO），清深度 1.0，比较 `LESS_OR_EQUAL`，偏置和采样沿用 [P4b](../../openspec/changes/p4b-shadow-free-camera/design.md)，支持动态 `DepthBias`，预留 CSM 多 Layer |
| **`GBufferPass`** | Graphics | `InstanceSSBO`、`MaterialSSBO`、`IndirectBuf` | `Albedo`、`Normal`、`Material`、`EmissiveAo`、`Depth` | Direct / `drawIndexedIndirectCount` 双路径，Reverse-Z `GREATER_OR_EQUAL` |
| **`DeferredLightingPass`** | Graphics / Compute | GBuffer 4 图 + `Depth` + `ShadowDepth` + `LightSSBO` + `IBL` | `HdrColor`（RGBA16F 线性） | PBR + IBL + PCF 阴影；全部纹理索引经 Bindless 统一读取 |
| **`SkyboxPass`** | Graphics | `Depth`、`EnvCubemap` | `HdrColor`（`LoadOp::Load`） | 仅在 Reverse-Z `depth == 0` 背景像素着色；关闭时由 Graph 自动跳过 |
| **`DisplayPass`** | Graphics | `HdrColor`（及可选 DebugView 所需 GBuffer） | `OutputTarget`（Swapchain 或离屏视口） | 曝光 EV + FilmACES ToneMap + sRGB 编码 + DebugView 调试直出 |
| **`OverlayPass`** | Graphics | `OverlayDrawList` + 字体图集 + 离屏视口 `BindlessHandle` | `SwapchainImage` | 编辑器/UI 最终合成，消费纯值 `OverlayDrawList`（不引入 ImGui 头） |
**切片回归重点**

- Graph：同一图像的两个 mip 以不同状态导入下一帧；带 `Load` 的 HDR 保留上一写者；环境图作为采样输入参与屏障与保活；丢弃录制后重新导入仍得到最近提交状态。
- RenderWorld：移动父节点后 CPU/GPU 剔除一致；连续两帧编辑同一材质，验证在途旧像素与新版本；删除中间实例触发交换后检查绘制索引；提交失败时该帧槽仍需补传。
- 阴影：迁移前后固定相机，对照受光区、遮挡区及边界，保持 P4b 的深度、偏置方向和采样结果。

---

## 7. Phase 4 & Phase 5a 切片实施顺序与清退清单

严格采用**纵切绞杀者路线**（先跑通最简单的 `Display` 纵切打通全链路，再逐个效果迁移，每步画面像素与数值回归全绿）：

| 切片 | 内容 | 清退旧代码 | 核心验收用例 |
| --- | --- | --- | --- |
| **P4a：动态 `RenderGraph` 内核** | 落地 `RenderGraphTypes`/`PassContext`（三类窄上下文 + 访问令牌 + `PassPrepareContext`）、`RgResources`/`RgCompiler`（死 Pass 裁剪、Usage 自动反推、Buffer+Image 子资源 Sync2 推导）、`RgExecutor`（`FrameLinearArena` 零堆分配 + 瞬态池同帧复用 + `TransientBindingCache` + 事务回滚） | — | `render-graph-dead-pass-cull`、`render-graph-subresource-sync2-barriers`、`render-graph-cycle-and-uninit-reject`、`render-graph-zero-heap-steady-state`、`render-graph-gpu-exec-and-rollback` |
| **P4b：纵切验证 `DisplayPass` + `OverlayPass`** | 打通 `ViewDesc`/`OverlayData` → `RenderGraph` → 自治 `DisplayPass` / `OverlayPass`（R3 分离 Bindless Shader，默认优先 1.4 Heap、Set 1.3 底层静默回退） | 准备清退旧 `DisplayPass` / `OverlayPass` / `OverlayDraw`（待入口切换） | `render-display-and-overlay-set-heap-parity` |
| **P4c：迁移核心延迟管线 Passes 并清退旧路径** | 依次迁移 `GBufferPass` → `DeferredLightingPass` → `SkyboxPass` → `ShadowPass` → `GpuCullPass` + `CpuCullReference`，新增零 RHI 修改演示 Pass，并切换展示入口清退旧代码 | **彻底删除** `engine/rhi/src/vulkan/passes/`、`rhi/PresentationGraph.h`、`PresentationPasses.cpp` | `render-deferred-pbr-ibl-shadow-pixel-parity`、`render-gpu-vs-cpu-cull-parity`、`render-new-pass-zero-rhi-edit` |
| **P5a：迁出 `RenderWorld` 5 大子池** | 落地 `MeshPool`、`MaterialPool`、`InstanceTable`（SoA + 分帧槽局部脏上传）、`LightPool`、`EnvironmentPool` | **彻底删除** `engine/rhi/src/vulkan/resources/StaticScene*`、`GpuCull.cpp`、`ShadowIndirectBatching.h`、`ViewportResources.*` | `render-world-dirty-slot-partial-upload`、`render-world-multiframe-no-hazard`、`render-world-env-transactional-swap` |

---

## 8. 确认的工程边界与绑定策略

1. **绑定路线（2026-11-29 确认）**：`ar_render` 与新版 Shader 统一消费 R3 分离 Bindless 契约（[bindless_access.glsl](../../shaders/common/bindless_access.glsl) + `shaders/shared/`），默认 `Auto` 优先启用 **Vulkan 1.4 `VK_EXT_descriptor_heap`**，`Set 1.3` 保留在 `BindingSystem` 内部作为跨设备自动回退与四配置对照基线，上层零后端分支。
2. **稳态分配预算**：针对已预热的固定场景，单独统计建图、编译期间实际堆分配次数与 arena 峰值（含 Arena 托管回调）。首次增长和视口重建单列；稳态零堆分配通过专项测试量化验证。
3. **分帧上传**：实例与材质按各帧槽的版本补齐；验收比较实际脏字节与全场景大小，并验证提交失败后重试和两帧可见性。
4. **死 Pass 裁剪默认开启**：未连到任何 `SideEffect` 或带导出终态资源（Swapchain / 离屏视口 / 显式 Readback）的 Pass 默认裁剪，支持导出每帧编译后存活/裁剪拓扑摘要用于诊断。
