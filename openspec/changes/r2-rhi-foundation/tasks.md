# R2 任务清单

- [x] T64 P2a：收口 C-21（`SlotPool::clear` 防 ABA）并落地 `Device`、不可变 `DeviceCaps`、多队列 `QueueScheduler`/`FrameClock` 与跨队列 `RetireQueue`（`rhi-device-caps-immutable`、`rhi-queue-timeline-sync-point`、`rhi-retire-queue-deferred-reclaim`）
- [x] T65 P2b：落地 `BufferStore`、`ImageStore`（多 mip/layer + 从属 `ViewCache` + 提交后子资源状态发布）与 `SamplerLibrary`（8 个 `SamplerPreset` 去重）（`rhi-resource-multimip-and-view-cache`、`rhi-sampler-presets-dedup`、`rhi-image-destroy-cascade-views`）
- [x] T66 P2c：落地 `TransientBufferPool`/`TransientImagePool`（8 帧 TTL）、`SpanAllocator`、`FrameStagingRing`、双轨 `AsyncUploader` 与非阻塞 `ReadbackChannel`（`rhi-transient-pool-reuse-and-ttl`、`rhi-staging-ring-wrap`、`rhi-async-uploader-cross-queue-sync`、`rhi-span-allocator-coalesce`、`rhi-readback-async-poll`）
- [x] T67 P2d：落地统一 `BindingSystem`（动态 Bindless 槽池 + 槽 0 默认兜底 + 延迟退役，1.3 Set 与 1.4 Heap 共享 SPIR-V 同构）（`rhi-binding-set-and-heap-parity`、`rhi-binding-slot-retire-no-hazard`）
- [x] T68 P2e：落地薄 `CommandContext`（+ RAII 守卫）、纯 WSI `Swapchain`、动态命名 `GpuTimings` 与离屏计算+图形双路径冒烟（`rhi-cmd-offscreen-compute-and-graphics`、`rhi-gpu-timings-dynamic-passes`、`rhi-swapchain-resize-no-leak`）
