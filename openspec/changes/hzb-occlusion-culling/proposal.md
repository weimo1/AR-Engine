# HZB 深度金字塔与 GPU 遮挡剔除（T139–T143）

## 范围

在 AR Engine 既有 `RenderGraph`、自治 `Pass`、`RenderContext` / `ComputeDispatch`、单向模块依赖与 Bindless（Vulkan 1.4 Descriptor Heap 主路径 + Vulkan 1.3 Descriptor Set 对照）之上，分阶段交付：全尺寸 `R32Float` HZB 深度金字塔（T139）、保守 AABB 遮挡诊断查询（T140）、独立 Reverse-Z `DepthPrepassPass` 与同帧 GPU HZB 遮挡剔除 Mode A/B/C（T141）、独立 `OcclusionHistoryStore` 两阶段遮挡剔除与同帧复检恢复 Mode D（T142），以及编辑器 UI/4 种 HZB 可视化/`r.occlusion.mode` INI 持久化/异步 Profiler 计数/可控多实例遮挡场景与 Benchmark 集成（T143）。严格保持 `OcclusionCullingMode::FrustumOnly`（Mode A）作为产品默认路径不变；关闭模式下零新增 Pass、零瞬态与历史分配。本变更不引入 Visibility Buffer、Meshlet、异步计算队列、全局 HZB Manager、CPU 同步回读决策或 RHI 新业务接口。完整设计与实测见 [HZB 与 GPU 遮挡剔除技术方案](../../../docs/第二阶段/HZB与GPU遮挡剔除技术方案.md)，执行进度见 [TASK](../../../TASK.md)。

## Capabilities

- `hzb-occlusion-culling`：全尺寸 Reverse-Z `R32Float` HZB 深度链构建（Furthest `min` 保留背景 0、按需 Closest `max`、奇数与单像素轴保守区间映射）、保守八角 AABB 遮挡查询、Mode A/B/C/D（FrustumOnly / DepthPrepass / HzbCurrentFrame / HzbTwoPass）GPU 驱动剔除与两阶段同帧复检恢复、4 种 HZB 调试视图、`r.occlusion.mode` INI 持久化与异步 Profiler/Benchmark 集成。

<!-- AR:CONTRACT capability=hzb-occlusion-culling -->
## Purpose

在改变产品几何绘制列表前，以纯数学严格证明与双后端实测锁定 HZB 深度金字塔与保守遮挡判定的零误剔正确性，明确分离遮挡 HZB 与 GTAO 加权线性深度链的语义边界，并为 T141 预深度与 GPU Indirect 命令接入建立可复现基线。

## ADDED Requirements

### Requirement: T139 全尺寸 R32Float HZB 深度金字塔与独立 CPU 参考

系统 SHALL 新增私有 `HzbPass` 与 `shaders/geometry/hzb.glsl`（`render_hzb_copy.comp`、`render_hzb_reduce.comp`），通过 `RenderContext` / `ComputeDispatch` 逐级 dispatch 构建与主深度同尺寸的完整 `R32Float` Mip 链；显式校验设备 `R32Float` 的 `SampledImage | StorageImage` 能力并在不支持时返回清晰错误；严禁复用 GTAO 线性加权深度；关闭模式零新增 Pass、零纹理与零历史分配。

#### Scenario: 每级范围与深度语义
- **WHEN** 从宽 width、高 height 的主深度构建金字塔，S 和 D 分别为该轴源与目标尺寸，i 为目标坐标
- **THEN** 链长 `L = levels = 1 + floor(log2(max(width, height)))`，每轴 `dstSize = max(1, srcSize >> 1)`。Mip 0 精确复制 Reverse-Z `D32Sfloat` 设备深度；Mip `1..L-1` 以防溢出整数左闭右开区间 `[floor(i*S/D), ceil((i+1)*S/D))` 归约 Furthest（`min`，保留背景 `0.0`，非有限/负值保守归 `0.0`）及按需生成的 Closest（`max`）。

#### Scenario: 奇数尺寸、单像素轴、针孔、每级 GPU 读回与关闭裁剪验证
- **WHEN** 在 `render-hzb-cpu-reference` 与 `render-hzb-pyramid-and-query-gpu`（Heap 1.4 + Set 1.3，`VK_VALIDATION_VALIDATE_SYNC=1`）中测试 `1×1`、`1×7`、`5×3`、`17×9`、`1919×1079` 分辨率、全背景、全遮挡、中心针孔与最右下角单个背景像素，以及关闭路径
- **THEN** GPU 每一级 Mip 读回均与独立 64 位整数 CPU 参考精确一致，奇数与单像素轴无越界漏采，单像素背景洞正确传播至顶层；关闭模式在 `BindingTrace` 中产生零 HZB Pass 与零资源分配；原有 GTAO、CSM、TAA 与 GBuffer 路径无回归。以 `render-hzb-cpu-reference`、`render-hzb-pyramid-and-query-gpu` 与 `shader-build-pipeline` 验证

### Requirement: T140 保守 AABB 遮挡查询、诊断输出与零误剔验证

系统 SHALL 新增 `shaders/geometry/render_hzb_occlusion_query.comp` 与单源 64 B `HzbOcclusionResultGpu` / 16 B `HzbOcclusionSummaryGpu` DTO，使用与主深度生产完全一致的光栅 `FrameGpu::viewProj`（含 TAA 抖动、负高度 viewport 与实际渲染分辨率）对每个实例的局部 AABB 八角投影，对相机在盒内、近远裁面穿越、负或过小 `w`、非有限投影、部分出屏、空/退化矩形与触及背景（`furthest <= 0.0`）一律保守保留；对合法屏幕矩形加保护边后按与建链一致的逐级保守整数区间映射选出每轴不超过 2 纹素的最细 Mip，并通过 `texelFetch` 完整采样覆盖范围内的全部纹素（禁止线性滤波或漏采内部的四角近似）；仅当 `nearestDepth + depthBias < furthestDepth` 时判定遮挡（等深保留）；仅输出诊断结果缓冲而不修改产品绘制命令。

#### Scenario: 暴力原图扫描、可见 ID 真值零误剔与实心墙剔除验证
- **WHEN** 在 `render-hzb-cpu-reference` 与 `render-hzb-pyramid-and-query-gpu` 中覆盖跨三列矩形、中心开孔墙、等深贴墙、近裁面穿越、负 `w`、镜像负缩放、TAA 抖动、屏幕边界 `UV=1` 以及真实 G-Buffer 多实例遮挡场景
- **THEN** 层级查询 `furthestDepth` 始终小于等于独立原图矩形暴力扫描最小值；对照无剔除可见 ID 图与深度真值实现零误剔（`falseCulls == 0`），同时实心墙后的完全遮挡目标被准确判定为遮挡；GPU 与 CPU 参考判定一致且 Heap 1.4 与 Set 1.3 一致。以 `render-hzb-cpu-reference`、`render-hzb-pyramid-and-query-gpu` 与 `shader-build-pipeline` 验证

### Requirement: T141 独立 Reverse-Z Depth Prepass 与同帧 GPU HZB 遮挡剔除（Mode A/B/C）

系统 SHALL 新增 `DepthPrepassPass` 与 `shaders/geometry/depth_prepass.glsl`，以及 `shaders/geometry/render_hzb_cull.comp`（复用 `shaders/common/hzb_query_core.glsl`），保持 20 B `SceneDrawCommand` 与 8 B `CullCounts`（`[0]=visible, [1]=emitted @ +4B`）ABI 不变，在 `GBufferPass` 复用已有预深度（`LoadOp::Load`、不二次清零），在容量小于 `instanceCount` 或超过 `maxDrawIndirectCount` 时构图期拒绝以杜绝幽灵预深度，并保持 CSM 阴影剔除严格独立于主相机遮挡。

#### Scenario: 预深度与主绘制共用覆盖规则
- **WHEN** 同一场景含不透明、Mask 与 Blend 几何，启用主相机预深度及方向光阴影
- **THEN** 预深度共享 `GBufferPass` 顶点变换、负高度视口、Reverse-Z 清除 `0.0` / `GreaterOrEqual` 及 `common/material_alpha.glsl::arEvaluateAlphaMaskDiscard`，独立于 Standard-Z `ShadowPass`，Blend 永不写预深度。

#### Scenario: Mode A/B/C 逐像素等价、Mask/Blend/CSM、幽灵深度防护与零实例验证
- **WHEN** 在 `render-hzb-depth-prepass-and-cull-gpu`（Heap 1.4 + Set 1.3，`VK_VALIDATION_VALIDATE_SYNC=1`）中运行含实心墙、被挡物体、Alpha Mask 镂空栅栏、Blend 透明玻璃、CSM 阴影与 TAA/GTAO 的场景，并测试 `capacity < instanceCount` 拒绝与 0 实例空场景
- **THEN** Mode B/C 与 Mode A 的颜色/深度逐像素一致且实心墙后目标被真实剔除，CSM 阴影与透明不受主相机遮挡影响，`capacity < instanceCount` 被显式拒绝，空场景零崩溃零 Graph 校验错误。以 `render-hzb-depth-prepass-and-cull-gpu` 与 `shader-build-pipeline` 验证

### Requirement: T142 独立历史两阶段遮挡剔除与同帧复检恢复（Mode D）

系统 SHALL 新增独立于 TAA/GTAO `ViewHistoryStore` 的 `OcclusionHistoryStore` 与 `render_hzb_twopass_classify.comp` / `render_hzb_twopass_retest.comp`：按稳定 `objectId` + 几何指纹 + `mat4` 相等匹配前帧可见性（新增/移动/重建/未知/切镜一律保守进入 Main），使用 `curVisibility ∈ {0=Culled, 1=Main, 2=Retest}` 保证 Main 与 Retest 严格互斥且不二次清零命令计数；先仅对 Main 批绘制 Depth Prepass 并构建本帧 Furthest HZB，再对 Retest 批用本帧 HZB 复检并将幸存者直接追加至最终命令列表（单次最终 GBuffer 着色）；支持多视图隔离、4 槽在途保护、提交后发布、取消帧保旧、延迟退役且正常 TAA 抖动不失效历史。

#### Scenario: 稳态预深度减免、开门移墙同帧显露、多视图与取消回滚验证
- **WHEN** 在 `render-hzb-twopass-occlusion-gpu`（Heap 1.4 + Set 1.3，`VK_VALIDATION_VALIDATE_SYNC=1`）中连续执行冷启动、稳态遮挡、TAA 抖动、第二视图隔离、未提交取消帧、移开遮挡墙/开门、移动物体与 `cameraCut` 重置
- **THEN** 稳态时 Main 预深度准确跳过不可见物体且被挡者进入 Retest；开门/移墙首帧即由 Retest 同帧恢复且颜色逐像素等于无剔除真值（零漏画帧）；取消帧不污染已发布历史；多视图零串用且关闭零泄漏。以 `render-hzb-twopass-occlusion-gpu` 验证

### Requirement: T143 编辑器集成、调试可视化、INI 持久化与基准验证

系统 SHALL 提供 `render_hzb_debug_vis.comp`（`FurthestMip` / `ClosestMip` / `QueryStatus` / `SelectedMipHeatmap`）、`RenderSettingsPanel` 与 `RendererInfoPanel` 的遮挡模式切换/参数/冻结开关/异步 GPU 耗时与统计计数器（含 `HzbCullStatsGpu` 与额外 HZB 显存）、`r.occlusion.mode` INI 持久化（越界整层原子拒绝）、`editor/content/showcase/occlusion_test.json` 可控多实例遮挡场景及 `BenchmarkRun` 的 A/B/C/D 对比与统计输出，并维持默认 `FrustumOnly` 直到开放场景与遮挡场景同时满足预设性能门槛。

#### Scenario: INI 持久化、DebugVis 与产品基准核验
- **WHEN** 运行 `editor-render-config` 验证 `r.occlusion.mode` 保存/重载/越界拒绝，并在 `render-hzb-depth-prepass-and-cull-gpu` 与 `ar_engine --benchmark` 中验证 4 种 DebugVis、可控遮挡场景及 Sponza A/B/C/D 实测
- **THEN** INI 读写与原子拒绝通过，DebugVis 在双后端渲染无验证错误，A/B/C/D 抓图逐像素 `MAE = 0.0000`，性能数据与默认路径决策有原始报告支撑。以 `editor-render-config`、`render-hzb-depth-prepass-and-cull-gpu`、`public-headers` 验证
<!-- /AR:CONTRACT -->

## 验收

- 纯 CPU 归约与保守查询单测：`render-hzb-cpu-reference`
- Shader（80 项）、反射、公开头与 INI 配置：`shader-build-pipeline`、`public-headers`、`editor-render-config`
- GPU 逐级读回、可见 ID 零误剔、Mode A/B/C 预深度与同帧剔除、Mode D 两阶段复检恢复、双后端与 Sync Validation：`render-hzb-pyramid-and-query-gpu`、`render-hzb-depth-prepass-and-cull-gpu`、`render-hzb-twopass-occlusion-gpu`（`LABELS gpu`，`VK_VALIDATION_VALIDATE_SYNC=1`，Heap 1.4 + Set 1.3）
- 1080p/1440p/Set1.3 A/B/C/D 交替性能基准与 `capture_only` 零差异核验：`build/benchmarks/t143-occlusion-culling/t143_occlusion_report.json`
- 最终双配置干净门禁 `python scripts/build_checks.py --performance` 与阶段统一独立评审由用户执行后归档。
