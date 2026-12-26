# 原生 TAA 与时域渲染基础设施（TA-01～TA-03）

## 范围

建立 AR Engine 原生时域渲染基础设施，服务后续原生分辨率 TAA（TA-04～TA-09）及 Temporal GTAO（TA-10）。本变更覆盖第一批三个基础任务（TA-01 Motion Vector、TA-02 Camera Jitter、TA-03 View History），不提前实现 TAA Resolve、锐化、Temporal GTAO、TAAU 或外部超分 SDK，且默认保持 Jitter 关闭与既有 Off/FXAA 产品行为。完整技术设计见 [原生 TAA 技术方案](../../../docs/第二阶段/原生TAA技术方案.md)、[视图历史与效果实验](../../../docs/架构重塑/分层改进/08-视图历史与效果实验.md) 与 [TAA 与超分](../../../docs/架构重塑/分层改进/09-TAA与超分.md)，执行队列见 [TASK](../../../TASK.md)。

## Capabilities

- `native-taa-foundation`：逐像素运动矢量与预期前帧视深、Halton(2,3) 相机抖动及一致投影/保守剔除、按稳定视图身份管理的跨帧提交边界与历史资源池。

<!-- AR:CONTRACT capability=native-taa-foundation -->
## Purpose

在不破坏现有 320 B `FrameGpu` 布局、单向模块依赖与默认非时域渲染路径的前提下，提供可精确验证的屏幕空间速度场、一致的亚像素抖动投影与提交安全的跨帧视图历史基础设施，并在 Vulkan 1.4 Descriptor Heap（主路径）与 Vulkan 1.3 Descriptor Set（对照）下保持一致。

## ADDED Requirements

### Requirement: TA-01 逐像素运动矢量与运动信息附件

系统 SHALL 统一采用左上角 UV 原点（X 向右、Y 向下），定义 `MotionUV = PreviousUnjitteredUV - CurrentUnjitteredUV` 与 `HistoryUV = OutputUV + MotionUV`；按稳定对象身份（`objectId`）而非紧凑实例索引或 GPU 帧槽匹配前帧模型变换，在 GBuffer 运动变体中通过第 5 个 `RGBA16F` 附件输出 `(motionU, motionV, expectedPrevViewDepth, validFlag)`，同时保持 320 B `FrameGpu` ABI 不变并在设备不满足附件数量或格式能力时显式拒绝；提供 Motion Vector Direction、Motion Vector Magnitude 与 Invalid Motion 三种诊断可视化。

#### Scenario: 静态、相机移动、刚体运动与对象边界验证
- **WHEN** 在 Heap 1.4 与 Set 1.3 下渲染静态场景、相机平移、单刚体移动后停止、删除回填、隐藏恢复、新生、父子层级、负缩放、Mask、前帧出屏及 Direct/Indirect 路径
- **THEN** 静态像素速度为 0 且有效位 1.0；1080p 8 px 位移误差 ≤ 0.1 px；前帧出屏/越裁剪面记 0.5（仅运动有效、历史不可用）；新生/天空/背面记 0.0；真实 Runtime 编辑物体/材质不重置历史，切换场景才重置。以 `render-temporal-foundation`、`sample-runtime-temporal-history` 与 `shader-build-pipeline` 验证

### Requirement: TA-02 Halton(2,3) 相机抖动与一致主投影

系统 SHALL 提供 1-based 居中 `Halton(2,3)` 8 相位抖动序列（支持固定相位、暂停与单步调试，默认关闭），保持抖动投影与非抖动投影及像素/NDC 换算一致，确保 Reverse-Z 与负高度 viewport 下 GBuffer、深度重建、光照、GTAO、天空与透明共享同一抖动主投影，同时主视图 CPU/GPU 视锥剔除使用覆盖最大抖动的保守未抖动视锥，Editor Gizmo、鼠标拾取、UI 与光源视图不受主视图抖动影响。

#### Scenario: 抖动序列、静态零速与边缘剔除稳定性
- **WHEN** 启用 Halton(2,3) 抖动遍历 8 个相位（含暂停与固定相位）渲染静态场景与位于视锥边缘的物体
- **THEN** 每个相位的投影与反投影逆矩阵闭环精度满足约定；静态场景仅改变抖动相位时输出运动矢量为零且有效；视锥边缘物体不随抖动相位逐帧进出剔除；阴影与未抖动拾取坐标保持稳定。以 `render-temporal-foundation` 验证

### Requirement: TA-03 私有 ViewHistoryStore 与真实提交发布语义

系统 SHALL 在 `render` 模块内部维护由 `Renderer` 拥有的私有 `ViewHistoryStore`，按 `(viewId, incarnation)` 稳定视图身份与 `sceneGeneration` 管理每视图的前帧相机、前帧对象变换、抖动相位、跨帧物理 `HDR History (RGBA16F)` 与 `Depth History (R32Float)` 图像、历史有效性及 GPU 最后读写完成点；仅在真实 `submit()` 成功后以不可失败方式发布候选历史；构图失败、录制失败、提交失败与帧取消不得推进历史；已提交但呈现失败仍保留真实 GPU 完成点追踪；按完成点复用物理图像且禁止每帧 `Device::waitIdle`。

#### Scenario: 多视图隔离、切镜/缩放重置、取消保旧与在途退役
- **WHEN** 在双视图、首帧、Camera Cut、Resize 后取消、关闭历史后取消、分配失败、活跃帧销毁、切场景、关闭时域零开销及提交后呈现重试下运行 `ViewHistoryStore` 与 `RuntimeSession`
- **THEN** 准备阶段不破坏已发布物理图与快照，仅提交成功发布并退役旧图；时域关闭时零 O(N) 遍历与零显存；活跃帧销毁安全延迟至帧末；历史深度导出独立于 GTAO。以 `render-temporal-foundation` 与 `sample-runtime-temporal-history` 验证
<!-- /AR:CONTRACT -->

## 验收

TA-01～TA-03 均已通过双配置全量 `scripts/build_checks.py`（`16/16`，Debug/RelWithDebInfo 各 `170/170`，零警告；`input_hash = a20c0b90328581a4a9dfcc09691b6b1c3bff29ed301b32b6c2e15beb163c6061`；RelWithDebInfo `build_id = 7d9c2b2aa032758ed880363924a4bb16ec9b75a895bd23bb57e8b0a6020ffa75`），待随 T132 + TA-01～TA-08 统一进入 DSH 独立评审。
