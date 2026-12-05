# `RuntimeRenderer` 拆分与 `render` 平级组件协作方案

更新日期：2026-12-01 · 适用范围：T77 真实产品入口职责拆分及后续 `FrameCoordinator` / 异步捕获演进 · 关联设计：[00-引擎抽象与封装规范](00-引擎抽象与封装规范.md) · [04-render与RenderGraph](04-render与RenderGraph.md) · [06-runtime与editor](06-runtime与editor.md) · [架构改进问题与迁移验收](架构改进问题与迁移验收.md)

本文用于固定 `runtime::RuntimeRenderer` 的减重与 `ar_render` 帧级辅助组件的职责拆分方案，避免在清理旧 `RhiSession` 之后制造出新的千行 `RuntimeRenderer` 或反向膨胀的 `render::Renderer`。

---

## 1. 设计原则与边界约束

1. **保留既有核心骨架，不引入冗余抽象**：继续沿用已验证的 `render::Renderer`、`render::RenderPipeline` 与 `render::RenderGraph`；不使用统一虚基类、服务定位器或全局注册中心，全部采用具体类型显式组合。
2. **`Renderer` 保持极薄执行核，辅助组件在 `ar_render` 内平级存在**：`ViewportTargets`、`OverlayResources`、`FrameCapture`、`FrameTelemetry` 与 `SceneResources / EnvironmentResources` 均为 `ar_render` 的独立平级组件，不回塞进 `Renderer::Impl`。`RuntimeRenderer` 在 `ar_runtime` 侧负责按需组装；离线单测或纯渲染入口可只实例化 `Renderer` 与必要组件。
3. **状态、操作与释放责任一并迁出**：拆出去的每个组件独占自己的 GPU/CPU 状态、生命周期与 `close()`/`release()` 路径；**严禁**保留所有字段在 `RuntimeRenderer::Impl` 中再将整包 `Impl` 传入子文件。
4. **单向依赖与最小公开头**：
   - `runtime` 组合 `platform / scene / render / rhi`；
   - `render` 不依赖窗口、编辑器、EnTT 或 ImGui；
   - `rhi` 管理硬件对象、队列提交与延迟退役；
   - `Renderer.h` / `RenderGraph.h` 对 `rhi::Swapchain*` 仅作前向声明透传给 `CommandContext::submit()`，不借机改造 RHI 私有信号量接口。
5. **显式最小协同数据**：组件之间只传递完成各自职责所需的最小显式数据（帧槽号 `slotIndex`、帧身份 `frameId / submittedFrame`、`RenderGraph&`、完成点 `rhi::SyncPoint`、目标元数据、取消通知等），不传递父对象内部状态包。
6. **范围克制（T77 先收口职责，不堆叠新特性）**：T77 优先完成平级拆分、元数据修正、Acquire 前后恢复与按帧身份统计关联；完整并发异步捕获池、多视口表与 E3 像素拾取通道延后至后续按需切片，本方案仅确保接口演进方向兼容。

---

## 2. 目标架构与组件所有权

### 2.1 调用与组合关系

```mermaid
flowchart TD
    APP["应用 / 编辑器"] --> RT["RuntimeSession<br/>窗口、输入、场景与后台任务"]
    RT --> AD["RuntimeRenderer<br/>会话生命周期、组件组装、Acquire / Present"]

    AD --> WSI["rhi::Swapchain<br/>Acquire / Present / Resize"]
    AD --> R["render::Renderer (执行核)<br/>帧槽 Arena / Command / ViewBuffers / Graph"]
    AD --> RES["render::SceneResources / EnvironmentResources<br/>(T77 沿用，后续迁 RenderWorld)"]
    AD --> VIEW["render::ViewportTargets<br/>离屏持久输出目标"]
    AD --> UI["render::OverlayResources<br/>UI 纹理表、代数句柄、每槽 VB/IB"]
    AD --> CAP["render::FrameCapture<br/>捕获请求、元数据快照、Graph Copy 与解码"]
    AD --> STAT["render::FrameTelemetry<br/>帧槽计数收集、GPU 计时收取与按帧关联"]

    R --> PIPE["render::RenderPipeline<br/>效果开关与 Pass 顺序"]
    PIPE --> PASS["各自治 Pass"]
    PASS --> G["render::RenderGraph"]
    CAP --> G
    STAT --> G
    G --> DEV["公开 rhi::Device / CommandContext"]
```

### 2.2 职责与边界矩阵

| 对象 | 独占状态与核心职责 | 明确不负责的内容 |
| --- | --- | --- |
| `runtime::RuntimeRenderer` | `Device`、`Swapchain`、`Renderer` 与平级 `render` 组件的会话生命周期；窗口尺寸协商、Acquire/Present、失败恢复、错误汇总与有序关闭 | 不打包 GPU 光照/材质，不登记 UI 纹理，不声明截图或读回 Pass，不维护与 `RuntimeSession` 重复的业务参数 setter 镜像 |
| `render::Renderer` | 帧槽（`FrameLinearArena`、`CommandContext`、每视图 `FrameGpu`/`ShadowFrame` 缓冲）、`RenderGraph`、`RenderPipeline`、`TransientBindingCache`；推进帧槽并执行提交 | 不拥有 `ViewportTargets`、`OverlayResources`、`FrameCapture`、`FrameTelemetry` 或业务场景快照 |
| `render::ViewportTargets` | 离屏持久输出目标图像、尺寸、代数与可用状态；处理 resize 与 0×0 折叠 | 不接管 GBuffer/Depth/HDR 等瞬态附件（仍归 `RenderGraph` + `TransientImagePool`）；不知道窗口布局或 ImGui |
| `render::OverlayResources` | 字体与 UI 用户纹理注册表、逻辑代数句柄、每帧槽 VB/IB 缓冲；校验引用并构造 `OverlayPassInputs` | 不处理键鼠输入，不直接执行队列提交，不做未定义行为的类型强转 |
| `render::FrameCapture` | 捕获请求与票据元数据、读回缓冲管理、Graph Transfer Copy 节点声明、完成后解码 | 不负责 PNG 文件编码、磁盘路径或测试断言 |
| `render::FrameTelemetry` | 每帧槽间接计数读回缓冲及旧槽提交身份、已完成时间戳收集与按 `submittedFrame` 关联汇总 | 不维护第二套帧循环，不将最新时间戳硬绑定到当前复用帧槽 |
| `render::SceneResources` / `EnvironmentResources` | 当前不可变 GPU 资源快照与共享引用（T77 沿用，后续按 `04` 分册迁往 `RenderWorld`） | 不感知窗口、交换链或编辑器状态 |
| `render::RenderPipeline` | 效果启停、读写依赖与自治 Pass 编排 | 不管理窗口、捕获输出、UI 纹理注册或业务参数存储 |
| `ViewPreparation`（纯函数单元） | 相机矩阵/视锥构建、`LightGpu` 打包与参数有限性校验 | 无跨帧状态、不持有任何 GPU 资源 |

### 2.3 `FrameParams` 消除重复状态镜像

当前 [RuntimeSession.cpp](../../engine/runtime/src/RuntimeSession.cpp) 与 [RuntimeRenderer.h](../../engine/runtime/src/RuntimeRenderer.h) 各自保存了一份相机、曝光 EV、调试视图、天空设置等状态并通过多个 setter 同步。拆分后建议改为：

- 业务侧（`RuntimeSession`）作为观测/渲染参数的唯一持有者；
- 每帧向 `RuntimeRenderer` 传入不可变值快照 `FrameParams`（含相机、光照、曝光、调试视图、天空参数、输出模式、可选 Overlay 绘制数据与可选捕获请求）；
- `RuntimeRenderer` 只持有真正的设备、交换链、组件与已发布的场景/环境 GPU 快照，从而与 [06-runtime与editor](06-runtime与editor.md) 中的 `FrameCoordinator` 平滑衔接。

---

## 3. 帧生命周期与两段失败恢复协议

### 3.1 帧接口与推进约束

保留三段核心执行接口，建议让 `Renderer::prepareFrame()` 直接返回包含 `frameIndex` 与 `slotIndex` 的值结构（`FrameSlotInfo`），避免调用方再绕道从 `Device::frameClock()` 反向查槽位：

```cpp
struct FrameSlotInfo {
    std::uint64_t frameIndex = 0u;
    std::uint32_t slotIndex = 0u;
};

// Renderer 核心调用序列
auto slotInfo = renderer.prepareFrame();               // 唯一帧槽推进入口
auto sceneOut = renderer.renderView(view, inputs);     // 场景视图
auto compOut  = renderer.renderOverlay(target, ui);    // 可选离屏/UI 合成
auto sync     = renderer.endFrame(swapchain, waits);   // 编译、录制、提交
```

固定三条刚性约束：

1. **帧槽只由 `Renderer::prepareFrame()` 推进**：其他平级组件仅接收 `slotInfo`，绝不各自调用 `device.beginFrame()`。
2. **Graph 句柄仅在本帧有效**：持久组件只保存 RHI 资源句柄（`rhi::ImageHandle` / `rhi::BufferHandle`），每帧导入获取 `RgTexture` / `RgBuffer`。
3. **句柄延迟退役与物理复用严格区分**：调用 `device.buffers().destroy(handle)` 进入 RHI `RetireQueue` 受对应 `SyncPoint` 保护，不等于立即释放物理显存；而在**自建可复用读回槽池**中，必须以对应 `SyncPoint` 完成为前提才允许覆写或复用该物理槽位。

### 3.2 单帧执行顺序

1. **阶段 1 — Acquire 前校验与尺寸对齐**：
   - 检查会话未关闭、窗口尺寸非 `0×0`；
   - 校验 `FrameParams`、相机参数、Overlay 纹理句柄有效性（可恢复的参数错误在 Acquire 之前直接拒绝）；
   - 若窗口尺寸变化，先调用 `swapchain.resize()` 并在必要时 `renderer.prepareOutput(swapchain.format())`；返回 `Minimized` / `OutOfDate` 则直接返回 `PresentStatus::Retry`。
2. **阶段 2 — 准备帧槽与旧槽收取（Acquire 之前）**：
   - 调用 `auto slotInfo = renderer.prepareFrame()`（等待该帧槽旧提交完成、清理旧 Graph 回调、重置 `FrameLinearArena`）；
   - 调用 `telemetry.onSlotReady(slotInfo.slotIndex)`：趁该槽旧提交已确认完成且尚未被新帧写入，按该槽记录的旧 `submittedFrame` 读取并暂存 8B 计数，同时独立收取已完成的 GPU 时间戳并按 `submittedFrame` 关联；
   - 上传本帧槽 `LightGpu`、执行可选 CPU 视锥剔除、更新本帧槽 Overlay VB/IB。
   - 若为 `EditorViewport` 模式且离屏视口有效，场景 3D 视图不依赖 Swapchain 尺寸，可在此阶段完成构图准备（失败则直接 `renderer.cancelFrame()`，不牵涉 Swapchain 图像）。
3. **阶段 3 — 取得输出图像（Acquire）**：
   - 调用 `swapchain.acquireNextImage()`；
   - 若返回 `OutOfDate` / `Minimized` 或错误：立即调用 `renderer.cancelFrame()` 释放活跃帧状态（此时尚未持有可用图像，不触发 abandoned-acquire 逻辑），必要时按当前尺寸重建 Swapchain 并返回 `Retry` 或错误。
4. **阶段 4 — 构图收尾与提交（`endFrame`）**：
   - Direct 模式对 `swapchainTarget` 调用 `renderView()`，Editor 模式对 `swapchainTarget` 调用 `renderOverlay()`；
   - 按需挂载 `capture.addToGraph(...)` 与 `telemetry.addReadbackToGraph(...)`；
   - 调用 `auto sync = renderer.endFrame(swapchain)`。
5. **阶段 5 — 呈现（`Present`）与结果收集**：
   - 仅在 `endFrame()` 成功后，向 `capture.onSubmitted(ticket, *sync)` 与 `telemetry.onSubmitted(slotInfo, *sync)` 发布提交完成点；
   - 调用 `swapchain.present(acquired.imageIndex)`；
   - 同步捕获模式下由调用方在呈现后显式等待并解码结果；正常渲染帧不执行同步等待。

### 3.3 失败恢复与错误分级矩阵

**不能将 `Swapchain::resize()` 视为无条件成功的取消操作。** 必须按“提交前 / 提交后”明确区分状态机与失败出口：

| 失败发生阶段 | 是否持有 Acquire 图像 | GPU 是否已接收提交 | 必须执行的恢复动作 | 恢复本身失败时的语义 |
| --- | --- | --- | --- | --- |
| **阶段 1（Acquire 前校验）** | 否 | 否 | 无状态副作用，直接返回错误或 `Retry` | 不适用 |
| **阶段 2（`prepareFrame` 后、Acquire 前）** | 否 | 否 | `capture.onAborted()`（若已建票据）→ `renderer.cancelFrame()` | 返回原始错误，会话保持可继续 |
| **阶段 3（Acquire 失败 / `OutOfDate` / `Minimized`）** | 否 | 否 | `renderer.cancelFrame()`；`OutOfDate` 时尝试重建 Swapchain | 重建成功返回 `Retry`；重建返回不可恢复错误时标记呈现失效并返回错误 |
| **阶段 4（Acquire 后、`endFrame` 提交前/提交失败）** | **是** | 否 | `capture.onAborted()` → `renderer.cancelFrame()` → 尝试 `swapchain.resize(extent)` 清理 abandoned-acquire | **若 `resize()` 成功**：返回原业务错误，允许下一帧继续尝试呈现；<br>**若 `resize()` 亦失败**：保留原始错误并附带/升级恢复失败错误，将交换链标记为不可继续呈现，拒绝后续呈现直至重建或关闭 |
| **阶段 5（`endFrame` 提交成功后、`Present` 异常）** | 已交回或待消费 | **是** | **严禁 `cancelFrame()`**；**严禁撤销已提交终态与 `SyncPoint`**；**严禁提前复用已提交的捕获槽位**（捕获缓冲继续受 `SyncPoint` 保护） | 按 Present 返回分级处理（见下表） |

**`Present` 返回结果分级契约**：

- `SwapchainStatus::Ok` / `Suboptimal`：本帧完成（`Suboptimal` 可标记下帧尺寸协商时重建，不中断本帧）。
- `SwapchainStatus::OutOfDate` / `Minimized`：**可重试**，返回 `PresentStatus::Retry`（已提交工作及捕获票据仍受 `SyncPoint` 保护，按正常路径收敛）。
- `DeviceLost` / `SurfaceLost` / 不可恢复驱动错误：**不可重试**，必须返回错误并停止继续呈现，交由调用方进入会话错误收敛与关闭流程。

---

## 4. 关键子组件设计细则

### 4.1 `OverlayResources`：严格遵守 C++ 类型访问规则

针对旧 `rhi::OverlayVertex` 与新 `render::OverlayVertex` 的边界转换，**禁止**以“大小、对齐和成员偏移相同”为由对两个独立结构体使用 `reinterpret_cast` 构造另一种对象类型的 `std::span`（`static_assert` 不能绕过 C++ `[basic.lval]` 严格别名与对象生命周期规则）。

按优先级采用以下安全方案：

1. **首选（推荐在 T77 批 2 或旧 `RhiSession` 退场时收口）**：全仓统一使用同一个 `OverlayVertex` 定义（以 `render::OverlayVertex` 为唯一真源；若旧 `rhi` 头仍需短期兼容，使用 `using` 类型别名指向同一结构体）。
2. **过渡次选**：在需要保留两种独立类型期间，使用显式逐元素字段转换，并在 `OverlayResources` 内持有可复用的转换 `std::vector` 缓冲以消除每帧重复堆分配。
3. **仅 GPU 缓冲上传路径**：向 `rhi::BufferStore::write()` 写入顶点数据时直接传入 `std::as_bytes(span)` 字节视图，绝不将其重新解释为另一结构体数组供 CPU 访问。

同时保留既定校验契约：每帧在 Acquire 之前完成全部 `OverlayTextureId` 代数与占用校验（含字体槽、视口槽、用户纹理槽），非法或过期句柄直接返回 `InvalidArguments`。

### 4.2 `FrameCapture`：元数据完整性与未来异步池背压契约

**T77 批 1 必做项（先落地结构与元数据修复）**：

- 抽离捕获请求、Graph Transfer Copy 节点声明与读回解码为独立 `render::FrameCapture`；
- 每次捕获票据必须固化当帧完整解码上下文，避免离屏尺寸误用，并为后续异步解码堵死状态竞态：
  - 实际采样的视图尺寸（`sceneExtent`）与交换链/输出尺寸（`outputExtent`）；
  - 当帧相机矩阵或解码所需参数；
  - 视图 ID、目标像素格式（用于 BGRA/RGBA 解码）与提交身份（`submittedFrame` / `rhi::SyncPoint`）；
  - 附件探针布局、偏移与有效字节数；
  - 若请求间接可见性（`IndirectVisibility`），固化当帧 `std::shared_ptr<const SceneResources>`（或轻量 `objectIds` 快照），确保将来异步解码期间发生场景替换时不会读到新场景的 `objectIds`。
- 明确区分 `onSubmitted(ticket, syncPoint)` 与 `onAborted(ticket)` 两条终结路径；
- 保持当前产品与测试行为：正常帧无请求时不追加 Transfer Pass、不做任何同步等待；调用方请求同步截图时显式等待对应 `SyncPoint` 后再解码。

**后续扩展完整异步捕获池时的刚性约束（不塞进 T77，留作契约）**：

1. **首次请求前不分配读回缓冲**，避免常规会话启动产生无谓显存占用；
2. **无请求时不追加读回 Pass**；
3. **已完成但尚未被调用方消费的结果仍占用槽位**，避免旧结果被静默覆写；
4. **池满时明确返回 `Busy` 错误/状态**，不覆盖旧结果、不暗中无限扩容；
5. **提供显式回收（`releaseUnused()`）或按空闲帧数阈值自动回收策略**，保证首次捕获后的读回显存可控释放；
6. `maxFramesInFlight + 1` 可作为默认初始槽数参考，不假设其对所有高频捕获节奏都必然充足。

### 4.3 `FrameTelemetry`：按帧身份分离收取与关联

当前 [RuntimeRenderer.cpp](../../engine/runtime/src/RuntimeRenderer.cpp) 已在 `prepareFrame()` 后、覆写本槽前调用过一次 `recordHarvestedGpuTiming(renderer->lastGpuTimings())`，因此不能仅凭“两个帧槽”推断必然存在错位；但原实现仍存在两个结构缺陷：一是把槽级计数与“最新完成时间戳”耦合在单次回调中，二是靠 Pass 名称字符串硬编码分类。

拆分后的 `FrameTelemetry` 遵守以下分离收取与关联规则：

1. **帧槽计数与时间戳分离收取**：
   - 最新完成的时间戳（`lastGpuTimings()`）**不一定**属于当前正准备复用的 `slotIndex`；**严禁**假设两者对应同一帧。
   - **帧槽计数收取**：每个帧槽记录自己上一次提交的 `submittedFrame` 与 `indirectCapacity`；当 `prepareFrame()` 确认该槽旧提交已完成、且新帧尚未写入该槽之前，立即读取该槽 8B `indirectCountsReadback` 并存入按 `submittedFrame` 索引的 CPU 侧暂存表。
   - **GPU 时间戳收取**：独立收取已完成的 `rhi::GpuTimingFrame`，以其自带的 `submittedFrame` 作为主键。
   - **按帧身份关联**：当同一 `submittedFrame` 的时间戳（以及按配置启用的计数元数据）齐备时，合并产出最终统计记录并推进给调用方。
2. **保留动态 Pass 列表**：内部保留完整的动态 `rhi::GpuTimingFrame`（适配未来新增的 Bloom/GTAO/Transparent/DebugLine Pass 与 Profiler 面板）；旧固定字段 `rhi::GpuFrameTimings` 仅作为兼容映射视图保留。
3. **Benchmark 完整样本核查点（批 3 专项核对）**：当前 RHI `lastGpuTimings()` / `harvestGpuTimings()` 一次只返回最新完成帧；若 Benchmark 验收要求不丢任何一帧的完整 GPU 时间戳序列，在批 3 需核查并按需在 RHI 层补齐已完成时间戳队列接口，再接入 `FrameTelemetry`。

### 4.4 `ViewportTargets`：持久目标与瞬态附件隔离

- `ViewportTargets` 仅管理跨 Pass / 跨帧持久的离屏显示输出图像（如编辑器视口最终颜色纹理）、当前尺寸、代数与可用状态；
- GBuffer、深度、阴影图与 HDR 中间缓冲继续由 `RenderGraph` 通过 `rhi::TransientImagePool` 瞬态借还与别名复用，不迁入 `ViewportTargets`；
- T77 保持单编辑器主视口最小实现；多视口表（如缩略图、材质预览）待后续实际消费者出现后再扩展。

---

## 5. 推荐文件组织

以下路径为候选组织，实施时与现有命名规范统一：

```text
engine/runtime/src/
  RuntimeRenderer.h/.cpp          # 会话、WSI、组件组装与 Acquire/Present 适配

engine/render/
  include/render/
    Renderer.h                    # 薄执行核（前向声明 rhi::Swapchain，返回 FrameSlotInfo）
    View.h                        # ViewDesc / CameraData / RenderOutputTarget
    OverlayData.h                 # OverlayVertex / OverlayDrawData（逐步统一旧 rhi 类型）
    ViewportTargets.h             # 离屏持久视口目标管理
    OverlayResources.h            # 字体与 UI 纹理注册表、每槽 VB/IB、OverlayPassInputs 构建
    FrameCapture.h                # 捕获请求、元数据票据、结果值契约与组件接口
    FrameTelemetry.h              # 计数/计时分离收取与按帧身份关联组件

  src/
    Renderer.cpp                  # 薄执行核
    RenderPipeline.cpp            # 效果编排
    frame/
      ViewPreparation.h/.cpp      # 相机矩阵、视锥、LightGpu 打包（纯函数）
      ViewportTargets.cpp
      OverlayResources.cpp
      FrameCapture.cpp
      FrameTelemetry.cpp
    world/
      SceneResources.cpp
      EnvironmentResources.cpp
    passes/
      ...                         # 沿用现有自治 Pass
```

---

## 6. 关闭顺序与残留资源协议

会话关闭固定按以下逆序执行，确保任意在途提交或等待失败都有确定归属：

1. 停止后台发布（由 `RuntimeSession` 停环境/资产后台任务）；
2. 若存在未提交活跃帧，执行 `capture.onAborted()` 与 `renderer.cancelFrame()`；
3. 调用 `renderer.close()` 收敛各帧槽在途提交的队列等待；
4. 释放平级组件与业务快照资源（`FrameCapture`、`FrameTelemetry`、`OverlayResources`、`ViewportTargets`、`SceneResources`、`EnvironmentResources`）；
   - **等待失败保护**：若步骤 3 队列等待失败（如 `DeviceLost` 或注入的等待错误），遵循 RHI 残留资源协议——不伪报 `resourcesReleased = true`，并将错误与残留资源汇总透传至 `CloseResult`。
5. 关闭并销毁 `rhi::Swapchain`；
6. 关闭并销毁 `rhi::Device`；
7. 关闭 OS `Window` 与诊断会话。

---

## 7. 分批落地顺序与验收口径

### 7.1 实施顺序（每批保持真实应用与回归可运行）

1. **第 1 批 — 拆 `FrameCapture` 与捕获元数据**：
   - 将截图、GBuffer 探针与间接可见性读回从 `RuntimeRenderer.cpp` 拆至 `render::FrameCapture`；
   - 修复探针尺寸、相机快照、像素格式与 `SceneResources` 身份固化；
   - 接入 `onSubmitted` / `onAborted` 边界，确保正常帧无读回 Pass 且无同步等待。
2. **第 2 批 — 拆 `ViewportTargets` 与 `OverlayResources`，完善 Acquire 前后恢复**：
   - 拆出离屏视口目标与 UI 纹理注册/每槽 VB/IB，按第 4.1 节采用合规的 `OverlayVertex` 类型统一或复用转换缓冲；
   - 将 `prepareFrame()` 与非 Swapchain 准备工作前移至 Acquire 之前，落地第 3.3 节两段失败恢复与 `Present` 错误分级（含 `resize()` 恢复失败路径）。
3. **第 3 批 — 拆 `FrameTelemetry` 与 `ViewPreparation`，收薄 `RuntimeRenderer`**：
   - 拆出 `FrameTelemetry` 实现帧槽计数与 GPU 时间戳分离收取、按 `submittedFrame` 关联，并核查 Benchmark 完整时间戳样本需求；
   - 下沉相机与 `LightGpu` 打包至 `ViewPreparation`；
   - 推行 `FrameParams` 消除重复 setter 状态镜像，收薄 `RuntimeRenderer`。
4. **后续按需扩展（不在 T77 范围）**：
   - 按第 4.2 节背压契约扩展并发异步捕获池；
   - 按实际编辑器/预览需求扩展多视口表与 E3 像素拾取通道；
   - 按 [04](04-render与RenderGraph.md) / [06](06-runtime与editor.md) 演进至 `RenderWorld` 与 `FrameCoordinator`。

### 7.2 验收口径

**硬性验收标准**：

- **单一所有权**：每份 GPU/CPU 状态只有一个明确所有者与销毁路径，无跨文件传入 `RuntimeRenderer::Impl`；
- **失败可恢复与错误收敛**：覆盖 Acquire 前参数/过期纹理拒绝、Acquire `OutOfDate` 后 `cancelFrame` 恢复、post-Acquire 提交前失败恢复（含 `resize()` 成功与失败两条路径）、post-Submit `Present` 失败/`OutOfDate` 不撤销已提交状态与 `SyncPoint`、关闭等待失败正确回报残留资源；
- **真实入口零回归**：产品直出模式、编辑器离屏视口（resize / 0×0 折叠 / F11 / 色彩一致）、不同窗口与视口尺寸下的探针解码、Benchmark 统计与关闭流程全部通过；
- **新增效果隔离**：新增由既有硬件原语表达的渲染 Pass 时无需修改 `RuntimeRenderer`。

> 注：代码行数目标（如收薄后的 `RuntimeRenderer.cpp` 体量）和“缩小 post-Acquire 失败面”属于职责过载提醒与设计预期，不作为硬性验收门槛，也不在实测前写作已验证结论。
