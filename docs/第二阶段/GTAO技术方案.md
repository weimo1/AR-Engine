# GTAO 技术方案与学习实验

本文定义算法、对照组和验收方法。[开发路线](../开发路线.md)决定优先级，[TASK.md](../../TASK.md)记录进度。[E1c](E1c后处理与展示.md)保留 T131.1–3 的推导、实现契约与既有证据。以下 AO-01～10 均为拟议实验，单项可以得出保留现状的结论。

## 1. 从一个像素读懂当前实现

先选平墙、墙角各一个像素。可见度 V=1 表示无遮挡，V=0 表示完全遮蔽。下图中每条箭头表示实际数据依赖。

~~~text
主视图 Reverse-Z D32 + FrameGpu
  ├─ D32 直接采样 ───────────────────┐
  └─ Raster 逐级 / Compute 单次建链 ──┤ 两者择一生成 R32F 视深 mip 0..L-1
原始中心深度 + 视空间法线 + FrameGpu ──┴→ GtaoMain → Raw AO
原始深度 + 法线 + FrameGpu + Raw AO ───→ GtaoBlur → Filtered AO
材质 AO × Filtered AO ─────────────────→ 间接漫反射
~~~

1. 从 [RenderPipeline](../../engine/render/src/RenderPipeline.cpp) 进入 [GtaoPass](../../engine/render/src/passes/lighting/GtaoPass.cpp)。画出开关关闭、D32 直读、预过滤三种图。关闭后不应保留 AO 工作，调试输出须注明选的是哪一层。
2. 阅读 [GtaoDepthPass](../../engine/render/src/passes/lighting/GtaoDepthPass.cpp)、[逐级 Raster](../../shaders/lighting/render_gtao_depth.frag) 和 [单次 Compute](../../shaders/lighting/render_gtao_depth.comp)。解释 D32 如何借助逆投影还原视空间位置，为什么正视深为 -z、天空记 0。将 17×9 逐级画到最粗层，检查边缘归属。AO 加权视深不得用于保守遮挡剔除。
3. 阅读 [Evaluate](../../shaders/lighting/render_gtao.frag)。从 main 跟踪一个切片，记录中心位置、法线、半径、两侧采样坐标、LOD、候选地平角和积分。每像素预算为切片数 × 每侧步数 × 2，实际纹理读取还受越界和双 mip 插值影响。当前偏移按 t² 分布，屏幕半径限制为 2～64 px，LOD 由 log2(offsetPx) − 2 得到。对照平墙和内角解释积分差异。
4. 阅读 [Blur](../../shaders/lighting/render_gtao_blur.frag)、[Deferred](../../shaders/lighting/render_deferred.frag) 与 [Lighting](../../shaders/common/lighting.glsl)。解释 5×5 平面距离、法线和空间权重。当前 Raw 已经应用 strength，比较积分时固定 strength=1。分别关闭环境光、仅开自发光，确认直接光和自发光不随 AO 改变。
5. 对照 [GPU 回归](../../tests/render/test_gtao_passes_gpu.cpp) 和 [计时收集](../../engine/render/src/frame/FrameTelemetry.cpp)。在一帧中标出每个绑定字段对应的资源、读写 mip、布局转换和消费方，解释为什么 Compute 写入可被随后片元读取。记录同帧时间戳与采样帧的关联。

## 2. 参考实现与研究问题

| 阅读材料 | 重点观察 | 在本引擎怎样验证 |
| --- | --- | --- |
| [Jimenez 等 GTAO 技术报告](https://www.activision.com/cdn/research/PracticalRealtimeStrategiesTRfinal.pdf) | 切片投影、可见弧积分、多次反射近似 | 手算正对相机的无遮挡平面，再换成斜面和墙角 |
| 本地 Flower，见下表 | 时空采样、厚度、工作组共享、历史管理 | 每次只替换一个环节，保留 AR 原路径 |
| [Intel XeGTAO 说明](https://github.com/GameTechDev/XeGTAO) 与 [Shader](https://github.com/GameTechDev/XeGTAO/blob/master/Source/Rendering/Shaders/XeGTAO.hlsli) | 加权视深、二次分布、薄物体补偿、参考图调参 | 固定预算，把近处细节、远处遮蔽和代价分开比较 |
| [Epic 控制台变量](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-engine-console-variables-reference) | 搜索 r.GTAO.，观察 ThicknessBlend、NumAngles、UseNormals、Downsample、Upsample、SpatialFilter、TemporalFilter、PauseJitter | 借鉴实验控制与调试粒度。公开开关不能证明 UE 内部公式或当前项目实际采用的 AO 路径 |

Flower 本地参照根目录为 `F:/cpp project/flower`，仅供阅读，不加入构建依赖。先从 `source/engine/renderer/pass/ssao_pass.cpp` 跟踪 GTAO 分支，再读 `install/shader/` 下各文件。

| 文件 | 关键差异及取舍 |
| --- | --- |
| gtao_common.glsl、hzb.glsl | 对照输入、输出、历史图和推送常量。Flower 使用远端 HZB，AR 另有 AO 专用深度链。两种 mip 数值不能直接互作真值 |
| gtao_evaluate.glsl | 8×8 组，IGN 加 6 个旋转相位和 4 个径向相位。按步数选择 HZB，含额外一级偏移。搜索上限 256 px。厚度控制弱样本对既有遮挡的衰减。Evaluate 的 2/π 与后续 π/2 要成对看 |
| gtao_prefilter.glsl | 过滤已生成的 AO，16×16 组缓存深度和 AO，利用局部深度梯度做 5×5 过滤。借鉴数据复用，保留 AR 视空间平面与法线权重。边缘线程必须经过所有工作组屏障 |
| gtao_temporal.glsl | 8×8 组，速度重投影、矩阵回退、历史限制、当前帧权重 0.1、切镜重置。实验另加显露区拒绝与可视化，固定权重仅作对照 |

## 3. T131.4 基线与 T131.5 选型

**第一轮只测现状。** 从 [BenchmarkRun](../../editor/BenchmarkRun.cpp) 核对设置读入和结果导出。先用 Sponza 1920×1080 跑通一组，再扩展。分辨率取实际内部渲染尺寸，记录场景与相机路径版本，缺失资产明确标为未测。

| 变量 | 实验设计 |
| --- | --- |
| 主矩阵 | Off 一组，加 D32、Raster、Compute 各配 32/18/16，共 10 组。固定半径、强度、曝光、光照、后处理、相机逐帧姿态和 LOD 模式。平滑 LOD 只在有 mip 的路径独立配对 |
| 场景 | Sponza 静止、慢横移、前进和转角显露。扩至 720p、1440p、材质实验室、Buddha、Bunny、Dragon。材质实验室查光照隔离，模型查褶皱与接触面 |
| 正确性 | Vulkan 1.4 Heap 主测，Set 1.3 同输入核对。启用同步验证，保留 Raw、Filtered、Final 同帧对照及移动片段。逐级读回只比较同一过滤规则的 Raster 与 Compute，D32 是独立画质基线 |
| 性能 | 发布优化配置，关闭验证、读回、录制和调试视图。建议每组预热 120 帧、采集 300 帧、交错顺序重复 3 轮。每轮重置固定轨迹，预热后从相同姿态开始。记录 GPU、驱动、提交版本、配置、VSync、实际后端和回退原因 |
| 统计 | 每帧记录 CPU、GPU 整帧、Depth 全部级别之和、Main、Blur 和 GTAO 合计。先按帧求和，再报中位数、P95 和各轮波动。区分未执行与时间戳缺失。避免将 GPU 分项相加当成整帧耗时 |
| 产物 | 固定配置、复跑命令、逐帧数据、汇总表、同机位裁图和结论。大型输出放在本地产物目录，仓库只保留必要的小型证据和复现入口 |

静止镜头观察噪声和漂移。移动时用相同轨迹配对相同帧，标注栏杆闪烁、接触阴影断裂、光晕和显露残影。直接对相邻屏幕像素作差会混入正常运动。没有可靠对应关系时只报告目视结果，有重投影后再统计有效区域时域残差。

T131.5 先排除漏绘、闪烁明显、同步错误和不可用配置，再比较完整链及整帧代价。差异在重复测量波动内时保留原默认。记录设备能力不足的实际行为、设置持久化与回退方法，冻结基线供后续实验使用。

> **T131.4 & T131.5 实测收口（RTX 4060 Laptop / Vulkan 1.4.357 / `RelWithDebInfo` / `build_identity = 5f919dd0...`）**：
> 已用最终门禁二进制（`input_hash = 3d7f4700...`）完整复跑 Sponza 720p / 1080p / 1440p（11 组主矩阵 + 3 条运动路径）、Sculpture Studio 1080p 与 Showroom 1080p 实测及 Vulkan 1.3 Set 抽查（完整表格见 [E1c后处理与展示](E1c后处理与展示.md#t1314-sponza-1080p-综合画质与性能实测)，全部 173 个 run 摘要与 2 份汇总报告均核验 `build_identity == 5f919dd0...`）。
> - `raster_32` vs `compute_32` 与 Heap 1.4 vs Set 1.3 全场景 **MAE = 0.0000、Max = 0**；
> - 720p / 1080p / 1440p 64 px 上限下，原始 D32 直读均快于 Raster/Compute 深度链（1080p GTAO 合计 `4.526` vs `4.772` / `4.724 ms`；1440p `10.411` vs `10.705` / `11.602 ms`）；Compute 深度链慢于 Raster 2.0–2.4×；`Smooth Depth LOD` 在全分辨率下均为负收益（Main `+23% ~ +67%`）；
> - **T131.5 冻结基线**：保持 `sampling = Baseline32`、`depthMips = false`（开启时默认 `Raster`）、`smoothDepthLod = false`。后续 AO-01～AO-03 全部以该基线为对照原点。

## 4. 进阶实验

### P0 · 基础版本冻结后逐项验证

**AO-01 薄物体与采样半径。** 学习深度缓冲单层表示的局限。先固定上限 64 px，对照原始极值搜索、Flower 式弱样本衰减、XeGTAO 式距离补偿。确认正负方向、角度与余弦空间的遮挡强弱关系，禁用时严格复现原结果。再固定算法，独立对比 64/128/256 px。测试薄杆与同高度厚墙、离地薄片、窗帘、近景雕像及斜面。记录遮蔽宽度、墙角保持、接触丢失和横移稳定性，防止靠全局减弱 AO 获得改善。

> **AO-01 实测记录与结论（已完成，`build/benchmarks/ao01-thin-and-radius/`，`build_identity = 5f919dd0...` / 37 runs）**：
> - **共享核心**：已将 GTAO 地平线搜索抽离至 [gtao_eval_core.glsl](../../shaders/common/gtao_eval_core.glsl)，在 `RenderGtaoPushParams` 复用最后 12 字节承载 `maxScreenRadiusPx`、`thicknessMode` 与 `thicknessHeuristic`，禁用态（`None` + `64 px`）与 T131.5 基线逐位一致。
> - **确定性薄杆 vs 同高度厚墙夹具（`render-gtao-parity`，Heap/Set 双后端一致）**：3 px 悬空薄杆旁暗晕基线 `0.790` → Flower(`0.65`) 升至 `0.875`（`+0.085`）、XeGTAO(`0.70`) 显著去黑晕；同高度厚墙内角基线 `0.834` → Flower(`0.65`) 保持 `0.814`（无削弱），XeGTAO(`0.70`) 保持 `< 0.90` 且薄杆缓解幅度远大于墙角变化。近景半径探测 `64 → 128 → 256 px` 依次 `1.000 → 0.936 → 0.922`。
> - **真实场景（Sponza 1080p & Sculpture Studio 1080p）**：
>   - `XeGTAO Z-Comp (0.50)` 表现最均衡：几乎零额外 GPU 开销，Sponza / Sculptures 深凹角平均变化仅 `+8.4 / +4.5 / 255`，局部悬空遮挡最大去黑晕达 `+210 / +207 / 255`；
>   - `Flower Decay (0.35 / 0.65)` 在合成厚墙表现优异，但在真实雕像狭小褶皱中后续远步易跨出褶皱落回外部表面，导致深褶皱平均变亮 `+20.1 ~ +34.8 / 255`；
>   - 固定 4 步径向下放宽 `maxScreenRadiusPx` 至 `128 / 256 px` 虽能补足近景大物体遮挡（开阔区 `-0.9 ~ -1.0 / 255`），但首步跨度同比放大导致极近接触缝变亮 `+6.7 ~ +13.1 / 255`。
> - **取舍**：维持 T131.5 冻结基线（`None`、`64 px`），保留三模式与三档半径上限为会话对照控制。

**AO-02 Compute Evaluate。** 先做全分辨率 8×8 组。Fragment 与 Compute 共用积分和采样逻辑，各自负责像素坐标与输出。固定像素中心、噪声、LOD、量化和边界，直接比未降噪结果。检查输出格式存储能力、越界保护和写后读依赖。记录 GPU 时间与可获得的寄存器、占用率数据。没有收益可保留 Fragment 默认。

> **AO-02 实测记录与结论（已完成，`build/benchmarks/ao02-compute-evaluate/`，`build_identity = 5f919dd0...` / 38 runs）**：
> - **单源共享**：新增 8×8 [render_gtao_eval.comp](../../shaders/lighting/render_gtao_eval.comp)（含 `render_gtao_eval_mips.comp` 变体），与 `render_gtao.frag` 完全共用 [gtao_eval_core.glsl](../../shaders/common/gtao_eval_core.glsl)；`GtaoPass::prepare()` 检查 `R8Unorm StorageImage` 能力，不支持时显式返回 `RequestedApiUnsupported`，绝不静默回退。
> - **等价性验收**：奇数与非整组尺寸（`1×1`、`1×7`、`17×9`、`65×37`、`64×64`，含天空/斜面/薄边/极近几何，`render-gtao-parity` 双后端通过）以及 Sponza 1080p（2,073,600 px）与 1440p（3,686,400 px）实测中，Fragment vs Compute Raw AO 及 Heap 1.4 vs Set 1.3 **全部达到 `max_diff = 0/255`、不一致像素数 `0`、`MAE = 0.000000`**（远优于 `<= 1/255` 目标），且 `recordedDispatchCount() == 1`、`BindingTrace` 核实 `StorageImage` 绑定。
> - **GPU 耗时（RTX 4060 Laptop / `RelWithDebInfo` / ABBA 360 帧）**：1080p `d32_32` Main `3.354` (Frag) vs `3.993 ms` (Comp)，GTAO 合计 `5.453` vs `5.231 ms`；1080p `d32_16` Main `1.654` vs `1.808 ms`，GTAO 合计 `3.684` vs `3.300 ms`；1080p `mips_32` Main `3.314` vs `4.214 ms`；1440p `d32_32` Main `7.358` vs `7.114 ms`（`-3.3%`，GTAO 合计 `9.839` vs `9.502 ms`），1440p `d32_16` GTAO 合计 `6.952` vs `6.176 ms`（`-11.2%`）。
> - **取舍**：无共享内存的单像素全分辨率 Compute 相比硬件光栅化在 1080p 单项略慢，继续保持 **Fragment** 为产品默认，保留 Compute Evaluate 供 AO-03 整链 Compute 交叉对照。

**AO-03 Compute 空间降噪。** 先固定同一张 Raw AO 输入，对照 Fragment、直接读取 Compute、共享内存 Compute。保留原 5×5 权重。16×16 输出需覆盖 20×20 含边界区域，另测 8×8。协作加载时安全处理边界，所有线程完成同步再屏蔽无效输出。列出每组缓存字节数，检查共享深度、AO、法线的成本。理论邻域引用减少不能代替 GPU 时间。最后交叉验证 Evaluate 和 Blur 的组合。

> **AO-03 实测记录与结论（已完成，`build/benchmarks/ao03-compute-blur/`，`build_identity = 5f919dd0...` / 37 runs）**：
> - **单源权重与协作加载安全**：抽离 5×5 平面距离 + 法线 `dot^8` + 空间高斯权重至 [gtao_blur_core.glsl](../../shaders/common/gtao_blur_core.glsl)，Fragment [render_gtao_blur.frag](../../shaders/lighting/render_gtao_blur.frag) 与同源三变体 [render_gtao_blur.comp](../../shaders/lighting/render_gtao_blur.comp) 共用。共享内存路径显式保证**全工作组所有线程先完成协作加载及 `memoryBarrierShared(); barrier();` 后，再屏蔽越界输出线程**（规避 Flower `gtao_prefilter.glsl` 越界提前返回导致的非一致屏障问题）。
> - **共享内存精确字节数（每纹素 5 × FP32 = 20 B，零额外法线/深度量化误差）**：
>   - `render_gtao_blur_direct.comp`（8×8）：**0 B LDS**，每像素 75 次全局纹理采样；
>   - `render_gtao_blur_lds8.comp`（8×8 → 12×12 tile = 144 元素）：**2,880 B（2.81 KiB）LDS/组**，全局纹理采样降至 6.75 次/像素（`-91.0%`）；
>   - `render_gtao_blur_lds16.comp`（16×16 → 20×20 tile = 400 元素）：**8,000 B（7.81 KiB）LDS/组**，全局纹理采样降至 4.69 次/像素（`-93.75%`）。
> - **等价性验收**：奇数/非整组尺寸（`1×1`、`1×7`、`17×9`、`65×37`、`64×64`，`render-gtao-parity` 双后端通过）以及 Sponza 1080p（2,073,600 px）与 1440p（3,686,400 px）全 5 种组合 + Heap vs Set 对照，**全部达到 `max_diff = 0/255`、不一致像素数 `0`、`MAE = 0.000000`**。
> - **真实 GPU 耗时（RTX 4060 Laptop / `RelWithDebInfo` / ABBA 360 帧，ms）**：
>   - **Sponza 1080p**：`Frag+Frag`（Blur `1.347` / GTAO `5.427` / 整帧 `8.223`）、`Frag+Direct`（Blur `1.529` `+13.5%`）、`Frag+LDS8`（Blur `0.952` `-29.3%`）、`Frag+LDS16`（Blur `0.981` `-27.2%` / GTAO `4.411`）、`CompEval+LDS8`（Blur **`0.701` `-48.0%`** / 整帧 `7.904`）、`CompEval+LDS16`（Blur **`0.640` `-52.5%`** / GTAO **`4.807` `-11.4%`** / 整帧 **`7.544` `-8.3%`**）。
>   - **Sponza 1440p**：`Frag+Frag`（Blur `2.518` / GTAO `9.823` / 整帧 `15.395`）、`Frag+Direct`（Blur `3.122` `+24.0%`）、`Frag+LDS8`（Blur `2.263` `-10.1%` / 整帧 `14.288`）、`Frag+LDS16`（Blur `2.127` `-15.5%`）、`CompEval+LDS8`（Blur **`1.518` `-39.7%`** / 整帧 `14.165`）、`CompEval+LDS16`（Blur **`1.423` `-43.5%`** / GTAO **`8.775` `-10.7%`** / 整帧 **`13.194` `-14.3%`**）。
> - **核心硬件结论与取舍**：直接读取 Compute 慢于 Fragment（`+13.5% ~ +24.0%`）；16×16 共享内存稳定优于 8×8 且大幅削减 5×5 双边滤波耗时（同为 Compute 上游时消除 Graphics→Compute 管线排空气泡，Blur 实测加速 **43.5%–52.5%**，1080p/1440p 整帧提速 **8.3% / 14.3%**）。按本方案 §5 约定，暂不覆盖 T131.5 冻结基线（默认维持 `Fragment`），`Compute Eval + Shared 16×16` 作为已验证 0 误差正向加速候选并入 T134。

AO-02/03 的等价验收先按同设备同输入 R8 最大误差 1/255 设置目标，另外报告不一致像素数、最大误差坐标和误差图。超出时定位坐标、舍入、读取或公式差异，不自动放宽阈值。覆盖 1×1、1×7、17×9、非整组尺寸、天空、斜面、薄边、极近几何及视口调整。无效访问、NaN、同步报错均阻止启用。

### P1 · 分辨率与时域

- **AO-04** 先研究半分辨率深度和法线如何对应同一表面。半宽半高向上取整，测试简单插值与全分辨率深度感知上采样。比较完整链成本、细栏杆、边缘漏色及奇数尺寸末行末列。
- **AO-05** 研究固定 IGN 与 6×4 相位序列，支持冻结帧号、单步及重置。先输出各相位和静态累积对照。AO-06 可用前，产品保持固定采样。
- **AO-06** 按[原生 TAA 的共享深度约定](原生TAA技术方案.md)，速度为上帧减当前帧的无抖动 UV。AO 与 RefDepth 在同一栅格，用 `uv + motionUV + (Jprev - Jcur) / extent` 读取。静态几何速度为零时仍要补偿投影抖动。按视图隔离上一帧与当前帧，提交成功才推进历史，按 GPU 完成点退役。切镜、尺寸或场景变化、关闭重开时重置。越界、深度或法线不一致时拒绝历史。在有效区域对比固定权重、范围裁剪和置信度累积。显示速度、历史权重及拒绝原因，验证移动物体、突然显露和快速转向。与 TAA 开关交叉检查双重累积拖影。

> **AO-05 / AO-06（TA-10）修复前实测记录与结论（工程实现与三场景实测完成，`build/benchmarks/ta09-10-sharpen-gtao/ta09_10_report.json`，待最终双配置门禁与统一 DSH 复核）**：
> - **算法与相对 Flower `gtao_temporal.glsl` 的关键修正**：
>   - AO-05 在 [gtao_eval_core.glsl](../../shaders/common/gtao_eval_core.glsl) 复用 `RenderGtaoPushParams::{temporalPhase, temporalFlags}`（保持 80 B ABI 不变）实现 6 旋转 × 4 径向 24 相位时空 IGN 序列，支持暂停与固定相位调试；`temporalFlags == 0` 时与 T131.5 基线逐 bit 一致。
>   - AO-06 新增 8×8 Compute [render_gtao_temporal.comp](../../shaders/lighting/render_gtao_temporal.comp)（10×10 0.8 KB LDS Tile，96 B `RenderGtaoTemporalPushParams`），规避了 Flower `gtao_temporal.glsl` 三处缺陷：(1) 用 Reverse-Z Cross-5 最近前景速度膨胀与 4 点共享历史视深（`ViewHistory.RefDepth`）显露检查替代 Flower `abs(v12.x + v12.y)` 符号抵消；(2) 用同表面 3×3 邻域 FP32 方差裁剪（`mean ± gamma*sigma` 与局部极值求交）替代 Flower 固定 `±0.1` 阈值；(3) 拒绝时干净回退至当前空间 AO 并标记 `RejectReason`，绝不混合当前 UV 的未重投影旧 AO。
> - **四象限与 32 / 18 / 16 采样预算实测（RTX 4060 Laptop, 1080p `strafe` 120 帧中位数，T131.5 DepthMips Compute + Frag Eval/Blur 基线）**：
>
>   | 场景与组合（Heap 1.4） | `Main` | `Blur` | `Temporal` | `GTAO 合计` | GPU 整帧中位数 / P95 | 历史显存（Color / Depth / AO） |
>   | --- | ---: | ---: | ---: | ---: | ---: | --- |
>   | Sponza `Spatial 32 + TAA Off` | `4.047 ms` | `0.871 ms` | — | `5.383 ms` | `7.377 / 7.997 ms` | `0 / 0 / 0 MB` |
>   | Sponza `Spatial 32 + TAA On` | `4.304 ms` | `0.893 ms` | — | `5.714 ms` | `9.117 / 9.817 ms` | `33.18 / 16.59 / 0 MB` |
>   | Sponza `Temporal 32 + TAA Off` | `4.177 ms` | `0.904 ms` | `0.310 ms` | `5.910 ms` | `8.409 / 9.229 ms` | **`0`** `/ 16.59 / 4.15 MB` |
>   | Sponza `Temporal 32 + TAA On` | `4.411 ms` | `0.957 ms` | `0.315 ms` | `6.094 ms` | `9.575 / 10.800 ms` | `33.18 /` **`16.59`** `/ 4.15 MB` |
>   | Sponza `Temporal 18 + TAA On` | `2.391 ms` | `0.912 ms` | `0.325 ms` | `4.425 ms` | `7.825 / 8.937 ms` | `33.18 / 16.59 / 4.15 MB` |
>   | Sponza `Temporal 16 + TAA On` | `2.124 ms` | `0.911 ms` | `0.323 ms` | **`4.244 ms (-25.7%)`** | **`7.682 / 8.703 ms`** | `33.18 / 16.59 / 4.15 MB` |
>   | Sponza `Temporal 16 + TAA Off` | `2.024 ms` | `0.847 ms` | `0.303 ms` | **`3.824 ms (-29.0%)`** | **`6.184 / 7.159 ms`** | **`0`** `/ 16.59 / 4.15 MB` |
>   | Sculptures `Spatial 32 + TAA On` | `4.513 ms` | `0.877 ms` | — | `5.757 ms` | `9.642 / 10.653 ms` | `33.18 / 16.59 / 0 MB` |
>   | Sculptures `Temporal 16 + TAA On` | `2.124 ms` | `0.893 ms` | `0.317 ms` | **`4.172 ms (-27.5%)`** | **`8.251 / 9.360 ms`** | `33.18 / 16.59 / 4.15 MB` |
>   | Showroom `Spatial 32 + TAA On` | `3.962 ms` | `0.698 ms` | — | `5.071 ms` | `6.900 / 8.167 ms` | `33.18 / 16.59 / 0 MB` |
>   | Showroom `Temporal 16 + TAA On` | `1.729 ms` | `0.711 ms` | `0.252 ms` | **`3.509 ms (-30.8%)`** | **`5.395 / 5.988 ms`** | `33.18 / 16.59 / 4.15 MB` |
>
> - **画质与双重时间滤波观察**：`Temporal GTAO + TAA Off` 静态画面帧间 MAE 仅 `0.0351`；`Temporal GTAO + TAA On` 在 Sponza `corner_reveal` 中准确识别并拒绝 `0.223%` 柱体边缘新显露像素，最终画面与 `Spatial 32 + TAA On` 全图 MAE 仅 `0.2995`（无大面积黑影拖尾），Heap 1.4 vs Set 1.3 Final 全图 `MAE = 0.0 / Max = 0`。维持 T131.5 冻结基线（`temporalSampling = false`、`temporalEnabled = false`），作为独立低预算优化项并入 T134 与 AO-03 Shared 16×16 Compute Blur 联合评估。
- **AO-10** 先复用解析夹具，条件具备时加入离线高样本光线参考。对齐相机、法线、半径、衰减和可见度定义，区分屏幕外缺失与估计误差。固定调参与留出机位，报告有效区域 MAE、RMSE、差异图和时间成本。高采样屏幕空间结果只能作为对照。

### P2 · 与光照结合

- **AO-07 Bent Normal** 在标量可见度之外输出未遮挡方向。明确坐标空间、退化回退与编码，检查方向长度、单侧开口方向、相机旋转和新增带宽。仅在间接漫反射对照中启用。
- **AO-08 Multi-Bounce** 用线性反照率近似补偿色彩。比较白墙、暗墙、彩色墙和金属球，保持原可见度调试图，避免材质 AO 重复相乘。
- **AO-09 Specular Occlusion** 独立评估粗糙度、视角与遮挡方向对环境镜面的影响。分别检查镜面球、粗糙金属和掠射角。默认不改直接光、现有阴影或自发光。

## 5. 接入和每轮交付

- 先在实验配置中暴露单一变量，面板常驻只保留有明确用途的控制。切换路径须报告请求值与实际执行值。实验分支按现有 Shader 清单、参数布局校验、Graph 声明、采样器和资源退役规则接入。没有消费者的变体不预建。
- 每批写清输入、输出、公式、一个可能出错的反例、复现命令、画面与计时、结论和局限。保留一张从 Shader 字段追到 Graph 资源的图，回答“如果去掉这一步，哪个像素或哪组数据会变”。
- 独立实验不得覆盖 T131.5 基线。确认收益后再单独调整默认配置。失败或无收益时记录结果并清理无用开关，首版作品集和毕业交付不依赖全部研究完成。

最新显露边缘修复、暂停切镜与 Sponza 同机复测见[原生 TAA 技术方案](原生TAA技术方案.md)末节。单次帧时间对照用于回归观察，保留原有默认选项。
