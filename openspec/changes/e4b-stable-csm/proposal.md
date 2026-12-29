# E4b 稳定四级级联阴影（T135–T138）

## 范围

在 AR Engine 既有 `RenderGraph`、自治 `Pass`、`RenderWorld` 与 Bindless（Vulkan 1.4 Descriptor Heap 主路径 + Vulkan 1.3 Descriptor Set 对照）之上，实现可学习、可维护、可调试、可测量的稳定四级方向光级联阴影（Stable 4-Cascade CSM），并保留既有单级阴影（Single Shadow）作为基线。本变更覆盖 T135（纯 CPU 级联数学）、T136（4 层 `D32Sfloat` 2D Array 阴影生产与逐级剔除）、T137（共享 `common/shadow.glsl` 与 416 B `ShadowCascadeGpu` 接入延迟光照与透明前向/OIT）及 T138（编辑器控件、诊断、遥测与多场景基准对照），不包含 SDSM、PCSS、VSM、光追阴影、局部光阴影图集或 HZB 遮挡剔除。完整技术设计见 [E4b 稳定四级 CSM 技术方案](../../../docs/第二阶段/E4b稳定四级CSM技术方案.md)，执行进度见 [TASK](../../../TASK.md)。

## Capabilities

- `e4b-stable-csm`：稳定四级方向光级联分割、旋转不变包围球与纹素对齐、4 层 2D Array 阴影生产与逐级剔除、共享多通道阴影采样与跨级混合，以及编辑器配置、可视化诊断与多场景基准。

<!-- AR:CONTRACT capability=e4b-stable-csm -->
## Purpose

在不破坏现有单级方向光阴影基线、单向模块依赖与 Vulkan 1.4 Heap / 1.3 Set 双后端契约的前提下，提供相机移动与旋转无爬动的四级 CSM 阴影系统，并确保延迟光照、排序前向透明与 Weighted Blended OIT 共享同一阴影可见性求值与参数契约。

## ADDED Requirements

### Requirement: T135 纯 CPU 稳定四级级联数学与边界校验

系统 SHALL 在 `render` 模块提供无 RHI/GPU 依赖的纯 CPU 级联计算（`CascadeBuilder` / `CascadeShadowConfig` / `ShadowCascade`），采用 Practical Split 分割主相机**未抖动**视锥（严格隔离 TAA Halton 抖动），使用旋转不变包围球锁定各级正交 XY 范围并在固定光源正交基下执行世界纹素对齐（Texel Snapping），沿光源上游扩展深度范围以包含场景离屏投影物，保留 Standard-Z 阴影约定并拒绝非法配置、非有限矩阵或零方向光源。

#### Scenario: 分割单调性、抖动不变性、纹素锁定与离屏投影物验证
- **WHEN** 在 `render-directional-shadow` 中测试 $\lambda \in \{0, 0.5, 0.75, 1.0\}$、8 个 TAA 抖动相位、相机连续平移与旋转、光线接近 `(0,1,0)`、空场景、近远裁面突变与位于相机后方的上游投影物
- **THEN** 分割距离严格单调且符合 Practical Split 公式；不同 TAA 抖动相位产出按位一致的级联矩阵；相机平移/旋转下各级世界纹素尺寸不变且静止世界点阴影纹素小数相位误差 `< 1e-4`；上游离屏投影物落入 Standard-Z `[0, 1]`；非法输入返回明确验证错误。以 `render-directional-shadow` 验证

### Requirement: T136 4 层 D32Sfloat 2D Array 阴影生产与逐级独立剔除

系统 SHALL 在 CSM 模式下通过 RenderGraph 申请单张 `D32Sfloat` 4 层 2D Texture Array（`arrayLayers = 4`），按子资源层范围分别执行 `ShadowCascade0..3` 深度写入与逐级独立的投影物剔除（`CullCascade0..3` 及 `CullMaskCascade0..3`），复用既有几何/材质/实例缓冲且不以主相机可见列表替代光源剔除；支持 Opaque 纯深度与 Alpha Mask 镂空及双面规则，Blend 透明默认不投射；保留 Single Shadow 基线，且在 `Off` 模式下裁剪全部阴影节点并不分配阴影深度资源。

#### Scenario: 四层数组生产、Direct/Indirect 一致性、离屏与镂空投影及关闭裁剪
- **WHEN** 在 Heap 1.4 与 Set 1.3 下开启 Vulkan Sync Validation 运行 `render-csm-parity` 覆盖 Single/CSM/Off 三模式、Direct 与 GPU Indirect 剔除、相机外上游投影物与 Alpha Mask 镂空投影物
- **THEN** 4 层深度均无同步校验错误，Direct 与 GPU Indirect 逐级渲染等价，离屏投影物与镂空孔洞正确投影，Off 模式零阴影 Pass 与零阴影深度分配。以 `render-csm-parity` 与 `shader-build-pipeline` 验证

### Requirement: T137 共享 shadow.glsl、ShadowCascadeGpu DTO 与多通道光照接入

系统 SHALL 定义单源 C++/GLSL std430 缓冲 DTO `ShadowCascadeGpu`（416 B，不写入 Push Constants）并登记至 `tools/shader_reflect` 校验；抽取共享 `shaders/common/shadow.glsl` 实现正线性视深选级、平滑跨级混合、远端平滑淡出、按世界纹素缩放的 Normal/Depth Bias、PCF 与越界安全返回 `1.0`；由 `DeferredLightingPass`、`TransparentForwardPass` 与 `OitAccumulationPass` 共同消费，并支持 `BindingTrace` 捕获。

#### Scenario: 延迟、排序透明与 OIT 共享 CSM 可见性与跨级连续性
- **WHEN** 在 Heap 1.4 与 Set 1.3 下以跨级联平面、边界混合区、远端淡出区、透明受影物体与级联着色模式运行 `render-csm-parity`、`render-lighting-passes-gpu` 与 `render-transparency-passes-gpu`
- **THEN** 三类通道对同一受影位置产生一致的阴影可见性，跨级过渡无突变，超出最大距离平滑淡出至 `1.0`，Heap 与 Set 输出一致且既有 Single Shadow 基线回归无破坏。以 `render-csm-parity`、`render-lighting-passes-gpu`、`render-transparency-passes-gpu` 与 `shader-build-pipeline` 验证

### Requirement: T138 编辑器阴影控件、诊断遥测与多场景基准对照

系统 SHALL 在编辑器 Render Settings 提供 `Off / Single / CSM`、阴影距离、分辨率、分割 $\lambda$、Cascade Blend、Normal/Depth Bias、PCF 半径、级联着色可视化、逐层阴影深度查看、冻结阴影视锥与逐级 GPU 耗时显示，持久化配置至 INI 并校验合法范围；在 `FrameTelemetry` 与 `BenchmarkRun` 暴露逐级 Cull/Draw GPU 耗时与显存统计，并在多场景完成 `Shadow Off`、`Single` 与 `4-Cascade CSM` 对照实测。

#### Scenario: 配置持久化、诊断交互与多场景 Off/Single/CSM 基准对照
- **WHEN** 运行 `editor-render-config`、`sample-editor-workbench` 并在 Sponza、Feature Test 与 Showcase 场景执行固定相机轨迹的 `Off / Single / CSM` 基准与 Heap/Set 抽查
- **THEN** 配置读写与非法值拒绝符合原子契约；逐层深度查看、级联着色与冻结视锥正常工作；基准报告记录逐级 Cull/Draw ms、光照 ms、总 GPU 中位数/P95、Draw 数、可见投影物数、Shadow VRAM 及真实 `build_id`。以 `editor-render-config`、`sample-editor-workbench` 与 `ar_engine --benchmark` 验证
<!-- /AR:CONTRACT -->

## 验收

- 纯 CPU 级联数学：`render-directional-shadow`、`public-headers`
- Shader 与反射：`shader-build-pipeline`、`shader-reflect-*`
- GPU 正确性与双后端等价：`render-csm-parity`、`render-lighting-passes-gpu`、`render-transparency-passes-gpu`（开启 `VK_VALIDATION_VALIDATE_SYNC=1`，Heap 1.4 + Set 1.3）
- 编辑器配置与基准：`editor-render-config`、`sample-editor-workbench`、`ar_engine --benchmark`（Sponza / Feature Test / Showcase）
- 最终双配置干净门禁 `python scripts/build_checks.py` 与统一 Gemini 独立评审由用户执行后归档。
