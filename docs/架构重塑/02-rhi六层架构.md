# 02 — `ar_rhi` 模块重构：彻底去业务化的 6 层 Vulkan 1.3/1.4 原生底座

版本：v1.2（补齐一职责一文件拆分与独立子管理器目录树，杜绝 `Device` 退化为上帝类） · 更新：2026-11-28 · 上位总纲：[全引擎架构重塑总方案](../archive/2026-12-05/路线规划/全引擎架构重塑总方案.md) · 依赖基础：[01-core与内存并发](01-core与内存并发.md)

本文是全引擎架构重塑的第 2 份分模块详细设计，面向 [engine/rhi](../../engine/rhi/CMakeLists.txt) 进行结构级瘦身与底座重塑。核心目标是：**把一切渲染算法、场景数据结构、硬编码 Pass 逻辑与 UI 概念彻底清出 `ar_rhi`**，打造一套 Vulkan 1.3/1.4 原生、底层封装完备易用、无虚接口/裸 `Vk*` 泄漏、对上层完全透明的双绑定（Set / Heap）硬件抽象层。

---

开发者从 [RHI 封装与 Pass 开发接口](RHI封装与Pass开发接口.md) 进入，查看当前公开服务、具名资源声明建议及提交失败时的所有权。下文的基线审计保留原版本语境。

## 1. 现状审计与横向参考取舍

### 1.1 基线 `4daa1ce` 的 5 大结构病灶

| 现存文件 | 实测问题 | 结构性危害 |
| --- | --- | --- |
| `RhiSession.h`（303 行）与 `RhiSession.cpp`（~2,832 行，已于 T102 清退） | `QueryConfig` 塞满 `enableStaticScene`、`enableGBuffer`、`deferredLighting`、`staticIndirect`、`overlayShaders` 等业务开关；`RhiSession` 直接暴露 `replaceStaticScene`、`setDirectionalLighting`、`setExposureEV`、`setDebugView`、`replaceEnvironment`、`uploadOverlayFont` | RHI 沦为“全引擎上帝后端”，任何上层渲染特性变化都直接侵入 RHI 公开契约 |
| [DescriptorHeapLayout.h](../../engine/rhi/src/vulkan/binding/DescriptorHeapLayout.h) | 硬编码 `kHeapSceneImageLimit`、`kHeapEnvironmentImageBase`、`kHeapShadowImageBase`、`kHeapOverlayFontImage`、`kHeapLightingBufferBase` 等业务槽位偏移 | 每新增一个 Pass（如 Bloom/GTAO/CSM），都必须手工修改 RHI 内部偏移算术，极易越界错位 |
| `PresentationGraph.h` 与 `vulkan/passes/`（已于 P4c-2 清退） | RHI 定义了写死的 `PresentationImage` / `PresentationPass` 枚举并持有全部 6 个效果 Pass 的录制代码 | `ar_render` 失去执行权，RenderGraph 退化为静态枚举校验壳 |
| `engine/rhi/include/rhi/FrameTimings.h`（已迁至 [FrameTimings.h](../../engine/render/include/render/frame/FrameTimings.h)） | `GpuFrameTimings` 硬编码 `shadowMs`、`geometryMs`、`lightingMs`、`skyboxMs`、`displayMs`、`overlayMs` 字段 | RHI 强耦合具体渲染管线阶段，新增 Pass 无法自动接入 GPU 计时 |
| [Buffer.h](../../engine/rhi/include/rhi/Buffer.h) / [Image.h](../../engine/rhi/include/rhi/Image.h) / `Transfers.cpp`（已于 T102 清退） | `ImageDesc` 仅支持单 mip/单层 RGBA8；`BufferDesc` 缺少 `Usage` 位标志；每次上传单独分配 staging 并同步等上一笔 fence | 无法支撑通用 RenderTarget、HDR/Depth/Cube/Mipmap 与高频增量每帧上传 |

### 1.2 横向参考取舍（借鉴 Chord/Flower 实用封装 vs AR Engine 更优抽象）

对照 Chord（`source/graphics/`）与 Flower（`engine/graphics/`）的底层封装实践，吸收其真正降低上层心智负担的工程设施，同时避免其历史包袱：

| 底层封装能力 | Chord / Flower 做法 | AR Engine 升级方案 |
| --- | --- | --- |
| **多队列与跨队列时间线** | Chord 封装 `Queue` / `GraphicsQueue` / `ComputeQueue` / `TransferQueue` + `QueueTimeline{ semaphore, waitValue, waitFlags }`，跨队列同步极简 | **全盘吸收并值化**：封装强类型 `QueueHandle`（`Graphics`/`AsyncCompute`/`AsyncTransfer`）与轻量 `SyncPoint{ queue, value }`，原生驱动 `vkQueueSubmit2` 跨队列等待 |
| **上传通道双轨化** | Chord 拆分 `StaticAsyncUploader`（常驻小块缓冲）+ `DynamicAsyncUploader`（超大块按需暂存），后台线程录制到 Transfer 队列不卡主帧 | **双轨并行**：保留帧首低延迟 `FrameStagingRing`（每帧 SSBO/UBO 脏更新）+ 新增独立 `AsyncUploader`（大纹理/网格后台分块上传，有专用 Transfer 队列时直走硬件 DMA，否则无缝退化到主队列） |
| **常用采样器与视图缓存** | Chord 提供 `GPUSamplerManager` 开箱预设（`linearClampEdge()` 等）与 `GPUTexture` 内部缓存 `ImageView`/SRV/UAV 索引 | **全部吸收并句柄化**：内置 `SamplerPresets`；支持 `Image` 从属子资源 `ViewCache`（按需懒创建、随父 `Image` 自动级联退役，减少调用方样板代码） |
| **资源状态追踪与 RAII 录制守卫** | Chord 在 `GPUTexture` / `GPUBuffer` 记录当前布局与访问掩码；命令录制提供便捷清屏/拷贝/调试域辅助 | **职责精准分层**：持久资源由 `ResourceStore` 跟踪跨帧 `LastKnownState`（供 `RenderGraph` 导入时自动衔接）；帧内屏障仍由 `RenderGraph` 统一编译；新增零开销 `ScopedRendering` / `ScopedGpuPass` / `ScopedDebugLabel` 防漏配对 |
| **所有权与公开头边界** | Chord 大量使用 `std::shared_ptr<IResource>` + 虚继承 + `dynamic_pointer_cast` + 公开头直接暴露 `VkFormat`/`VkImageUsageFlags`/`VkCommandBuffer` | **坚决更进一步**：零 `shared_ptr`、零虚继承、公开头零 `Vk*` 泄漏；全线采用 8 字节 `core::Handle<Tag>` + 单权威 `RetireQueue` 管理寿命 |

### 1.3 绝对红线与保留资产

- RHI 提供资源、绑定、提交和命令原语。已有原语足以表达的效果在 render 内实现；新增硬件特性需提供能力查询和通用命令。
- **继承的既有基线**：完整保留 P0 加载器探测（[LoaderSource.h](../../engine/rhi/include/rhi/LoaderSource.h)、[Capabilities.h](../../engine/rhi/include/rhi/Capabilities.h)）、fixture DLL 负向验证与残留进程隔离（quarantine）；保留 [ADR-0001 VMA](../adr/0001-Vulkan内存分配采用VMA.md)、Dynamic Rendering、Synchronization2、`VK_KHR_swapchain_maintenance1` Present Fence 以及 **Vulkan 1.3 Descriptor Set + Vulkan 1.4 `VK_EXT_descriptor_heap` 双绑定路线**。

---

## 2. 六层扁平拓扑与目标目录结构

```mermaid
flowchart TD
    L6["Layer 6: CommandContext (+ RAII Scoped 守卫) & Swapchain & 泛化 GpuTimings"]
    L5["Layer 5: ShaderLibrary & 值键 PipelineCache"]
    L4["Layer 4: BindingSystem（统一 Bindless 槽：1.3 Set / 1.4 Heap 透明切换）"]
    L3["Layer 3: ResourceStore（VMA + ViewCache + SamplerPresets + TransientPool + 双轨上传/读回）"]
    L2["Layer 2: QueueScheduler（多队列 Timeline / SyncPoint）& 统一 RetireQueue"]
    L1["Layer 1: Device、Loader & 不可变 DeviceCaps（含 P0 探测与 DebugUtils）"]

    L6 --> L5
    L6 --> L4
    L6 --> L3
    L6 --> L2
    L5 --> L4
    L5 --> L2
    L5 --> L1
    L4 --> L3
    L4 --> L2
    L4 --> L1
    L3 --> L2
    L3 --> L1
    L2 --> L1
```

### 目标文件拆分与子管理器边界（一职责一文件，杜绝上帝类）

坚决避免把几十个接口重新堆进 `Device.h` / `Device.cpp` 制造下一个 2,800 行 `RhiSession`。公开头与私有实现均按**单一概念独立成文件**（单 `.cpp` 目标控制在 400 行以内），`Device` 仅作为极薄的生命周期组合根，按子管理器分组暴露能力（如 `device.buffers()`、`device.images()`、`device.samplers()`、`device.transientBuffers()`、`device.transientImages()`、`device.staging()`、`device.uploader()`、`device.readback()`、`device.binding()`、`device.pipelines()`、`device.queues()`）：

```text
engine/rhi/include/rhi/               # 公开契约（按概念拆分，零 Vk* 类型泄漏）
├── Handles.h                         # 全套 8B core::Handle<Tag> GPU 句柄与 QueueType / SyncPoint
├── Types.h                           # Format / Usage / Stage / Access / Layout / Barrier 枚举与值结构
├── LoaderSource.h                    # System / ExplicitPath 加载源（兼容 P0）
├── Capabilities.h                    # P0 CapabilityReport + 不可变 DeviceCaps
├── Buffer.h                          # BufferDesc、BufferView、BufferStore 独立接口
├── Image.h                           # ImageDesc、ImageViewDesc、SubresourceRange、ImageStore（含 ViewCache）
├── Sampler.h                         # SamplerDesc、SamplerPreset、SamplerLibrary 独立接口
├── BufferPool.h                      # TransientBufferPool（瞬态缓冲池 + TTL 回收）
├── ImagePool.h                       # TransientImagePool（瞬态纹理/RT 池 + TTL 回收）
├── SpanAllocator.h                   # GPU 大缓冲区间子分配器（Coalescing Free-List）
├── Uploader.h                        # FrameStagingRing（帧内快传）+ AsyncUploader（后台 DMA 双轨上传）
├── Readback.h                        # ReadbackChannel（非阻塞 GPU→CPU 读回通道）
├── Binding.h                         # BindlessHandle 与统一 BindingSystem 接口
├── Shader.h                          # ShaderDesc / ShaderLibrary 接口
├── Pipeline.h                        # GraphicsPipelineDesc / ComputePipelineDesc / PipelineCache 接口
├── Queue.h                           # QueueScheduler / FrameClock / SyncPoint 接口
├── CommandContext.h                  # 薄命令录制器 + ScopedRendering / ScopedGpuPass / ScopedDebugLabel
├── Swapchain.h                       # 纯 WSI 交换链（acquire / present / resize）
├── GpuTimings.h                      # 泛化命名 GpuPassTiming / GpuFrameTimings
└── Device.h                          # 极薄组合根：仅管初始化/关闭/beginFrame 与各子管理器访问器

engine/rhi/src/vulkan/                # 私有 Vulkan 1.3/1.4 实现（与公开头严格镜像拆分）
├── core/
│   ├── VulkanLoader.h/.cpp           # OS DLL / volk 初始化、P0 探测与 quarantine 隔离
│   ├── VulkanDevice.h/.cpp           # VkInstance / VkPhysicalDevice / VkDevice / DebugUtils
│   ├── VulkanVma.cpp                 # VMA 单一实例化编译单元
│   ├── QueueScheduler.h/.cpp         # Graphics / AsyncCompute / AsyncTransfer Timeline 队列
│   └── RetireQueue.h/.cpp            # 跨队列 Timeline 驱动的统一延迟销毁队列
├── resources/
│   ├── BufferStore.cpp               # VMA Buffer 生命周期、持久映射与 BDA
│   ├── ImageStore.cpp                # VMA Image、从属 ViewCache 与 TrackedResourceState
│   ├── SamplerLibrary.cpp            # Sampler 哈希去重与 8 个内置 SamplerPresets
│   ├── TransientBufferPool.cpp       # 瞬态 Buffer 分桶复用与 8 帧 TTL 淘汰
│   ├── TransientImagePool.cpp        # 瞬态 Image/RT 分桶复用、TTL 淘汰与 aliasing 预留
│   ├── SpanAllocator.cpp             # 大缓冲子区间合并分配器
│   ├── FrameStagingRing.cpp          # 32 MiB 帧内环形快传
│   ├── AsyncUploader.cpp             # StaticRing + DynamicStaging 后台异步上传
│   └── ReadbackChannel.cpp           # 异步读回槽位与 SyncPoint 轮询
├── binding/
│   ├── BindingSystem.cpp             # 通用动态 Bindless 槽池分发与延迟退役
│   ├── SetBindingBackend.h/.cpp      # Vulkan 1.3 Global Bindless DescriptorSet 实现
│   └── DescriptorHeapBackend.h/.cpp  # Vulkan 1.4 VK_EXT_descriptor_heap 实现（含溢出处校验）
├── pipeline/
│   ├── ShaderLibrary.cpp             # SPIR-V 模块管理与反射元数据对接
│   └── PipelineCache.cpp             # 值键规范化哈希缓存与 VkPipelineCache 落盘
└── execution/
    ├── CommandContext.cpp            # DynamicRendering / Sync2 / Draw / Dispatch / Copy / 状态去重
    ├── GpuTimestampPool.h/.cpp       # 每帧 QueryPool 与泛化 GpuFrameTimings 收获
    └── Swapchain.cpp                 # WSI Surface / Swapchain / PresentFence 重建与呈现
```

> CPU 查表身份使用 8B `core::Handle<Tag>`。`BindlessHandle` 是这项身份；查询得到的 `BindingInfo` 另含 Shader 索引及种类，其有效期受槽位版本约束。

---

## 3. 六层核心机制逐层详述

### 3.1 Layer 1：Device、Loader 与不可变 `DeviceCaps`

1. **职责拆分（探测 vs 运行时设备）**：
   - `rhi::probeCapabilities(const ProbeConfig&, core::DiagnosticSession&)`：保留 P0 轻量无设备查询能力，完整兼容所有既有 P0 负向/fixture/quarantine 用例。
   - `rhi::Device::create(const DeviceDesc&, core::DiagnosticSession&)`：创建逻辑设备、一次性物化不可变 `DeviceCaps` 并初始化下属 5 个子系统；部分初始化失败按严格逆序回滚并回报 `residualResources`。
2. **`DeviceCaps`（启动期一次性冻结，热路径零查询）**：
   - `apiVersion`、`deviceName`、`driverVersion`、`bindingBackend`（`DescriptorSet13` 或 `DescriptorHeap14`）
   - 队列拓扑：`graphicsFamily`、是否具备独立 `hasAsyncComputeQueue` / `hasAsyncTransferQueue` 及各自族索引
   - 硬件限制：`timestampPeriodNs`、`minUniformBufferOffsetAlignment`、`minStorageBufferOffsetAlignment`、`maxPushConstantsSize`、`maxImageDimension2D`、`supportsMultiDrawIndirectCount`、`supportsBufferDeviceAddress`、`supportsSwapchainMaintenance1`
   - 1.4 扩展能力表：`std::optional<DescriptorHeapLimits>`（仅启用 Heap 时填充）。
3. **RenderDoc 与 Validation 友好封装**：
   - `Device::setDebugName(handle, std::string_view name)` 在 Debug / 启用 `VK_EXT_debug_utils` 时直接命名底层 Vulkan 对象，关闭时零成本空操作；瞬态池复用时自动按当前帧用途重命名对象，避免 RenderDoc 中张冠李戴。
   - Validation / Synchronization2 Validation 回调定向写入 `core::DiagnosticSession`，回调内严禁再调用 Vulkan API。

### 3.2 Layer 2：多队列 `QueueScheduler`、`SyncPoint` 与统一 `RetireQueue`

吸收 Chord `QueueTimeline` 的简洁性并升级为值语义句柄体系，彻底取代散落各处的 `frameSlot` 与 `ResourceLifetime.h`：

1. **逻辑队列与实际提交队列**
   - `QueueType::Graphics`（必需，主渲染与呈现队列）
   - `QueueType::AsyncCompute`（可选；若硬件无独立计算族，内部透明回退复用 Graphics 队列，上层接口不变）
   - `QueueType::AsyncTransfer`（可选；专用于大资产 DMA 上传，无独立传输族时透明回退）
   - 每条实际提交队列拥有单调递增的 timeline 值。`SyncPoint` 携带设备内队列身份与值；多个逻辑角色映射到同一实际队列时，复用同一提交序列。
   - **跨队列同步极简**：如异步上传大贴图完成后返回 `SyncPoint{ AsyncTransfer, 42 }`，主渲染提交只需传入 `waitPoints = { { AsyncTransfer, 42, PipelineStage::FragmentShader } }`，底层直接映射 `vkQueueSubmit2`，零手工维护二元信号量！
2. **`FrameClock` 帧窗口节流**：
   - 以 `Graphics` 队列的 Timeline 作为帧时钟基准（`cpuFrame` / `completedFrame`，`maxFramesInFlight` 默认 `2`，可配 `2/3`）。
   - 每帧首 `beginFrame()` 刷新全部队列的 `completedValue`，仅当在途帧满窗口时等待最旧在途帧完成，正常循环**永不调用 `vkDeviceWaitIdle()`**。
3. **统一 `RetireQueue`（跨队列安全回收）**：
   - 对外销毁立即使句柄失效。录制期由命令上下文固定所有引用的内部记录（含间接引用的绑定版本）；提交成功将借用转为每个实际队列的最后使用点，放弃录制释放借用。只有录制借用为零且各队列均达到本队列的完成值，才能回收。单图形队列首片只存一个点；同一实际队列共享提交串行化和完成点身份。
   - 每帧 `beginFrame()` 依据各队列最新 `completedValue` 批量回收全部到期对象，并严格按依赖逆序销毁：**`BindlessSlot` → `ImageView` → `Image` / `Buffer`(VMA) → `Sampler` → `Pipeline` → `ShaderModule`**。

```mermaid
stateDiagram-v2
    [*] --> Alive: createXxx() -> SlotPool 分配 8B Handle
    Alive --> Retiring: destroyXxx(handle)\nCPU 句柄立即失效 (gen++)
    Retiring --> Reclaimed: 无录制借用且各队列已达各自的最后使用点
    Reclaimed --> [*]: 按依赖逆序销毁 VkObject + VMA Allocation\n槽位归还空闲链
```

### 3.3 Layer 3：`ResourceStore`、封装便利层、瞬态池与双轨上传/读回

#### A. 完整持久资源 + 减负封装（`ViewCache`、`SamplerPresets`、`LastKnownState`）

| 能力 | 设计契约与减负收益 |
| --- | --- |
| **完整 `BufferDesc` / `ImageDesc`** | 支持完整 `Format`、`ImageType`（2D/2DArray/Cube/3D）、`mipLevels`、`arrayLayers`、`SampleCount`、`BufferUsage`/`ImageUsage` 位标志与 `MemoryDomain`（`DeviceLocal` / `CpuToGpu` 持久映射 / `GpuToCpu` 读回）；`CpuToGpu` 缓冲提供直接 `mappedSpan()` 与自动范围 `flush` |
| **Image 从属 `ViewCache`** | 既支持显式 `createImageView(ImageViewDesc)`，也提供便捷的 `getDefaultView(ImageHandle)` 与 `getOrCreateSubView(ImageHandle, SubresourceRange)`（内部按子资源范围哈希缓存，**父 `ImageHandle` 销毁时自动级联退役全部从属视图与 Bindless 槽**，避免调用方手写大量清理样板） |
| **开箱即用 `SamplerPresets`** | `SamplerCache` 按 `SamplerDesc` `Hash64` 去重，并预置 8 个常用静态预设句柄（`PointClamp`、`PointRepeat`、`LinearClamp`、`LinearRepeat`、`LinearMipClamp`、`LinearAnisoRepeat`、`ShadowCompareLinearClamp`、`LinearClampBorder0000`），且启动时自动注册进 Bindless Sampler 池 |
| **跨帧 `TrackedResourceState`** | RHI 按 image 的 aspect/mip/layer 和 buffer 的访问区间保存已成功提交的状态、所属队列族和使用点，相邻同态范围可合并。Graph 导入快照并输出按提交划分的状态差量；只有提交成功才更新存储。跨队列消费须等待对应提交，独占资源跨队列族时配对转移所有权。Swapchain 另遵守 acquire/present 同步。 |

#### B. 瞬态资源池（`TransientResourcePool`）

专为 `ar_render::RenderGraph` 每帧临时渲染目标与中间缓冲设计：
- 按规范化描述符 `Hash64` 分桶复用；支持标志 `allowSameFrameReuse`（GPU-Only RT 同帧无重叠生命周期可立即复用，HostVisible 缓冲禁止同帧复用）。
- **TTL 自动淘汰**：空闲超过 `kTransientTtlFrames = 8` 帧的过时尺寸资源自动推入 `RetireQueue` 释放显存。
- **VMA Aliasing 预留**：池内保存 `VkMemoryRequirements`，Phase 4 `RenderGraph` 生命周期区间稳定后可无缝开启物理显存重叠复用。

#### C. 双轨上传与异步读回（`FrameStagingRing` + `AsyncUploader` + `ReadbackChannel`）

| 通道 | 适用场景 | 底层机制 |
| --- | --- | --- |
| **轨道 1：`FrameStagingRing`（帧内快传）** | 每帧小块高频脏更新（`RenderWorld` SSBO 局部块、Lighting/Camera UBO、少量材质参数、ImGui 顶点/索引） | 固定容量（默认 `32 MiB`）持久映射环形缓冲，按 `FrameClock` 自动回卷，帧首随主命令流批量录制拷贝，**零延迟、零新分配** |
| **轨道 2：`AsyncUploader`（后台大资产流送）** | 异步加载的大型 glTF 网格、4K HDR / 贴图 Mip 链、IBL 预计算数据 | 吸收 Chord 双缓冲思路：**常驻小块静态环（`StaticRing`，如 16 MiB）+ 超大单笔动态暂存（`DynamicStaging`）**；支持多后台线程安全入队上传请求，优先提交至独立 `AsyncTransfer` 队列录制 DMA 拷贝（无独立队列时无缝合并到帧首队列），完成后返回 `SyncPoint`（带必要队列族所有权释放/获取转换）通知主队列安全发布 |
| **`SpanAllocator`（GPU 大缓冲子分配器）** | 未来 `RenderWorld` 静态几何大顶点/索引 Mega-Buffer 与统一实例池子区间管理 | 基于自由区间合并（Coalescing Free-List）的偏移/大小分配器，与物理 VMA `VkBuffer` 解耦 |
| **`ReadbackChannel`（非阻塞异步读回）** | 截图、E3 像素 ID 拾取、Indirect DrawCount 诊断读回 | 分配 `GpuToCpu` 读回槽位并记录 `copyImageToBuffer`/`copyBuffer` + 绑定 `SyncPoint`；调用方按 `pollReadback(handle)` 在对应帧完成后零阻塞取回字节（也提供测试专用的显式 `waitReadback`） |

### 3.4 Layer 4：统一 `BindingSystem`（1.3 Descriptor Set 与 1.4 Descriptor Heap 彻底同构）

**核心突破**：彻底清除 [DescriptorHeapLayout.h](../../engine/rhi/src/vulkan/binding/DescriptorHeapLayout.h) 里写死的 `kHeapEnvironmentImageBase`、`kHeapShadowImageBase`、`kHeapOverlayFontImage` 等一切业务偏移，改为**完全通用的动态 Bindless 槽池**：

```cpp
namespace ar::rhi {

enum class BindlessKind : std::uint8_t {
    SampledImage,
    StorageImage,
    UniformBuffer,
    Sampler,
    Sampler,
};

using BindlessHandle = core::Handle<BindlessTag>;

struct BindingInfo {
    BindlessHandle handle{};
    std::uint32_t shaderIndex = UINT32_MAX; // 直接写入 PushConstants 或 GPU DTO 的无符号索引
    BindlessKind kind = BindlessKind::SampledImage;
};

} // namespace ar::rhi
```

| 维度 | Vulkan 1.3 后端（`SetBindingBackend`） | Vulkan 1.4 后端（`DescriptorHeapBackend`） |
| --- | --- | --- |
| **底层组织** | 根据 Shader 反射接口匹配现有 descriptor set 布局，覆盖纹理、sampler、storage image、SSBO 和逐帧 UBO。保持现有设备能力下的更新协议 | 同一 SPIR-V 的 set/binding 按阶段映射到独立资源堆与采样器堆，逐帧 UBO 显式选择当前槽，校验范围、对齐和设备限制 |
| **默认占位兜底** | 启动时固定槽 `0` 写入 1×1 白/紫红校验纹理、默认黑缓冲与 `LinearRepeat` 采样器，避免未绑定采样产生驱动未定义行为 | 完全相同的槽 `0` 默认占位契约 |
| **安全退役** | 注销后禁止新的 CPU 借用，已录制或在途的槽位版本按 §3.2 保活；完成后才允许覆写或复用 | 与 Set 遵守相同的版本可见性和退役规则 |
| **Pass 侧调用** | `cmd.bindGlobalResources()` + `cmd.pushConstants(indices)` | 完全相同的调用代码，**上层 Render Pass 零 `#ifdef`、零后端感知** |

> 统一的是逻辑绑定接口。Set 复用兼容的 `VkPipelineLayout`，Heap 路径沿用空原生 layout 与显式映射，push 数据按当前后端限制校验。共同的反射签名与后端映射共同参与 PSO 兼容性判断，详见 [03 Shader 与 PSO](03-shader与PSO管理.md)。

### 3.5 Layer 5：`ShaderLibrary` 与值键 `PipelineCache`（接口边界）

- 废除一切 `PipelineKind` 枚举；`Device` 仅暴露 `createShader`、`getOrCreateGraphicsPipeline(const GraphicsPipelineDesc&)`、`getOrCreateComputePipeline(const ComputePipelineDesc&)` 与 `destroyShader` / `destroyPipeline`。
- `GraphicsPipelineDesc` / `ComputePipelineDesc` 为纯值语义结构体，经 `core::Hash64` 查表缓存并支持 `VkPipelineCache` 落盘持久化与开发期热重建。
- **详细规范**（含 `shaders/shared/` 双编译 DTO 与构建期 `SPIRV-Reflect` 布局/PushConstant 核验）见下一篇 `03-shader与PSO管理.md`。

### 3.6 Layer 6：薄 `CommandContext`、RAII 守卫、`Swapchain` 与泛化 `GpuTimings`

#### A. `CommandContext` 原语集 + 零开销 RAII 守卫

每帧/每队列上下文持有独立 `VkCommandPool` 与 `VkCommandBuffer`（天然预留多 Frame Worker 并行录制能力）：

| 类别 | 核心接口 | 封装亮点与 Vulkan 映射 |
| --- | --- | --- |
| **屏障同步** | `barrier(span<const BufferBarrier>, span<const ImageBarrier>)`、`memoryBarrier(...)` | 直译 Synchronization2 `vkCmdPipelineBarrier2`，由 `RenderGraph` 编译结果直接驱动 |
| **动态渲染** | `beginRendering(const RenderingInfo&)` / `endRendering()` + **`ScopedRendering` RAII 守卫** | 直译 `vkCmdBeginRendering`；`ScopedRendering` 析构自动闭合，杜绝漏写 `endRendering` |
| **管线与绑定** | `bindPipeline(PipelineHandle)`、`bindGlobalResources()`、`pushConstants<T>(const T&)`、`setViewport` / `setScissor`、`bindVertexBuffer` / `bindIndexBuffer` | 内部对当前 `Pipeline` / `GlobalBindless` / `IndexBuffer` 做轻量状态去重，消除冗余 Vulkan 命令 |
| **绘制与计算** | `draw`、`drawIndexed`、`drawIndirect`、`drawIndexedIndirectCount`、`dispatch`、`dispatchThreads(w, h, d, groupX, groupY, groupZ)`、`dispatchIndirect` | 新增 `dispatchThreads` 自动向上取整计算 Group 数，避免上层反复写 `(w + 7) / 8` 出错 |
| **传输与清除** | `copyBuffer`、`copyBufferToImage`、`copyImageToBuffer`、`blitImage`、`fillBuffer`、`clearColorImage`、`generateMipmaps(ImageHandle)` | 常用 Mipmap 生成与清零直接提供干净原语，无需每个 Pass 重写 Blit 循环 |
| **调试与计时** | **`ScopedDebugLabel(cmd, name, rgba)`**、**`ScopedGpuPass(cmd, core::NameId)`** | 自动配对 `vkCmdBeginDebugUtilsLabelEXT` 与每帧 Timestamp Query Pool，自动汇总到动态 `GpuFrameTimings` |

#### B. 泛化 `GpuTimings`（零硬编码 Pass 名）

```cpp
namespace ar::rhi {

struct GpuPassTiming {
    core::NameId passName{};
    double durationMs = 0.0;
};

struct GpuFrameTimings {
    std::uint64_t submittedFrame = 0;
    bool available = false;
    std::string unavailableReason;
    double totalGpuMs = 0.0;
    std::vector<GpuPassTiming> passes; // 动态承载 RenderGraph 任意数量与名称的 Pass
};

} // namespace ar::rhi
```

#### C. 纯 WSI `Swapchain`

- 只管 `VkSurfaceKHR` + `VkSwapchainKHR` + 交换链 `ImageHandle` 外部导入封装，**不持有任何业务管线、阴影图或截图逻辑**。
- `acquireNextImage()` 返回 `SwapchainAcquireResult{ status, imageHandle, viewHandle, extent, imageIndex }`，状态显式区分 `Ok` / `Suboptimal` / `OutOfDate` / `Minimized`。
- `present()` 继续使用 `VK_KHR_swapchain_maintenance1` Present Fence 跟踪每张交换链图像呈现完成，确保 `renderFinished` 二元信号量零提前复用。

---

## 4. 单帧多队列同步、提交与设备丢失时序

```mermaid
sequenceDiagram
    participant BG as Background 线程 / Assets
    participant RD as render (Graph / Passes)
    participant DEV as rhi::Device (Queues/Store/Pools)
    participant CMD as rhi::CommandContext
    participant SW as rhi::Swapchain
    participant GPU as Vulkan Queues (Transfer + Graphics)

    BG->>DEV: AsyncUploader.enqueue(4K 贴图 / 网格)
    DEV->>GPU: Transfer 队列提交 DMA 拷贝 -> 返回 SyncPoint(Transfer, T)

    DEV->>DEV: beginFrame(): 刷新全队列 Timeline completedValue，必要时等待 Graphics 窗口
    DEV->>DEV: 释放无录制借用且全部相关队列使用点均已完成的记录
    DEV->>DEV: FrameStagingRing 回卷；TransientPool 淘汰超时 TTL 资源；收获 GpuFrameTimings

    RD->>DEV: FrameStagingRing 写入本帧脏 SSBO / UBO
    RD->>SW: acquireNextImage() -> SwapchainImage (导入 RenderGraph)
    RD->>DEV: TransientPool 借用本帧临时 RT / Buffer
    RD->>CMD: beginFrameRecording() -> 刷新 FrameStagingRing 拷贝 + Barrier
    loop 每个存活 RenderGraph Pass
        RD->>CMD: barrier(...) -> ScopedGpuPass(name) -> ScopedRendering(...)
        RD->>CMD: bindPipeline + bindGlobalResources + pushConstants + draw/dispatch
    end
    RD->>CMD: endFrameRecording()
    DEV->>GPU: vkQueueSubmit2 等待 acquire 与上传完成点，发出图形提交点及呈现信号
    SW->>GPU: vkQueuePresentKHR (wait renderFinishedSem, PresentFence)
    DEV->>DEV: 提交成功后发布状态差量，瞬态资源按各队列实际使用点退役
```

### 设备丢失与安全关闭契约

1. **正常关闭**：停止 `AsyncUploader` 接收并等待在途传输收敛 → `waitIdle()`（等待全队列）→ 清空 `RetireQueue` → 销毁 `TransientResourcePool`、`FrameStagingRing`、`AsyncUploader`、`ReadbackChannel`、`Swapchain`、`PipelineCache`、`BindingSystem`、`ResourceStore`(VMA) → 销毁 `VkDevice` / `VkDebugUtilsMessengerEXT` / `VkInstance` → `volkFinalize()` → 卸载 OS Loader；重复关闭幂等返回缓存 `CloseResult`。
2. **设备丢失（`VK_ERROR_DEVICE_LOST`）或等待异常**：立即冻结后续提交，仅回收可证明已停止使用的对象；无法确认的对象按 P0/P1a 既有规则标记为 `ResidualResource` 并置进程隔离（quarantine），绝不强行 `vkDestroy*` 触发驱动崩溃或伪造“干净释放”。

---

## 5. Phase 2 切片实施顺序、旧代码清退映射与验收门禁

对应总纲 **Phase 2**，拆为 5 个全绿增量切片（Phase 4/5 迁移完成前旧 `RhiSession` 保留作为回归对照，互不破坏）：

| 切片 | 建设内容 | 独立验收用例（无需依赖 `ar_scene` / `ar_render`） |
| --- | --- | --- |
| **P2a：Device + QueueScheduler + RetireQueue** | 独立 `rhi::Device`、不可变 `DeviceCaps`、多队列 Timeline `SyncPoint`、`FrameClock`、统一 `RetireQueue` | `rhi-device-caps-immutable`、`rhi-queue-timeline-sync-point`、`rhi-retire-queue-deferred-reclaim` |
| **P2b：`ResourceStore` + `ViewCache` + `SamplerPresets`** | 统一 8B `core::Handle<Tag>`、完整多 mip/layer/format 资源、`Image` 从属 `ViewCache` 级联退役、`SamplerPresets` 与跨帧 `TrackedResourceState` | `rhi-resource-multimip-and-view-cache`、`rhi-sampler-presets-dedup`、`rhi-image-destroy-cascade-views` |
| **P2c：`TransientPool` + 双轨上传 + `ReadbackChannel`** | 瞬态 RT 哈希复用 + 8 帧 TTL 淘汰；`FrameStagingRing` + `AsyncUploader`（StaticRing + DynamicStaging）+ `SpanAllocator` + 异步 `ReadbackChannel` | `rhi-transient-pool-reuse-and-ttl`、`rhi-staging-ring-wrap`、`rhi-async-uploader-cross-queue-sync`、`rhi-span-allocator-coalesce`、`rhi-readback-async-poll` |
| **P2d：统一 `BindingSystem`** | 动态 Bindless 槽池 + 槽 `0` 默认兜底 + 延迟退役；1.3 `SetBindingBackend` 与 1.4 `DescriptorHeapBackend` 同构实现，零硬编码业务偏移 | `rhi-binding-set-and-heap-parity`、`rhi-binding-slot-retire-no-hazard` |
| **P2e：`CommandContext` + RAII 守卫 + `Swapchain` + `GpuTimings`** | 薄录制器 + `ScopedRendering`/`ScopedGpuPass`/`dispatchThreads`、纯 WSI `Swapchain`、动态命名 GPU Timestamp、独立离屏图形+计算冒烟测试 | `rhi-cmd-offscreen-compute-and-graphics`、`rhi-gpu-timings-dynamic-passes`、`rhi-swapchain-resize-no-leak` |

`rhi-retire-queue-deferred-reclaim` 覆盖两种顺序：销毁发生在录制与提交之间，随后分别提交或丢弃命令；图形已完成、传输仍在途时，图像与绑定槽均保持占用。

### 后续阶段清退映射

下列为清退目标，阶段名称不代表删除已完成。R5d 收口后仍有查询、负向验证及非 GBuffer 业务消费者；实际按 [T99–T102 调用者清退计划](../../openspec/changes/rhi-legacy-entry-retirement/design.md) 逐支替代，替代证据通过且消费者为零后才执行删除。

- **Phase 4 完成后彻底删除**：`engine/rhi/src/vulkan/passes/*`、`engine/rhi/include/rhi/PresentationGraph.h`、`engine/rhi/src/vulkan/PresentationPasses.cpp`。
- **Phase 5 完成后彻底删除**：`engine/rhi/src/vulkan/resources/StaticScene*`、`GpuCull.cpp`、`ShadowIndirectBatching.h`、`OverlayDraw.*`、`OverlayTextureRegistry.h`、`ViewportResources.*`、`Presentation.*` 与旧单体 `RhiSession.cpp` 及 `QueryConfig` 业务布尔开关。

---

## 6. 需确认的局部设计点

1. **多队列默认降级策略**：逻辑上始终提供 `Graphics` / `AsyncCompute` / `AsyncTransfer` 三类队列与统一 `SyncPoint` 接口；当运行硬件无独立传输/计算族时内部透明回退至主队列，上层代码零条件分支。
2. **双轨上传划分**：每帧脏数据走 `FrameStagingRing`（默认 `32 MiB` 持久映射，主帧首零延迟刷出）；大资产（纹理/网格）走 `AsyncUploader`（`16 MiB` 静态环 + 超大单笔动态暂存，通过 `SyncPoint` 通知发布）。
3. **绑定映射**：沿用 P5 的共享产物与设备能力契约。新增通用槽种类或强制设备特性，应先用实际 Shader、反射与设备验证。
