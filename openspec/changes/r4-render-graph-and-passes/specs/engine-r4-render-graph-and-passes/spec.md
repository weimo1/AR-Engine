<!-- Generated from proposal.md; source-sha256: f9e197087904617053f4b233eaa1c445b670c7f2b8fdc30123b6edc7a542350e. Do not edit. -->

## Purpose

落地零堆分配动态 `RenderGraph`（两层强类型句柄/访问令牌、三类窄录制上下文、子资源 Sync2 状态机、死 Pass 裁剪、瞬态用途自动反推与事务提交回滚），并将全部核心渲染效果 Pass 以统一分离 Bindless 契约（默认优先 Vulkan 1.4 `VK_EXT_descriptor_heap`、`Set 1.3` 底层自动回退）迁回 `ar_render`，实现“已有硬件原语覆盖的效果零修改 `ar_rhi`”并彻底清退旧 `engine/rhi/src/vulkan/passes/`。

## ADDED Requirements

### Requirement: 零堆分配动态 RenderGraph、访问令牌防呆与三类窄录制上下文

`ar_render` SHALL 提供运行在 `core::FrameLinearArena` 上的动态 `RenderGraph`，使用 8B SSA 资源句柄表达跨 Pass 依赖、Pass 局部访问令牌绑定 Setup 声明与 Record 解析，并提供 `Raster`/`Compute`/`Transfer` 三类窄上下文（屏蔽完整 `CommandContext` 并由 Graph 自动管理 `ScopedRendering`/`ScopedDebugLabel`/`ScopedGpuPass`）；预热稳态帧建图与编译 SHALL 达到零堆分配。

#### Scenario: 非法声明/跨 Pass 令牌拦截与稳态零堆分配验收
- **WHEN** 运行 `render-graph-cycle-and-uninit-reject` 与 `render-graph-zero-heap-steady-state`
- **THEN** 未初始化读、子资源读写冲突、跨帧过期句柄、跨 Pass 非法令牌与依赖环均返回结构化 `core::Error`，预热稳态构图与编译期间实际堆分配次数为 0

### Requirement: 反向可达性死 Pass 裁剪、瞬态用途反推与子资源级 Sync2 编译器

`ar_render::RenderGraph` 编译器 SHALL 从 `SideEffect` Pass 与带导出终态资源反向裁剪无消费者分支（`LoadOp::Load` 与 `ReadWrite` 保留前驱写者），依据存活访问自动反推瞬态 `ImageUsage`/`BufferUsage`，并维护 `(aspect, mip, layer)` 与缓冲状态机生成精确合批的 Sync2 屏障与帧尾过渡屏障。

#### Scenario: 死 Pass 裁剪、Usage 反推与子资源 Sync2 屏障验收
- **WHEN** 运行 `render-graph-dead-pass-cull` 与 `render-graph-subresource-sync2-barriers`
- **THEN** 调试视图与死分支按预期裁剪、瞬态用途精确反推、多 mip/layer 异态导入与 RAW/WAR/WAW/`discardContents` 屏障正确合批且连续只读无冗余屏障

### Requirement: 事务式 RenderGraph GPU 执行器、瞬态视图槽缓存与失败零污染回滚

`ar_render::RenderGraph` 执行器 SHALL 对接 `rhi::TransientImagePool`/`TransientBufferPool` 按生命周期区间借还物理资源（同帧复用时插入覆盖前驱访问的同步屏障），通过 `TransientBindingCache` 按 `(ImageViewHandle, BindlessKind)` 复用 Bindless 槽位，并在提交成功时以 `SyncPoint` 归还借用与发布外部图像终态；录制中止或提交失败时 SHALL 通过 `CommandContext::discard()` 丢弃未提交状态差量并立即归还全部瞬态借用。

#### Scenario: 真机多 Pass 执行、瞬态复用与回滚零污染验收
- **WHEN** 运行 `render-graph-gpu-exec-and-rollback`
- **THEN** Compute → Raster → Transfer Readback 多 Pass 链路在默认 Heap 1.4 与 Set 1.3 下产出正确回读结果，同帧复用与跨帧稳态复用零 Sync Validation 错误与槽位泄漏，录制放弃或提交失败后外部导入图像保持原提交状态且瞬态池活动借用归零

### Requirement: 自治效果 Pass 纵切迁移、双后端等价与零 RHI 修改扩展性

`ar_render` SHALL 通过 `PassPrepareContext`、`ViewDesc`、`OverlayData` 与动态 `RenderGraph` 实现 `DisplayPass`、`OverlayPass`、`GpuCullPass`（含 `CpuCullReference`）、`ShadowPass`、`GBufferPass`、`DeferredLightingPass` 与 `SkyboxPass` 的声明与录制内聚，全部消费 R3 分离 Bindless 契约（默认优先 Heap 1.4、Set 1.3 底层自动回退，上层零后端分支与零 `Vk*` 头），允许仅改动 `ar_render` 与 Shader 新增多级 Mip 效果 Pass，并在入口切换后彻底清退 `engine/rhi/src/vulkan/passes/` 与旧 `PresentationGraph`。

#### Scenario: Display/Overlay 纵切、延迟 PBR/IBL/Shadow 像素等价、CPU/GPU 剔除对照与零 RHI 修改扩展验收
- **WHEN** 运行 `render-display-and-overlay-set-heap-parity`、`render-deferred-pbr-ibl-shadow-pixel-parity`、`render-gpu-vs-cpu-cull-parity`、`render-new-pass-zero-rhi-edit` 与全量双配置门禁
- **THEN** 新版 `ar_render` 管线在 Heap 1.4 与 Set 1.3 下像素与可见集完全一致，Debug Validation 与 Sync Validation 零错误，新增多级 Mip 演示 Pass 不修改 `ar_rhi`，旧 `engine/rhi/src/vulkan/passes/` 清退后全量双配置零警告全绿
