# E1c 后处理与 FeatureTest 展示

修订 2，2026-12-05，已按 R4 自治 Pass 与动态 `RenderGraph` 架构同步归属（不再扩建旧 `PresentationGraph` 或 RHI 私有效果资源）。依赖 [E1a](E1a环境与材质.md)、[E1b](E1b透明与多光源.md) 的线性 HDR 和材质，观测与退出沿用[公共架构](架构接口与诊断.md)。

## 当前进度（T131 采样对照）

T131.4 起的实验矩阵、学习顺序与 AO-01～10 验收见 [GTAO 技术方案](GTAO技术方案.md)。以下保留现有实现与基线证据。

- **已完成**：`render::PostProcessSettings` / `ToneMapMode`（ACES / AgX / Reinhard / Khronos PBR Neutral）、自治 `BloomPass`（`engine/render/src/passes/postprocess/BloomPass.cpp` + `shaders/postprocess/bloom.glsl`，13-tap Karis 降采样 + 3×3 Tent 加法上采样）、`FxaaPass`（`engine/render/src/passes/postprocess/FxaaPass.cpp` + `shaders/postprocess/render_fxaa.frag`，位于 `DisplayPass` 后、`OverlayPass` 前）、`RenderPipeline` 编排、`RuntimeSession::setPostProcess` 与编辑器 Render Settings 面板实时调参（Set 1.3 / Heap 1.4 逐像素等价）。
- **尚未完成**：GTAO 多场景运动画质与 GPU 耗时验收、后处理设置随场景持久化、Bloom/FXAA 专项数值边界夹具。

### 从 Bloom 看一次全屏效果怎样执行

从 [BloomPass::addToGraph](../../engine/render/src/passes/postprocess/BloomPass.cpp) 读起。假设画面为 1920×1080，先在编辑器中把 Bloom Mips 设为 1，再设为 3。三层时可以沿下表在 [bloom.glsl](../../shaders/postprocess/bloom.glsl) 中查找对应宏。每一行代表一次全屏三角形绘制。

| GPU 标签 | 编译宏 | 读取 | 写入 | 画面变化 |
|---|---|---|---|---|
| BloomDown.0 | BLOOM_PREFILTER | 场景 HDR | Mip 0，960×540 | 依据 threshold 和 knee 提取高亮，Karis 权重抑制孤立亮点 |
| BloomDown.1 | BLOOM_DOWNSAMPLE | Mip 0 | Mip 1，480×270 | 13 个采样点加权降采样 |
| BloomDown.2 | BLOOM_DOWNSAMPLE | Mip 1 | Mip 2，240×135 | 再次缩小，覆盖更大区域 |
| BloomUp.1 | BLOOM_UPSAMPLE | Mip 2 | Mip 1 | 3×3 帐篷滤波，叠加到已有亮度 |
| BloomUp.0 | BLOOM_UPSAMPLE | Mip 1 | Mip 0 | 得到最终光晕 |

**参数从哪来？** [参数头](../../shaders/shared/params/PostProcessParams.h) 中的 RenderBloomPushParams 是一次绘制的 32 字节数据。BloomPass 填写阈值、软过渡和滤波半径，借用共享线性采样器，通过 [RenderContext](../../engine/render/src/passes/common/RenderContext.h) 与 `FullscreenProgram<BloomStepArgs>` 线性声明每一层读写：先预检与声明要读写的层，再在录制时由编译期成员指针把源层解析为 sourceSlot，从目标获取 dstWidth 和 dstHeight，最后调用 pushConstants 和 draw。Shader 通过 bloom.threshold 等字段读取。上采样的 `addToMip` 对应 `FullscreenWriteMode::PreserveAdd`（加法混合与 Load），因此旧内容被保留。[Display](../../shaders/output/render_display.frag) 在线性 HDR 中把 Mip 0 乘以 intensity 后加回场景。

**如何自己试？** 在开发版中打开 Bloom，固定曝光，先调高阈值，观察哪些亮点最先失去光晕。再把 Mips 设为 1，此时只有首行执行。改动 upsampleTent 后按 F5，此时应看不到这段改动的影响。把 Mips 改为 3，再观察变化。实验后恢复代码并再次按 F5。

[编译清单](../../shaders/shaders.json) 将同一源文件以三个互斥宏分别编译为三个片元程序。prepare 取得对应管线并借用共享采样器。修改函数体可使用开发版 F5，增加变体、修改共享数据布局或 C++ 时需重新构建并启动编辑器。

### T131 空间采样与滤波对照

以 `68529b0` 为基线，默认 32 样本。Sponza 交叉实验分别替换主计算、滤波和两个阶段。Balanced18 原主计算两轮中位数为 0.398、0.409 ms，仅替换主计算后为 0.463、0.464 ms。移除去重分支的候选仍需 0.437、0.441 ms。最终保留原主计算和采样位置。滤波保持完整 5×5 邻域，空间高斯权重取两个一维常量的乘积，法线权重通过三次平方求八次幂，固定循环提供展开提示。

下表估算投影半径对重复采样的影响。取 [0, π) 内 256 个等分区间中点和 [0, 1) 内 128 个抖动区间中点，按 Shader 的步距生成每侧整数偏移，统计重复偏移占总步数的比例。忽略背景、屏幕外裁剪及线程分支差异。

| 投影半径 | 每侧 4 步（32、16 档） | 每侧 3 步（18 档） |
|---|---:|---:|
| 2 px | 63.8% | 56.6% |
| 4 px | 37.9% | 31.6% |
| 8 px | 22.5% | 6.5% |
| 16 px | 2.1% | 0.0% |
| 32 px | 0.0% | 0.0% |

`render-gtao-parity` 对三档分别验证斜面、画面边缘、天空、孤立前景轮廓和调试输出。上表仅估算已放弃的偏移去重方案，不能预测线程分支和实际耗时。

#### Sponza 单机对照

RTX 4060 Laptop，Vulkan 1.4 Heap，RelWithDebInfo，1280×720，半径 0.75 m、强度 1、衰减 0.65。仅换滤波的最终候选与基线按候选、基线、基线、候选顺序运行。每档每轮预热 60 帧，转动视角采集 240 帧，计时关闭截图。下表单位为 ms，滤波列分别列出两轮中位数，合计按 480 帧逐帧相加后取分位数。

| 档位 | 基线滤波 | 候选滤波 | 合计中位数 基线 → 候选 | 合计 P95 基线 → 候选 |
|---|---|---|---|---|
| 32 | 0.311 / 0.309 | 0.285 / 0.289 | 1.043 → 1.104 | 1.538 → 1.313 |
| 18 | 0.459 / 0.296 | 0.281 / 0.430 | 0.713 → 0.705 | 1.349 → 1.014 |
| 16 | 0.457 / 0.313 | 0.273 / 0.427 | 0.803 → 0.638 | 1.144 → 1.099 |

32 档的滤波两轮均更快，但合计中位数上升。18、16 档滤波轮间波动明显，暂不认定整体加速。需在稳定频率与更高分辨率下复测。

画质另采每档 3 帧静止和 24 帧原地转头（每帧 0.002 弧度），比较同机位 8 位 AO 调试画面。每档仅一个像素样本差值超过 1，最大为 2。按视图投影矩阵重投影上一帧，双线性采样并去掉四周 8 像素后，三档平均绝对残差分别为 1.572、1.535、1.779，前后保留三位小数一致。残差包含重采样误差，尚未覆盖平移遮挡变化、其他场景与分辨率。

## 代码与公开设置

| 实际 / 候选位置 | 职责 | 状态 |
| --- | --- | --- |
| `engine/render/include/render/View.h` | `ToneMapMode`、`PostProcessSettings` 与参数校验（`isValidPostProcessSettings`） | 已落地，含 GTAO 采样档位 |
| `engine/render/src/passes/postprocess/BloomPass.cpp`、`FxaaPass.cpp`、`DisplayPass.cpp` | 自治效果 Pass，直接经 `render::RenderGraph` 声明瞬态资源、子资源 per-mip 读写与窄录制上下文，零修改 `ar_rhi` | 已落地 |
| `engine/render/src/passes/lighting/GtaoPass.cpp` | 空间 GTAO + 深度/法线保边滤波，输出 AO 供 `DeferredLightingPass` 间接光消费 | 已接入，待综合验收 |
| `engine/render/src/RenderPipeline.cpp` | 拼合 `GBuffer → (GTAO) → Lighting → Skybox → (Transparent) → (Bloom) → Display/ToneMap → (FXAA) → Overlay` | Bloom/ToneMap/FXAA 已落地 |
| `shaders/postprocess/bloom.glsl`、`render_fxaa.frag`、`render_display.frag`、`shaders/lighting/render_gtao.frag`、`render_gtao_blur.frag` | 独立具名产品 Shader，与 `shaders/shared/params/` 共享 Push DTO，Set/Heap 复用同一 SPIR-V | Bloom/FXAA/Display/GTAO 已落地 |
| `engine/runtime`、`editor/EditorShell.cpp` | `RuntimeSession::setPostProcess`、Render Settings 实时控件及后续 `scene.json` 持久化 | 实时控制已落地，持久化待补 |
| `editor/content/feature_test`（候选） | 综合效果展示夹具，原 `showroom` 独立保留作为回归基线 | 尚未开始 |

## T131 第一组实验 · 角度分辨率与径向分辨率

在 Render Settings 打开 GTAO，切换 GTAO Samples。配置键为 `[GTAO]` 下的 `r.gtao.sampling`，通过现有用户 INI 覆盖保存。旧配置缺键时保留原版。算法开关、灰度调试和采样档位相互独立，灰度调试仅在 Final 视图生效。

| INI | 显示 | 切片 × 每侧步数 × 两侧 | 观察重点 |
|---|---|---|---|
| 0 | Baseline | 4 × 4 × 2 = 32 | 原始采样分布，作为同机位对照 |
| 1 | Balanced | 3 × 3 × 2 = 18 | 减少方向与步数，观察远离折角的遮蔽衰减 |
| 2 | Radial | 2 × 4 × 2 = 16 | 保留每侧四步，观察斜边、细柱和转动时的方向敏感性 |

切片是经过视线的一张平面。每个切片沿屏幕上的两个相反方向搜索地平角，再把可见圆弧对投影法线积分。总数表示每个有效像素的地平线深度读取上限，不含中心深度和降噪阶段。[主 Shader](../../shaders/lighting/render_gtao.frag) 共用二次径向分布、静态噪声和原版角度衰减。[GtaoPass](../../engine/render/src/passes/lighting/GtaoPass.cpp) 在构图时冻结档位，用 48 B 推送块的偏移 32、36 传入切片数和步数。三个档位均为全分辨率，沿用 [5×5 保边滤波](../../shaders/lighting/render_gtao_blur.frag) 和间接光合成。

### 资料与选型

- [Jimenez 等人的 GTAO 原始报告](https://www.activision.com/cdn/research/PracticalRealtimeStrategiesTRfinal.pdf) 用于核对积分。[Intel XeGTAO](https://github.com/GameTechDev/XeGTAO) 的全分辨率高质量档提供 3×3 参考。本实验仅借用采样预算，深度 Mip 作为独立实验开关，未迁入边缘信息滤波。
- 本地 Flower 的 `source/engine/renderer/pass/ssao_pass.cpp` 从组件读取方向和步数，备用配置为 2×4。其 `install/shader/gtao_evaluate.glsl` 可读取 Hi-Z，`gtao_prefilter.glsl` 过滤已生成的 AO，`gtao_temporal.glsl` 利用速度和历史帧。这里的 prefilter 与 XeGTAO 对输入深度的预过滤含义不同。
- [Unity URP 2026 年 6 月 GTAO 预览](https://discussions.unity.com/t/preview-of-urp-ground-truth-ambient-occlusion-gtao/1724061) 将方向、步数、滤波与时间累积分开。AR Engine 先固定空间噪声，待运动矢量和历史失效规则具备后再试跨帧旋转。
- [2026 年 7 月的光追遮挡点复用预印本](https://arxiv.org/abs/2607.23122) 研究跨像素复用光线首次命中点。它依赖额外光追数据，单独保留为未来参考。

### 如何比较

1. 使用 Heap 主路径，在 Sponza、Buddha 和材质实验室固定相机、视口、光照、半径、强度和衰减。先看 GTAO Debug View，再看正常合成，保留关闭对照。保持相同的 Bloom、曝光和抗锯齿设置。
2. 在 Renderer Info 查看同一 GPU 帧的 `GtaoMain` 和 `GtaoBlur`。建议预热 120 帧，采集 300 帧，报告各段及逐帧合计的中位数和 P95。关闭验证和捕获后再做正式测速。动态循环会影响编译器展开，32 样本的旧版计时应从改动前二进制独立获取。
3. 固定速度平移并旋转，检查细栏杆背后的黑边、屏幕边缘、倾斜平面条纹和闪烁。[GPU 回归](../../tests/render/test_gtao_passes_gpu.cpp) 以 64×64 折角探针比较三档，并限制同档 Heap/Set 的最大差异为 1/255。与基线的差异不能代替光追真值误差。
4. 开启深度 Mip 时把同帧所有 `GtaoDepth.*` 节点耗时计入总数。保留已有 Reverse-Z 约定，验证奇数尺寸、前后景深度断层及薄物体，再决定是否改用 Compute 与边缘辅助降噪。

### T131.1 第一课：从一个像素看懂 GTAO

先在 Sponza 找到柱脚和地面相接的位置，固定相机，保持 Debug View 为 Final。打开 GTAO，选 32 样本，Strength 设为 1，关掉 Prefilter Depth Mips。打开 GTAO Debug View (Grayscale)，再切换 Raw AO (Before Blur)。白色表示没有遮蔽，越暗表示估算的环境可见度越低。这个开关只在灰度模式生效，不写入 INI。

1. 在 [GtaoPass::render](../../engine/render/src/passes/lighting/GtaoPass.cpp) 找到输入。深度告诉我们表面在哪，法线告诉我们它朝哪，帧缓冲中的相机矩阵把像素和深度还原为视空间位置。depthSlot 等字段保存资源索引，采样后才得到深度值。
2. 在 [render_gtao.frag](../../shaders/lighting/render_gtao.frag) 从 main 读起。以当前像素为中心，沿屏幕上一个方向及其反方向找遮挡。每条线对应一个穿过视线的切片。32 样本就是 4 个切片 × 两侧 × 每侧 4 步。先只跟踪一个切片，观察右侧障碍物怎样让 h2 变小，左侧障碍物怎样让 h1 变大。
3. 假设表面正对相机，投影法线长度为 1，角度 n 为 0。把它代入 gtaoIntegrateArc，得到 (2 − cos(2h1) − cos(2h2)) / 4。两边无遮挡时角度为 −90° 和 90°，结果为 1。右边被墙挡到 45° 时为 0.75，两边都挡到 45° 时为 0.5。这是单个切片的贡献。实际像素还会合并各切片、应用 Strength 并写入 R8。
4. Raw AO 显示上述 R8 结果，跳过 GtaoBlur。关闭 Raw AO，观察 5×5 双边滤波能否消掉地面颗粒，同时保留柱脚细节。再缓慢横移，比较细栏杆边缘。如果噪声在滤波前就存在，优先追踪采样位置和深度断层。若滤波后才出现跨轮廓的暗边，检查深度与法线权重。两种视图都没有历史帧累积。

动手题：把采样改成 16，先猜沿一条线的步数和方向数哪个发生变化，再回到 samplingPattern 核对。每次只改变一个变量。

### T131 视空间深度预过滤实验

在 Render Settings 启用 GTAO 后切换 **Prefilter Depth Mips**。用户 INI 的 `[GTAO]` 下 `r.gtao.depthMips` 默认 false。两种路径共享三档采样预算、噪声、积分和滤波。不开启时直接取 D32 的 LOD 0，不创建额外图资源。开启时使用以下路径。

1. [GtaoDepthPass](../../engine/render/src/passes/lighting/GtaoDepthPass.cpp) 以全屏三角形逐级写一张 R32Float 图。层数取自然链与 5 的较小值。第 0 层把 Reverse-Z 还原为正视距，天空保留 0。每次降采样使用前一层独立视图，按整数区间分配源像素，奇数边缘最多覆盖 3×3。
2. [预过滤 Shader](../../shaders/lighting/render_gtao_depth.frag) 参考 [Intel XeGTAO 深度滤波](https://github.com/GameTechDev/XeGTAO/blob/master/Source/Rendering/Shaders/XeGTAO.hlsli) 的远侧加权。忽略天空，以有效最远深度为中心，深度差超过 0.75 倍 AO 半径时权重归零，衰减起点沿用本引擎的 falloff 参数。全空输出 0。这条链只为 AO 服务，不能用作遮挡剔除的保守 HZB。
3. 主计算变体 `render_gtao_mips.frag` 仍用原深度定位中心。周围采样按 `floor(log2(像素步距) - 2)` 选择层级，限制在有效范围；取该层视距沿原采样射线重建。滤波保持原始深度。没有引入时域历史或 XeGTAO 的其他阶段。

### T131.2 固定与平滑深度 LOD 对照

在 Render Settings 开启 Prefilter Depth Mips 后，使用 **Smooth Depth LOD** 切换实验。默认关闭，开关只保留在当前会话。关闭深度链始终直接读 D32。切换后只改变邻域取样，中心位置、采样方向、半径、强度和双边滤波保持一致。

[主 Shader](../../shaders/lighting/render_gtao.frag) 的 `depthFootprint` 为每对正负采样选择相同的层级和权重。固定模式在 8、16、32、64 px 直接换层。实验模式在边界前后各 0.25 个 LOD 内用 smoothstep 过渡。例如第一次从约 6.73 px 开始，8 px 两层各占一半，约 9.51 px 结束。只有相邻层存在且权重大于零才多采一次。屏幕半径有 64 px 上限，实际采样偏移更小，最后一档可能只走到过渡区前半段。

`sampleHorizon` 使用同一条观察射线分别重建两层的位置。`horizonAngle` 先做距离衰减、限制到表面切平面，再混合两层候选角。无有效深度的一层贡献切平面角。这样不会在栏杆和后墙之间插值出虚假深度，但无法恢复深度预过滤已经丢弃的细节。平滑模式会增加部分深度读取与角度计算，是否改善闪烁、能否接受开销均待实测。

验收时对每个采样档位分别比较 D32、固定 Mip、平滑 Mip。固定 Sponza 相机轨迹、分辨率和光照，先用灰度 Raw AO 看细栏杆、墙角、天空轮廓在平移和旋转时的跳变，再恢复双边滤波对照。正常 Final 模式测同帧所有深度级、主计算与滤波的总耗时，另报主计算增量。下方旧数据只覆盖前两条路径。

**Sponza 首轮对照**，基线为 `a0369a8` 的采样及滤波，同一可执行文件切换选项。沿用上述 720p Heap 场景与相机，按关、开、开、关交错，第二轮反向跑档位，每档每路径 480 帧。单位 ms，合计先逐帧相加再统计。运动残差来自另一组 24 帧转头的 8 位 AO 画面，未测平移。

| 采样 | 五级预过滤中位数 | 总中位数 关 → 开 | 总 P95 关 → 开 | 运动残差 关 → 开 |
|---|---:|---:|---:|---:|
| 32 | 0.050 | 1.131 → 1.238 | 1.387 → 1.449 | 1.572 → 1.613 |
| 18 | 0.050 | 0.723 → 0.841 | 1.025 → 1.177 | 1.535 → 1.553 |
| 16 | 0.056 | 0.785 → 0.846 | 1.255 → 1.168 | 1.779 → 1.791 |

同机位开关对照平均相差 0.86–0.90 个灰度级，约 1.9% 的像素差值超过 8，最大差值 214。差异不等于真值误差。当前保持默认关闭。下一步观察深度断层和细栏杆，比较固定与平滑 LOD 过渡，再评估单次 Compute 生成和更高分辨率收益。

`render-gtao-parity` 在 Heap 和 Set 上回读 17×9、1×7、1×1、2×2 的全部层，按已知视距验证末行末列、空背景、近景剔除和权重过渡。另以 65×37 折角场景覆盖三档的整图后端对照。

### T131.3 单次 Compute 生成 GTAO 深度链

**本批只换深度生产者。** 在 `Prefilter Depth Mips` 开启时提供会话级 Raster / Compute 选择，默认 Raster。关闭预过滤时仍直接读 D32，不创建金字塔。沿用 T131.2 的 Smooth Depth LOD、三档采样、Raw AO 和模糊开关，不改变主积分、可见度、光照合成和用户 INI。显式选择 Compute 遇到设备或管线不支持时给出原因，保留可用的旧设置和 Raster 路径，不允许静默替换后端。首次对照不引入异步计算队列。

**参考和差别。** Flower 本地 `source/engine/renderer/pass/hzb_pass.cpp` 与 `install/shader/hzb.glsl` 使用 8×8 线程组，逐级 dispatch，分别输出 Reverse-Z 最近和最远深度。它的 `gtao_prefilter.glsl` 过滤的是 AO。参考 [XeGTAO_PrefilterDepths16x16](https://github.com/GameTechDev/XeGTAO/blob/master/Source/Rendering/Shaders/XeGTAO.hlsli#L546) 的工作组内归约思路。数值基线始终是本项目 [Raster Shader](../../shaders/lighting/render_gtao_depth.frag)，包括天空 0、正视空间轴向深度、忽略无效样本、以最远有效深度为中心的半径衰减和原累加顺序。该深度链不满足通用保守 HZB 的极值契约。

#### 分组与奇数尺寸

沿用 [GtaoDepthPass](../../engine/render/src/passes/lighting/GtaoDepthPass.cpp) 的单张 R32Float 纹理，层数为自然链与 5 的较小值。一个 Graph Compute Pass、一条 dispatch 命令完成所有存在的层，包括 Mip 0。工作组 8×8，**每组拥有最后一级的一个像素**，组数等于最后一级的实际宽高。若调用的是按线程总数向上取整的助手，先核对其参数单位。禁止对原图尺寸直接按 16 向上取整来推断组数。

从最后一级 texel 对应的半开区间 `[g,g+1)` 开始，按 X、Y 两轴分别从子级向父级递推。若子级长为 C、父级长为 P，父区间为 `[floor(begin*P/C), floor(end*P/C))`。逐级整数除法必须与 Raster 一致。邻组共享同一个区间边界，所以每级都无重叠、无遗漏，也不需要跨组等待。不要将多次取整合并成一次比例换算。

| 单轴 Mip 0 长度 | 实际逐级长度 | 最后一组覆盖的 Mip 0 长度 |
|---:|---|---:|
| 1（另一轴较长） | 1 → 1 → 1 → 1 → 1 | 1 |
| 31 | 31 → 15 → 7 → 3 → 1 | 31 |
| 65 | 65 → 32 → 16 → 8 → 4 | 17 |
| 1080 | 1080 → 540 → 270 → 135 → 67 | 24 |
| 1920 | 1920 → 960 → 480 → 240 → 120 | 16 |

1. 常规完整组处理 16×16 原图，64 个线程各负责一个 Mip 1 texel。按该 texel 的父区间加载 D32，线性化、写出唯一的 Mip 0，并在寄存器内过滤出 Mip 1，同时写回图和共享内存。短链按实际尺寸处理，只有一级时只写 Mip 0。
2. 边界组以线程扁平索引按 64 步长遍历实际 Mip 1 区域。每个父区间每轴最多 3 个样本。由 `P <= 2*C+1` 得最多五级时各层单组跨度上限 31、15、7、3、1，分配共享内存不能只按 8×8 假设。建议两块共享数组轮换，例如 15×15 和 7×7 个 float，避免同一轮提前覆写其他线程尚未读取的数据。
3. 后续每级读取上一层共享值，按全图分区求采样范围，减去本组上一层起点得到局部下标。写出独立的单 Mip Storage View。每轮生产与消费之间所有线程执行相同的共享内存屏障，空闲线程也要参加。禁止非一致提前返回，禁止跨组读取其他组在本次 dispatch 刚写的结果。常规组的快捷路径仅在先验证与通用路径相等后采用。

#### 接入边界

- [ComputeDispatch](../../engine/render/src/passes/common/ComputeDispatch.h) 现有 bindTexture 按 Color2D 校验，已有写入助手主要针对 Buffer。补最小的深度采样读和单 mip Storage 写契约，复用 [PassContext](../../engine/render/include/render/graph/PassContext.h) 的 writeStorageTexture、storageSlot 及 [现有用例](../../tests/render/test_render_graph_v2.cpp)。先验证同 Pass 内同纹理不同 mip 写入可表达；不得扩大允许重叠访问的范围，也不得把 D32 伪装为 Color。
- 声明 D32 深度和 FrameGpu 的 Compute 读取，每个实际输出 mip 单独声明一次写入并解析相应 View。顺序传递图版本，整组成功后发布完整链，失败时保留原写游标并报告首错。下游仍用整链采样视图。RenderGraph 负责逐子资源 Compute 写到 Fragment 采样读和测试 Transfer 读的屏障。不要在效果层手写 Vulkan 命令。
- 新 Shader 采用独立逻辑 ID、共享推送参数和具名 Slot 契约。输出槽不假定连续，缺失层不解析也不访问。同步 [参数](../../shaders/shared/params/GtaoParams.h)、[反射](../../tools/shader_reflect/main.cpp)、[清单](../../shaders/shaders.json)、安装及 Shader 测试。Set/Heap 使用同一 SPIR-V。追踪中可区分 Raster 各级与 Compute 单节点，检查各 mip 的范围与真实槽号，Profiler 记录真实时间。
- 两条生产路径共享深度语义。允许复用局部 GLSL 纯函数，保留独立 CPU 参考和 Raster 结果，不能仅依赖两条共享代码路径互相证明。准备、热重载失败、释放与重建遵循既有 Pass 生命周期。无需修改全局 Bindless 分配策略。

#### 验收与交接

- 先用 CPU 分区测试覆盖 1–5 级、单轴为 1、跨组边界和最坏尾块，断言每层每个像素恰写一次。增加同 mip 重叠拒绝、缺层、过期句柄和失败不发布测试。
- 扩展 [GTAO GPU 测试](../../tests/render/test_gtao_passes_gpu.cpp)。原深度用例的上传和回读各固定 4096 B，增加尺寸前按实际总字节和对齐扩容。对 1×1、1×7、17×9、31×31、32×32、33×17、65×37、64×1080 等输入逐级独立读回，覆盖全空、常量、仅尾像素、深度台阶、跨组细条和斜面。天空严格为 0，排除 NaN/Inf，记录最坏误差的坐标与层级，预先确定浮点容差并保持原断言。
- 检查真实 Heap 1.4 与 Set 1.3，固定及平滑 LOD × 三档，最终 AO 沿用跨后端 1/255 容差。关闭预过滤时零深度节点，Raster 有 L 个，Compute 仅一个且只有一次 dispatch。验证 Sync Validation、可选资源和追踪，不以节点个数代替 dispatch 计数。
- T131.4 再统一测 Sponza 与复杂模型，固定轨迹、分辨率、采样和 LOD，比 Raster 各级之和与 Compute 节点，以及完整 GTAO 链的中位数/P95。记录边界工作量、移动闪烁、误差和性能回退。保留旧路径直到 T131.5 决定默认值。用户执行全量脚本，未运行项不得记为通过。

#### 工程实现与验收状态

- **已落地实现**：[render_gtao_depth.comp](../../shaders/lighting/render_gtao_depth.comp)（8×8 工作组、`sDepthA[15*15]`/`sDepthB[7*7]` 共享内存轮换、`memoryBarrierShared()+barrier()` 一致控制流、精确整数除法区间递推）、[GtaoParams.h](../../shaders/shared/params/GtaoParams.h) `RenderGtaoDepthComputePushParams`（48 B）、[ComputeDispatch.h](../../engine/render/src/passes/common/ComputeDispatch.h)（`bindDepth`/`writeStorageTexture`/`dispatchGroups` 与重叠/格式/单 mip/失败保游标校验）、[GtaoDepthPass.cpp](../../engine/render/src/passes/lighting/GtaoDepthPass.cpp)（`computeGtaoDepthDispatchGroups`/`computeGtaoDepthWorkgroupPartition`、R32Float `StorageImage` 能力检测与无静默回退）、[RuntimeSession.cpp](../../engine/runtime/src/RuntimeSession.cpp) 能力校验、[RenderSettingsPanel.cpp](../../editor/ui/panels/RenderSettingsPanel.cpp) 会话级 `Depth Prefilter Backend` 切换，以及 [test_render_scene_passes.cpp](../../tests/render/test_render_scene_passes.cpp) 与 [test_gtao_passes_gpu.cpp](../../tests/render/test_gtao_passes_gpu.cpp) 回归。
- **验收证据**：双配置 clean-first 全量门禁 `python scripts/build_checks.py` **16/16** 通过（Debug / RelWithDebInfo 各 **166/166**、每配置 65 GPU、零警告零错误，`input_hash` `06d22ff8ba05c214fcae0b3bc0e40eaa5bb394696c18e700d027f6904f0fdc60`），`render-gbuffer-input-validation`、`render-gtao-parity`（含真实 `recordedDispatchCount() == 1`、`BindingTrace`、Heap 1.4 / Set 1.3 与 Vulkan Sync Validation）、`shader-build-pipeline`（59 条编译条目）、`shader-reflect`、`sample-installed-package`、`check_cpp_quality.py --worktree` 与 `workflow.py ci` 全过；DSH 独立代码评审结论 **PASS**。
- **后续事项**：不支持 Compute 设备的独立硬件负向实测列为非阻断观察项；多场景与多分辨率画质/性能实测、RenderDoc 抓帧与最终默认方案决策按 T131.4–T131.5 推进。

### T131.4 Sponza 1080p 综合画质与性能实测

#### 测试基础设施复用

复用既有 [FrameTelemetry](../../engine/render/src/frame/FrameTelemetry.cpp) 与 [BenchmarkRun](../../editor/BenchmarkRun.cpp)（`ar_engine.exe --benchmark SPEC_JSON`），未新建平行基准框架：

- [FrameTimings.h](../../engine/render/include/render/frame/FrameTimings.h) 与 `mapGpuTimingFromProfile()` 逐帧汇总 `gtaoDepthMs`（`GtaoDepth.*` 累加或 `GtaoDepthCompute`）、`gtaoMainMs`（`GtaoMain`）、`gtaoBlurMs`（`GtaoBlur`）及同帧合计 `gtaoTotalMs`。
- `BenchmarkConfig` 向后兼容扩展 `post_process.gtao`、`environment`（`constant`/`directional`）、`camera` 覆盖、`camera_path`（`static`/`strafe`/`advance`/`corner_reveal`/`sweep`）及分离式 `capture_frames` / `capture_modes`（`final`/`ao_filtered`/`ao_raw`）。
- **正确性验证与性能计时严格分离**：计时轮在 `RelWithDebInfo`（`validation_enabled = false`）下关闭截屏与读回（`enableScreenshot = false`）；画质捕获轮显式走 `mode = "capture_only"`，输出原子无损 RGBA PNG 且不计入正式计时统计。

#### Sponza 1080p 固定条件与硬件环境

- **设备、驱动与构建身份**：NVIDIA GeForce RTX 4060 Laptop GPU · Vulkan 1.4.357 · 驱动原始版本号 `2604679168` · `RelWithDebInfo`（`validation_enabled = false`）· `immediate` 呈现模式 · `1920 × 1080` · 最终门禁二进制 `build_identity = 5f919dd0a209fe64728801f43c7891b6734145dfec3924ab396c9b02eea362b1`（`input_hash = 3d7f4700ca32e84ddb5d9e9c3e711eb85a94296758afdf6a5d8dfd917192df3d`）。
- **场景与固定参数**：Sponza Atrium（25 实例），中性环境光（`constant`），2048 方向光阴影，`exposure_ev = 0.0`，GTAO `radius_meters = 0.75`、`strength = 1.0`、`falloff = 0.65`。基准相机 `pos = [9.0, 1.65, 0.0]` 沿中庭长轴向 `-X` 观察柱列与拱廊；4 条路径：`static`（静止）、`strafe`（沿右轴 `±1.4 m` 缓慢横移）、`advance`（沿水平前向推进 `4.0 m`）、`corner_reveal`（横移 `±1.6 m` + 前进 `0.8 m` + `22°` 偏航绕柱显露）。
- **样本与原始产物**：每组 `warmup = 48` 帧 + Drain + `sample = 180` 帧；静止路径采用 ABBA 正反两轮对称（每组 360 帧）。全套 74 组可复跑 JSON、原始 `frames.csv`、`summary.json`、1080p 无损 PNG 及聚合报告保存在 `build/benchmarks/t131-4-sponza-1080p/`（全部 74 个摘要与汇总报告已核验 `build_identity == 5f919dd0...`）。

#### 分项与整帧 GPU / CPU 耗时（Heap 1.4 主路径，单位 ms）

**静止镜头（`static`，正反两轮合并 n = 360 帧）：**

| 配置 | Depth 中位 | Main 中位 | Blur 中位 | GTAO 合计中位 / P95 | 整帧 GPU 中位 / P95 | CPU 帧时间中位 / P95（含等待帧槽） |
|---|---:|---:|---:|---:|---:|---:|
| `gtao_off` | - | - | - | - | 1.813 / 3.158 | 3.810 / 4.415 |
| `d32_32` | - | 2.906 | 0.865 | 4.526 / 4.987 | 6.663 / 7.810 | 8.415 / 9.469 |
| `d32_18` | - | 1.587 | 0.844 | 2.907 / 4.168 | 5.667 / 6.718 | 7.175 / 8.768 |
| `d32_16` | - | 1.409 | 0.846 | 2.441 / 3.785 | 5.318 / 5.756 | 6.805 / 7.924 |
| `raster_32` | 0.130 | 2.968 | 0.855 | 4.772 / 5.229 | 6.801 / 8.187 | 8.646 / 9.739 |
| `raster_18` | 0.129 | 1.616 | 0.830 | 3.539 / 4.271 | 5.812 / 7.035 | 7.397 / 8.867 |
| `raster_16` | 0.130 | 1.422 | 0.831 | 2.726 / 3.732 | 5.247 / 5.745 | 6.688 / 7.781 |
| `compute_32` | 0.295 | 2.961 | 0.857 | 4.724 / 5.325 | 6.798 / 8.273 | 8.394 / 9.774 |
| `compute_18` | 0.289 | 1.828 | 1.047 | 3.635 / 4.377 | 5.965 / 7.117 | 7.740 / 8.794 |
| `compute_16` | 0.290 | 1.649 | 0.868 | 3.308 / 4.017 | 5.684 / 6.621 | 7.301 / 8.450 |
| `compute_32_smooth` | 0.289 | 4.392 | 1.061 | 5.872 / 6.558 | 8.212 / 9.380 | 9.916 / 11.145 |

**三条运动路径（Heap 1.4，n = 180 帧）与 Set 1.3 静止抽查（整帧 GPU 中位 / GTAO 合计中位，ms）：**

| 配置 | `strafe` 横移 | `advance` 前进 | `corner_reveal` 转角显露 | Set 1.3 `static` 抽查 |
|---|---:|---:|---:|---:|
| `gtao_off` | 3.015 / - | 2.796 / - | 2.296 / - | - |
| `d32_32` | 9.542 / 5.839 | 9.523 / 6.010 | 9.724 / 5.956 | 8.557 / 5.706 |
| `raster_32` | 8.740 / 5.830 | 8.708 / 5.593 | 8.471 / 5.912 | 8.711 / 6.036 |
| `compute_32` | 9.383 / 6.116 | 12.772 / 8.277 | 9.891 / 6.494 | 9.048 / 6.221 |
| `compute_18` | 8.474 / 5.027 | - | 8.441 / 4.986 | - |
| `compute_16` | 7.089 / 4.308 | - | 7.219 / 4.332 | - |
| `compute_32_smooth` | 10.350 / 7.384 | 14.857 / 10.677 | 11.900 / 8.726 | - |

#### 画质、运动稳定性与实测结论（非预设判断）

1. **像素正确性与双后端一致性**：Sponza 1080p 全图 2,073,600 像素下，`raster_32` 与 `compute_32` 在 `ao_raw`（`max_diff = 0`, `mismatch = 0`）均完全逐位一致；Vulkan 1.4 Heap 与 Vulkan 1.3 Set 在 `d32_32`、`raster_32`、`compute_32` 三组同样 **MAE = 0.0000、Max = 0**。
2. **Compute 深度链（0.295 ms）当前慢于逐级 Raster（0.130 ms）**：8×8 工作组每线程串行写 4 个 Mip 0 纹素且绕过硬件 ROP/颜色压缩，后三级归约活跃线程少（16/4/1 of 64）；且深度预过滤仅占 1080p 整帧的 2%–4.5%，真正瓶颈是 `GtaoMain`（2.91–2.97 ms）与 `GtaoBlur`（0.86–0.87 ms）。
3. **1080p 下 Depth Mips 未能明显加速 `GtaoMain`**：RTX 4060 的 24 MB L2 可完整容纳 7.9 MB 的 1080p D32 深度图，额外 mip 计算略增总耗时（GTAO 合计 `4.526` vs `4.772` / `4.724 ms`），全图 Filtered AO 差异 `MAE = 0.858 / 255`（边缘微亮 `+0.507 / 255`）。
4. **采样档位 32 / 18 / 16 权衡**：`18` 档与 `16` 档分别削减 `GtaoMain` 耗时约 **45%** 与 **51%**（整帧节省 `1.0–1.35 ms`）。`16` 档（2×4）因保留 4 步径向步进，滤波后更接近 32 档（`ao_filtered MAE = 1.328 / 255`；对比 `18` 档 3×3 `MAE = 1.976 / 255`、`mean_signed = +1.575` 偏亮丢细节），但 `16` 档原始高频噪声约为 32 档的两倍，更依赖双边滤波。
5. **`Smooth Depth LOD` 为负收益实验**：`GtaoMain` 激增 **+48.3%**（2.961 → 4.392 ms），而最终画面差异仅 `final MAE = 0.0144 / 255`，不建议设为默认。
6. **漏光与暗晕核查**：开 GTAO 相对 `gtao_off` 异常变亮（`> +1 / 255`）像素仅 `0.132%`（Tone Mapping 量化边界），无大面积漏光；墙角/柱脚接触暗化可达 `-134 / 255`。

#### T131.4 扩展实测：720p / 1440p 与多场景（Sculpture Studio / Showroom）

沿同一最终门禁二进制（`build_identity = 5f919dd0...`、`input_hash = 3d7f4700...`）完成扩展矩阵（99 组全量复跑与身份校验，ABBA 2 轮交错、每轮预热 48 帧 + 采集 180 帧 = 360 帧，独立 `capture_only` 无损 PNG 截屏与 Set 1.3 抽查），产物位于 `build/benchmarks/t131-4-extended/`。

**Sponza 720p（1280×720）与 1440p（2560×1440）Heap 1.4 静止 ABBA 汇总（中位 / P95，ms）：**

| 配置 | 720p Depth | 720p Main | 720p Blur | 720p GTAO | 720p GPU 整帧 | 1440p Depth | 1440p Main | 1440p Blur | 1440p GTAO | 1440p GPU 整帧 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `gtao_off` | - | - | - | - | 1.103 / 2.699 | - | - | - | - | 4.695 / 5.817 |
| `d32_32` | - | 1.354 | 0.376 | 2.080 / 3.768 | 4.141 / 5.160 | - | 7.323 | 3.147 | 10.411 / 12.418 | 15.596 / 18.481 |
| `d32_18` | - | 0.691 | 0.372 | 1.356 / 3.777 | 3.891 / 5.141 | - | 5.096 | 2.841 | 7.468 / 10.005 | 13.072 / 15.962 |
| `d32_16` | - | 0.608 | 0.364 | 1.226 / 2.762 | 3.400 / 4.209 | - | 4.128 | 2.891 | 6.799 / 8.875 | 12.418 / 15.321 |
| `raster_32` | 0.066 | 1.194 | 0.370 | 2.196 / 3.849 | 4.297 / 5.268 | 0.229 | 7.823 | 2.450 | 10.705 / 13.508 | 15.806 / 19.156 |
| `raster_18` | 0.065 | 0.693 | 0.366 | 1.376 / 3.276 | 3.424 / 4.642 | 0.231 | 5.163 | 2.628 | 7.791 / 10.316 | 12.983 / 16.484 |
| `raster_16` | 0.064 | 0.602 | 0.359 | 1.248 / 3.226 | 2.982 / 4.748 | 0.231 | 4.214 | 2.598 | 7.081 / 8.685 | 12.127 / 14.479 |
| `compute_32` | 0.131 | 1.208 | 0.372 | 2.408 / 3.749 | 4.362 / 5.059 | 0.552 | 7.503 | 2.722 | 11.602 / 14.729 | 16.794 / 20.660 |
| `compute_18` | 0.128 | 0.684 | 0.368 | 1.476 / 3.306 | 3.229 / 4.754 | 0.765 | 5.268 | 3.398 | 9.509 / 12.922 | 14.806 / 19.880 |
| `compute_16` | 0.129 | 0.601 | 0.360 | 1.322 / 3.379 | 3.270 / 4.718 | 0.563 | 4.787 | 2.520 | 7.896 / 10.142 | 13.519 / 16.211 |
| `compute_32_smooth` | 0.133 | 1.816 | 0.610 | 3.508 / 4.423 | 5.112 / 6.457 | 0.543 | 9.230 | 2.804 | 12.704 / 16.168 | 17.483 / 21.532 |

**Sculpture Studio（Bunny/Buddha/Dragon，1080p）与 Showroom（材质实验室，1080p）Heap 1.4 汇总（中位 / P95，ms）：**

| 场景 / 配置 | Depth | Main | Blur | GTAO 合计 | GPU 整帧 | CPU 整帧 | 轮间波动 |
|---|---:|---:|---:|---:|---:|---:|---:|
| Sculptures `gtao_off` | - | - | - | - | 3.271 / 4.671 | 5.271 / 6.392 | 0.052 |
| Sculptures `d32_32` | - | 3.541 | 1.227 | 5.393 / 6.326 | 8.840 / 11.251 | 11.063 / 13.268 | 1.298 |
| Sculptures `d32_16` | - | 1.475 | 1.012 | 2.938 / 4.721 | 6.908 / 9.178 | 8.967 / 11.148 | 0.747 |
| Sculptures `raster_32` | 0.129 | 3.831 | 1.247 | 5.848 / 7.023 | 9.800 / 11.448 | 11.956 / 13.776 | 0.365 |
| Sculptures `compute_32` | 0.297 | 3.487 | 1.116 | 6.003 / 7.483 | 9.508 / 11.610 | 11.693 / 13.972 | 0.756 |
| Sculptures `compute_18` | 0.296 | 1.968 | 1.169 | 4.881 / 5.688 | 8.416 / 10.443 | 10.826 / 12.502 | 0.192 |
| Sculptures `compute_16` | 0.297 | 1.686 | 1.103 | 4.494 / 5.715 | 8.266 / 10.996 | 10.426 / 13.098 | 1.193 |
| Sculptures `compute_32_smooth` | 0.298 | 5.812 | 1.127 | 7.564 / 9.807 | 11.768 / 14.274 | 13.901 / 16.190 | 1.189 |
| Showroom `gtao_off` | - | - | - | - | 0.583 / 1.821 | 2.157 / 3.418 | 0.001 |
| Showroom `d32_32` | - | 2.897 | 0.916 | 4.530 / 5.275 | 5.524 / 6.737 | 7.292 / 8.967 | 0.316 |
| Showroom `raster_32` | 0.114 | 2.725 | 0.914 | 4.760 / 5.764 | 5.758 / 7.030 | 7.522 / 9.228 | 0.304 |
| Showroom `compute_32` | 0.265 | 3.055 | 0.700 | 5.104 / 5.866 | 6.024 / 7.351 | 7.790 / 9.594 | 0.020 |
| Showroom `compute_16` | 0.263 | 1.385 | 0.690 | 3.449 / 4.438 | 4.477 / 5.276 | 6.236 / 7.600 | 0.434 |

**扩展定量比对结论**：
- `raster_32` vs `compute_32`（Raw AO）：720p、1440p、Sculptures、Showroom 全部 **MAE = 0.0000、Max = 0**；
- Vulkan 1.4 Heap vs Vulkan 1.3 Set（Final）：Sponza 1440p（`d32_32` / `raster_32` / `compute_32`）与 Sculptures 1080p（`compute_32`）全部 **MAE = 0.0000、Max = 0**；
- 漏光核查（`gtao_off` vs `compute_32` Final）：Sculptures 与 Showroom `brighter_gt1_pct = 0.0%`，Sponza 1440p `0.134%`（色调映射边界量化）；
- 即使在 **1440p**（14.7 MB D32 深度），64 px 半径上限下 `d32_32` GTAO 合计（`10.411 ms`）仍快于 `raster_32`（`10.705 ms`）与 `compute_32`（`11.602 ms`）；Compute 深度链（`0.552 ms`）仍慢于 Raster（`0.229 ms`）约 2.4×；`Smooth Depth LOD` 在全部场景与分辨率均为负收益（`+23% ~ +67%` Main 耗时）。

### T131.5 基础版本默认选型与冻结基线

严格依据 T131.4 最终构建 `5f919dd0...` 横跨 720p / 1080p / 1440p × 3 个真实场景的画质、稳定性、设备支持与 GPU 计时证据，确定并冻结以下产品默认基线：

1. **默认采样档位**：保持 `GtaoSampling::Baseline32`（4×4，32 次采样）。1080p 下 `d32_32` 整帧中位 `6.66 ms`，原始噪声约为 `Radial16` 的一半且无 `Balanced18` 的边缘偏亮；`Balanced18` 与 `Radial16` 保留在 INI（`r.gtao.sampling`）与面板中作为低预算档位。
2. **默认深度路径**：保持 `depthMips = false`（原始 D32 直读），若开启 `depthMips = true` 则默认 `depthBackend = GtaoDepthBackend::Raster`。在 720p / 1080p / 1440p 实测中，64 px 搜索上限下 D32 直读在三档预算总体最快且零额外深度链显存；Raster 深度预过滤比 Compute 稳定快 2.0–2.4× 且不依赖 `R32Float` StorageImage。
3. **会话实验项与不支持设备行为**：
   - `depthBackend = Compute` 保留为会话对照开关；若物理设备不支持 `R32Float` `StorageImage`，`RuntimeSession::setPostProcess()` 与 `GtaoPass::addToGraph()` 显式返回 `RequestedApiUnsupported`，绝不静默回退至 Raster，编辑器面板对应选项灰显并展示具体原因。
   - `smoothDepthLod` 保留为会话对照开关（默认 `false`），实测负收益不作为默认。
4. **设置持久化与手动对照方法**：
   - `r.gtao.enabled`、`r.gtao.sampling`、`r.gtao.depthMips`、`r.gtao.radiusMeters`、`r.gtao.strength`、`r.gtao.falloff` 通过 `RenderConfigStore` 持久化并经 `editor-render-config` 回归验证（1/1 PASS）；会话实验开关不写入用户 INI，重开编辑器自动回到冻结基线。
   - 手动复跑与对照命令：使用 `ar_engine.exe --benchmark <spec.json>`（规格模板位于 `build/benchmarks/t131-4-sponza-1080p/specs/` 与 `build/benchmarks/t131-4-extended/specs/`），或在编辑器 `Render Settings` 面板实时切换 `GTAO Samples`、`Prefilter Depth Mips`、`Depth Prefilter Backend` 与 `GTAO Debug View (Grayscale)` / `Raw AO`。
5. **下一步瓶颈定位**：1080p / 1440p 下 GTAO 占整帧 GPU 62%–68%，其中 `GtaoMain`（58%–73%）与 `GtaoBlur`（21%–25%）为主瓶颈，深度链仅占 3%–6%，因此后续 AO-01（薄物体与大半径）、AO-02（Compute Evaluate）与 AO-03（Compute Shared-Memory Blur）直接对准主要画质与性能瓶颈。

### 首轮探针数据

Debug 下运行 `render-gtao-parity`，半径 1.2 m、强度 1.25、衰减 0.5。取滤波后的可见度，1 表示无遮蔽。差异为整张 64×64 R8 图逐像素绝对差的均值，除以 255 归一化，含背景。

| 样本上限 | 平面 (4,32) | 中距 (25,32) | 折角 (31,32) | 与 32 档平均绝对差 |
|---|---:|---:|---:|---:|
| 32 | 0.9922 | 0.9255 | 0.6784 | 0 |
| 18 | 0.9922 | 0.9765 | 0.6824 | 0.00688 |
| 16 | 0.9922 | 0.9412 | 0.6706 | 0.00809 |

该样例中 18 档整图更接近基线，16 档在中距点更接近。尚未完成真实场景的运动稳定性与 GPU 耗时比较，继续使用 32 档作为默认值。

## Graph 与资源安全

空间 GTAO 在动态 RenderGraph 中创建两张全分辨率 R8Unorm 瞬态图。GtaoMain 写原始 AO，GtaoBlur 读原始 AO、法线和深度并写滤波结果。DeferredLighting 按屏幕像素坐标读取结果，要求尺寸与主视图一致。关闭、强度为零或非 Final 视图时跳过这两个阶段。后续半分辨率方案需要显式上采样或调整消费端采样规则。

Bloom 分别使用源和目标 mip，写后读插入相应依赖，同一级的读写若算法不安全则使用 ping-pong。帧槽资源在完成条件后复用。格式、尺寸与 mip 链内存需要检查，关闭某效果不释放仍被在途帧采样的图像。

## 算法口径和调试输出

1. **GTAO。** 从本帧法线与 Reverse-Z 深度重建视空间位置，按米解释 radius，先得到原始 AO，再作深度/法线保边滤波。背景深度无有效表面时 AO=1。AO 在 Lighting 的间接分量应用，材质 AO 和屏幕 AO 的组合规则固定为一处。当前使用 spatial-only GTAO，不读取历史帧；相机快速移动的噪声与稳定性须实测。
2. **Bloom。** 在曝光/显示语义明确的线性 HDR 上提取高亮，候选使用 scene-linear threshold，逐级 downsample 和 upsample，相加后进入 tone map。mip 数 clamp 到 extent 可支持范围，1×1 或奇数尺寸都有定义。建议保留原 HDR，写独立 composite 目标以便调试对照。
3. **Tone map 与 FXAA。** Bloom 后统一曝光和选定 tone map，FXAA 在明确定义的 LDR 亮度/颜色空间处理，最终输出由目标 attachment 完成一次正确编码。方案候选使用线性 UNORM 中间纹理、shader 显式计算 gamma 亮度作边缘判断；实际 FXAA 实现及纹理编码在数值实验后固定。Overlay 在 FXAA 后画，避免 UI 文本被后处理。
4. **DebugView。** 法线/深度/AO/Bloom 调试视图只经过对应的可视化映射，独立于最终画面美术参数。读取当前可用资源，关闭 AO/Bloom 时相关预览显示不可用。保留最终输出和中间结果的抽样探针。

图形全屏与 compute 的取舍按格式能力和已有代码决定，E1c 首批保持单图形队列；算法名称、pass 命名和 GPU 时间戳必须对齐，让面板曲线能定位到真实工作量。

## 场景与验收真值

[Feature Test](../../editor/content/SceneLibrary.md) 已提供独立场景、两个机位和四组同路径截图配置。30 个实例分别覆盖接触阴影、薄几何、材质球、镂空、透明与高亮。渲染比较按相邻配置逐项开启 TAA、Temporal GTAO 和 CAS。每个数值断言使用自己的小夹具，综合场景用来观察交互和完整画面。

| 验证 | 可执行判断 |
| --- | --- |
| AO 平面/墙角 | 无遮挡平面接近 1，墙角遮蔽随距离收敛；背景无错误暗边，AO 不改变纯自发光和被定义为独立的直接光 |
| Bloom 黑图/亮点 | 黑图无自发亮；阈值上下响应有序、亮点向邻域扩散；逐 mip 尺寸与像素预算正确 |
| Tone map/FXAA | 灰阶单调、曝光变化与已选映射一致；斜边处理有预期差异；最终 UI 文字保持清晰 |
| Graph | 未写读拒绝，单个 mip 越界和重叠写冲突拒绝；关闭效果后计划中无该效果读写 |
| Resize 与退役 | 奇数分辨率、1×1、零尺寸折叠恢复、两帧在途开关后无过期绑定及未初始化读 |
| 双路径与基线 | Set/Heap 使用同输入和容差。原 showroom 关闭全部新增效果，回归图像及 CPU/GPU 耗时 |

最小算法 fixture 的容差、采样数和固定像素在实施 proposal 内冻结。不能以“像参考截图”代替可重复验收。候选测试 render-postprocess-plan、sample-postprocess-parity、sample-feature-test 在创建 change 时登记。

## 性能、日志与交付顺序

Tracy 区间 PostProcess.Plan、PostProcess.Resize、PostProcess.Publish；GPU 每个效果区间和总时长，记录分辨率、mip 数、质量设置及显存。预分配复用小向量和 GPU 常量区，关闭效果时没有额外整图回读、Shader 热编译或等待空闲。先测原 P7 同质量基线，再逐项开 AO/Bloom/FXAA，报告中位数和 P95 及共享带宽变化，避免把降低分辨率算成算法优化。

实施先补范围用途和 CPU 计划测试，再逐项 AO、Bloom、FXAA 的 GPU 夹具，最后综合场景与面板。每项保留可独立关闭的回归入口。E1 收口统一检查环境、材质、透明、多光源和所有后处理的交互，并跑双配置与 DSH。

## 取舍

推荐单视图 spatial AO、持久帧槽中间图和显式资源用途。代价是按分辨率增加显存及 AO 缺少时序稳定化；E5 的运动向量/历史系统具备后再接 temporal AO/TAA。Bloom 级数、GTAO 质量档与 FXAA 实现属于本批需要以画质和耗时实验固定的参数。

## T134 性能实验

### 一帧的资源流

下面画出 Compute 深度、Fragment 估算和双边滤波这一路径。虚线是可选的时域分支。

```mermaid
flowchart LR
    G[GBuffer] -->|D32| P[Compute 写五级线性深度]
    P -->|mip 0 至 4| E[GTAO 估算]
    G -->|深度与法线| E
    E -->|原始 AO| B[双边滤波]
    G -->|深度与法线| B
    B -->|空间模式| L[延迟光照]
    B -.-> T[时域重投影]
    H[历史深度与 AO] -.-> T
    V[运动矢量与当前深度] -.-> T
    T -.-> L
    L -->|HDR| A[TAA 与显示]
    T -.->|成功提交后发布| N[下一帧历史]
```

在 `tests/render/test_gtao_passes_gpu.cpp` 的 `render-gtao-parity` 中，上传已知深度和法线代替 GBuffer，末端读回 AO 和 HDR。无 IBL、非调试模式下，开启 Compute 深度链有 6 个存活节点、一次 dispatch。关闭 AO 剩上传、光照、读回 3 个节点，dispatch 为零。

- 查看 `graph.passImageBarriers`。估算前，计算阶段的存储写对片元采样可见，布局切至 ShaderReadOnly，逐段覆盖 mip 0–4，不能丢弃内容。光照前按滤波输出的纹理 ID 核对颜色附件写到片元采样读。相同夹具还验证直接光与自发光不受影响。产品 Shader 在 `shaders/lighting/render_deferred.frag` 将材质 AO 与屏幕 AO 相乘，再由共享光照函数作用于间接漫反射。
- `RgExecutor.cpp` 的帧内末次访问允许受同步约束的物理复用。跨提交由 `RgExecutionReceipt::commit` 把实际提交点交给瞬态池，未提交回滚不虚构 GPU 使用。跨帧历史另归 `HistoryImagePool` 管理。取消帧不推进上一帧历史。图编译断言、真机读回、池回归分别提供证据，未做 RenderDoc 抓帧。

### Sponza 实测（最终门禁构建 `52eb6e5e...`）

RTX 4060 Laptop，Vulkan 1.4 Heap，RelWithDebInfo（`build_id = 52eb6e5e1d1bf0a1759b7946f23d3f91006cb3c6bb92c8f28e2139619e580e20`，`input_hash = 2f234748e81ffdb571f32043ee74050f2205ea88d7770d77912de48fe3cdd1ef`，16/16 门禁与双配置 171/171 通过），1920×1080，25 实例，立即呈现，验证关闭。TAA 开启，Bloom 和锐化关闭。横移幅度 1.2，预热 32 帧，每轮 120 帧，经 `python scripts/measure_gtao.py build/benchmarks/t134-final-52eb6e5e` 轮换三种模式顺序运行 3 轮（9 份 `summary.json` 全部核验为同一最终 `build_id`）。下表每列取三轮对应统计量的中位数，时间单位 ms。CPU 帧时间含等待，不与 GPU 时间相加。

| 模式 | CPU 中位 / P95 | GPU 整帧中位 / P95 | AO 总中位 / P95 | 深度 / 估算 / 滤波 / 时域（中位） | TAA / 几何（中位） | 历史图逻辑字节（Color / Depth / AO / 合计） |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 关闭 AO | 6.812 / 8.043 | 4.034 / 5.791 | — | — | 1.124 / 1.577 | 33,177,600 / 16,588,800 / 0 / 49,766,400 |
| Spatial 32 | 12.884 / 15.006 | 10.606 / 12.678 | 6.768 / 7.862 | 0.301 / 4.441 / 1.120 / — | 0.975 / 1.701 | 33,177,600 / 16,588,800 / 0 / 49,766,400 |
| Temporal 16 | 11.387 / 13.363 | 8.907 / 10.299 | 4.226 / 6.324 | 0.299 / 2.235 / 0.868 / 0.329 | 0.982 / 1.590 | 33,177,600 / 16,588,800 / 4,147,200 / 53,913,600 |

- **最终构建结论**：`Temporal 16` 相对 `Spatial 32` 的 AO 中位耗时下降 **37.6%**（P95 下降 **19.6%**），GPU 整帧中位下降 **16.0%**（P95 下降 **18.8%**），CPU 整帧中位下降 **11.6%**，`GtaoTemporal` 单项仅 `0.329 ms`。同时改变采样预算和历史复用，不能把收益单独归给时域滤波；各阶段中位数不能直接相加。多出的 `4,147,200 B`（`4.15 MB`）是 R8Unorm AO 历史图逻辑估算值（与 TAA 共享单份 `16,588,800 B` R32F 深度历史），未计驱动分配对齐、瞬态峰值或整机显存。对照图可观察窗格、叶片与柱脚，未量化拖影或证明画质等价。
- **历史对照（旧构建 `7d9c2b2a...`，保留于 `build/benchmarks/t134/`，不代表当前工作树）**：关闭 AO CPU `5.274` / GPU `3.085 (P95 4.740)`；Spatial 32 CPU `10.836` / GPU `8.991 (P95 11.064)` / AO `5.824 (P95 7.782)`（`0.302 / 4.124 / 0.894 / —`）；Temporal 16 CPU `8.656` / GPU `7.402 (P95 9.134)` / AO `3.744 (P95 5.684)`（`0.319 / 2.114 / 0.909 / 0.351`，AO `-35.7%`，整帧 `-17.7%`）。最终构建因笔记本热态/抖动栅格修复后绝对帧时整体偏高，但相对收益结构（AO `-37.6%`、整帧 `-16.0%`、时域单项 `0.329 ms`）与历史对照一致。

额外（历史 `7d9c2b2a...` 探索）曾用 Temporal 16 比较两个起点：中庭 (9, 1.65, 0) 几何 1.479、AO 3.851，侧廊 (9, 1.65, 4.2) 几何 1.014、AO 3.726。当前只有 25 个实例，未测片元过绘或真实遮挡率。暂不提前 Hi-Z，下一阶段按 T135 做固定分割 CSM。更大场景再比较预深度和剔除总成本。

### 单节点编辑

`tests/render/test_instance_buffers.cpp` 的隐藏用例 `[.t134]` 使用共享网格的不透明投影实例。先初始化槽 0，连续修改同一对象，预热 10 次，计时 100 次。外部时钟覆盖整个 `applyDelta` 调用及旧候选析构，排除构造输入、GPU 上传和等待。持有旧快照验证原值，单位 µs。下表保留首轮旧/新交替对照（历史参考），并列出最终门禁构建 `52eb6e5e...` 的 3 轮独立复核中位数（`build/benchmarks/t134-final-52eb6e5e/edits.log`，每轮 368/368 断言通过）：

| 实例 | 旧实现中位 / P95（历史） | 首轮共享索引中位 / P95（历史） | 最终构建 `52eb6e5e` 3 轮中位 / P95 | 表行估算 B | 冻结快照估算 B | 最后一次补传 B |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 24 | 8.00 / 10.00 | 4.20 / 6.10 | **4.80 / 5.70** | 8,480 | 8,064 | 320 |
| 1024 | 250.40 / 405.70 | 239.70 / 345.20 | **266.60 / 341.10** | 360,480 | 344,064 | 320 |
| 4096 | 1226.35 / 1846.20 | 945.90 / 1327.00 | **1150.55 / 1520.40** | 1,441,824 | 1,376,256 | 320 |

修改前每次 fork 都复制两份对象 ID 哈希索引。现在同一所有者线程内共享索引，首次增删先分离，清空共享表直接换空索引。代际、行、版本和上传计划仍独立。最终构建 3 轮复核显示 24 行与 4096 行相对旧实现保持正向收益（24 行中位 `8.00 -> 4.80 µs`、P95 `10.00 -> 5.70 µs`；4096 行中位 `1226.35 -> 1150.55 µs`、P95 `1846.20 -> 1520.40 µs` `-17.6%`），1024 行 P95 下降 `15.9%` 而中位受后台调度抖动略高于首轮对照。表行估算不含哈希节点，快照和行仍为 O(N)，未测分配次数。连续编辑后仅提交一次，主实例和投影各补传 160 B（合计 320 B）。

### 复跑与交付

使用同一 RelWithDebInfo 构建，先按[场景库](../../editor/content/SceneLibrary.md)安装 Sponza。输出目录须为新目录。计时期间不要并行跑其他 GPU 任务。

```powershell
python scripts/measure_gtao.py build/benchmarks/repro-t134
python scripts/measure_gtao.py build/benchmarks/repro-views --mode views
python scripts/measure_gtao.py build/benchmarks/repro-capture --mode capture
& ./build/RelWithDebInfo/tests/RelWithDebInfo/ar_render_tests.exe '[.t134]'
ctest --test-dir build/RelWithDebInfo -C RelWithDebInfo -R 'render-gtao-parity|render-sharpen-and-temporal-gtao|render-graph-gpu-exec-and-rollback|rhi-transient-pool-reuse-and-ttl|render-world-' --output-on-failure
```

最终门禁构建（`build_id = 52eb6e5e...`，`input_hash = 2f234748...`）的实测报告与单节点编辑日志归档于 `build/benchmarks/t134-final-52eb6e5e/`；首轮历史对照与演示材料（含演示 `AR-Engine-T134.mp4`、同帧对照 `pair.png`、阶段图 `flow.png` 及旧构建 `7d9c2b2a` 报告）保留在 `build/benchmarks/t134/` 作为历史参考，不冒充当前工作树全量构建结果。截图为 720p，24 帧预热，视频按 24 fps 播放，计时独立采集。复跑脚本生成原始帧和报告，不重制视频。
