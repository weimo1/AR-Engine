# T145 SDSM 自适应级联阴影（T145.1–T145.6）

## 范围

在 AR Engine 既有稳定四级 CSM（T135–T138）、HZB 遮挡剔除（T139–T143）与编辑器视图工作台（EV1–EV4）之上，实现**有效深度范围自适应级联阴影（`ShadowSplitMode::AdaptiveRange`，Min/Max SDSM）**。本变更严格保留 `ShadowSplitMode::Fixed` 作为产品默认与数值基线，覆盖 T145.1（有效主深度范围 GPU 归约 `SceneDepthRangePass`）、T145.2（GPU 级联构建 `CascadePreparePass` 与 CPU 参考对拍）、T145.3（渲染管线全 GPU 闭环接入与多模式兼容）、T145.4（时间滞回稳定化、透明接收并集、离屏投影保护与独立 `ShadowRangeHistoryStore`）、T145.5（编辑器参数、5 种诊断视图、`Renderer Info` 遥测与 INI 持久化）以及 T145.6（多场景画质与性能基准对照）。不包含直方图完整 SDSM（不暴露未实现选项）、PCSS、VSM 或局部光阴影图集。完整技术设计见 [T145 自适应级联阴影技术方案](../../../docs/第二阶段/T145自适应级联阴影技术方案.md)，执行队列见 [TASK](../../../TASK.md)。

## Capabilities

- `sdsm-adaptive-csm`：排除天空的有效主深度范围归约、GPU 级联构建与单源缓冲消费、全 GPU 管线接入与多模式兼容、时间滞回与边界稳定化、编辑器调试与遥测集成，以及 `Fixed` vs `AdaptiveRange` 多场景画质与性能验证。

<!-- AR:CONTRACT capability=sdsm-adaptive-csm -->
## Purpose

在不破坏既有 `ShadowSplitMode::Fixed` 默认行为、单向模块依赖与 Vulkan 1.4 Heap / 1.3 Set 双后端契约的前提下，为方向光四级 CSM 引入零同步回读的自适应接收深度范围分割，提高可见接收面的有效阴影纹素利用率，同时保证透明接收、离屏投影、空帧回退、相机运动稳定性与多视图隔离。

## ADDED Requirements

### Requirement: T145.1 有效主深度范围 GPU 归约（SceneDepthRangePass）

系统 SHALL 在 `render` 模块提供 `SceneDepthRangePass`，读取主视图最终 Reverse-Z `D32Sfloat` 深度（在 HZB Two-Pass 模式下读取最终 `GBuffer` 深度，严禁使用含背景 `0.0` 的 HZB 顶层或中间 Main-only Prepass 深度），通过共享内存工作组归约统计有效接收像素的 `minDeviceZ`、`maxDeviceZ` 与 `validPixelCount`；严格排除背景 `0.0`、`NaN`、`Inf` 及超出 `(0, 1]` 的非法值；支持任意与奇数分辨率；正常渲染路径零 CPU 同步读回；并提供独立 CPU 参考实现用于精确对拍。

#### Scenario: 边界尺寸、全天空、极近极远、非法值与 Two-Pass 最终深度验证
- **WHEN** 在 `render-sdsm-cpu-reference` 与 `render-sdsm-depth-range-gpu`（Heap 1.4 与 Set 1.3，开启 `VK_VALIDATION_VALIDATE_SYNC=1`）中测试 `1×1`、`5×3`、`17×9`、`161×91`、全背景、极近、极远、混合深度、`NaN/Inf/<0/>1` 非法值以及 HZB Two-Pass 最终深度
- **THEN** GPU 产出的 `minDeviceZBits`、`maxDeviceZBits` 与 `validPixelCount` 与独立 CPU 参考逐位一致，无 Vulkan Sync Validation 告警。以 `render-sdsm-cpu-reference` 与 `render-sdsm-depth-range-gpu` 验证

### Requirement: T145.2 GPU 级联构建与单源 DTO（CascadePreparePass）

系统 SHALL 在 `render` 模块提供 `CascadePreparePass`，基于有效深度范围、未抖动主相机矩阵、光源方向、场景世界包围盒与透明接收深度范围，在 GPU 上完成 Adaptive Near/Far、Practical Split、旋转不变包围球、Texel Snapping、上游离屏 Z 扩展与偏置计算，直接写出 416 B `ShadowCascadeGpu` 与每级 320 B `FrameGpu`，全程零 GPU→CPU→GPU 往返；新增共享 GPU DTO 须登记至 `tools/shader_reflect`，且 GPU 产出须与纯 CPU 参考数值等价。

#### Scenario: GPU 级联准备与 CPU 参考数值对拍及反射契约校验
- **WHEN** 运行 `shader-build-pipeline`、`render-sdsm-cpu-reference` 与 `render-sdsm-cascade-prepare-gpu`（Heap 1.4 与 Set 1.3）覆盖 1 与 4 级联、任意 $\lambda$、TAA 抖动隔离与离屏投影物场景包围盒
- **THEN** `SdsmGpu.h` 与扩展 Push Constants 通过 SPIRV-Reflect 静态与构建期校验，GPU 产出的分割距离、世界纹素尺寸、偏置与 `lightViewProj` 与 CPU 参考在浮点误差阈值内一致。以 `shader-build-pipeline`、`render-sdsm-cpu-reference` 与 `render-sdsm-cascade-prepare-gpu` 验证

### Requirement: T145.3 自适应阴影渲染管线接入与多模式兼容

系统 SHALL 在 `DirectionalShadowSettings` 保留 `ShadowSplitMode::Fixed` 为默认（保持原有执行顺序与零额外 Pass/显存/屏障），新增 `ShadowSplitMode::AdaptiveRange`（不暴露未实现选项）；在 `AdaptiveRange` 下按 `最终 GBuffer 深度 → SceneDepthRangePass → CascadePreparePass → 逐级 GPU Cull → ShadowPass → Deferred / TransparentForward / OIT` 编排 RenderGraph，使所有阴影消费方共享同一 GPU `ShadowCascadeGpu`；支持 1–4 级联、Opaque/AlphaMask/Blend、镜像双面、4 种 HZB 模式、TAA Jitter、Resize、Heap 1.4 与 Set 1.3。

#### Scenario: 全链路双后端与多模式兼容性验证
- **WHEN** 在 Heap 1.4 与 Set 1.3 开启 `VK_VALIDATION_VALIDATE_SYNC=1` 下运行 `render-sdsm-pipeline-gpu`，覆盖 `Fixed` 默认零开销、`AdaptiveRange` 1/4 级联、Opaque/AlphaMask/Blend、镜像双面、Mode A/B/C/D HZB、TAA Jitter 与 Resize
- **THEN** 全链路无同步校验错误，Deferred/TransparentForward/OIT 消费同一 GPU 级联缓冲，Heap 1.4 与 Set 1.3 渲染结果一致，且 `Fixed` 模式不创建任何 SDSM Pass 或缓冲。以 `render-sdsm-pipeline-gpu` 验证

### Requirement: T145.4 稳定性控制、透明接收、离屏投影与独立历史所有权

系统 SHALL 提供独立于 `ViewHistoryStore` 与 `OcclusionHistoryStore` 的 `ShadowRangeHistoryStore`（按 `ViewHistoryKey` 隔离，多槽 `SyncPoint` 保护，提交后发布，取消帧不破坏已发布历史）；范围扩大立即生效，范围收缩应用时间滞回与最大收缩速率限制；Camera Cut、Resize 与场景代次变化立即重置历史；全天空/空帧/退化范围安全回退至 Fixed CSM；透明接收面保守视深范围与不透明范围求并集；离屏投影物沿光源上游扩展不被裁断；冻结自适应范围时同时锁定深度范围与级联矩阵。

#### Scenario: 稳定化、边界退化、多视图隔离与取消帧保旧验证
- **WHEN** 在 Heap 1.4 与 Set 1.3 运行 `render-sdsm-stability-gpu`，覆盖扩张立即生效、收缩滞回限速、切镜/Resize/切场景重置、全天空与空帧回退、悬浮透明物体受影、相机外上游投影物投影、冻结锁定、多视图并发隔离及取消帧不污染已发布历史
- **THEN** 全部场景行为符合契约且无在途资源竞争或同步校验错误。以 `render-sdsm-stability-gpu` 验证

### Requirement: T145.5 编辑器阴影设置、统一调试视图、遥测与配置持久化

系统 SHALL 将自适应级联阴影集成至既有编辑器工作台（不新建独立窗口、不重复已有 CSM 调试视图、不向 Scene View 顶部工具栏堆叠零散开关）：在 `Render Settings > Shadows` 暴露 `Fixed / AdaptiveRange`、有效接收范围读数、Range Padding、Shrink Rate、Hysteresis、固定与自适应分割对照及 Freeze Adaptive Range；在 `ViewModeCatalog` 新增 5 种 SDSM 诊断视图（Valid Depth Range、Cascade Coverage、Split Distribution、Shadow Texel Density、Fixed vs Adaptive）；在 `Renderer Info` 展示来自真实已完成帧的分项 GPU 耗时（无同步等待）；通过 `RenderConfigSchema` 持久化正式参数至 INI，临时调试视图与冻结开关绝不污染 INI 或场景 JSON。

#### Scenario: 编辑器配置持久化、调试视图互斥与工作台交互验证
- **WHEN** 运行 `editor-render-config`、`editor-layout-and-selection` 与 `sample-editor-workbench`
- **THEN** `r.shadow.splitMode` 与自适应参数按原子契约读写并拒绝非法值；临时调试视图与冻结开关不写入 INI；5 种 SDSM 调试视图支持互斥切换与一键回 `Lit`；`Renderer Info` 正确展示真实耗时或 `waiting` 状态。以 `editor-render-config`、`editor-layout-and-selection` 与 `sample-editor-workbench` 验证

### Requirement: T145.6 多场景画质与性能实测验收

系统 SHALL 在 FeatureTest、Sponza、`occlusion_test.json` 及可控近/远接收面测试场景中，分离正式计时（关闭验证层与抓帧）与画质抓帧，实测 `Fixed` vs `AdaptiveRange` 在 1080p（及可行时 1440p）下的 GPU Median/P95、分项 GPU 耗时（SceneDepthRange、CascadePrepare、CascadeCull、ShadowDepth、Lighting）、额外显存、分割演化、世界纹素密度变化及关键帧截图，并将真实证据写入技术方案与 `TASK.md`。

#### Scenario: 1080p 多场景 Fixed vs AdaptiveRange 基准与画质对照
- **WHEN** 使用当前 `RelWithDebInfo` 二进制执行 `ar_engine --benchmark` 覆盖 FeatureTest、Sponza、`occlusion_test.json` 与近/远接收面场景的 `Fixed` 与 `AdaptiveRange` 对照
- **THEN** 产出完整可复跑配置与统计报告，量化有效阴影纹素利用率变化、额外 Pass 耗时、额外显存与稳定性表现。以 `ar_engine --benchmark` 验证
<!-- /AR:CONTRACT -->

## 验收

- 纯 CPU 参考与数学：`render-sdsm-cpu-reference`、`public-headers`
- Shader 与反射：`shader-build-pipeline`、`shader-reflect-*`
- GPU 正确性、稳定性与双后端等价：`render-sdsm-depth-range-gpu`、`render-sdsm-cascade-prepare-gpu`、`render-sdsm-pipeline-gpu`、`render-sdsm-stability-gpu`（开启 `VK_VALIDATION_VALIDATE_SYNC=1`，Heap 1.4 + Set 1.3）
- 编辑器与配置：`editor-render-config`、`editor-layout-and-selection`、`sample-editor-workbench`
- 多场景实测：`ar_engine --benchmark`（FeatureTest / Sponza / `occlusion_test.json` / 近远接收面夹具）
- 最终双配置干净门禁 `python scripts/build_checks.py --full` 与统一独立评审由用户执行后归档。
