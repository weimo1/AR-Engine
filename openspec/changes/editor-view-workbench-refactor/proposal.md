# 编辑器 Scene View、Render Settings、View Mode 与 Renderer Info 重构（EV1–EV4）

## 范围

依据 [编辑器开发方案 §8](../../../docs/第二阶段/编辑器开发方案.md#8-scene-view效果设置与性能观察重组)，在保留现有 Dear ImGui、ImGuizmo、DockSpace、`EditorFrameInput`/`EditorFrameActions` 单向数据流、`EditorShell`/`EditorWorkbench`/`CommandService` 与 `RenderConfigStore` 持久化契约的前提下，连续实施：

- **EV1 统一调试视图系统**：建立编辑器私有 `ViewModeCatalog` 与 `ViewModeMenu`，统一管理 `DebugViewMode`、`GtaoDebugView`、`TemporalDebugView`、`TaaDebugView`、`SharpenDebugView`、`HzbDebugView` 与阴影叠层；区分 `Material AO (Baked)` 与 `GTAO`；实现互斥切换、一次返回 `Lit`（零残留隐藏调试状态）、能力/前置状态检查、同帧按域合并编辑与失败保旧；纯调试观察不污染 `user.ini` 与场景文件。
- **EV2 Scene View 重构**：实现紧凑视口工具栏（`Camera ▾`、`Lit / View Mode ▾`、`Show ▾`、`Effects ▾`、`Move/Rotate/Scale`、`More ▾`）、按当前视图按需展示上下文微调栏（HZB Mip、Shadow Cascade Layer、GTAO 模式、快速跳转设置页、返回 `Lit`、图例与冻结状态提示条）以及窄屏折叠；先布局工具栏再计算真实 `sceneViewRect`，确保相机、拾取、Gizmo、资产拖入、DPI、Resize 与 F11 准确且工具栏/弹窗不穿透。
- **EV3 Render Settings 领域拆分**：按 `Lighting`（Sun & Sky / Shadows / Ambient Occlusion）、`Visibility`（Occlusion Culling & HZB / Transparency）、`Post Processing`（Anti-Aliasing / Bloom / Color & Exposure / Sharpen）、`Experiments`（Shader Lab）建立导航概览、跨页搜索与独立领域详情页；100% 迁移所有已有参数与编辑事务（含方向光预览/撤销、HDR 异步加载、23 项 `RenderConfig` 托管键），以 `PushID` 彻底隔离同名 `Depth Bias`，去掉正式 UI 中的开发任务编号，将低频来源/`Inherit`/`Factory` 收入字段上下文菜单，将 `Save Render Config` 固定于面板操作区。
- **EV4 Renderer Info 重组与联动收口**：重构 `RendererInfoPanel` 为 Device/Backend、Frame Summary、GPU Pass Timings、Visibility Statistics、Shadows、Temporal Rendering、Memory 区块，支持点击有效 Pass/效果跳转并聚焦对应 Render Settings 页；保持简洁 Profiler 叠层、真实帧号关联与无数据等待态（禁止伪造 0 ms 或同步等待 GPU），清退无消费者旧 UI 代码。

本变更不引入新渲染算法（不实施 SDSM/大气散射/体积云），不修改 Vulkan/RHI 接口，不引入反射框架或通用 Manager。

## Capabilities

- `editor-view-workbench-refactor`：编辑器统一调试视图目录与互斥切换、Scene View 紧凑工具栏与真实矩形隔离、Render Settings 按效果领域拆分与搜索导航、Renderer Info 分区遥测与效果页联动。

<!-- AR:CONTRACT capability=editor-view-workbench-refactor -->
## Purpose

随着 GTAO、TAA、Sharpen、CSM、HZB 等现代渲染效果落地，编辑器需要将“看什么（Scene View / View Mode）”、“改什么（Render Settings 按效果拆分）”与“花了多少开销（Renderer Info / Profiler）”清晰解耦，形成面向实时渲染算法学习、调试与性能分析的长期工作台。

## ADDED Requirements

### Requirement: EV1 统一调试视图目录、互斥切换与同帧编辑合并

系统 SHALL 在编辑器私有层提供 `ViewModeCatalog` 与 `ViewModeMenu`，将 `Lit`、GBuffer（区分 `Material AO (Baked)` 与 `GTAO`）、Shadows、GTAO、HZB、Motion Vectors、TAA、Sharpen 全部真实调试输出纳入单一数据源供菜单栏、Scene View 工具栏与设置页共用；切换主观察视图时 SHALL 自动清理其余互斥调试字段并设置目标字段，同时按域合并同帧已有编辑（不得互相覆盖）；一次返回 `Lit` SHALL 清除全部替换主画面的调试模式与渲染染色而不修改正式渲染算法、不污染 `user.ini` 或场景脏状态；前置未开启或设备不支持时 SHALL 禁用并显示原因，应用失败时保持旧有效状态。

#### Scenario: 跨视图连续互斥切换、同帧合并编辑与返回 Lit 零残留验证
- **WHEN** 在 `editor-layout-and-selection` 与 `editor-render-config` 回归中依次执行 `Lit → Material AO → GTAO Raw → HZB Furthest → Shadow Depth → TAA Resolved → Lit`，并在同帧同时修改 Bloom 强度与切换 TAA 调试视图
- **THEN** 每次切换均精确关闭其他互斥调试位，同帧 Bloom 数值与调试视图均完整保留不覆盖，返回 `Lit` 后零隐藏调试残留，正式渲染参数与 `user.ini` 脏状态不被临时观察污染。以 `editor-layout-and-selection` 与 `editor-render-config` 验证

### Requirement: EV2 Scene View 紧凑工具栏、上下文栏与真实视口矩形隔离

系统 SHALL 在 `SceneViewPanel` 顶部绘制紧凑工具栏（`Camera ▾`、`View Mode ▾`、`Show ▾`、`Effects ▾`、`Move/Rotate/Scale`、`More ▾`）及按当前视图与冻结状态按需显示的上下文栏，窄屏自动折叠低频项；`sceneViewRect`、`requestedViewport`、相机漫游、射线拾取、ImGuizmo `SetRect` 与资产拖入 SHALL 统一使用扣除工具栏后的真实图像矩形，工具栏/弹窗/叠层命中时 SHALL 阻止事件穿透至场景操作，并保持 F11 往返与旧布局兼容。

#### Scenario: 真实 ImGui 帧输入互斥、窄屏折叠、边缘拾取与 F11 往返验证
- **WHEN** 在 `editor-input-routing`、`editor-scene-picking-and-gizmo` 与 `sample-editor-workbench` 中测试点击工具栏/弹窗期间的场景拾取与 Gizmo 隔离、非零顶部工具栏偏移下的边缘拾取与 Gizmo 拖动、1280×720 / 1920×1080 / 2560×1440 尺寸下的视口布局及 F11 纯视口往返
- **THEN** 点击工具栏或弹出菜单绝不触发场景拾取或相机漫游，扣除工具栏后的图像矩形与 Gizmo/拾取坐标精确对齐，F11 退出后完整恢复原面板与调试状态。以 `editor-input-routing`、`editor-scene-picking-and-gizmo` 与 `sample-editor-workbench` 验证

### Requirement: EV3 Render Settings 领域拆分、搜索导航与同名控件 ID 隔离

系统 SHALL 将 `RenderSettingsPanel` 拆分为导航/搜索/固定操作区与按领域划分的独立设置页（Lighting / Shadows / Ambient Occlusion / Visibility & Transparency / Anti-Aliasing / Bloom & Color & Sharpen & Shader Lab），完整迁移所有既有渲染参数、方向光预览/撤销事务、HDR 异步加载及 23 项 `RenderConfig` 托管键；各效果页 SHALL 使用独立 `ImGui::PushID` 作用域以彻底隔离同名 `Depth Bias`（Shadows vs HZB），正式 UI 名称不展示开发任务编号，低频 `Inherit`/`Factory`/来源收纳于字段上下文菜单，`Save Render Config` 固定于设置面板操作区；拖动方向光等参数时切页 SHALL 按既有编辑契约收敛预览不遗留悬空状态。

#### Scenario: 搜索定位、两个 Depth Bias 独立编辑、拖动切页撤销与 INI 持久化验证
- **WHEN** 在 `editor-layout-and-selection`、`editor-material-transactions` 与 `editor-render-config` 中搜索 `HZB`/`CSM`/`Bias`/`History`，分别编辑 Shadows `Depth Bias` 与 HZB `Depth Bias`，在拖动方向光期间切换设置页并执行 Undo，以及执行保存/Inherit/Factory 操作
- **THEN** 搜索准确定位到带所属路径的条目，两个 `Depth Bias` 互不冲突且各自更新对应运行时结构，切页安全收敛方向光预览且 Undo 恢复原值，INI 持久化范围保持原契约不变。以 `editor-layout-and-selection`、`editor-material-transactions` 与 `editor-render-config` 验证

### Requirement: EV4 Renderer Info 分区重组、设置页联动与无数据真实反馈

系统 SHALL 将 `RendererInfoPanel` 重组为 `Device & Backend`、`Frame Summary`、`GPU Pass Timings`、`Visibility Statistics`、`Shadows`、`Temporal Rendering`、`Memory` 区块，所有 GPU 计时与统计严格关联真实提交帧号，无数据时显示 `waiting` / `unavailable` 而禁止伪造 `0 ms` 或同步等待 GPU；点击有效 Pass 或效果计时入口 SHALL 打开并跳转至对应 `Render Settings` 效果页。

#### Scenario: 帧号关联、无数据状态与 Pass 跳转设置页验证
- **WHEN** 在 `editor-layout-and-selection` 与 `sample-editor-workbench` 中分别以无 GPU 样本帧和带完整 `FrameProfile`/`GpuFrameTimings`/`ViewHistoryStats` 帧渲染 `Renderer Info` 与 Profiler 叠层，并触发 Pass 跳转操作
- **THEN** 无样本帧明确显示等待/不可用而非 0 ms，有样本帧展示一致的帧号与分区统计，点击 Pass 入口正确打开 `Render Settings` 并切换至对应效果页。以 `editor-layout-and-selection` 与 `sample-editor-workbench` 验证
<!-- /AR:CONTRACT -->

## 验收

- 编辑器 CPU 回归：`editor-input-routing`、`editor-render-config`、`editor-layout-and-selection`、`editor-material-transactions`、`editor-scene-picking-and-gizmo`
- GPU 工作台与安装包回归：`sample-editor-workbench`（`LABELS gpu`）、`sample-installed-package`
- 多分辨率（1280×720 / 1920×1080 / 2560×1440）实机渲染检查与真实编辑器截图（`build/screenshots/ev-workbench/`，不入库）
- 最终双配置全量门禁 `python scripts/build_checks.py --performance` 与阶段统一独立评审由用户执行后归档。
