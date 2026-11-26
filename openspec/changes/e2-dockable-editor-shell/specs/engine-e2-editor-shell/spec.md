<!-- Generated from proposal.md; source-sha256: 172bb9fe3ff33cab7a9d581bad001dbf304b7628049aa9df741c0f87fe38910b. Do not edit. -->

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
