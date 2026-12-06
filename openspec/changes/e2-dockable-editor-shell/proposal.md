# E2：停靠式编辑器工作台与独立离屏视口

依据 [第二阶段架构与开发计划](../../../docs/archive/2026-12-05/路线规划/第二阶段架构与开发计划.md)、[架构接口与诊断](../../../docs/第二阶段/架构接口与诊断.md)、[E2a 离屏视口与多纹理](../../../docs/第二阶段/E2a离屏视口与多纹理.md) 与 [E2b 编辑器工作台](../../../docs/第二阶段/E2b编辑器工作台.md)，本变更在 F0 冻结基线（`3a79383`）之上分 **E2a → E2b** 两个切片交付独立离屏渲染视口、固定容量多纹理 2D Overlay 以及零参启动的单窗口 ImGui Docking 工作台，同时保持单 Vulkan 后端、1.3 Descriptor Set 与 1.4 Descriptor Heap 双路径等价、安装包零第三方 DLL，以及隐藏窗口截图与四配置性能基准零退化。

## 范围与交付切片

1. **E2a · 独立离屏视口与多纹理 `OverlayDraw`**
   - **独立代际视口资源**：将 `Depth / GBuffer[3] / HDR / ViewportColor` 从 `SwapchainResources` 拆离至私有 `ViewportResources`（双帧槽），场景管线（Geometry / Lighting / Display）切换为动态 `Viewport` / `Scissor`，拖拽编辑器面板仅重建视口附件而不重建交换链或图形管线。
   - **三尺寸映射与零尺寸安全**：明确窗口逻辑尺寸（ImGui）、交换链像素尺寸（整窗 UI / Present）与 Scene View 离屏渲染像素尺寸（面板内容区 × DPI 缩放，最大夹持 `8192×8192`）；面板折叠或零尺寸返回 `available = false`、跳过 3D 场景 Pass 而不关闭窗口，展开后无缝恢复。
   - **固定容量多纹理 Overlay 与色彩一致**：公开值类型 `OverlayTextureId{index, generation}`、`SceneOutputMode{Direct, EditorViewport}`、`ViewportRequest`、`ViewportSnapshot`、`ViewportRect` 与 `OverlayTextureDesc`；逻辑容量固定 64 项（0 = 字体、1 = 逐帧槽视口、2..63 = 用户纹理），Heap 外部 UI 槽扩展至 65 槽（总图像槽 `336`，零传统描述符池/集），按 draw 切换绑定，拒绝过期代数 ID 与超容量注册；硬件 sRGB / UNORM 色彩转换配对消除离屏重复 gamma 或重复色调映射。
   - **Graph 扩展与在途零竞争退役**：`PresentationGraph` 新增 `PresentationImage::ViewportColor`（`ColorWrite → FragmentSample`）与 `editorViewport`/`viewportActive` 计划；通过 `Frame::boundViewport` 保活、逐帧槽按需刷新 Heap 槽位以及有界退役队列（最多 2 代退役视口）保障上一帧在途条件下连续拖拽缩放、折叠恢复与 `Direct ↔ EditorViewport` 切换零 Validation 错误。
2. **E2b · 停靠式编辑器工作台（`EditorShell` 与五大面板）**
   - **应用私有组合层**：在 `examples/triangle/editor/` 落地具体类型 `EditorShell`、`EditorPreferences` 及五大面板（`SceneViewPanel`、`HierarchyPanel`、`InspectorPanel`、`RendererInfoPanel`、`ConsolePanel`），ImGui 仍私有链接于 `ar_engine`，不向 `engine/` 公开头泄露。
   - **值快照与稳定 ID**：`RuntimeSession` 新增缓存化 `sceneOutline()`（返回 `{sceneGeneration, revision, nodes[id, parentId, name, hasMesh, visible, castShadows]}`，仅在打开/修改场景时递增重建）与 `recentDiagnostics()`（读取 `DiagnosticSession::recentEntries()`）；`EditorSelection{sceneGeneration, objectId}` 切场景自动清空，重名节点用稳定 `uint64_t` ID 独立标识。
   - **单事件泵输入路由与持久化容错**：沿用 `pollFrameInput → UI NewFrame → 面板交互 → setUiCapture → sampleCameraInput → setCamera → presentFrame(pollEvents=false)` 单泵顺序；Scene View 右键漫游拖出面板保持焦点至释放/失焦，失焦/隐藏恢复光标并丢弃首帧差值，文本输入与菜单捕获屏蔽相机；Windows 中文字体回退链（`msyh.ttc → msyh.ttf → simhei.ttf → segoeui.ttf → 默认字体`）+ atlas 尺寸上限；布局/偏好原子保存至用户可写目录，坏文件/不可写自动恢复出厂布局；`F11` 切纯画面并保存/恢复布局；新增 `--pure-viewport` 确定性启动入口，`--hidden` / `--screenshot` / `--gbuffer-probes` / `--benchmark` 保持原 `Direct` 直出路径零退化。

## 明确非目标

- 不引入多原生平台窗口（ImGui Multi-Viewport）或多并发 `Scene View`。
- 不实现 E3 级 3D 线框点选、选中轮廓、`ImGuizmo` 拖拽、分帧槽脏实例更新或撤销重做命令栈。
- 不实现 E1 HDR 天空盒/透明/多光源/后处理或 E4 Content Browser / 缩略图 / CSM。
- 不在 `core`/`rhi`/`render`/`runtime` 公开头暴露 ImGui 类型，不把可变 ECS / `SceneNode` 指针跨帧交给 UI。

<!-- AR:CONTRACT capability=engine-e2-editor-shell -->
## Purpose

为 AR Engine 建立独立生命周期的离屏渲染视口、支持 Vulkan 1.3 Descriptor Set 与 1.4 Descriptor Heap 双路径等价的固定容量多纹理 2D Overlay 管线，以及零参启动的单窗口 ImGui Docking 渲染器工作台，在保证既有直出截图、四配置基准与零第三方 DLL 便携包不退化的前提下支撑后续 E1/E3/E4 可视化调试与场景编辑。

## ADDED Requirements

### Requirement: 独立离屏视口、三尺寸映射与在途安全退役

`ar_rhi`、`ar_render` 与 `ar_runtime` SHALL 将场景附件（Depth/GBuffer/HDR/ViewportColor）从 `SwapchainResources` 拆离为独立代际资源，严格区分窗口逻辑尺寸、交换链像素尺寸与 Scene View 渲染像素尺寸，支持 `SceneOutputMode::Direct` 与 `SceneOutputMode::EditorViewport` 双模式；面板折叠或零尺寸时 SHALL 返回 `available == false`、不分配零宽/零高图像并暂停 3D 场景 Pass 而保持 Overlay 存活；在上一帧仍在途条件下执行连续缩放、折叠恢复、模式切换与窗口 Resize 时，旧代资源与绑定 SHALL 在最后引用帧完成后按有界预算退役且不产生 Vulkan Sync Validation 错误，且同尺寸离屏输出与 `Direct` 直出 SHALL 保持色彩等价（无重复 gamma 或重复色调映射）。

#### Scenario: 离屏视口同尺寸对拍、连续缩放、折叠恢复、F11 切换与双路径退役验收
- **WHEN** `sample-offscreen-viewport-parity` 在 Vulkan 1.3 Descriptor Set 与 1.4 Descriptor Heap 下分别验证同尺寸 `EditorViewport` 与 `Direct` 像素及 GBuffer 探针对拍、上一帧仍在途时连续多次 `configureViewport` 缩放、折叠至 `0×0` 再恢复、`EditorViewport ↔ Direct`（F11）切换、窗口 Resize 及会话关闭
- **THEN** 同尺寸离屏 `Scene View` 采样像素与 `Direct` 输出在色彩与 GBuffer 探针上保持一致（无双倍 gamma），折叠期间 `available == false` 且 Overlay 仍可绘制，连续缩放与切换全过程零 Validation 错误，退役代在关闭时完全释放

### Requirement: 固定容量多纹理 Overlay、双路径等价与非法句柄拒绝

`OverlayDraw` SHALL 以值类型 `OverlayTextureId{index, generation}` 标识逻辑容量为 64 项的 UI 纹理（含固定字体、逐帧槽视口及用户注册纹理），在 Vulkan 1.3 Set 与 1.4 Heap（65 个物理 UI 外部槽、总场景图像槽 336、零传统描述符池/集）下按 draw 切换纹理采样，并在提交绘制前显式拒绝过期代数 ID、未注册索引与超容量注册请求。

#### Scenario: 多纹理注册、过期 ID/超容量拒绝、三尺寸映射与 Graph 屏障校验
- **WHEN** `rhi-overlay-texture-registry` 与 `rhi-descriptor-heap-scene-layout` 校验 `OverlayTextureId` 编解码、64 逻辑容量与 336 物理 Heap 槽布局、三尺寸坐标映射及 `PresentationGraph` 的 `ViewportColor` 屏障与折叠分支，且 `sample-offscreen-viewport-parity` 在 Set/Heap 下绘制两张不同颜色的用户纹理并注入过期 ID 与超容量注册
- **THEN** 两张用户纹理与字体/视口在 Set 与 Heap 两条路径呈现一致颜色，过期 ID 绘制与超容量注册返回明确校验错误且不向 GPU 写入悬垂描述符

### Requirement: 停靠式编辑器工作台、缓存大纲快照与单事件泵输入路由

`ar_engine` SHALL 在交互式零参启动时进入单窗口 ImGui Docking 工作台（顶部菜单、`Scene View`、`Hierarchy`、`Inspector`、`Renderer Info`、`Console`），通过仅在场景修订变化时重建的值类型 `SceneOutline`（含 `sceneGeneration`、`revision` 与稳定 `uint64_t` 对象 ID）驱动层级树与选择状态，按单事件泵顺序处理 Scene View 命中测试、右键漫游焦点保持、失焦光标恢复与文本捕获屏蔽，提供 Windows 中文字体回退链、坏布局/不可写偏好降级恢复及 `F11` 纯画面切换，同时确保 `--pure-viewport`、`--hidden`、`--screenshot`、`--gbuffer-probes` 与 `--benchmark` 保持 `Direct` 直出零退化。

#### Scenario: 编辑器输入路由、大纲选择稳定性、容错恢复与双路径工作台验收
- **WHEN** `editor-input-routing` 与 `editor-layout-and-selection` 验证右键漫游拖出面板保持焦点与失焦恢复光标、文本/菜单吞键屏蔽相机、`SceneOutline` 修订缓存、重名节点稳定 ID 区分、切场景清空选择、中文 UTF-8 名称、坏布局/不可写偏好恢复及 Console 增量日志快照，且 `sample-editor-workbench` 在 Set 与 Heap 下实跑停靠工作台、`F11` 切换与直出对照
- **THEN** 输入路由与选择状态按帧确定一致，坏布局与缺字体优雅降级不阻断主画面，Set 与 Heap 工作台同布局采样一致且 `--hidden`/`--pure-viewport` 维持原直出路径零退化
<!-- /AR:CONTRACT -->
