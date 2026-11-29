# R2 技术设计：`ar_rhi` 六层 Vulkan 1.3/1.4 硬件底座

本设计承接 [02-rhi六层架构.md](../../../docs/架构重塑/02-rhi六层架构.md)、[00-引擎抽象与封装规范.md](../../../docs/架构重塑/00-引擎抽象与封装规范.md) 与 [03-shader与PSO管理.md](../../../docs/架构重塑/03-shader与PSO管理.md) 的接口边界，冻结 Phase 2 五个切片（T64–T68 / P2a–P2e）的绞杀者共存策略、文件拆分、所有权与线程契约。

---

## 1. 绞杀者共存策略（零破坏既有 125 项回归）

1. **既有遗留接口隔离**：
   - `RhiSession.h` 中仅由旧 `RhiSession` 与 `engine/rhi/src/vulkan/*` 私有代码使用的旧 16B `BufferHandle`/`ImageHandle`/`ImageViewHandle` 与旧简版 `BufferDesc`/`ImageDesc` 机械改名为 `LegacyBufferHandle`/`LegacyImageHandle`/`LegacyImageViewHandle`/`LegacyBufferDesc`/`LegacyImageDesc`（留在 `RhiSession.h` 内，`test_rhi_session.cpp` 使用花括号初始化与 `auto`，零测试代码修改），由此释放规范路径 `rhi/Handles.h`、`rhi/Buffer.h`、`rhi/Image.h` 供新一代 8B `core::Handle<Tag>` 底座直接使用。
   - 既有 `rhi/FrameTimings.h`（被 `RuntimeSession` / `BenchmarkRun` / `EditorShell` 引用）保持原样不动；新动态计时类型定义于 `rhi/GpuTimings.h`（`GpuPassTiming` + `GpuTimingFrame`），待 Phase 5 清退旧 `RhiSession` 后再收口命名。
   - `DescriptorHeapLimits`、`PresentMode`、`DeviceSelection`、`CloseResult`、`makeApiVersion` 迁入共享公开头 `rhi/Capabilities.h` / `rhi/Types.h` 并由 `RhiSession.h` 继续包含，保持 100% 源码兼容。
2. **每设备独立函数表与 VMA 实例**：
   - `VulkanLoader` 显式持有加载的 OS 模块句柄（`vulkan-1.dll` 或 `ExplicitLoaderPath` 夹具 DLL）与实例级函数表；`VulkanDevice` 持有独立的 `VolkDeviceTable`（`volkLoadDeviceTable`）与显式传入函数指针的 `VmaAllocator`，不依赖进程全局 `volk` 设备表，支持同进程串行或并行构造多台 `rhi::Device`（例如 1.3 Set 与 1.4 Heap 同用例对照），且不与遗留 `RhiSession` 互相污染。

---

## 2. 六层架构与模块/类边界

```mermaid
flowchart TD
    DEV["rhi::Device (薄组合根)"]
    DEV --> Q["QueueScheduler & FrameClock & RetireQueue"]
    DEV --> BS["BufferStore / ImageStore (+ViewCache, TrackedState) / SamplerLibrary"]
    DEV --> TP["TransientBufferPool / TransientImagePool / SpanAllocator"]
    DEV --> UP["FrameStagingRing / AsyncUploader / ReadbackChannel"]
    DEV --> BD["BindingSystem (1.3 SetBindingBackend | 1.4 DescriptorHeapBackend)"]
    DEV --> PL["ShaderLibrary / PipelineCache (Phase 2 最小入口, Phase 3 扩展)"]
    DEV --> EX["CommandContext (+RAII 守卫) / Swapchain / GpuTimestampPool"]
```

### 公开头文件清单（全部位于 `engine/rhi/include/rhi/`，零 `Vk*`/`Vma*`/Win32/GLFW/ImGui 泄漏）

| 切片 | 公开头 | 核心契约 |
| --- | --- | --- |
| P2a | `Handles.h`, `Types.h`, `Capabilities.h`, `Queue.h`, `Device.h` | 8B `core::Handle<Tag>`、`Format`/`Usage`/`Stage`/`Access`/`Layout`/Barrier、不可变 `DeviceCaps`、`QueueType`/`QueueId`/`SyncPoint`/`SyncPointSet`/`FrameClock`/`QueueScheduler`/`RetireQueue`、薄 `Device` |
| P2b | `Buffer.h`, `Image.h`, `Sampler.h` | 完整 `BufferDesc`/`BufferStore`、多 mip/layer/cube `ImageDesc`/`ImageViewDesc`/`SubresourceRange`/`SubresourceState`/`ImageStateDelta`/`ImageStore`（含 `ViewCache`）、`SamplerDesc`/`SamplerPreset`(8)/`SamplerLibrary` |
| P2c | `BufferPool.h`, `ImagePool.h`, `SpanAllocator.h`, `Uploader.h`, `Readback.h` | 瞬态池（Hash64 分桶 + 8 帧 TTL）、合并区间分配器、`FrameStagingRing`（默认 32 MiB）、`AsyncUploader`（16 MiB `StaticRing` + `DynamicStaging`）、`ReadbackChannel` |
| P2d | `Binding.h` | `BindlessKind`（`SampledImage`/`StorageImage`/`UniformBuffer`/`StorageBuffer`/`Sampler`）、`BindlessHandle`、`BindingInfo`、`BindingSystem` |
| P2e | `Shader.h`, `Pipeline.h`, `CommandContext.h`, `Swapchain.h`, `GpuTimings.h` | 最小 SPIR-V `ShaderLibrary`/`PipelineCache`（Phase 3 直接扩展，无 throwaway）、薄 `CommandContext` + `ScopedRendering`/`ScopedGpuPass`/`ScopedDebugLabel`、纯 WSI `Swapchain`、`GpuPassTiming`/`GpuTimingFrame` |

---

## 3. 核心机制与所有权/线程契约

### 3.1 多队列 `QueueScheduler`、`SyncPointSet` 与 `RetireQueue`
- **物理队列映射**：逻辑队列枚举 `QueueType::{Graphics, AsyncCompute, AsyncTransfer}` 映射到唯一 `PhysicalQueueId`（`0..2`）。若硬件不存在独立计算或传输队列族，则透明映射到 Graphics 的 `PhysicalQueueId` 并复用同一 `VkQueue`、同一 Timeline Semaphore 与同一单调递增序列号（`submit()` 内对同一物理队列串行提交，不产生虚假并发竞争）。
- **`SyncPoint` 与 `SyncPointSet`**：
  - `SyncPoint{ PhysicalQueueId queueId, std::uint64_t value }`。
  - `SyncPointSet` 为定长内联数组（最多 3 条物理队列，按 `queueId` 记录最大使用值），零堆分配合并单次资源跨队列使用点。
- **录制借用与延迟退役协议**：
  - 内部资源记录维护 `recordingBorrowCount`、`retired` 标记与 `lastUsed: SyncPointSet`。
  - 对外 `destroyXxx(handle)` 立即从 `SlotPool` 失效 CPU 句柄（后续借用全部拒绝），将底层记录置 `retired = true` 并入 `RetireQueue`。
  - 命令录制引用资源（含通过 `BindingSystem` 间接引用的槽位版本及其底层资源）时调用 `pinForRecording()` 增加借用计数；`submit()` 成功时将录制集合中的所有借用一次性转换为目标物理队列的 `SyncPoint` 并递减借用计数；`discard()` 或提交失败时直接递减借用计数不写入完成点。
  - `RetireQueue::reclaim(completedValues)` 仅回收同时满足 `recordingBorrowCount == 0` 且对 `lastUsed` 中每条物理队列 `completedValues[q] >= lastUsed[q]` 的记录，并严格按依赖逆序销毁：`BindlessSlot` → `ImageView` → `Image` / `Buffer` → `Sampler` → `Pipeline` → `ShaderModule`。

### 3.2 持久 `Image` 子资源状态追踪（仅 `submit()` 成功后发布）
- `ImageStore` 为每张持久图像按 `(aspectMask, mipLevel, arrayLayer)` 维护 `SubresourceState{ ImageLayout layout, PipelineStage stage, AccessFlags access, std::uint32_t queueFamilyIndex, SyncPoint lastUse }`（默认全子资源初始化为 `Undefined` / `None` / `None` / Graphics 族）。
- 录制期间 `CommandContext` 仅在本次命令记录内累积 `ImageStateDelta`（不修改 `ImageStore` 权威状态）；仅当 `QueueScheduler::submit()` 返回 `VK_SUCCESS` 后，由设备原子应用该批 `ImageStateDelta` 至 `ImageStore`；放弃录制或提交失败直接丢弃差量。

### 3.3 1.3 Set 与 1.4 Heap 共享 SPIR-V 契约（沿用 P5）
- 同一份 GLSL/SPIR-V 声明标准逻辑 set/binding（例如 Set 0：`binding 0` `sampledImage[]`、`binding 1` `storageImage[]`、`binding 2` `storageBuffer[]`、`binding 3` `uniformBuffer` 逐帧 UBO、`binding 4` `sampler[]`）。
- **1.3 `SetBindingBackend`**：创建单一全局 Bindless `VkDescriptorSetLayout`（配合 `descriptorIndexing` / `PARTIALLY_BOUND` / `UPDATE_AFTER_BIND` 或安全的动态逐帧 UBO 偏移）并维护兼容 `VkPipelineLayout`；`bindGlobalResources()` 绑定全局描述符集，逐帧 UBO 通过动态偏移或 UBO 槽索引选择。
- **1.4 `DescriptorHeapBackend`**：分配对齐的 VMA Resource Heap（含 SampledImage、StorageImage、StorageBuffer、UniformBuffer 区域与驱动保留区）与 Sampler Heap（含 Sampler 区域与驱动保留区），所有槽位动态从 `SlotPool` 分配，**零硬编码业务偏移**；管线创建期挂接 `VkShaderDescriptorSetAndBindingMappingInfoEXT` 将同一 SPIR-V 逻辑 set/binding 映射到对应堆区域与步长，逐帧 UBO 按当前槽偏移映射并由 `vkCmdPushDataEXT` 传递 Push 数据。

### 3.4 线程访问契约表

| 组件 | 归属与并发规则 |
| --- | --- |
| `Device` / `FrameClock` / `RetireQueue` / `BufferStore` / `ImageStore` / `SamplerLibrary` / `Transient*Pool` / `FrameStagingRing` / `BindingSystem` / `Swapchain` | 主线程（设备归属线程）独占，Debug 启用 `core::ThreadOwnerGuard` 守卫 |
| `QueueScheduler::submit()` / `completedValue()` | 内部按物理队列加轻量互斥锁，支持主线程 Graphics 提交与 `AsyncUploader` 后台线程 Transfer 提交安全并发（单队列回退时自动互斥串行） |
| `AsyncUploader::enqueue*()` | 线程安全（内部互斥保护请求队列与暂存池），可从任意 `JobSystem` Background 线程并发入队；`flush()` / `poll()` 支持跨线程调用 |
| `CommandContext` | 单命令录制上下文单线程独占；每帧/每队列独立 `VkCommandPool`，不同上下文可独立录制 |
| `SpanAllocator` | 纯 CPU 非线程安全容器，由调用方负责同步 |

---

## 4. 切片验收映射

| 切片 | 任务 | 验收用例 | 环境标签 |
| --- | --- | --- | --- |
| P2a | T64 | `core-handle-and-memory`（补 C-21）、`rhi-device-caps-immutable`、`rhi-queue-timeline-sync-point`、`rhi-retire-queue-deferred-reclaim` | 前两项 `gpu`（含 Sync Validation），`rhi-retire-queue-deferred-reclaim` 纯 CPU |
| P2b | T65 | `rhi-resource-multimip-and-view-cache`、`rhi-sampler-presets-dedup`、`rhi-image-destroy-cascade-views` | 全部 `gpu` + `VK_VALIDATION_VALIDATE_SYNC=1` |
| P2c | T66 | `rhi-transient-pool-reuse-and-ttl`、`rhi-staging-ring-wrap`、`rhi-async-uploader-cross-queue-sync`、`rhi-span-allocator-coalesce`、`rhi-readback-async-poll` | `rhi-span-allocator-coalesce` 纯 CPU，其余 4 项 `gpu` + `VK_VALIDATION_VALIDATE_SYNC=1` |
| P2d | T67 | `rhi-binding-set-and-heap-parity`、`rhi-binding-slot-retire-no-hazard` | 全部 `gpu` + `VK_VALIDATION_VALIDATE_SYNC=1` |
| P2e | T68 | `rhi-cmd-offscreen-compute-and-graphics`、`rhi-gpu-timings-dynamic-passes`、`rhi-swapchain-resize-no-leak` + 新增公开头探针 | 全部 `gpu` + `VK_VALIDATION_VALIDATE_SYNC=1` |
