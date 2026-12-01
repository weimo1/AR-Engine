# R4 任务清单

- [x] T74 P4a：动态 `RenderGraph` 内核、三类窄上下文门面、`PassPrepareContext` 与事务执行器（`render-graph-dead-pass-cull`、`render-graph-subresource-sync2-barriers`、`render-graph-cycle-and-uninit-reject`、`render-graph-zero-heap-steady-state`、`render-graph-gpu-exec-and-rollback`、`public-headers`）
- [x] T75 P4b：纵切验证 `ViewDesc`/`OverlayData` + 自治 `DisplayPass` 与 `OverlayPass`（`render-display-and-overlay-set-heap-parity`）
- [x] T76 P4c-1：核心延迟管线 Passes 自治实现与零 RHI 修改扩展验证（`render-deferred-pbr-ibl-shadow-pixel-parity`、`render-gpu-vs-cpu-cull-parity`、`render-new-pass-zero-rhi-edit`）
- [x] T77 P4c-2：产品入口切换至新 `render::Renderer` 与彻底清退 `engine/rhi/src/vulkan/passes/`（全量双配置零警告门禁与 DSH 独立评审 `PASS`）
