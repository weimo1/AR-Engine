# E2 详细技术设计（E2a 离屏视口与多纹理 Overlay + E2b 停靠工作台）

本设计依据 [架构接口与诊断](../../../docs/第二阶段/架构接口与诊断.md)、[E2a 离屏视口与多纹理](../../../docs/第二阶段/E2a离屏视口与多纹理.md)、[E2b 编辑器工作台](../../../docs/第二阶段/E2b编辑器工作台.md) 与 [模块设计模板](../../../docs/modules/模块设计模板.md) 编制，冻结 E2 实施的公开/私有接口、资源所有权、GPU 内存与描述符槽布局、色彩转换矩阵、在途退役时序、错误分类与可观测性埋点。

---

## 1. 模块依赖、所有权与代码组织

模块编译依赖保持单向不变：`core ← rhi ← render`，`runtime` 组合 `core / scene / assets / platform / render / rhi`，应用层 `ar_engine`（含私有 `examples/triangle/editor/`）私有链接 `imgui`（`imgui[docking-experimental]`）。**严禁** ImGui 头文件进入 `engine/` 任何目标，**严禁**把 EnTT entity 或可变 `SceneNode*` 暴露给 UI。

```mermaid
flowchart TD
    APP["ar_engine + examples/triangle/editor/* (私有链接 ImGui Docking)"] --> RT["ar_runtime (组合门面 / PImpl)"]
    APP --> RN["ar_render (值类型 / 相机 / Graph)"]
    RT --> SC["ar_scene (EnTT 私有, 无 ar_assets 依赖)"]
    RT --> AS["ar_assets"]
    RT --> PL["ar_platform (单窗口事件泵)"]
    RT --> RN
    RT --> RHI["ar_rhi (Vulkan 1.3 Set & 1.4 Heap 私有)"]
    RN --> RHI
    RHI --> CORE["ar_core (Error / Diagnostics / JobSystem / Profile)"]
    RT --> CORE
```

### 1.1 E2a 与 E2b 文件清单与所有权

| 模块 / 文件 | 新增/变更 | 所有者与职责 |
| :--- | :--- | :--- |
| `engine/rhi/include/rhi/Overlay.h` | 扩展 | 公开值类型：`OverlayTextureId`、`pack/unpackOverlayTextureId`、`SceneOutputMode`、`ViewportRequest`、`ViewportSnapshot`、`ViewportRect`、`computeViewportRenderExtent`、`mapPanelPointToViewportPixel`、`OverlayTextureDesc`、`OverlayDrawCommand::texture` |
| `engine/rhi/include/rhi/PresentationGraph.h` | 扩展 | 新增 `PresentationImage::ViewportColor`；`PresentationGraphInput` 新增 `editorViewport`、`viewportActive` |
| `engine/render/src/PresentationGraph.cpp` | 扩展 | `EditorViewport` 活跃分支（Display → `ViewportColor` → Overlay 采样 + 清除 `Output`）与折叠 `0×0` 分支（跳过 3D Pass、保留 Overlay 与单图 Copy） |
| `engine/rhi/src/vulkan/binding/DescriptorHeapLayout.h` | 扩展 | Overlay 外部图像槽由 1 扩至 **65 槽**（271 字体 + 272..273 视口双帧槽 + 274..335 62 用户纹理），`kHeapTotalSceneImages = 336` |
| `engine/rhi/src/vulkan/ViewportResources.h/.cpp` | 新增（私有） | `Presentation` 通过 `std::shared_ptr<ViewportResources>` 持有每代视口：双帧槽 `depth` / `gbuffer[3]` / `hdr` / 可选 `viewportColor`、`PresentationStates` 与 Set 模式独立 `VkDescriptorPool`/`directSet`/`displaySet` |
| `engine/rhi/src/vulkan/OverlayDraw.h/.cpp` | 升级（私有） | `Presentation` 独占；维护 64 项逻辑纹理表（代数校验）、65 个 Set 描述符集或 Heap push-index 映射（Heap 零传统描述符对象）、按 draw 切换绑定、双位色彩标志与纹理退役 |
| `engine/rhi/src/vulkan/Presentation.h/.cpp`、`PresentationPasses.cpp`、`PresentationCapture.cpp`、`PresentationGraph.cpp` | 升级（私有） | 场景管线改动态 `Viewport`/`Scissor`；分离 `m_directViewport` / `m_editorViewport` / `m_retiredViewports` 与 `Frame::boundViewport` 保活；`writeLightingFrame` / `cullCpu` / `record` / `copyRawProbes` 统一按 `sceneExtent` 工作 |
| `engine/rhi/include/rhi/RhiSession.h` & `engine/rhi/src/vulkan/RhiSession.cpp` | 扩展 | 暴露 `setSceneOutputMode`、`configureViewport`、`viewportSnapshot`、`registerOverlayTexture`、`unregisterOverlayTexture` |
| `engine/runtime/include/runtime/StaticSceneSession.h` & `.cpp` | 扩展 | 维护递增的 `sceneGeneration`（切场景递增）与 `revision`（同场景编辑递增） |
| `engine/runtime/include/runtime/RuntimeSession.h` & `.cpp` | 扩展 | 透传视口与多纹理 UI API；新增值快照 `sceneOutline()`（按 `(sceneGeneration, revision)` 缓存，普通帧零重建）与 `recentDiagnostics()` |
| `shaders/overlay.vert`、`shaders/overlay.frag` | 升级 | 24B Push Constant：`scale`、`translate`、`flags`（bit0 目标 sRGB 解码、bit1 纹理 sRGB 解码）、`textureSlot`（Heap push index） |
| `examples/triangle/AppPaths.h/.cpp`、`main.cpp` | 扩展 | 新增 `--pure-viewport` 启动开关；零参交互启动默认进入 `EditorShell`（`EditorViewport`），`--hidden` / `--screenshot` / `--gbuffer-probes` / `--benchmark` 保持 `Direct` 直出 |
| `examples/triangle/editor/EditorTypes.h`、`EditorPreferences.h/.cpp`、`EditorShell.h/.cpp` 及 5 面板实现 | 新增（应用私有） | 单窗口 ImGui Docking 工作台、Windows 中文字体回退、五大面板（`SceneView` / `Hierarchy` / `Inspector` / `RendererInfo` / `Console`）、`F11` 纯画面切换与布局持久化 |

---

## 2. E2a 核心接口、物理槽布局与色彩矩阵

### 2.1 公开值类型与签名（`rhi` & `runtime`）

```cpp
// engine/rhi/include/rhi/Overlay.h
struct OverlayTextureId {
    std::uint32_t index = 0u;      // 0 = font, 1 = offscreen viewport, 2..63 = user textures
    std::uint32_t generation = 0u; // 0 = invalid; incremented on register / viewport recreate
    [[nodiscard]] constexpr bool valid() const noexcept { return generation != 0u; }
    constexpr bool operator==(const OverlayTextureId&) const noexcept = default;
};
inline constexpr std::uint32_t kOverlayTextureCapacity = 64u;
inline constexpr OverlayTextureId kFontOverlayTextureId{0u, 1u};

enum class SceneOutputMode : std::uint8_t { Direct = 0u, EditorViewport = 1u };
struct ViewportRequest { std::uint32_t width = 0u; std::uint32_t height = 0u; };
struct ViewportSnapshot {
    OverlayTextureId texture{};
    std::uint64_t generation = 0u;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    bool available = false;
};
struct ViewportRect { float x = 0.F; float y = 0.F; float width = 0.F; float height = 0.F; };
struct OverlayTextureDesc {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::vector<std::uint8_t> rgba;
    bool srgb = true;
};

// RuntimeSession / RhiSession（主线程调用）
std::expected<void, core::Error> setSceneOutputMode(SceneOutputMode mode);
[[nodiscard]] SceneOutputMode sceneOutputMode() const noexcept;
std::expected<ViewportSnapshot, core::Error> configureViewport(ViewportRequest request);
[[nodiscard]] ViewportSnapshot viewportSnapshot() const noexcept;
std::expected<OverlayTextureId, core::Error> registerOverlayTexture(const OverlayTextureDesc& desc);
std::expected<void, core::Error> unregisterOverlayTexture(OverlayTextureId id);
```

- `ImTextureID` 编解码对称：`packOverlayTextureId(id) = (uint64_t(generation) << 32) | index`，严禁将原生指针或物理槽号直接塞入 `ImTextureID`。
- 三尺寸映射公式：
  - `renderExtent = {clamp(round(panelRect.width * fbScaleX), 1, maxExtent), clamp(round(panelRect.height * fbScaleY), 1, maxExtent)}`（任一维度 `<= 0` 或非有限返回 `{0, 0}`）。
  - `viewportPixel = {(screenX - panelRect.x) / panelRect.width * renderExtent.width, (screenY - panelRect.y) / panelRect.height * renderExtent.height}`（面板外或零尺寸返回 `std::nullopt`）。

### 2.2 Vulkan 1.4 Descriptor Heap 与 1.3 Descriptor Set 槽位布局

| 图像区间 | 起始槽 | 槽数 | 用途 | 绑定方式（1.4 Heap） | 对应 1.3 Set 机制 |
| :--- | ---: | ---: | :--- | :--- | :--- |
| Static Scene Textures | `0` | `256` | 静态场景材质贴图 | Constant offset array | `SetBindingTable` |
| Frame Attachments (Slot 0/1) | `256` | `10` | 每槽 5 图：Albedo/Normal/Material/Depth/HDR | Push index (`frameSlot * 5`) | `ViewportResources::lightingPool` 每槽 `directSet`/`displaySet` |
| Environment IBL | `266` | `3` | Diffuse / Specular / BRDF LUT | Constant offset | `directSet` bindings `4..6` |
| Shadow Depth (Slot 0/1) | `269` | `2` | 方向光阴影深度图 | Push index (`frameSlot`) | `directSet` binding `7` / `displaySet` binding `5` |
| **Overlay Font** | **`271`** | **`1`** | 逻辑索引 `0`（ImGui 字体图集） | Push index `pc.textureSlot = 0`（基址 `271`） | `OverlayDraw::m_sets[0]` |
| **Overlay Viewport (Slot 0/1)** | **`272`** | **`2`** | 逻辑索引 `1`（逐帧槽 `ViewportColor`） | Push index `pc.textureSlot = 1 + frameIndex` | `OverlayDraw::m_sets[1 + frameIndex]` |
| **Overlay User Textures** | **`274`** | **`62`** | 逻辑索引 `2..63`（用户纹理 / 未来缩略图） | Push index `pc.textureSlot = 3 + (index - 2)` | `OverlayDraw::m_sets[3 + (index - 2)]` |
| **合计图像槽** | — | **`336`** | `kHeapTotalSceneImages = 336`（缓冲 `10`、采样器 `4` 不变） | Sampler Heap 槽 `2`（linear clamp） | 共享不可变 linear clamp `m_sampler` |

- `OverlayPushGpu`（`static_assert(sizeof(OverlayPushGpu) == 24u)`）：
  - `offset 0..15`: `float scaleX, scaleY, translateX, translateY`
  - `offset 16`: `uint32_t flags`（`bit 0` = `decodeTargetSrgb`；`bit 1` = `decodeTexelSrgb`）
  - `offset 20`: `uint32_t textureSlot`（Heap `VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT` 偏移 `20u`，步长 `plan.imageStride`，采样器固定槽 `2`）

### 2.3 色彩空间真值表（消除重复 Gamma / Tone Map）

`ViewportColor` 优先选用与 `m_swapchain.format` 相同的格式（检查 `VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT`），不支持时回退至同 sRGB 属性的 `R8G8B8A8_SRGB` 或 `R8G8B8A8_UNORM`。

| Swapchain 格式 | 采样源类型 | DisplayPass `encodeSrgb` | `flags` (`bit0:inColor`, `bit1:texel`) | 结果验证 |
| :--- | :--- | :---: | :---: | :--- |
| `*_SRGB` | Font Atlas (`R8G8B8A8_UNORM`) | N/A | `bit0=1, bit1=1` | 与 P6/P7 原 Overlay 完全一致 |
| `*_SRGB` | User RGBA8 (`srgb=true`, `UNORM`) | N/A | `bit0=1, bit1=1` | sRGB 贴图转线性后由 HW 编码，准确还原 |
| `*_SRGB` | User RGBA8 (`srgb=false`, `UNORM`) | N/A | `bit0=1, bit1=0` | 线性数据直通 |
| `*_SRGB` | `ViewportColor` (`*_SRGB`) | `0`（输出线性，HW 编码 sRGB） | `bit0=1, bit1=0`（采样器 HW 解码线性） | `inColor=(1,1,1)`，像素与 `Direct` 精确一致，**无重复 gamma** |
| `*_SRGB` | `ViewportColor`（回退 `*_UNORM`） | `1`（shader 编码 sRGB） | `bit0=1, bit1=1` | shader 解码回线性再由 HW 编码，无重复 gamma |
| `*_UNORM` | 任意源（`ViewportColor` 亦为 `*_UNORM`） | `1`（shader 编码 sRGB） | `bit0=0, bit1=0` | `inColor * texel` 直出，与 `Direct` 精确一致 |

---

## 3. 所有权类图与在途退役时序

```mermaid
classDiagram
    class Presentation
    class SwapchainResources
    class ViewportResources
    class Frame
    class OverlayDraw
    Presentation *-- SwapchainResources
    Presentation *-- OverlayDraw
    Presentation *-- Frame : 2 in-flight slots
    Presentation o-- ViewportResources : m_directViewport / m_editorViewport / m_retiredViewports
    Frame --> ViewportResources : shared_ptr boundViewport 保活
    OverlayDraw ..> ViewportResources : 仅在当前槽空闲后写入本槽 descriptor
```

```mermaid
sequenceDiagram
    participant APP as EditorShell
    participant P as Presentation
    participant V1 as 旧 ViewportResources (Gen N)
    participant V2 as 新 ViewportResources (Gen N+1)
    participant GPU as GPU Queue

    Note over P,GPU: Frame 0 仍在途采样 V1.slot[0]（Heap 槽 256..260 & 272）
    APP->>P: configureViewport(newW, newH)
    P->>P: 校验尺寸与退役队列上限 (<= 2 代)
    P->>V2: 分配双帧槽图像/视图与 Set 池（不覆写 Heap 槽）
    V2-->>P: 候选完整就绪
    P->>P: m_retiredViewports.push_back(V1); m_editorViewport = V2
    Note over P: Frame 0 仍安全持有 V1 且 Heap 槽 272 未被改动
    APP->>P: presentFrame(Frame 1)
    P->>GPU: drain(Frame 1 fence)
    P->>P: 释放 Frame 1 旧 boundViewport；清理 use_count==1 的退役代
    P->>P: 仅刷新 slot 1 的 Heap 槽 (261..265 & 273) 指向 V2.slot[1]
    P->>P: Frame 1.boundViewport = V2
    P->>GPU: 录制 Shadow/Geometry/Lighting/Display(V2.slot[1]) -> Overlay(采样 V2.slot[1] 写入 Output) -> Present
    Note over P,GPU: 下次轮到 Frame 0 时 drain(Frame 0) 完成 -> 释放 V1 最后引用 -> 销毁 V1 全部 VkImage/View/Pool
```

### 3.1 退役预算与失败回滚策略

- **同帧合并与复用**：若 `request` 与当前 `m_editorViewport` 尺寸相同，直接返回当前 `ViewportSnapshot`（零分配）；若 `width == 0 || height == 0`，将当前 `m_editorViewport` 移入 `m_retiredViewports`（不阻塞等待）并返回 `available = false`。
- **有界退役队列**：`kMaxRetiredViewports = 2u`（对应双帧槽最多同时存在 1 个活跃代 + 2 个在途退役代）。若高频连续拖拽导致 `m_retiredViewports.size() >= 2`，先尝试无阻塞回收已完成 fence 的帧，若仍满则仅等待最早持有退役代的在途帧 fence 后回收，确保峰值显存严格有界。
- **候选失败回滚**：创建 `ViewportResources` 任一步骤失败时，立即释放该候选的全部附件与池，**保持原有 `m_editorViewport` 与 `available` 状态不变**并返回可定位 `core::Error`。
- **字体与用户纹理替换**：`uploadOverlayFont` 与 `unregisterOverlayTexture` 在释放旧图像前确保引用该槽的在途帧已结束，并在 Heap 模式下通过 `resetExternalImageSlotToDefault` 重置空槽，防止任何悬垂描述符；若 `OverlayDraw::prepareFrame` 遇到无效或过期代数的 `OverlayTextureId`，立即返回 `ErrorCategory::InvalidArguments` 且拒绝录制。

---

## 4. E2b 工作台、选择代数与单事件泵输入路由

### 4.1 `RuntimeSession` 值快照与 `EditorShell` 数据交接

```cpp
// engine/runtime/include/runtime/RuntimeSession.h
struct SceneOutlineNode {
    std::uint64_t id = 0u;
    std::uint64_t parentId = 0u;
    std::string name;
    bool hasMesh = false;
    bool visible = true;
    bool castShadows = true;
};
struct SceneOutline {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t revision = 0u;
    std::vector<SceneOutlineNode> nodes;
};

// RuntimeSession 新增读接口（均返回拥有值或 const 引用，零锁持有于 UI 渲染期）
[[nodiscard]] const SceneOutline& sceneOutline() const noexcept;
[[nodiscard]] core::LogRingSnapshot recentDiagnostics() const;
```

- `StaticSceneSession` 在 `open()` 成功时递增 `sceneGeneration` 并重置 `revision = 1`；任何同场景编辑操作递增 `revision`。`RuntimeSession` 缓存 `SceneOutline`，仅在 `(sceneGeneration, revision)` 变化时重建一次，常规帧 O(1) 返回。
- `EditorSelection{std::uint64_t sceneGeneration = 0u; std::uint64_t objectId = 0u;}`：当 `outline.sceneGeneration != selection.sceneGeneration` 或 `objectId` 不存在于大纲中时自动清空选择。

### 4.2 单事件泵每帧顺序与输入状态机

1. `RuntimeSession::pollFrameInput()`（每帧只泵一次 GLFW 事件）。
2. `EditorShell::tick(deltaSeconds, frameInput, snapshot, outline, consoleSnapshot)`：
   - 同步显示尺寸/DPI 与平台事件到 ImGui；处理快捷键 `F11`（切换 `Direct ↔ EditorViewport`，切换前保存/恢复工作台布局）。
   - 在工作台模式下构建全窗 `DockSpace` 与五大面板：
     - **顶部菜单栏**：`File`（Save/Load Preset、Exit）、`View`（5 面板显示开关、Reset Layout、Pure Viewport `F11`）、`Render`（Debug View 0..5 快速切换）。
     - **`Scene View`**：读取内容区 `ViewportRect` 计算下一帧 `ViewportRequest`，以 `ImGui::Image(packOverlayTextureId(viewport.texture), contentSize)` 渲染离屏场景；记录 `hovered` / `focused` 与精确面板矩形。
     - **`Hierarchy`**：按 `parentId` 组织树状列表，每个节点 `PushID(node.id)` 保证同名节点独立选中，显示节点名（UTF-8 安全裁剪）与 `[Mesh]`/`[Group]` 标识。
     - **`Inspector`**：选中节点时只读展示 ID / Name / Parent / Transform / MeshRenderer（visible/castShadows）；同时提供渲染参数区（曝光 EV、方向光方向/颜色/强度/阴影开关、6 通道 Debug View、重置相机与观测预设保存/加载），改动经 `EditorFrameActions` 交由 `main.cpp` 调用既有 `RuntimeSession` setter 校验并回显错误。
     - **`Renderer Info`**：展示绑定路径（1.3 Set / 1.4 Heap）、设备名、交换链尺寸与视口渲染尺寸、活跃实例数、最近完成帧 CPU/GPU 各 Pass 耗时（带缺测原因说明）与固定 120 帧耗时折线图。
     - **`Console`**：按 `lastSequence` 增量合并 `LogRingSnapshot` 副本（读锁早已在 `recentDiagnostics()` 释放），支持级别过滤（Debug/Info/Warning/Error）、关键字过滤、清空视图与 `droppedCount` 展示，**绝不在绘制 Console 时反向写日志**。
   - **相机输入仲裁规则（纯 CPU 可单测 `EditorInputRouter`）**：
     - 仅当鼠标悬停在 `Scene View` 内容区（或纯画面 `Direct` 模式且未被 UI 捕获）时按下右键才进入 `cameraRoamActive = true`。
     - 进入漫游后**保持焦点直到右键释放或窗口失焦/隐藏/打开菜单**（光标拖出 `Scene View` 面板边缘不中断、不跳变）。
     - 文本输入激活（`WantTextInput`）或顶部菜单打开时屏蔽键盘漫游（WASD/QE）与快捷键。
     - 退出漫游、窗口失焦或隐藏时立即恢复 `CursorMode::Normal`，并在恢复后的下一帧**丢弃首次光标差值**，避免视角突跳。
3. `RuntimeSession::setUiCapture(...)` → 相机更新 `setCamera(...)` → `configureViewport(...)` → `setSceneOutputMode(...)` → `presentFrame(..., pollEvents = false)`。

### 4.3 中文字体回退、布局持久化与容错

- **Windows 字体回退链**：依次探测 `C:\Windows\Fonts\msyh.ttc`（微软雅黑）→ `C:\Windows\Fonts\msyh.ttf` → `C:\Windows\Fonts\simhei.ttf` → `C:\Windows\Fonts\segoeui.ttf`；均缺失时回退至 ImGui 内置默认字体。仅加载基础拉丁 + 常用中文字符集并限制 atlas 上限 `<= 4096×4096`（实测 `msyh.ttc` 16px 常规字形约 `2048×1024` / `2048×2048`），记录实际选中字体与尺寸到一条 `INFO` 日志（若全部缺失或超限则降级至内置字体并记录 `WARNING`，绝不阻断启动）。
- **布局与偏好文件**：保存在可写输出目录的 `editor_layout.ini` 与 `editor_prefs.json`（先写 `.tmp` 再原子替换）；首次启动或文件损坏/不可写时使用内置确定性 DockBuilder 默认布局（左 `Hierarchy`、中 `Scene View`、右 `Inspector` + `Renderer Info`、下 `Console`），并在界面状态栏展示一次错误提示而非每帧刷屏。

---

## 5. 可观测性（Tracy & GPU Timestamps）与失败分类

- **Tracy CPU 埋点（`AR_ENABLE_TRACY=OFF` 时零开销）**：
  - E2a：`Viewport.Prepare`、`Viewport.Publish`、`Viewport.Retire`、`Overlay.Record`。
  - E2b：`Editor.BuildUi`、`Editor.SceneOutline`、`Console.Snapshot`。
- **GPU Timestamps**：沿用现有 `Shadow / Cull / Geometry / Lighting / Display / Overlay / Total` 7 项区间；折叠 `0×0` 时仅统计实际执行的 `Overlay` 与 `Total`，不伪造未执行的场景耗时。
- **失败分类**：复用现有 `core::Error` 分类（不新增枚举）——无效/过期 `OverlayTextureId`、非法尺寸或超容量返回 `InvalidArguments` / `InvalidState`；Vulkan 创建失败回滚旧代；设备丢失走现有 `Presentation` 终止与安全释放路径。
