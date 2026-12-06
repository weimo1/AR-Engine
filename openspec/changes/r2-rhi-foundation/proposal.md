# R2：全引擎架构重塑 Phase 2 — `ar_rhi` 六层 Vulkan 1.3/1.4 硬件底座

依据 [全引擎架构重塑总方案](../../../docs/archive/2026-12-05/路线规划/全引擎架构重塑总方案.md)、[00 抽象与封装规范](../../../docs/架构重塑/00-引擎抽象与封装规范.md) 与 [02 rhi 六层架构](../../../docs/架构重塑/02-rhi六层架构.md)，本变更作为全引擎架构重塑的第 2 阶段，在 `93ba4df`（R1 冻结基线）之上按绞杀者模式并行构建彻底去业务化的 6 层 Vulkan 1.3/1.4 原生 RHI 底座，保留既有 `RhiSession` 与全部 125 项回归零破坏。

## 范围与交付切片

1. **T64 · P2a：`Device`、`DeviceCaps`、`QueueScheduler`、`FrameClock` 与跨队列 `RetireQueue`（含 R1 评审约束 C-21 收口）**
   - 收口 R1 评审约束 C-21：修正 `core::SlotPool::clear()` 与 `core::DenseSlotMap::clear()` 推进池盐基准，确保清表后旧句柄绝不误命中新对象，并在 `core-handle-and-memory` 补测。
   - 新增 `rhi/Handles.h`（全套 8B `core::Handle<Tag>` GPU 句柄）、`rhi/Types.h`（Format/Usage/Stage/Access/Layout/Barrier 值结构与位掩码）、扩展 `rhi/Capabilities.h`（`BindingBackend`、`DescriptorHeapLimits`、`DeviceCaps`）、`rhi/Queue.h`（`QueueType`、`QueueId`、`SyncPoint`、`SyncPointSet`、`FrameClock`、`QueueScheduler`、`RetireQueue` 接口）与极薄组合根 `rhi/Device.h`。
   - 私有实现按一职责一文件落地 `engine/rhi/src/vulkan/core/{VulkanLoader,VulkanDevice,QueueScheduler,RetireQueue,Device}.*`：逻辑上暴露 `Graphics`/`AsyncCompute`/`AsyncTransfer` 队列与单队列透明回退；`RetireQueue` 实现“外部销毁立即失效、录制中借用保活、提交转 `SyncPointSet`、放弃录制立即释放、按依赖逆序回收”。
2. **T65 · P2b：`ResourceStore`（`BufferStore`/`ImageStore`/`ViewCache`/`TrackedResourceState`）与 `SamplerLibrary`**
   - 将既有 `RhiSession` 内部遗留缓冲/图像类型机械改名为 `Legacy*`（不改外部调用与现有测试），释放规范头 `rhi/Buffer.h`、`rhi/Image.h` 与新增 `rhi/Sampler.h`。
   - 落地多 mip/layer/cube/depth/HDR 持久资源与 VMA 管理、HostVisible 持久映射与显式范围 `flush`、从属 `ViewCache`（按子资源范围缓存且父 `ImageHandle` 销毁时自动级联退役）、按 `(aspect, mip, layer)` 跟踪持久图像状态且仅在 `submit()` 成功后发布差量、`SamplerLibrary` 哈希去重与 8 个开箱 `SamplerPreset`。
3. **T66 · P2c：`TransientPool`、`SpanAllocator`、双轨上传（`FrameStagingRing` + `AsyncUploader`）与 `ReadbackChannel`**
   - 新增 `rhi/BufferPool.h`、`rhi/ImagePool.h`、`rhi/SpanAllocator.h`、`rhi/Uploader.h`、`rhi/Readback.h` 及私有实现。
   - 落地规范化 `Hash64` 分桶复用 + `allowSameFrameReuse` + 8 帧 TTL 自动退役；Coalescing Free-List `SpanAllocator`；默认 32 MiB 持久映射 `FrameStagingRing` 按 `FrameClock` 回卷；支持多线程安全入队的双轨 `AsyncUploader`（16 MiB `StaticRing` + 超大单笔 `DynamicStaging`，独立 `AsyncTransfer` 队列 DMA 或无缝回退主队列，含跨队列族所有权转移与 `SyncPoint` 返回）；非阻塞 `ReadbackChannel` 异步轮询与等待。
4. **T67 · P2d：统一 `BindingSystem`（动态 Bindless 槽池 + 1.3 Set / 1.4 Heap 同构）**
   - 新增 `rhi/Binding.h` 与私有 `BindingSystem`、`SetBindingBackend`、`DescriptorHeapBackend`，彻底清除业务槽位硬编码偏移。
   - 严格遵循 [P5 场景绑定契约](../p5-descriptor-heap-scene/proposal.md)：同一份 SPIR-V 复用在 1.3 Set 与 1.4 Heap 两条路径（含逐帧 UBO 显式选槽、SampledImage/StorageImage/UniformBuffer/StorageBuffer/Sampler 动态槽池），槽 `0` 固定写入默认占位资源，注销槽位受录制借用与跨队列 `SyncPointSet` 保护并在到期后恢复默认映射再复用。
5. **T68 · P2e：薄 `CommandContext`（+ RAII 守卫）、纯 WSI `Swapchain`、泛化 `GpuTimings` 与离屏冒烟**
   - 新增 `rhi/CommandContext.h`（Sync2 屏障、Dynamic Rendering、`ScopedRendering`、`ScopedGpuPass`、`ScopedDebugLabel`、轻量状态去重、`dispatchThreads`、拷贝/Blit/`generateMipmaps`）、`rhi/Swapchain.h`（纯 WSI + Present Fence）、`rhi/GpuTimings.h`（动态 Pass 命名计时，无硬编码 Pass 字段），以及供 Phase 2 独立冒烟与 Phase 3 演进的前向兼容最小 `rhi/Shader.h` / `rhi/Pipeline.h` 入口。

## 明确非目标

- 不在本变更删除或改写既有 `RhiSession` / `Presentation` / `StaticScene*` / `passes/*` 业务行为（保留全部既有 125 项 CTest 100% 通过）。
- 不在 `engine/rhi/include/rhi/` 公开头暴露任何 `Vk*`、`volk`、`Vma*`、Win32、GLFW、EnTT 或 ImGui 类型；不引入 Scene/Camera/Material/PBR/GBuffer/Shadow/Skybox/Overlay 等渲染业务概念。
- 不在本变更落地完整 `shaders/shared/` DTO、离线 `SPIRV-Reflect` 工具、`shader_manifest.json`、磁盘 `DriverPipelineCache` 或热重载（留待 Phase 3）。

<!-- AR:CONTRACT capability=engine-r2-rhi-foundation -->
## Purpose

在 `ar_rhi` 中以绞杀者模式构建彻底去业务化的 6 层 Vulkan 1.3/1.4 原生硬件底座（`Device`/`DeviceCaps`、多队列 Timeline `QueueScheduler`/`FrameClock`/跨队列 `RetireQueue`、`ResourceStore`/`ViewCache`/`SamplerPresets`、瞬态池/双轨上传/`SpanAllocator`/`ReadbackChannel`、1.3 Set 与 1.4 Heap 共享 SPIR-V 的动态 `BindingSystem`、薄 `CommandContext` + RAII 守卫 + 纯 WSI `Swapchain` + 动态命名 `GpuTimings`），并在接入前收口 R1 `SlotPool::clear()` 防 ABA 约束（C-21），为 Phase 3 Shader/PSO 与 Phase 4 动态 `RenderGraph` 提供完整硬件抽象。

## ADDED Requirements

### Requirement: Device、不可变 DeviceCaps、多队列 Timeline 与跨队列安全 RetireQueue

`ar_rhi` SHALL 提供独立于既有 `RhiSession` 的极薄组合根 `rhi::Device`、一次性物化的不可变 `DeviceCaps`（含 `BindingBackend`、队列拓扑与 1.4 `DescriptorHeapLimits`）、逻辑 `Graphics`/`AsyncCompute`/`AsyncTransfer` 队列调度器 `QueueScheduler`（无独立计算/传输族时透明回退主队列并共享实际提交序列）、`FrameClock` 在途窗口节流，以及统一跨队列 `RetireQueue`（外部销毁立即失效句柄，录制期间借用固定内部记录，提交成功将借用转为 `SyncPointSet`，放弃录制立即释放借用，仅当录制借用归零且所有相关队列均达到各自完成值时按依赖逆序销毁）；`ar_core` SHALL 在 `SlotPool::clear()` / `DenseSlotMap::clear()` 时推进池盐基准防止清表后旧句柄 ABA 误命中。

#### Scenario: 不可变能力表、多队列时间线同步与跨队列/录制期延迟退役验收
- **WHEN** 运行 `core-handle-and-memory`（清表后旧句柄拒绝）、`rhi-device-caps-immutable`（1.3 Set 与 1.4 Heap 真机及负向夹具校验与确定性关闭）、`rhi-queue-timeline-sync-point`（跨队列 Timeline 提交、等待与单队列透明回退、`FrameClock` 窗口节流）与 `rhi-retire-queue-deferred-reclaim`（销毁发生在录制与提交之间分别提交与丢弃两条路径，以及图形已完成但传输仍在途时图像与绑定槽持续保活）
- **THEN** 全部能力断言、时间线单调推进、录制保活与弃录释放、跨队列未完成前零提前回收及依赖逆序释放均严格通过，Debug Validation 与 Sync Validation 零错误

### Requirement: 多子资源 ResourceStore、从属 ViewCache、SamplerPresets 与提交后状态发布

`ar_rhi` SHALL 提供 8 字节强类型句柄驱动的 `BufferStore`、`ImageStore` 与 `SamplerLibrary`：支持完整多 mip/layer/cube/depth/HDR 格式与用途标志、HostVisible 持久映射与范围 `flush`、`Image` 从属 `ViewCache`（按子资源范围哈希复用且父 `ImageHandle` 销毁时自动级联退役全部从属视图与关联绑定槽）、按 `(aspect, mip, layer)` 跟踪持久图像已提交状态（仅在 `submit()` 成功后发布差量，放弃录制或提交失败不污染已提交状态），以及按描述符 `Hash64` 去重的 `SamplerLibrary` 与 8 个内置 `SamplerPreset`。

#### Scenario: 多 mip/layer 资源、ViewCache 级联退役与采样器预设去重验收
- **WHEN** 运行 `rhi-resource-multimip-and-view-cache`、`rhi-sampler-presets-dedup` 与 `rhi-image-destroy-cascade-views`
- **THEN** 多 mip/layer/cube/depth 图像与多用途缓冲创建/读写正确，从属视图复用与父销毁级联退役完整，未提交子资源状态差量丢弃且提交成功后准确更新，8 个采样器预设有效且同描述符去重，Debug Validation 与 Sync Validation 零错误

### Requirement: 瞬态池、区间分配器、双轨上传与非阻塞异步读回

`ar_rhi` SHALL 提供 `TransientBufferPool` 与 `TransientImagePool`（规范化 `Hash64` 分桶复用、`allowSameFrameReuse` 区分 GPU-Only 与 HostVisible、8 帧 TTL 自动推入 `RetireQueue`）、纯 CPU `SpanAllocator`（对齐分配与左右邻合并释放）、持久映射按 `FrameClock` 回卷的 `FrameStagingRing`、支持多线程安全入队的双轨 `AsyncUploader`（常驻 `StaticRing` + 超大单笔 `DynamicStaging`，支持跨队列族所有权转移与 `SyncPoint` 同步），以及非阻塞轮询与等待的 `ReadbackChannel`。

#### Scenario: 瞬态池 TTL、StagingRing 回卷、跨队列异步上传、区间合并与异步读回验收
- **WHEN** 运行 `rhi-transient-pool-reuse-and-ttl`、`rhi-staging-ring-wrap`、`rhi-async-uploader-cross-queue-sync`、`rhi-span-allocator-coalesce` 与 `rhi-readback-async-poll`
- **THEN** 瞬态资源按约定复用并在超时后回收，StagingRing 跨多帧安全回卷，跨队列异步上传（含小块与超大动态暂存）与图形队列等待读回逐字节一致，`SpanAllocator` 合并无碎片残留，`ReadbackChannel` 异步轮询与数据一致，Debug Validation 与 Sync Validation 零错误

### Requirement: 1.3 Set 与 1.4 Heap 共享 SPIR-V 的统一动态 BindingSystem

`ar_rhi` SHALL 提供无硬编码业务槽位偏移的通用动态 `BindingSystem`，向上统一暴露 `BindlessKind`（`SampledImage`、`StorageImage`、`UniformBuffer`、`StorageBuffer`、`Sampler`）、8 字节 `BindlessHandle` 与 `BindingInfo`，在启动时预置槽 `0` 默认占位资源；底层严格遵循 P5 契约，以同一份 SPIR-V 着色器分别驱动 Vulkan 1.3 `SetBindingBackend` 与 Vulkan 1.4 `DescriptorHeapBackend`（含逐帧 UBO 显式选槽与限制校验），注销槽位遵守与资源一致的录制保活及跨队列 `SyncPointSet` 延迟退役协议。

#### Scenario: 1.3 Set 与 1.4 Heap 同 SPIR-V 等价与在途槽位退役无竞争验收
- **WHEN** 运行 `rhi-binding-set-and-heap-parity`（同一份 SPIR-V 分别在 1.3 Set 与 1.4 Heap 设备上采样纹理/Storage/SSBO/逐帧 UBO/Sampler 与槽 0 默认回退）与 `rhi-binding-slot-retire-no-hazard`（在途录制与提交期间注销槽位，核对立即拒绝新借用、完成前保活、完成后重置默认并安全复用）
- **THEN** 1.3 Set 与 1.4 Heap 输出逐字节一致，在途槽位及底层图像/缓冲无提前覆写或销毁，Debug Validation 与 Sync Validation 零错误

### Requirement: 薄 CommandContext、RAII 守卫、纯 WSI Swapchain 与动态命名 GpuTimings

`ar_rhi` SHALL 提供薄命令录制器 `CommandContext`（Sync2 屏障、Dynamic Rendering、状态去重、绘制/间接绘制/`dispatchThreads`/拷贝/Blit/`generateMipmaps`）与不可复制 RAII 守卫（`ScopedRendering`、`ScopedGpuPass`、`ScopedDebugLabel`），提供仅负责 WSI 与 Present Fence 同步的纯 `Swapchain`，并提供不硬编码任何 Pass 字段的动态命名 `GpuPassTiming`/`GpuTimingFrame`；全套新公开头 SHALL 零泄漏 `Vk*`/`Vma*`/Win32/GLFW/EnTT/ImGui 类型且保留全部既有 125 项回归通过。

#### Scenario: 离屏计算+图形冒烟、动态命名 GPU 计时与 Swapchain 缩放无泄漏验收
- **WHEN** 运行 `rhi-cmd-offscreen-compute-and-graphics`（脱离 `ar_scene`/`ar_render` 在 1.3 Set 与 1.4 Heap 上执行 Compute → Sync2 屏障 → Graphics Dynamic Rendering → Blit/Mipmap → Readback）、`rhi-gpu-timings-dynamic-passes`（动态命名多个自定义 Pass 并收获耗时）与 `rhi-swapchain-resize-no-leak`（多次缩放、最小化恢复与 Present Fence 清理），并编译全部新增公开头探针
- **THEN** 离屏双路径像素/数值一致，动态 Pass 计时准确反映 `NameId` 与耗时，Swapchain 缩放与关闭零残留，全部公开头探针与既有 125 项回归全绿，Debug Validation 与 Sync Validation 零错误
<!-- /AR:CONTRACT -->
