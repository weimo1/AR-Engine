# E4b 稳定四级级联阴影（CSM）技术方案

更新：2026-12-27。本文是 AR Engine **T135–T138**（E4b 稳定四级 CSM）的完整技术设计与数学说明，目标是在现有 `RenderGraph`、自治 `Pass`、`RenderWorld` 与 Bindless（Vulkan 1.4 Descriptor Heap 主路径 + Vulkan 1.3 Descriptor Set 对照）之上，建立一套**可学习、可维护、可调试、可测量**的稳定四级方向光级联阴影系统，同时完整保留原有单级阴影（Single Shadow）作为正确性与性能基线。

执行队列与验收状态只维护在 [TASK.md](../../TASK.md)，阶段范围与契约见 [e4b-stable-csm](../../openspec/changes/e4b-stable-csm/proposal.md)。

---

## 1. 目标、范围与非目标

### 1.1 目标
1. **近景高解析度 + 远景大覆盖**：用 4 级正交投影级联覆盖主相机 `[nearPlane, maxShadowDistance]` 深度范围，解决单级全场景阴影在 Sponza / 室外大场景下近处锯齿严重的问题。
2. **相机移动与旋转零爬动（Stable CSM）**：通过未抖动主视锥切片、旋转不变包围球与固定光源基 Texel Snapping，消除旋转时的覆盖面积缩放抖动与平移时的边缘爬动（Shadow Shimmering）。
3. **离屏投影物正确投影**：沿光源反向扩展每级近裁剪面至场景上游包围盒，使位于主相机视锥之外、但在光源上游的物体仍能正确投射阴影。
4. **多通道一致消费**：通过单一共享 `shaders/common/shadow.glsl` 与 std430 缓冲 DTO `ShadowCascadeGpu`，让 **Deferred**、**Sorted Forward** 与 **Weighted Blended OIT** 共用同一级联选择、PCF 过滤、跨级平滑混合与远端淡出。
5. **可调试与可测量**：提供 `Off / Single / CSM` 切换、级联着色可视化、逐层深度图查看、冻结阴影视锥调试开关、逐级 GPU Cull / Draw 计时与显存统计。

### 1.2 严格非目标（本阶段不做）
- 不实现 SDSM（Sample Distribution Shadow Maps，需读取主深度最小/最大归约，留待后续阴影进阶研究）。
- 不实现 PCSS、VSM（Virtual Shadow Maps / Variance Shadow Maps）、光线追踪阴影或局部光阴影图集。
- 不接入 HZB 遮挡剔除，不进行无关的大规模跨模块架构重构。
- 不删除或破坏既有 Single Shadow 基线及其全部既有测试。

---

## 2. 参考资料调研与设计取舍

| 参考来源 | 核实位置 / 出处 | 核心机制 | AR Engine 采用与取舍 |
| --- | --- | --- | --- |
| **本地 Flower Engine** | `F:/cpp project/flower/source/engine/renderer/pass/directional_lit_shadow_pass.cpp`<br>`F:/cpp project/flower/install/shader/shadow_directionalLit.glsl` | Compute 准备级联（Practical Split + 包围球 `ceil(r*16)/16` + 投影矩阵原点 Texel Snap）→ 逐级 Compute 剔除 → 逐级独立深度图 → 屏幕空间 Shadow Mask | **采用** Practical Split 公式、旋转不变包围球 `ceil(r*16)/16` 量化与逐级独立 GPU 剔除；**不采用** SDSM/ShadowMask/Reverse-Z 阴影深度，AR 保留 Standard-Z（Clear `1.0`、`LessOrEqual`）、直接 `D32Sfloat` 4 层 `2D Texture Array`（减少 4 个绑定槽位并直接支持跨级混合采样）以及纯 CPU 参考级联计算（零 GPU 依赖、便于精确数学单测） |
| **本地 Chord Engine** | `F:/cpp project/chord/source/scene/manager/manager_shadow.cpp`<br>`F:/cpp project/chord/install/resource/shader/cascade_shadow_projection.hlsli` | 多级配置 UI 组织、投影矩阵边界检查、按级联尺度缩放的偏移思路 | **参考**编辑器参数分组与按级联尺度缩放偏移的思想；**不采用** CoD Contact-Harden PCF 与双精度相机相对坐标复杂路径 |
| **Zhang et al. 2006 (PSSM)** | *Parallel-Split Shadow Maps for Large-Scale Virtual Environments*, I3D 2006 | Practical Split：$d_i = \text{mix}(d_{\text{uniform}}, d_{\text{log}}, \lambda)$ | **直接采用**作为默认级联分割公式 |
| **Microsoft Learn CSM / Stable CSM** | *Cascaded Shadow Maps* & *Common Techniques to Improve Shadow Depth Maps* | 旋转不变包围球锁定 XY 投影尺寸 + 光源空间纹素对齐（Texel Snapping）+ 光源 Z 范围覆盖离屏投影物 + 硬件比较采样 PCF + 级联过渡带混合 | **直接采用**核心稳定化与离屏 Z 扩展策略 |
| **Unreal Engine / Unity URP CSM 公开设计** | UE `FShadowProjectionMatrix` / Unity URP `MainLightShadowCasterPass` | 按世界纹素尺寸缩放的 Normal Bias + 线性视深选级 + 过渡带双级混合 + 最远级联末端平滑淡出至 `1.0` | **直接采用**，保证近/远级联偏置一致且无硬边界截断 |

---

## 3. 模块架构与职责划分

遵循单向依赖 `core ← rhi ← render ← runtime ← editor`，所有 CSM 算法与资源编排留在 `render`，不向 `rhi` 注入业务语义。

```mermaid
flowchart TD
    UI["RenderSettingsPanel / BenchmarkRun / INI"] --> CFG["View.h: DirectionalShadowSettings"]
    CFG --> RT["RuntimeSession / RuntimeRenderer"]
    RT --> RF["RenderFrame / PreparedView"]
    RF --> CB["CascadeBuilder (Pure CPU, DirectionalShadow.{h,cpp})"]
    CB --> CS["CascadeShadowSet (1..4 ShadowCascade)"]
    RF --> REN["Renderer: Upload ShadowCascadeGpu + Cascade FrameGpu[0..3]"]
    REN --> RP["RenderPipeline::addToGraph"]
    RP --> CULL["GpuCullPass / CPU Cull: CullCascade0..3 (+Mask)"]
    RP --> SH["ShadowPass: ShadowCascade0..3 -> D32Sfloat 2D Array (4 layers)"]
    CULL --> SH
    SH --> DL["DeferredLightingPass (common/shadow.glsl)"]
    SH --> TF["TransparentForwardPass (common/shadow.glsl)"]
    SH --> OIT["OitAccumulationPass (common/shadow.glsl)"]
    SH --> DISP["DisplayPass (ShadowDepth Layer 0..3)"]
```

| 组件 | 位置 | 职责与所有权边界 |
| --- | --- | --- |
| `DirectionalShadowMode` / `DirectionalShadowSettings` | [View.h](../../engine/render/include/render/View.h) | 轻量纯值配置（`Off / Single / Csm`、分辨率、最大阴影距离、分割 $\lambda$、过渡比例、Normal/Depth Bias、PCF 半径、级联着色、调试层与冻结视锥），零重头依赖 |
| `CascadeShadowConfig` / `ShadowCascade` / `CascadeShadowSet` / `CascadeBuilder` | [DirectionalShadow.h](../../engine/render/include/render/lighting/DirectionalShadow.h)<br>[DirectionalShadow.cpp](../../engine/render/src/DirectionalShadow.cpp) | 纯 CPU 级联数学，零 RHI/GPU 依赖；校验输入并产出每级 `lightView`、`lightProj`、`lightViewProj`、`splitNear/Far`、`worldTexelSize`、按纹素缩放的 `normalBias`/`depthBias` 与 `blendWidth`。同时保留 `buildDirectionalShadowView` 单级基线 |
| `ShadowPass` | [ShadowPass.h](../../engine/render/src/passes/lighting/ShadowPass.h)<br>[ShadowPass.cpp](../../engine/render/src/passes/lighting/ShadowPass.cpp) | 支持单层（`Single`）与 4 层 2D Array（`Csm`）深度生产；逐层绑定 `RgSubresourceRange::mip(0, layer, 1, Depth)` 写入，同 Pass 内绘制 Opaque（纯深度 PSO）与 Alpha Mask（镂空 PSO），复用 `GeometryDrawPlan` |
| `RenderPipeline` | [RenderPipeline.cpp](../../engine/render/src/RenderPipeline.cpp) | 根据 `DirectionalShadowMode` 编排：`Off` 零阴影节点零显存；`Single` 走原有单级路径；`Csm` 为各级独立调度 `CullCascade0..3`（及 `CullMaskCascade0..3`）与 `ShadowCascade0..3`，并向光照/透明/Display 传递同一 4 层 `RgTexture` 与 `ShadowCascadeGpu` 缓冲 |
| `ShadowCascadeGpu` | [ShadowCascadeGpu.h](../../shaders/shared/ShadowCascadeGpu.h) | 单源 C++/GLSL std430 缓冲 DTO（416 B），注册于 `tools/shader_reflect/main.cpp`，不塞入 128 B Push Constants |
| `shadow.glsl` | [shadow.glsl](../../shaders/common/shadow.glsl) | 统一提供 `arEvaluateSingleShadowVisibility`、`arEvaluateCascadeShadowVisibility`、`arEvaluateDirectionalShadow` 与 `arCascadeDebugTint`，被 Deferred、Sorted Forward 与 OIT 共同 `#include` |

---

## 4. 核心数学推导与约定

### 4.1 坐标与深度约定（严格保持现有引擎契约）
- **主视图**：右手系，相机朝 `-Z`，**Reverse-Z**（近平面 NDC $z=1$，远平面 NDC $z=0$），渲染视口采用负高度翻转。线性正视深为 $d_{\text{view}} = -\text{viewPos}.z > 0$。
- **阴影视图**：右手系正交投影，**Standard-Z**（`orthoRH_ZO`，近平面 NDC $z=0$，远平面 NDC $z=1$），Clear `1.0`，深度测试 `LessOrEqual`，正高度视口（`setPositiveYViewport`），采样 UV 为 `ndc.xy * 0.5 + 0.5`。
- **禁止 TAA 抖动污染**：`CascadeBuilder` 强制读取 `camera.effectiveUnjitteredProj()` 与 `camera.view`，绝不使用含 Halton 抖动的 `camera.proj` / `camera.viewProj`。

### 4.2 Practical Split 级联分割
设主相机近裁面为 $n = \text{camera.nearPlane}$，远裁面为 $f_{\text{cam}} = \text{camera.farPlane}$，有效阴影最大距离为：

$$f_{\text{eff}} = \operatorname{clamp}(\text{maxShadowDistance},\; n + 0.01,\; f_{\text{cam}})$$

对第 $i \in \{0, \dots, N-1\}$ 级，令 $p_i = \frac{i+1}{N}$：

$$d_{\text{uniform}}(i) = n + (f_{\text{eff}} - n)\,p_i, \qquad d_{\text{log}}(i) = n\left(\frac{f_{\text{eff}}}{n}\right)^{p_i}$$

$$\text{splitFar}_i = (1 - \lambda)\,d_{\text{uniform}}(i) + \lambda\,d_{\text{log}}(i), \qquad \text{splitNear}_i = \begin{cases} n & i = 0 \\ \text{splitFar}_{i-1} & i > 0 \end{cases}$$

### 4.3 旋转不变包围球与 Texel Snapping 证明
1. **未抖动视空间角点**：利用 `inv(unjitteredProj)` 反投影 8 个 NDC 角点得到近/远面视空间角点，沿 4 条视锥射线按线性深度比 $t = \frac{d - n}{f_{\text{cam}} - n}$ 在 `double` 精度下插值得到第 $i$ 级子视锥的 8 个视空间角点 $\mathbf{v}_0, \dots, \mathbf{v}_7$。
2. **旋转不变包围球**：在视空间求重心 $\mathbf{c}_{\text{view}} = \frac{1}{8}\sum_{k=0}^{7} \mathbf{v}_k$ 与半径 $R = \frac{\lceil 16 \cdot \max_k \|\mathbf{v}_k - \mathbf{c}_{\text{view}}\| \rceil}{16}$。由于 $\mathbf{v}_k$ 完全位于视空间，相机任意平移或旋转时 $R$ 与世界纹素尺寸 $s_i = \frac{2R}{\text{res}}$ **严格按位不变**。
3. **固定光源正交基**：对归一化光线传播方向 $\mathbf{f}$（从光源指向场景），当 $|\mathbf{f}\cdot(0,1,0)| > 0.99$ 时切换参考上向量为 $(0,0,-1)$，构建锚定世界原点的纯旋转矩阵 $\mathbf{V}_{\text{base}} = \operatorname{lookAtRH}(\mathbf{0}, \mathbf{f}, \mathbf{u}_{\text{ref}})$。
4. **Texel Snapping**：将球心 $\mathbf{c}_{\text{world}} = \mathbf{V}_{\text{cam}}^{-1} \mathbf{c}_{\text{view}}$ 变换至固定光源基得到 $(c_x, c_y, c_z) = \mathbf{V}_{\text{base}}\mathbf{c}_{\text{world}}$，然后对齐至整数纹素网格：

$$\tilde{c}_x = \operatorname{round}\!\left(\frac{c_x}{s_i}\right) s_i, \qquad \tilde{c}_y = \operatorname{round}\!\left(\frac{c_y}{s_i}\right) s_i$$

对场景中任意静止世界点 $\mathbf{P}$，其在 $\mathbf{V}_{\text{base}}$ 下的横纵坐标 $(p_x, p_y)$ 恒定不变；最终阴影纹素坐标满足：

$$u_{\text{texel}}(\mathbf{P}) = \frac{p_x - (\tilde{c}_x - R)}{s_i} = \frac{p_x + R}{s_i} - \operatorname{round}\!\left(\frac{c_x}{s_i}\right)$$

可见相机移动或旋转仅使 $u_{\text{texel}}(\mathbf{P})$ 偏移**整数个纹素**，小数相位严格不变，从而根除阴影边缘爬动。

### 4.4 离屏投影物 Z 范围扩展
在右手系 $\mathbf{V}_{\text{base}}$ 中，$z_{\text{LS}} = -\mathbf{P}\cdot\mathbf{f}$：越靠近光源（上游投影物），$z_{\text{LS}}$ 越大。
将可选场景世界包围盒 `SceneWorldBounds` 的 8 个角点投影到 $\mathbf{V}_{\text{base}}$ 得最大上游值 $z_{\text{scene,max}}$，取：

$$z_{\text{caster,max}} = \max(c_z + R,\; z_{\text{scene,max}}) + m_z, \qquad z_{\text{receiver,min}} = c_z - R - m_z$$

将光源视点置于光源空间的 $(\tilde{c}_x, \tilde{c}_y, z_{\text{caster,max}} + z_{\text{near}})$（其中 $z_{\text{near}} = 0.1$），反变换回世界空间 $\mathbf{E}_{\text{world}} = \mathbf{V}_{\text{base}}^{-1}(\tilde{c}_x, \tilde{c}_y, z_{\text{caster,max}} + z_{\text{near}})$，构造：

$$\mathbf{V}_{\text{light}} = \operatorname{lookAtRH}(\mathbf{E}_{\text{world}}, \mathbf{E}_{\text{world}} + \mathbf{f}, \mathbf{u}_{\text{ref}}), \qquad \mathbf{P}_{\text{light}} = \operatorname{orthoRH\_ZO}(-R, R, -R, R, z_{\text{near}}, z_{\text{far}})$$

其中 $z_{\text{far}} = \max(z_{\text{near}} + 0.1,\; z_{\text{caster,max}} + z_{\text{near}} - z_{\text{receiver,min}})$。由此：
- 相机背后的上游建筑/立柱均位于 $[z_{\text{near}}, z_{\text{far}}]$ 内不会被近裁剪面切掉；
- XY 正交区间固定为 $[-R, +R]^2$，避免在投影矩阵平移列引入大数值精度损失。

### 4.5 按世界纹素缩放的偏置、跨级混合与远端淡出
- **Normal Bias（世界米）**：`cascade.normalBiasWorld = config.normalBiasTexels * cascade.worldTexelSize`（远级联纹素更大，自动按比例放大法线偏移，避免远处阴影痤疮）。
- **Depth Bias（NDC $[0,1]$）**：当 `config.depthBias > 0` 时，`cascade.depthBias = config.depthBias + 0.5f * (cascade.worldTexelSize / depthRange)`（`config.depthBias == 0` 时严格保持 `0`）；配合硬件光栅化 `depthBiasConstantFactor = 1.5`、`depthBiasSlopeFactor = 2.0`。
- **级联选择与过渡带混合**：在 `shadow.glsl` 中用正视深 `viewDepth = max(-viewPos.z, 0.0)` 选取满足 `viewDepth <= splitFar[i]` 的最小级联 `i`。当 `i + 1 < cascadeCount` 且 `viewDepth > splitFar[i] - blendWidth[i]` 时，以 `smoothstep` 平滑混合第 `i` 级与第 `i + 1` 级的 PCF 可见性。
- **远端平滑淡出**：在 `[farFadeStart, maxShadowDistance]` 区间内，以 `smoothstep` 将阴影可见性平滑淡出到 `1.0`，超出 `maxShadowDistance` 或阴影 UV/深度越界时安全返回 `1.0`。

---

## 5. RenderGraph 资源依赖与 GPU 数据契约

### 5.1 2D Texture Array 资源与逐层同步屏障
实核引擎现有 RHI 与 RenderGraph 已完整原生支持 2D Texture Array：
- `TransientImagePool` 按 `arrayLayers` 池化复用；
- `ImageStore::getDefaultView` 对 `Image2D` 且 `arrayLayers > 1` 自动创建 `VK_IMAGE_VIEW_TYPE_2D_ARRAY` 视图；
- `ImageStore::getOrCreateSubView` 对单层范围（`layerCount == 1`）自动创建 `VK_IMAGE_VIEW_TYPE_2D` 视图；
- `RgCompiler` 按 `mip * arrayLayers + layer` 逐子资源维护 Sync2 访问前沿；
- `DescriptorHeapBackend`（Vulkan 1.4）与 `SetBindingBackend`（Vulkan 1.3）均通过统一 `set = 0, binding = 0` 绑定 `gBindlessTex2DArray[]`。

```text
Transient Image: ShadowCascadeArray (Image2D, D32Sfloat, res x res, arrayLayers = 4)
  ├── CullCascade0 (+Mask) ──▶ ShadowCascade0 : writeDepth(layer 0, Clear 1.0, Store)
  ├── CullCascade1 (+Mask) ──▶ ShadowCascade1 : writeDepth(layer 1, Clear 1.0, Store)
  ├── CullCascade2 (+Mask) ──▶ ShadowCascade2 : writeDepth(layer 2, Clear 1.0, Store)
  ├── CullCascade3 (+Mask) ──▶ ShadowCascade3 : writeDepth(layer 3, Clear 1.0, Store)
  │     [RgCompiler emits Sync2 DepthStencilAttachmentWrite -> FragmentShaderSampledRead for layers 0..3]
  ├── DeferredLighting     : readTexture(all 4 layers, View2DArray) + readBuffer(ShadowCascadeGpu)
  ├── TransparentForward   : readTexture(all 4 layers, View2DArray) + readBuffer(ShadowCascadeGpu)
  ├── OitAccum             : readTexture(all 4 layers, View2DArray) + readBuffer(ShadowCascadeGpu)
  └── DisplayPass (ShadowDepth Debug): readTexture(single layer k, View2D) -> 仅保活被查看层
```

### 5.2 `ShadowCascadeGpu`（416 字节 std430）
位于 [ShadowCascadeGpu.h](../../shaders/shared/ShadowCascadeGpu.h)，并登记至 `tools/shader_reflect/main.cpp`：

| 偏移 | 字段 | 类型 | 语义 |
| --- | --- | --- | --- |
| `0` | `meta` | `uvec4` | `x = cascadeCount [1..4]`, `y = shadowFlags`, `z = resolution`, `w = pad` |
| `16` | `params` | `vec4` | `x = maxShadowDistance`, `y = farFadeStart`, `z = pcfRadiusTexels`, `w = cascadeBlendFraction` |
| `32` | `lightViewProj[4]` | `mat4[4]` | 世界空间到各级 Standard-Z 光源裁剪空间矩阵 |
| `288` | `splitAndBias[4]` | `vec4[4]` | `x = splitNear`, `y = splitFar`, `z = normalBiasWorld`, `w = depthBias` |
| `352` | `texelAndBlend[4]` | `vec4[4]` | `x = worldTexelSize`, `y = invResolution`, `z = blendWidth`, `w = depthRange` |

Push Constants 增量：
- `RenderLightingPushParams`：新增 `shadowCascadeSlot`（96 B ≤ 128 B 预算），`flags` 扩展 `bit4 = CSM`、`bit5 = CascadeTint`。
- `RenderTransparentPushParams`：复用既有 `pad0` 偏移 `68` 为 `shadowCascadeSlot`（保持 80 B 不变），复用同一 `flags` 位定义。

---

## 6. 反例清单与验收计划

| 编号 | 验证目标 / 反例 | 验收方式 |
| --- | --- | --- |
| **T135-1** | Practical Split 单调性与 $\lambda \in \{0, 0.5, 0.75, 1.0\}$ 闭式精确度 | `render-directional-shadow` 纯 CPU 单测 |
| **T135-2** | TAA Halton 抖动不变性：8 个抖动相位下级联矩阵按位一致 | `render-directional-shadow` 纯 CPU 单测 |
| **T135-3** | 旋转不变半径与 Texel Snapping：平移/旋转后静止世界点阴影纹素小数相位误差 `< 1e-4` | `render-directional-shadow` 纯 CPU 单测 |
| **T135-4** | 边界拒绝与离屏投影物：平行 `(0,1,0)` 光源、非有限矩阵、空场景、近/远面突变、相机后方上游投影物落入 `[0, 1]` | `render-directional-shadow` 纯 CPU 单测 |
| **T136-1** | 4 层 2D Array 生产与逐层 Sync2 屏障（`VK_VALIDATION_VALIDATE_SYNC=1`） | `render-csm-parity` GPU 测试（Heap 1.4 + Set 1.3） |
| **T136-2** | Direct vs GPU Indirect 逐级剔除等价、离屏投影物、Alpha Mask 镂空孔洞、Blend 不投射、Shadow Off 零阴影节点裁剪 | `render-csm-parity` GPU 测试（Heap 1.4 + Set 1.3） |
| **T137-1** | `ShadowCascadeGpu` 反射与 ABI 一致性、`BindingTrace` 捕获 4 级阴影与 CSM 光照槽位 | `shader-build-pipeline`、`render-csm-parity` |
| **T137-2** | Deferred、Sorted Forward、OIT 共享 `common/shadow.glsl`（级联选择、跨级混合连续性、远端淡出、级联着色、Single 基线零回归） | `render-csm-parity`、`render-lighting-passes-gpu`、`render-transparency-passes-gpu` |
| **T138-1** | 编辑器配置持久化与 UI 控件（`Off/Single/CSM`、距离/分辨率/$\lambda$/Blend/Bias/PCF/着色/逐层查看/冻结视锥） | `editor-render-config`、`sample-editor-workbench` |
| **T138-2** | 多场景基准对照（Sponza / Feature Test / Showcase）：`Shadow Off` vs `Single` vs `4-Cascade CSM`，记录逐级 Cull/Draw ms、光照 ms、总 GPU 中位数/P95、可见投影物数、Draw 数、Shadow VRAM 及 Heap vs Set 等价性 | `ar_engine --benchmark` 实测数据归档至 `build/benchmarks/e4b-csm/` 并回填本文第 7 节 |

---

## 7. 实测数据与对比结论

### 测试环境与方法

- **设备**：`NVIDIA GeForce RTX 4060 Laptop GPU`（Vulkan `1.4.357`，Driver `2604679168`）
- **配置**：`RelWithDebInfo` 增量构建（无 Validation Layer；内嵌 `build_identity` 仍沿用上次正式门禁 `52eb6e5e...`，**正式双配置 clean-first `python scripts/build_checks.py --full` 与最终构建身份刷新待用户执行**）
- **基准条件**：计时与抓帧严格分离；Timing 统一为 `1920×1080`、GPU Cull、Immediate、`warmup_frames = 32`、`sample_frames = 120`（全部 `120/120` 非溢出正式样本）、GTAO/Bloom 关闭以隔离阴影与光照成本；Sponza 另增 `TAA On` 与 `Vulkan 1.3 Descriptor Set` 对照组。原始 CSV/JSON/PNG 保存在 `build/benchmarks/e4b-csm/`（不入库）。

### 多场景 1080p GPU / CPU / 显存对照（中位数 / P95）

| 场景（实例 / 路径） | 模式 / 后端 | Shadow VRAM | Shadow GPU (ms) | C0..C3 Draw (ms) | C0..C3 Cull (ms) | Lighting GPU (ms) | GPU Total Med / P95 (ms) | CPU Total Med / P95 (ms) |
| --- | --- | ---: | ---: | --- | --- | ---: | ---: | ---: |
| Sponza (`25` / `strafe`) | Shadow Off (Heap 1.4) | 0.0 MiB | 0.000 (pruned) | — | — | 0.228 | 1.726 / 3.543 | 3.653 / 5.034 |
| Sponza (`25` / `strafe`) | Single 2048 (Heap 1.4) | 16.0 MiB | 0.216 | — | — | 0.302 | 2.132 / 4.135 | 4.550 / 5.704 |
| Sponza (`25` / `strafe`) | **4-CSM 2048 (Heap 1.4)** | 64.0 MiB | **0.845** | 0.239 / 0.306 / 0.201 / 0.086 | 0.025 / 0.021 / 0.021 / 0.021 | 0.349 | 3.298 / 4.523 | 5.417 / 6.389 |
| Sponza (`25` / `strafe`) | 4-CSM 1024 (Heap 1.4) | 16.0 MiB | 0.472 | 0.109 / 0.152 / 0.115 / 0.092 | 0.026 / 0.021 / 0.021 / 0.021 | 0.351 | 2.874 / 4.262 | 5.028 / 5.920 |
| Sponza (`25` / `strafe`) | 4-CSM 2048 (Set 1.3) | 64.0 MiB | 0.819 | 0.232 / 0.296 / 0.194 / 0.083 | 0.020 / 0.019 / 0.018 / 0.018 | 0.353 | 2.680 / 4.472 | 4.807 / 6.408 |
| Sponza (`25` / `strafe`) | 4-CSM 2048 + TAA (Heap 1.4) | 64.0 MiB | 1.098 | 0.264 / 0.345 / 0.224 / 0.095 | 0.026 / 0.023 / 0.022 / 0.022 | 0.388 | 5.678 / 6.680 | 7.608 / 8.723 |
| Feature Test (`30` / `sweep`) | Shadow Off (Heap 1.4) | 0.0 MiB | 0.000 (pruned) | — | — | 0.146 | 0.558 / 1.329 | 2.028 / 3.101 |
| Feature Test (`30` / `sweep`) | Single 2048 (Heap 1.4) | 16.0 MiB | 0.028 | — | — | 0.201 | 0.660 / 1.724 | 2.227 / 3.658 |
| Feature Test (`30` / `sweep`) | **4-CSM 2048 (Heap 1.4)** | 64.0 MiB | **0.073** | 0.015 / 0.033 / 0.014 / 0.010 | 0.022 / 0.019 / 0.018 / 0.019 | 0.268 | 0.841 / 1.903 | 2.786 / 3.820 |
| Lake Showcase (`28` / `sweep`) | Shadow Off (Heap 1.4) | 0.0 MiB | 0.000 (pruned) | — | — | 0.247 | 0.712 / 2.152 | 2.344 / 3.711 |
| Lake Showcase (`28` / `sweep`) | Single 2048 (Heap 1.4) | 16.0 MiB | 0.034 | — | — | 0.289 | 0.780 / 1.824 | 2.352 / 3.733 |
| Lake Showcase (`28` / `sweep`) | **4-CSM 2048 (Heap 1.4)** | 64.0 MiB | **0.073** | 0.035 / 0.021 / 0.010 / 0.007 | 0.022 / 0.019 / 0.018 / 0.018 | 0.321 | 0.926 / 2.330 | 2.592 / 4.122 |

### 关键实测结论

1. **双后端一致性**：Sponza `1280×720` 独立抓帧（`frame 0` 与 `frame 5`，每张 `3,687,468 B` PNG）在 Vulkan 1.4 Descriptor Heap 与 Vulkan 1.3 Descriptor Set 下达到 **100% 字节级一致**（`exact_byte_equal = True`）；`render-csm-parity` 合成 GPU 回归亦验证两后端逐像素差异 `<= 1/255` 且开启 `VK_VALIDATION_VALIDATE_SYNC=1` 零告警。
2. **显存与死 Pass 裁剪**：`Shadow Off` 准确释放全部阴影 Pass 与瞬态深度数组（`0.0 MiB`、`shadowMs = N/A`）；`4-CSM 1024` 仅占用 `16.0 MiB`（与 `Single 2048` 显存持平）即可将 Sponza 阴影绘制控制在 `0.472 ms`，适合显存受限或轻负载档位；`4-CSM 2048` 占用 `64.0 MiB`，Sponza 阴影绘制 `0.845 ms`（约 `Single 2048` 的 `3.9×`，光照 Pass 仅增加 `0.047 ms`）。
3. **逐级独立剔除表现**：Sponza 与 Lake Showcase 的四级 Draw 耗时呈现清晰的空间尺度衰减（如 Showcase `C0 0.035 -> C1 0.021 -> C2 0.010 -> C3 0.007 ms`），逐级 Compute Cull 单级仅 `0.018–0.026 ms`。
4. **产品默认基线**：为保持既有回归测试与展示基线零破坏，出厂默认维持 `DirectionalShadowMode::Single`（2048），用户可在 Editor `Render Settings -> Directional Shadows (CSM)` 或 `user.ini` (`r.shadow.mode=2` / `csm`) 中一键切换 4-Cascade CSM 并持久化。
