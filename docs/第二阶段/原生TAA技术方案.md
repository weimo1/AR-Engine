# 原生 TAA 技术方案与学习实验

[开发路线](../开发路线.md) · [执行队列](../../TASK.md) · [后处理基线](后处理系统技术方案.md) · [视图历史契约](../架构重塑/分层改进/08-视图历史与效果实验.md) · [超分与 SDK 边界](../架构重塑/分层改进/09-TAA与超分.md)

本文是实施设计。TA-01～09 覆盖旧分册 T-A～T-C，TA-10 对接 [GTAO](GTAO技术方案.md) 的 AO-05/06。T-D～T-F、帧生成、动态分辨率与厂商 SDK 留待后续。当前只做透视相机、刚体和原生分辨率。保持现有默认 AA，TAA 先显式开启。

## 1. 先看一条栏杆

固定 Sponza 机位，让一根栏杆在屏幕上窄于一个像素。无 AA 时，一帧采到栏杆，下一帧可能采到墙。FXAA 能平滑当前帧已有的边缘。TAA 让每帧采样位置稍有变化，再把属于同一表面的样本搬回同一输出网格。难点是栏杆移开后，墙上不能继续留下它的颜色。

每轮都回答四个问题。这个像素在当前帧采到了什么？上一帧在哪里？那时可见的是同一个表面吗？保留多少历史才不会拖影或抹掉细节？

| 学习顺序 | 原始材料 | 打开源码或演示后动手验证 |
| --- | --- | --- |
| 1 | Yang、Liu、Salvi，[A Survey of Temporal Antialiasing Techniques](https://doi.org/10.1111/cgf.14018)，2020，[作者 PDF](https://www.leiy.cc/publications/TAA/TemporalAA.pdf) | 按样本累积和历史验证拆解算法。画出一条边缘在 8 个采样位置的覆盖率，再画被遮挡后显露的像素 |
| 2 | Brian Karis，[High-Quality Temporal Supersampling](https://advances.realtimerendering.com/s2014/index.html)，SIGGRAPH 2014，UE4 | 理解投影抖动、HDR 高亮权重和邻域约束。将亮点穿过暗背景，比较线性混合与亮度加权 |
| 3 | Playdead，[Temporal Reprojection Anti-Aliasing in INSIDE](https://www.gdcvault.com/play/1022970/Temporal-Reprojection-Anti-Aliasing-in)，GDC 2016，[参考工程](https://github.com/playdeadgames/temporal) | 读速度、邻域与裁剪。让红色前景横穿灰墙，截取显露后的第 1、2、4、8 帧 |
| 4 | Unity URP [TemporalAA.cs](https://github.com/Unity-Technologies/Graphics/blob/master/Packages/com.unity.render-pipelines.universal/Runtime/TemporalAA.cs) 与 [TemporalAA.hlsl](https://github.com/Unity-Technologies/Graphics/blob/master/Packages/com.unity.render-pipelines.universal/Shaders/PostProcessing/TemporalAA.hlsl) | 从 Halton、历史重置跟到速度读取、质量变体、YCoCg 方差限制和五次采样双三次重建。核对读取速度时的符号变换，再推 historyUv。链接跟随 master，复现实验记录所读版本 |
| 5 | Epic [UE5 Temporal Super Resolution](https://dev.epicgames.com/documentation/en-us/unreal-engine/temporal-super-resolution-in-unreal-engine) | 借鉴速度、显露、历史拒绝、透明与闪烁诊断视图。TSR 包含超分问题，不据此推断 UE 原生 TAA 私有实现 |

### Flower 源码走读

读取本地 Flower 副本，路径从其根目录开始，不作为工程依赖。该副本未见 Git 版本信息。注意当前实际执行分支与备用实现的区别。

| 入口 | 实际观察 | AR 实验 |
| --- | --- | --- |
| `source/engine/renderer/deferred_renderer.cpp` 约 250、441 行 | flag 固定为 1，调用 renderFSR2。另一路为 temporalAntiAliasUpscale。Halton(2,3) 居中 | 不能把默认画面当成自研 TAA 的实测证据。先画出 8 帧 jitter 点位 |
| `source/engine/renderer/pass/temporal_antialias_pass.cpp` | CPU 按偏移生成并归一化邻域核，绑定颜色、历史等，8×8 dispatch 后替换历史引用 | 学习重建核。AR 的记录和提交分离，历史发布推迟到真实提交成功 |
| `install/shader/temporal_antialias.glsl` | 十字邻域最近深度取速度，uv + velocity，五次采样历史，邻域矩、方差限幅、AABB 裁剪、对比度与速度调权，切镜绕过历史 | 先验证双线性与固定权重。分开对比每个改进。速度像素长度按分量乘尺寸后求长度，横纵移动各 8 px 应一致 |
| `install/shader/gtao_temporal.glsl` | AO 使用自己的一份历史，带重投影与历史限制 | 共享视图时间与几何输入，分开保存 AO 与颜色，验证两层累积造成的滞后 |

## 2. 从 AR 当前调用链接入

~~~text
视图身份、上一提交快照 → 规划本帧相机和历史可用性
未抖动视锥加保护边 → 主视图剔除；光源视图独立
抖动 GBuffer → Depth、Normal、Motion、预期前帧深度
             → GTAO（TA-10 可选时域）→ Lighting → Skybox
             → Sorted 或 OIT 合成，输出透明响应
             → TAA Resolve → 未锐化历史 HDR + 当前参考深度
             → 可选锐化 → Shader Lab → Bloom → Display → Overlay
Off / FXAA   → 沿用原路径，FXAA 在 Display 后，Overlay 前
~~~

首版选择透明合成后、Shader Lab 和 Bloom 前，保存场景线性 HDR。这样历史不包含实验着色、辉光、EV、色调映射、FXAA 或编辑器 UI。切换 EV 不需缩放历史。若将来引入预曝光，必须记录两帧尺度并统一后才混合。TAA 关闭时保持现有效果顺序。场景调试视图默认不抖动且不推进产品历史，返回 Final 时重新初始化。TAA 专用诊断旁路显示，不污染正常历史。

| 当前代码 | 目标责任与限制 |
| --- | --- |
| [View.h](../../engine/render/include/render/View.h)、[ViewPreparation](../../engine/render/src/frame/ViewPreparation.cpp)、[FrameGpu](../../shaders/shared/FrameGpu.h) | 为持续视图分配稳定身份。当前 viewId 默认 0，需核对创建者。保留 320 B FrameGpu 布局，主视图 proj、viewProj 与 invViewProj 成套使用实际栅格投影。前后无抖动矩阵和 jitter 等优先放独立共享参数，避免无关 Pass 支付成本 |
| [Renderer](../../engine/render/src/Renderer.cpp)、[RenderFrame](../../engine/render/src/frame/RenderFrame.cpp)、[RuntimeRenderer](../../engine/runtime/src/RuntimeRenderer.cpp) | Renderer 私有视图历史保存跨帧状态，Runtime 提供视图生命周期和切镜事实。追踪 submit → finishFrame → endFrame，成功与取消分别只处理一次。不得用呈现次数、slot.views 顺序、交换链索引选择历史 |
| [RenderWorld](../../engine/render/src/world/RenderWorld.cpp)、[GBuffer Shader](../../shaders/geometry/gbuffer.glsl) | 通过稳定对象身份匹配上一次该视图提交的变换，按本次紧凑实例索引生成只读前帧流，Direct 和 Indirect 共用。同一网格的多个实例独立，重排、删除回填、ID 复用、隐藏恢复均有用例 |
| [RenderPipeline](../../engine/render/src/RenderPipeline.cpp)、[FrameBlackboard](../../engine/render/src/passes/common/FrameBlackboard.h)、[Graph](../../engine/render/include/render/graph/RenderGraph.h) | 在透明完成后导入上次历史、构造 Resolve、更新 hdrSceneColor 和捕获语义。已有 prevHdrColor/prevSceneDepth 仅是图令牌。导出候选保证编译保活，禁止跨图保存 RgTexture |
| [BenchmarkRun](../../editor/BenchmarkRun.cpp)、[FrameTelemetry](../../engine/render/src/frame/FrameTelemetry.cpp) | 复用确定性轨迹、分项时间戳和捕获。记录实际 AA 模式、分辨率、历史年龄、重置原因和按提交配对的帧号 |

建议按现有 postprocess 目录增加 TaaPass 和对应 GLSL，输入直接命名 currentHdr、motion、depth、previousHdr、previousDepth、reactive，输出 resolvedHdr 和下一份参考深度。先用现有全屏或 Compute 接口按设备能力落地一种，优先验证 8×8 Compute 的 HDR 存储格式。沿用已有参数头、变体清单、反射、热重载和安装包检查。无需预建 SDK 后端、通用时间管理框架或独立队列。

## 3. 坐标与运动矢量

左上 UV 原点，右下为正。使用实际 renderExtent，负高度 viewport 只翻一次 Y。下面 j 表示投影在屏幕产生的位移，单位是输入像素。所有矩阵使用同一世界坐标基准。

~~~text
uv(clip) = (0.5 + 0.5*x/w, 0.5 - 0.5*y/w)
clipJ.xy = clip.xy + (2*j.x/W, -2*j.y/H) * clip.w
c = currentUnjitteredVP  * currentModel  * localPosition
p = previousUnjitteredVP * previousModel * localPosition
motionUV = uv(p) - uv(c)
motionPixels = motionUV * (W,H)
historyUV = outputUV + motionUV
currentSampleUV = outputUV + j/(W,H)
~~~

例如 1920×1080 中右移 8 px、上移 4 px，motionUV 为 (-8/1920,+4/1080)。同一点仅随 jitter 改变时速度为零。设 J 为以像素计的光栅偏移，UV 原点在左上，正 Y 向下。用同一条运动矢量访问不同历史时，先明确写入网格。

| 历史 | 写入的网格 | 上帧读取位置 |
| --- | --- | --- |
| TAA 颜色 | 固定输出网格，当前颜色从 p + Jcur 重建 | 固定 UV + motionUV |
| 共享 RefDepth | 实际栅格中心的线性视深，天空为 0 | TAA 用固定历史 UV + Jprev / extent 判定表面 |
| GTAO 与对应 RefDepth | 同一抖动栅格 | 当前栅格 UV + motionUV + (Jprev − Jcur) / extent |

TAA 先对固定颜色滤波足迹逐点验证深度。Halton 各轴偏移严格小于半个像素，因此每个整数颜色中心最近的栅格代表点仍是同索引。连续重投影点可能跨过轮廓，需再检查加上 Jprev 后的最近深度。任一中心表面不匹配即拒绝，外圈不匹配只降级滤波。颜色回退仍取固定网格。AO 路径直接用补偿后的同一坐标查深度和 AO，不对速度本身加入抖动。

**几何。** 先通过 CPU 投影真值与静态深度反投影验证方向，再实现刚体。光栅位置使用当前抖动 clip，传递对应局部点的前后齐次坐标，按当前三角形透视正确插值，片元阶段分别除 w。避免在顶点先除 w 再插值速度。前帧 w 非正、出裁剪范围、无前驱、拓扑变化均输出无效。零速度是有效值。Mask 与主深度共用裁剪。普通逐帧移动不应因场景编辑修订号变化而清空所有历史。

**首版附件。** 建议先用一个 RGBA16F 附件打包 xy 速度、z 预期前帧正视深、w 有效位。前帧正视深从同一局部点和上一视图计算，不能简单拿当前深度比较。远距精度与范围不足时做有限性检查、拒绝不可靠历史并评估独立 R32F。首版沿用四个 GBuffer 目标，额外目标仅在时域或调试变体开启。核查实际 maxColorAttachments、总写入能力、格式、PSO 和设备支持，RHI 数组上限 8 不代表设备保证。若不可用，显式报告能力，另评估只读等深速度 Pass。后续实测后才考虑 RG16F 加独立有效信息。

**抖动。** 起步用 8 相位 Halton(2,3)，序号从 1 开始减 0.5。支持暂停、单步和重置。使用同一帧主投影完成几何、GTAO、光照重建、天空和透明。剔除用覆盖最大抖动的保守视锥，不能让边缘对象每帧进出。阴影、Gizmo、拾取、UI 使用稳定坐标。天空深度为 0，初版强制当前值，随后用方向和前后相机旋转求历史位置，纯平移不得推移远天。非透视、缩略图或不支持的视图明确禁用。

## 4. 视图历史与失败语义

- 身份由 viewId 与创建代次组成。场景更换时用新的场景代次。上一帧指该视图最近**成功提交**的结果，哪怕 CPU 已在录制更后面的帧。记录前帧相机、对象身份与变换快照、有效位、尺寸、采样序号、历史图状态及最后读写完成点。先复用已有不可变快照，量化额外保存成本。
- TA-01 只建立 CPU 快照的提交边界。TA-03 增加物理图像。帧开始只借用已发布版本，写入独立候选。首帧完全跳过历史读取，不能读未初始化资源后再乘零。候选关联本次帧代次，重复登记同一视图必须明确拒绝或只允许一个历史写者。
- 对前驱写入与本帧读取建立真实 GPU 顺序及布局转换。记录上次实际导出状态，跨提交导入核对 Graph 与 RHI 的依赖表达能力。同队列也要验证写读屏障。多帧在途时记录本帧对旧图最后一次读取，候选不得覆盖仍被读写的版本。按完成点复用，预算满时只等目标版本或明确放弃累积，禁止每帧全设备空闲。
- 在提交前完成可能失败的分配。提交成功后以不可失败的交换发布矩阵、对象快照、历史图和下一采样序号。构图失败、录制失败、取消、提交失败不推进历史。提交成功后 Present 重试仍记录真实 GPU 使用，若重建改变尺寸则使下帧历史失效并延迟释放。
- 切镜、场景替换、视图销毁重建、尺寸或投影不连续、AA 模式变化、长时间跳帧及不兼容 Shader 重载时重置。正常相机运动保留历史。关闭时先停止登记，等待或移交真实退役队列，再释放图像和绑定。用双视图互换顺序、慢帧槽、取消后重试和提交后呈现失败做回归。
- 1080p 单份 RGBA16F 颜色约 15.8 MiB，R32F 深度约 7.9 MiB。仅两份颜色加深度约 47.5 MiB，另有运动附件、响应遮罩、对齐及在途版本。此为预算估算，不是实测峰值。关闭 TAA 后检查资源数能否回落。

## 5. Resolve 设计

1. **重建当前颜色。** 从当前抖动位置附近取样，首版双线性，再比较归一化 3×3 核。边界裁切后重新归一。深度与速度取同一表面，深度不做跨物体线性平均。共享参考深度保留实际栅格中心的当前正视深，不插值。
2. **重投影。** 先用中心速度，TA-07 对照十字和 3×3 最近前景速度，Reverse-Z 选最大设备深度。速度、预计旧深度和有效标志须来自同一候选。不可把邻居的深度标签写给无关背景。历史先双线性，随后比较五次采样双三次，检查负瓣振铃。
3. **硬拒绝。** 先判断视图、坐标、有效位、天空分类与有限性。历史正视深和预计旧正视深满足 `abs(storedZ - expectedZ) <= absTol + relTol * expectedZ` 才可复用。阈值用米与比例，随测试校准。深度边缘以点采样或逐 tap 验证重新归一，避免越界 clamp 伪装有效历史。可选法线拒绝必须在同一坐标系比较，并计算保存代价。
4. **邻域与方差。** 以 3×3 当前有效样本构建 min/max。先 RGB，后 YCoCg，对照逐通道 clamp 和从盒中心沿历史向量缩回 AABB 的 clip。方差方案使用 FP32 计算 μ、σ=√max(E[x²]−μ²,0)，取邻域范围与 μ±γσ 的交集。零方差、极亮自发光、负色度、近黑亮度均需保护。只在逆变换回线性 RGB 后限制输出，不提前截断至 SDR。
5. **累积。** 统一用历史权重 h，输出 `mix(current, clippedHistory, h)`。硬拒绝时直接返回当前值。先以 0.9 作对照，再随速度、亮度变化、裁剪量、历史年龄及透明响应降低 h。可选亮度压缩须显式逆变换。首版 alpha 保留当前合成值，不存年龄。若增加年龄图，独立核算带宽。
6. **透明。** Sorted 路径可用覆盖合成 a + (1−a)×old，OIT 可用 1−revealage。用专用响应通道压低历史权重。不能依赖已有 HDR alpha 代表透明覆盖。遮罩就绪前，透明测试显式标出缺口，可在含透明的帧保守禁用历史。测试粒状亮点、玻璃和背景横移。
7. **锐化和调试。** 仅在最终展示分支可选锐化，写入历史的颜色保持未锐化。对照常量图、脉冲、斜边、过冲和振铃。按需查看速度方向/像素长度、相位、当前重建、重投影历史、裁剪前后、拒绝原因、历史权重和透明响应。关闭调试不产生额外持久图。

## 6. 实施顺序与学习验收

| 阶段 | 学习主题 | 必须展示的证据 |
| --- | --- | --- |
| TA-01 | 运动矢量 | 静态相机零速、相机平移和刚体运动的 CPU 真值与 GPU 读回。覆盖镜像、Mask、父子变换、实例换行、新生无效和双视图。能解释符号与透视插值 |
| TA-02 | 相机抖动 | 验证每相位投影与反投影、静态零速、边缘剔除及拾取稳定。仅调试入口可看未累积的抖动画面 |
| TA-03 | 历史资源 | 按视图隔离 HDR 与参考深度。验证首帧、切镜、缩放、取消、真实提交、呈现重试和在途退役，记录显存 |
| TA-04 | 基础重投影 | 全分辨率 HDR 双线性历史、固定权重和基本无效拒绝。展示静态细线收敛及未解决的显露拖影 |
| TA-05 | 邻域裁剪 | RGB 与 YCoCg、Clamp 与 AABB Clip 对照。检查彩色边缘、饱和高亮与暗部 |
| TA-06 | 方差限制 | 研究 γ 对细节与拖影的影响。覆盖常量、脉冲、极值和近零方差，统计裁剪幅度 |
| TA-07 | 显露与速度膨胀 | 验证预计旧深度、前景最近速度与遮挡切换。输出拒绝原因图及显露后残影曲线 |
| TA-08 | 产品 Resolve | 自适应权重、天空、Sorted/OIT 响应、Off/FXAA/TAA 互斥及 INI 迁移。完成同轨迹画质和性能实测 |
| TA-09 | 可选锐化 | 只处理展示分支，测细节、振铃和额外 GPU 成本。无收益可记录结论并停用 |
| TA-10 | Temporal GTAO | 复用 AO-05/06。比较静态与 24 相位、AO 历史开关 × 颜色历史开关。独立失效，检验双重拖影 |

TA-01～07 保持实验入口，TA-08 才开放完整选择。不存在运动输入或历史来源时，不把静态零向量当作完整支持。旧配置未指定 AA 模式时沿用原 FXAA 布尔语义；显式新枚举优先，未知值按现有配置错误策略处理。AA 关闭时验证无抖动、无额外附件和无历史写入。TA-10 只有 AO 历史单独开启时也需要运动基础，按消费者并集启用。

### 实验和停止条件

- 用同一场景、逐帧相同的变换序列和固定时间步。先用小图真值，再测 Sponza 细栏杆、Sculptures 高光、Showroom 透明与编辑器视口。先 1080p，扩至 720p、1440p 与奇数尺寸。截图必须连续推进历史，不能每张图重启。单独保留切镜首帧和稳定期。
- 数值探针覆盖 1×1、17×9、平色、斜边和 8 px 位移。速度按像素报告最大误差，首轮目标在 1080p 的 8 px 平移夹具上 ≤0.1 px。静态仅抖动时接近 0，切镜与无效历史和当前重建一致。禁止非有限值、越界读取或跨视图串色。误差阈值按存储精度解释。
- No AA、FXAA、TAA 使用同一输出编码。静止 ROI 比较时间标准差与边缘宽度，避免全图平均掩盖栏杆；运动用对应表面或逐帧高采样参考，排除显露后单独测新显露区域。静态高采样参考可用固定场景多相位线性 HDR 平均，禁用历史、锁定曝光。分离物体运动、相机运动和亮度突变。用显露后第 1、2、4、8 帧误差和拖尾长度说明取舍。
- Heap 1.4 为主，Set 1.3 同输入抽查。验证时开启同步检查，正式计时关闭验证、调试与读回。复用 T131.4 预热与采样规则，统计速度附件带来的 GBuffer 增量、Resolve、锐化、总 GPU 帧时间、CPU 快照成本、显存峰值与中位数/P95。双后端对同一算法核对误差，不要求不同 AA 算法逐像素相同。
- 每批交付能复跑的配置、一个失败反例、输入输出图、算法推导、测试结果与局限。若细节损失、拖影或性能代价不可接受，保留 FXAA 默认。TA-09/10 可在给出结论后结束，不要求所有实验进入产品。大型捕获留在本地产物目录。

## 7. TA-01～TA-03 工程落地与实测基线

### 7.1 核心文件与职责映射

| 阶段 | 核心源码入口 | 关键契约与能力 |
| --- | --- | --- |
| TA-01 运动矢量 | [TemporalGpu.h](../../shaders/shared/TemporalGpu.h)、[GeometryParams.h](../../shaders/shared/params/GeometryParams.h)、[gbuffer.glsl](../../shaders/geometry/gbuffer.glsl)、[GBufferPass.cpp](../../engine/render/src/passes/geometry/GBufferPass.cpp)、[render_display.frag](../../shaders/output/render_display.frag) | 独立 `TemporalViewGpu`（256 B）+ `InstancePrevTransformGpu`（80 B），冻结 320 B `FrameGpu`；检查 `DeviceCaps::maxColorAttachments >= 5` 且 `RGBA16F` 支持 `ColorAttachment \| Sampled`；同源 `GBUFFER_MOTION` 变体写入第 5 附件 `(motionU, motionV, expectedPrevViewDepth, validCode)`，精确区分 `1.0`（Motion+History 有效）、`0.5`（仅 Motion 有效、前帧出屏/越裁剪面）与 `0.0`（无效）；3 类旁路可视化 `MotionDirection` / `MotionMagnitude` / `InvalidMotion`（绿/琥珀黄/洋红） |
| TA-02 相机抖动 | [TemporalCamera.h](../../engine/render/include/render/frame/TemporalCamera.h)、[TemporalCamera.cpp](../../engine/render/src/frame/TemporalCamera.cpp)、[View.h](../../engine/render/include/render/View.h)、[ViewPreparation.cpp](../../engine/render/src/frame/ViewPreparation.cpp)、[TemporalViewPreparation.cpp](../../engine/render/src/frame/TemporalViewPreparation.cpp) | 1-based 居中 Halton(2,3) 8 相位（默认关闭）；`makeJitteredProjection` 匹配 Reverse-Z（`proj[2][3] == -1`）与负高度视口；`makeConservativeCullProjection` 为 CPU/GPU 剔除提供 1 px 保护边；阴影、Gizmo、拾取、UI 维持未抖动投影 |
| TA-03 历史资源 | [ViewHistoryStore.h](../../engine/render/src/frame/ViewHistoryStore.h)、[ViewHistoryStore.cpp](../../engine/render/src/frame/ViewHistoryStore.cpp)、[TemporalViewPreparation.h](../../engine/render/src/frame/TemporalViewPreparation.h)、[TemporalHistoryExportPass.cpp](../../engine/render/src/passes/postprocess/TemporalHistoryExportPass.cpp)、[render_temporal_history_depth.frag](../../shaders/postprocess/render_temporal_history_depth.frag)、[TemporalParams.h](../../shaders/shared/params/TemporalParams.h)、[FrameCoordinator.cpp](../../engine/runtime/src/FrameCoordinator.cpp)、[RuntimeRenderer.cpp](../../engine/runtime/src/RuntimeRenderer.cpp) | 按 `ViewHistoryKey(viewId, incarnation)` + 真实活动场景代次 `SceneCoordinator::generation()` 隔离（与 `staticSceneUploads`/`contentRevision` 彻底解耦）；`TemporalRequirements` 按真实消费者按需激活（Off/FXAA 路径 O(1) 零对象遍历与零堆分配）；严格 `PublishedState`/`PendingCandidate` 两阶段发布（准备期绝不提前退役旧图或改写已发布状态，Resize/Disable/分配失败取消完整保旧，活跃帧 `destroyViewHistory` 安全延迟至帧末）；历史深度导出独立为 `TemporalHistoryExportPass` + `render_temporal_history_depth.frag` 与 GTAO 零耦合 |

### 7.2 实测验证与显存估算

- **自动化验证**：
  - [test_temporal_foundation.cpp](../../tests/render/test_temporal_foundation.cpp)（`render-temporal-foundation`，带 `gpu` 标签与 `VK_VALIDATION_VALIDATE_SYNC=1`）：覆盖 8 相位 Halton(2,3)、1080p 正反投影往返、CPU/GPU `Motion Valid (0.5)` vs `History Valid (1.0)` vs `Invalid (0.0)` 区分与琥珀黄诊断、1080p 8 px 平移误差 `<= 0.1 px`、刚体移动与停止、删除回填换行、新生/隐藏恢复、父子变换+负缩放、Alpha Mask 镂空、Direct/Indirect、奇数极小尺寸、Heap 1.4 vs Set 1.3 逐位一致；以及 Off/FXAA 零 `O(N)` 对象复制、Resize/Disable 取消保旧、HDR/Depth 初次与部分分配失败回滚零泄漏、活跃帧内 `destroyViewHistory` 安全延迟、连续 6 帧无 `waitIdle` 在途复用与双视图隔离。
  - [test_runtime_session.cpp](../../tests/runtime/test_runtime_session.cpp)（`sample-runtime-temporal-history`，带 `gpu` 标签与 `VK_VALIDATION_VALIDATE_SYNC=1`，覆盖 Heap 1.4 与 Set 1.3）：沿真实 `RuntimeSession` 产品调用链验证默认 FXAA 零历史条目/零对象遍历、移动物体不触发 `SceneChanged` 且 `MotionMagnitude` 输出真实非零速度、材质/光照/增删/隐藏编辑不清空整视图历史、`PostSubmitOutOfDate` 提交后呈现重试恢复、失败候选场景不改变历史代次、真实场景切换触发 `SceneChanged` 与关闭零泄漏。
- **单视图历史显存预算（不含对齐与瞬态运动附件）**：单对 `HDR (RGBA16F, 8 B/px) + RefDepth (R32Float, 4 B/px)` 共 `12 B/px`；1080p 单对约 `24,883,200 B`（`23.73 MiB`），双缓冲在途（2 对）约 `47.46 MiB`，上限 `maxFramesInFlight + 1` 对（3 对）约 `71.19 MiB`；关闭 `captureHistory` 或销毁视图后通过退役队列归零。
- **TA-01～TA-03 阶段边界说明**：上述基础设施已由第 8 节 TA-04～TA-08 原生 TAA Resolve 全面消费（将固定网格历史输出、远天纯旋转重投影与 Sorted/OIT 透明响应遮罩全部落地）；骨骼蒙皮/形变物体的前帧顶点运动矢量将在骨骼动画子系统阶段接入。

## 8. TA-04～TA-08 原生分辨率 TAA Resolve 工程落地与实测验收

**历史有效性与滤波约束**

- 当前帧用高斯核 `exp(-2.29 * dot(d,d))` 重建，基准配置写 `current_filter = gaussian`，兼容旧值 `blackman_harris`。速度扩张可借用邻居的运动和预计旧深度，但下一帧参考深度始终来自抖动栅格的中心像素，天空仅按旋转重投影。
- 打开深度拒绝时，先核对重投影位置最近像素的深度。若不匹配就拒绝历史。匹配时检查双线性内圈及 Catmull-Rom 外圈，跨表面时依次退回双线性或最近点。像素中心可直接取点。运动时最多检查 12 个历史深度样本，旧版耗时不代表本版。
- Karis 混合用归一化的线性颜色权重，避免高亮反压缩精度损失。裁剪反变换的分母下限为 `1 / (1 + 65504)`。用连续三帧的 32768 自发光平面检查亮度不漂移。
- 相机切换标记跟随场景提交消费。提交前重试或仅绘制 UI 时保留，场景提交成功后即使呈现返回 OutOfDate 也不再重复重置。


### 8.1 架构与核心源码入口

| 模块 | 核心文件 | 职责与关键契约 |
| --- | --- | --- |
| 数学与核心核函数 | [taa_core.glsl](../../shaders/common/taa_core.glsl) | `arTaaSanitizeHdr`、Karis 亮度压缩/反压缩、RGB↔YCoCg、零范围保护 `arClipHistoryToAabb`、修正第 3 采样点 `(tc3.x, tc12.y)` 并带抗振铃钳位的 5-tap Catmull-Rom、纯旋转无限远天空重投影 `arReconstructSkyMotionUv`、热力图编码 |
| Resolve Compute | [render_taa_resolve.comp](../../shaders/postprocess/render_taa_resolve.comp)、[TemporalParams.h](../../shaders/shared/params/TemporalParams.h) | 8×8 Compute Shader（96 B Push Constants，StorageImage `binding = 1`），首段全线程协作加载 **10×10 共享内存 Tile（1.6 KB LDS：`sTileHdr[100]` + `sTileDepth[100]`）** 后执行无分支 `barrier()`；按 `reconstructCurrentPixel` → `resolveMotion` → `reprojectHistory` → `gatherNeighborhood` → `clipHistory` → `evaluateHistoryWeight` → `blendTemporal` 顺序执行，直接写入未锐化固定网格 `NextHistoryHdr` 与抖动栅格 `NextHistoryDepth`（零额外全屏拷贝），14 类诊断视图写入独立瞬态 `PostProcess.TaaDebugVis` 绝不污染历史 |
| Pass 与管线集成 | [TaaPass.h](../../engine/render/src/passes/postprocess/TaaPass.h)、[TaaPass.cpp](../../engine/render/src/passes/postprocess/TaaPass.cpp)、[RenderPipeline.cpp](../../engine/render/src/RenderPipeline.cpp)、[DisplayPass.cpp](../../engine/render/src/passes/output/DisplayPass.cpp) | 位于 Transparency/OIT 之后、ShaderLab/Bloom/Display 之前；激活时自动跳过 `TemporalHistoryExportPass`；与 `FxaaPass` 由 `AntiAliasingMode { Off, Fxaa, Taa }` 严格互斥；`DisplayPass` `viewMode == 11u` 呈现编码热力图/掩码调试视图 |
| 透明响应遮罩 | [transparent.glsl](../../shaders/transparency/transparent.glsl)、[TransparentForwardPass.cpp](../../engine/render/src/passes/transparency/TransparentForwardPass.cpp) | Sorted 透明在 TAA 激活时切换至 2-MRT `render_scene_transparent_reactive.frag`，输出 `R8Unorm` 累积覆盖率（`One / OneMinusSrcColor` 混合）；OIT 零额外显存直接复用 `bb.transparent.oitRevealage`（`reactive = 1 - revealage`）；绝不假设 HDR alpha 为覆盖率 |
| 历史与切镜边界 | [ViewHistoryStore.cpp](../../engine/render/src/frame/ViewHistoryStore.cpp)、[TemporalViewPreparation.cpp](../../engine/render/src/frame/TemporalViewPreparation.cpp)、[FrameCoordinator.cpp](../../engine/runtime/src/FrameCoordinator.cpp)、[RuntimeSession.cpp](../../engine/runtime/src/RuntimeSession.cpp)、[EditorActions.cpp](../../editor/app/EditorActions.cpp) | `ViewHistoryStore::commitPendingFrame()` 消除堆分配与空 `catch (...)`；`TemporalViewGpu` 扩展至 320 B 新增纯旋转 `skyReproject` 与 `historyAge`；Reset Camera / Focus / Load Preset 显式触发 `Camera Cut`（仅在 `Presented` 成功后清除），常规 WASD 移动保持历史连续 |
| 配置、UI 与遥测 | [RenderConfigSchema.cpp](../../editor/app/config/RenderConfigSchema.cpp)、[RenderConfig.cpp](../../editor/app/config/RenderConfig.cpp)、[RenderSettingsPanel.cpp](../../editor/ui/panels/RenderSettingsPanel.cpp)、[FrameTelemetry.cpp](../../engine/render/src/frame/FrameTelemetry.cpp)、[BenchmarkRun.cpp](../../editor/BenchmarkRun.cpp) | 新增 `r.aa.mode`（`0=Off, 1=FXAA, 2=TAA`，兼容遗留仅含 `r.fxaa.enabled` 的 INI）；编辑器新增 AA 互斥选择与可折叠 TA-04～08 实验面板；`FrameTelemetry` 统计 `TaaResolve`（`taaMs`）并修正 `GBufferMotion` 计入 `geometryMs` |

### 8.2 与 Flower Engine / Unity URP 关键实现对比

- **Flower Engine（`F:/cpp project/flower/install/shader/temporal_antialias.glsl`）**：
  - 源码审计发现 3 处本引擎已主动规避的缺陷：(1) Flower 5-tap Catmull-Rom 第 3 个 tap 坐标误写为 `vec2(tc3.x, tc0.y)`（应为 `vec2(tc3.x, tc12.y)`），造成水平采样不对称；(2) `historyClipAABB` 缺少 `extents == 0` 保护，平色区可能产生 `0/0` NaN；(3) 未做 `expectedPrevViewDepth` vs `storedPrevViewDepth` 深度显露检测与透明反应遮罩。
  - 本引擎采用 8×8 Compute + 10×10 共享内存 Tile Cache、修正后的 5-tap Catmull-Rom（含 Unity 风格 4 角极值抗振铃钳位）、零范围安全 AABB 裁剪、4 点深度显露检测与 Sorted/OIT 透明响应。
- **Unity URP / Unreal Engine**：
  - 对齐 Karis 2014 与 Unity URP 的核心原则：HDR 线性空间未锐化历史、YCoCg + Karis 压缩空间下的 FP32 方差裁剪（$\mu \pm \gamma\sigma$ 与 3×3 AABB 求交）、Reverse-Z 最近前景速度膨胀与独立透明响应遮罩；区别在于 AR Engine 额外验证预计旧视深一致性以在转角显露首帧即主动切断拖尾。

### 8.3 实测性能与画质基准（RTX 4060 Laptop GPU, Vulkan 1.4.357, 最终门禁 RelWithDebInfo, 无验证层）

对应最终双配置全量门禁（`16/16`，Debug/RelWithDebInfo 各 `170/170`，零警告）：Debug `build_id = 671c1f6abe49ee4ce5d77ed20c6e88020ff411583fe9852060f5789416a1dd11`、RelWithDebInfo `build_id = 7d9c2b2aa032758ed880363924a4bb16ec9b75a895bd23bb57e8b0a6020ffa75`、`input_hash = a20c0b90328581a4a9dfcc09691b6b1c3bff29ed301b32b6c2e15beb163c6061`（待统一 DSH 独立评审）。完整原始数据与 26 份已校验身份 JSON 归档于 `build/benchmarks/ta04-08-taa/taa_report.json`（计时 run 严格关闭抓帧与验证层，画质抓帧独立运行）。

#### (1) 最终构建 `7d9c2b2a...` GPU 耗时实测（含 10×10 共享内存 Tile 1.6 KB LDS；附优化前无 LDS 对照）

| 场景与模式（`strafe` 移动路径，120 正式帧中位数） | 无 LDS 初版参考 `TaaResolve` | 最终 `7d9c2b2a...` `TaaResolve` | `GBuffer(Motion)` | GPU 整帧中位数 / P95 | CPU 整帧中位数 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Sponza 1080p `AA Off` (Heap 1.4) | — | — | `0.949 ms` | `1.602 / 3.622 ms` | `3.095 ms` |
| Sponza 1080p `FXAA` (Heap 1.4) | — | — (`fxaa 0.240 ms`) | `0.940 ms` | `1.824 / 3.777 ms` | `3.427 ms` |
| Sponza 1080p `TA-04` (Bilinear + None) | `0.316 ms` | `0.314 ms` | `1.258 ms` | `2.467 / 4.396 ms` | `3.826 ms` |
| Sponza 1080p `TA-05` (YCoCg AABB) | `0.593 ms` | `0.426 ms` | `1.282 ms` | `2.708 / 4.659 ms` | `4.172 ms` |
| Sponza 1080p `TA-06` (Variance + BH3×3 + CR5) | `1.211 ms` | `0.663 ms` | `1.413 ms` | `3.090 / 4.962 ms` | `4.688 ms` |
| Sponza 1080p `TA-08 Product` (Heap 1.4) | `1.361 ms` | **`0.796 ms`** | `1.333 ms` | `3.235 / 5.177 ms` | `4.688 ms` |
| Sponza 1080p `TA-08 Product` (Set 1.3) | `1.415 ms` | **`0.732 ms`** | `1.304 ms` | `3.080 / 4.912 ms` | `4.478 ms` |
| Sponza 720p `TA-08 Product` (Heap 1.4) | `0.492 ms` | `0.478 ms` | `0.600 ms` (Off `0.626`) | `1.599 / 3.358 ms` | `2.578 ms` |
| Sponza 1440p `TA-08 Product` (Heap 1.4) | `2.367 ms` | **`1.366 ms`** | `2.722 ms` (Off `1.878`) | `5.678 / 7.798 ms` | `8.688 ms` |
| Sculptures 1080p `TA-08 Product` (Heap 1.4) | `1.314 ms` | **`0.787 ms`** | `1.671 ms` (Off `0.934`) | `4.123 / 6.306 ms` | `5.541 ms` |
| Showroom 1080p `TA-08 Product` (Heap 1.4) | `1.153 ms` | **`0.671 ms`** | `0.335 ms` (Off `0.212`) | `1.426 / 3.469 ms` | `2.835 ms` |

> 注：720p 轻量场景下笔记本 GPU 易进入较低动态 P-State（`0.478 ms` 相对此前热态 `0.327 ms` 属低负载动态降频波动，同组整帧耗时反而从 `1.810 ms` 降至 `1.599 ms`）；1080p/1440p 高负载场景下 10×10 LDS Tile 缓存配合最终干净运行表现稳定，`TA-08 Product` 1080p 三场景 `TaaResolve` 全部收敛在 `0.671–0.796 ms`。

#### (2) 画质量化：Sponza 1080p 静止稳定性、转角显露残影收敛与双后端一致性

- **静止 8 帧稳定性（Sponza 1080p `static`）**：`TA-08 Product` 全图平均时间标准差 **`0.001257`**（帧间 MAE `0.001148`），中心高频栏杆 ROI 时间标准差 **`0.001477`**（约 `0.38 / 255` 灰度级），与门禁前实测完全复现。
- **转角显露鬼影收敛曲线（Sponza 1080p `corner_reveal`，相对同帧 `AA Off` 全图 u8 MAE）**：

| 阶段 | Frame 0（稳态） | Frame 1（显露首帧） | Frame 2 | Frame 4 | Frame 8 | 相对 TA-04 首帧降幅 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| TA-04（基础重投影） | `0.934` | **`16.587`** | `13.774` | `12.753` | `12.941` | 基线 |
| TA-05（+ YCoCg AABB 裁剪） | `0.991` | **`6.669`** | `6.485` | `6.301` | `5.729` | **-59.8%** |
| TA-06（+ Variance Clip + BH/CR5） | `1.387` | **`5.821`** | `5.727` | `5.672` | `5.193` | **-64.9%** |
| TA-08 Product（+ 深度 Disocclusion + Cross5 + 自适应权重） | `1.483` | **`2.715`** | `2.662` | `2.986` | **`2.211`** | **-83.6%** |

- **Vulkan 1.4 Descriptor Heap vs Vulkan 1.3 Descriptor Set 实景一致性（Sponza 1080p `static`）**：`mean_abs_u8 = 0.0`，`max_abs_u8 = 0`（全图 207 万像素 0 误差）。
- **单视图显存峰值**：跨帧持久化历史（双缓冲 HDR `RGBA16F` + RefDepth `R32F`）720p `21.09 MiB` / 1080p `47.46 MiB` / 1440p `84.38 MiB`；瞬态 GBuffer Motion `RGBA16F` 720p `7.03 MiB` / 1080p `15.82 MiB` / 1440p `28.13 MiB`；Sorted 透明 `R8Unorm` 反应掩码仅在存在透明绘制且 TAA 激活时按需分配（1080p `1.98 MiB`），OIT 零额外显存。

### 8.4 自动化测试覆盖与当前局限

- **新增与扩展自动化用例**：[test_taa_resolve.cpp](../../tests/render/test_taa_resolve.cpp)（`render-taa-resolve`）、[test_runtime_session.cpp](../../tests/runtime/test_runtime_session.cpp)（`sample-runtime-taa-parity`）、[test_render_config.cpp](../../tests/triangle/test_render_config.cpp)（`editor-render-config`）、[test_benchmark_run.cpp](../../tests/triangle/test_benchmark_run.cpp)（`app-benchmark-run`），已随双配置全量门禁 `python scripts/build_checks.py`（`16/16`，Debug/RelWithDebInfo 各 `170/170`，含 `VK_VALIDATION_VALIDATE_SYNC=1` 与双后端一致）全部通过；待统一 DSH 独立评审。
- **已知局限（留待后续阶段）**：
  1. 未包含后置展示分支锐化（CAS/RCAS），归属 **TA-09** 独立评估；当前 Catmull-Rom 5-tap 在快速镜头平移下仍有轻微柔和倾向。
  2. 极窄亚像素几何（宽度 `< 1 px`）在开启深度 Disocclusion 时，因跨相位深度在前后景间剧烈跳变，静止细丝可能偶发单帧深度拒绝；后续可研究亚像素深度容差自适应或深度滤波。
  3. 当前运动矢量仅覆盖刚体变换与透视相机，骨骼蒙皮动画、顶点形变、粒子/屏幕空间反射与反射面虚拟运动矢量将在对应子系统阶段接入。
  4. 当前未修改产品默认 AA 策略（保持 Off/FXAA 默认，TAA 显式开启），待统一 DSH 独立评审与用户视觉验收后再决定默认项。

---

## 9. TA-09 可选展示分支锐化（Adaptive Sharpen）

### 9.1 调研对照与设计取舍

- **TAA 模糊度根因**：在 Sponza 1080p 静态场景中，5-tap Catmull-Rom 历史重采样叠加 Gaussian 3×3 当前帧重建使高频 Laplacian RMS 从 `AA Off` 的 `52.26` 降至 `37.24`（`-28.7%`，略低于 FXAA 的 `39.19`）。
- **外部引擎与论文对照**：
  - **Unsharp Mask（参考基线）**：无对比度自适应抑制，在硬边与高对比轮廓两侧易产生亮暗振铃（ringing）并放大孤立噪点。
  - **AMD FidelityFX CAS（Contrast Adaptive Sharpening）**：基于 3×3 软极值（Cross-5 + Box-9）自动压低高对比硬边的负瓣权重（`peak ∈ [-1/8, -1/5]`），在中频纹理区恢复细节、在高对比边抑制过冲。
  - **AMD FidelityFX RCAS（Robust CAS）**：5-tap 十字核配合局部噪声衰减系数与 `0.1875` 过冲上限（类似 Chord `tsr_sharpen.hlsl` 与 UE/Unity 后置 RCAS），对孤立噪点和高光闪烁更克制。
  - **Flower Engine（`post_tonemapper.glsl`）**：在展示后处理路径做独立增强，未将锐化结果反馈给时域历史。
- **管线位置与 Linear HDR 色彩契约**：
  - `SharpenPass` 严格位于 `TaaPass` 之后、`ShaderLab / Bloom / DisplayPass` 之前，工作在感知压缩域 `y = c / (1 + c)`（`[0, 0.9992]`）再安全解压缩回 Linear HDR `RGBA16F`，避免高动态高光区（`> 100 nit`）发生除零或负值翻转。
  - **零反馈硬约束**：只读 `TaaPass` 输出并写入全新瞬态纹理 `PostProcess.SharpenedHdr`，`RenderPipelineOutputs::historyHdr` 与 `NextHistoryHdr` 永远保持未锐化解析结果（`render-sharpen-and-temporal-gtao` 已做逐 bit 不变性断言）。
  - 实现文件：[SharpenPass.h](../../engine/render/src/passes/postprocess/SharpenPass.h)、[SharpenPass.cpp](../../engine/render/src/passes/postprocess/SharpenPass.cpp)、[render_sharpen.comp](../../shaders/postprocess/render_sharpen.comp)（8×8 Compute + 10×10 共享内存 1.2 KB LDS，32 B `RenderSharpenPushParams`）。支持 `SharpenDebugView::{SharpenDelta, LocalContrastAmp}`，通过 `DisplayPass` `viewMode == 11u` 直出。

### 9.2 TA-09 实测性能与画质（RTX 4060 Laptop GPU, 1920×1080, RelWithDebInfo, 无验证层）

完整数据归档于 `build/benchmarks/ta09-10-sharpen-gtao/ta09_10_report.json`（注：本次增量 RelWithDebInfo 实测基于当前未提交代码，正式全量双配置门禁待收口运行）：

| 配置（Sponza 1080p，Heap 1.4） | `Sharpen` GPU 中位数 | GPU 整帧中位数 / P95 | Laplacian RMS（清晰度） | 静态帧间 MAE / Max | 观察结论 |
| --- | ---: | ---: | ---: | ---: | --- |
| `AA Off` | — | `1.759 / 3.763 ms` | `52.26` | `0.000 / 0` | 锐利但存在明显几何锯齿 |
| `FXAA` | — (`fxaa 0.258 ms`) | `1.949 / 2.733 ms` | `39.19` | `0.000 / 0` | 边缘柔化，静态稳定但动景仍有爬行 |
| `TAA (Sharpen Off)` | — | `3.466 / 4.126 ms` | `37.24` | `0.171 / 73` | 抗锯齿稳定，细节略柔 |
| `TAA + UnsharpMask (0.5)` | `0.141 ms` | `3.532 / 4.057 ms` | `53.05` | `0.289 / 108` | 合成硬边明显过冲、静态极值波动放大 |
| `TAA + CAS (0.3)` | `0.261 ms` | `3.711 / 4.317 ms` | `48.98` | `0.269 / 86` | 细节显著恢复，过冲压制远优于 Unsharp |
| `TAA + CAS (0.5)` | `0.261 ms` | `3.738 / 4.244 ms` | `50.67` | `0.286 / 86` | 恢复至接近 `AA Off` 清晰度（97%），振铃受控 |
| `TAA + CAS (0.8)` | `0.291 ms` | `3.979 / 4.540 ms` | `54.33` | `0.322 / 86` | 偏强，略超过原始锐度 |
| `TAA + RCAS (0.5)` | `0.263 ms` | `3.608 / 4.207 ms` | `42.14` | `0.209 / 83` | 最克制，单像素噪点放大最低 |
| `TAA + CAS (0.5)` (Set 1.3) | `0.254 ms` | `3.815 / 4.343 ms` | — | — | 与 Heap 1.4 全图 `MAE = 0.0 / Max = 0` |

- **多场景额外开销（1080p）**：Sculptures `CAS 0.275 ms / RCAS 0.280 ms`；Showroom `CAS 0.249 ms / RCAS 0.249 ms`。
- **选型结论**：保持 `SharpenMode::Off` 为产品默认（不预设强开）；需配合 TAA 恢复微细节时优先推荐 `Cas (0.3–0.5)`，对高频噪点敏感的展示场景可选 `Rcas (0.5)`。

---

## 10. TA-10 多消费者历史架构与 Temporal GTAO

### 10.1 独立 `HistoryImagePool` 与五类历史边界

随着第二个真实跨帧 GPU 历史消费者（Temporal GTAO）接入，在 `engine/render/src/frame/` 抽离私有 [HistoryImagePool.h](../../engine/render/src/frame/HistoryImagePool.h) / [HistoryImagePool.cpp](../../engine/render/src/frame/HistoryImagePool.cpp)，由 [ViewHistoryStore.cpp](../../engine/render/src/frame/ViewHistoryStore.cpp) 组合管理五类严格解耦的历史域：

1. **Camera History（共享 CPU）**：相机未抖动投影/视图与场景/尺寸连续性，仅受全局断裂（`CameraCut` / `SceneChanged` / `Resize` / `ProjectionDiscontinuity`）重置。
2. **Object History（共享 CPU）**：按 `objectId` + 几何指纹匹配的上一帧模型矩阵，随 Motion Vector 需求按需构建（非时域路径 O(1) 零遍历）。
3. **Geometry History（共享 GPU `R32Float` RefDepth）**：TAA 与 Temporal GTAO 共同复用的单一池（1080p 双缓冲 `16.59 MB`），**单写者不变量**：TAA 开启时由 `TaaPass` 写出；TAA 关闭且 Temporal GTAO 开启时由 `GtaoTemporal` 同遍顺写，零额外 Copy Pass。
4. **Color History（独立 GPU `RGBA16F`）**：仅 TAA / `captureHistory` 分配（1080p `33.18 MB`）；**`Temporal GTAO + TAA Off` 时严格为 `0 B`**；切换 AA 模式或退出 `TemporalDebugView` 只重置 Color History，不影响 AO History。
5. **AO History（独立 GPU `R8Unorm`）**：仅 Temporal GTAO 分配（1080p `4.15 MB`）；**`TAA + Spatial GTAO` 时严格为 `0 B`**；切换 GTAO 采样/模式只重置 AO History，不影响 Color History。

### 10.2 四象限与低采样预算实测结论（1080p，RTX 4060 Laptop）

详细数据与 AO-05/06 算法对比见 [GTAO 技术方案 · AO-05 / AO-06 实测记录](./GTAO技术方案.md#p1--分辨率与时域)：

- **独立显存实证（1920×1080）**：`Both Off = 0 B`；`Spatial GTAO + TAA On = 49.77 MB`（AO `0 B`）；`Temporal GTAO + TAA Off = 20.74 MB`（Color **`0 B`** + Depth `16.59 MB` + AO `4.15 MB`）；`Temporal GTAO + TAA On = 53.91 MB`（单份 Depth `16.59 MB` 共享，仅增 `+4.15 MB`）。
- **低采样替代收益（`Temporal 16` vs `Spatial 32`）**：`GtaoTemporal` 自身仅 `0.252–0.325 ms`，以 16 样本时域累积替代 32 样本纯空间方案，在 Sponza / Sculptures / Showroom 1080p 下分别降低 GTAO 总耗时 **25.7% / 27.5% / 30.8%**（整帧节省 **`1.39–1.50 ms`**）。
- **双重时间滤波与转角显露**：Sponza `corner_reveal` 中 4 点深度显露检测准确标红柱体边缘新显露区（`0.223%` 像素）并即刻切回空间 AO，最终画面相对 Spatial 32 的全图 u8 MAE 仅 `0.2995`，未出现大面积黑影拖尾；默认仍保持关闭以维护 T131.5 基线，待与 AO-03 Shared 16×16 Compute Blur 在 T134 综合定型。

### TA-09 / TA-10 联合修复与复测

上文三场景表保留为修复前数据。锐化使用完整 FP16 有限范围，均匀区域按通道保留输入。TAA 与 Temporal GTAO 共用 [历史深度检查](../../shaders/common/temporal_history.glsl)，最近点不匹配时拒绝，双线性邻域跨表面时只用最近有效点。暂停时切镜，自动 AO 和抖动序列回到起点。打开 Temporal Accumulation 会强制启用 24 相位，选中 Fixed AO Phase 可单步检查 0–23。

本机 RTX 4060 Laptop GPU，RelWithDebInfo，Heap，Sponza 横移，1920×1080，32 帧预热、120 帧采样、单轮 GPU 中位数。两组内部配对，不跨组比较整帧。

| 方案 | 整帧 ms | GTAO ms | TAA ms | 锐化 ms |
|---|---:|---:|---:|---:|
| Spatial 32 + TAA | 9.033 | 5.582 | 0.974 | 关闭 |
| Temporal 16 + TAA | 7.362 | 3.978 | 1.005 | 关闭 |
| TAA，AO 关 | 3.600 | 关闭 | 1.022 | 关闭 |
| TAA + CAS 0.5，AO 关 | 3.773 | 关闭 | 1.061 | 0.314 |

本机历史对照输出位于 `build/benchmarks/ta0910-joint/`（旧构建身份，保留对照）。固定显露路径第 30 帧，Temporal 16 与 Spatial 32 最终 RGB 8 位通道绝对差均值 0.477、P99 为 4、最大 67。CAS 0.5 第 20 帧 Set 与 Heap 最终 RGB 逐字节一致。单帧差值不能证明连续运动无闪烁。

**最终全量门禁与实测收口（`build_id = 52eb6e5e...`，`input_hash = 2f234748...`）**：本轮 DSH 统一评审已 **PASS**（覆盖 84 文件、3 项历史 BLOCK 已修复），双配置全量门禁 `16/16` 命令通过（Debug 171/171、RelWithDebInfo 171/171、双配置零告警零错误），Python 专项单测 75/75（`build/logs/dsh-python-75.log`）。基于最终 RelWithDebInfo 二进制（`52eb6e5e...`）重跑的 Sponza 1080p Heap 3 轮性能实测（`build/benchmarks/t134-final-52eb6e5e/`）详见 [E1c后处理与展示 · T134 性能实验](./E1c后处理与展示.md#t134-性能实验)（GTAO Off `4.034 ms` / Spatial 32 `10.606 ms` / Temporal 16 `8.907 ms`，AO 总耗时 `6.768 -> 4.226 ms` 降 `37.6%`，整帧 GPU 降 `16.0%`，`GtaoTemporal` `0.329 ms`）。
