# HZB 与 GPU 遮挡剔除技术方案

设计基线为 AR Engine `8764fe2`。本方案定义 T139–T145 的依赖、实验和验收。执行状态以 [TASK.md](../../TASK.md) 为准，优先级见[开发路线](../开发路线.md)。当前没有跨引擎同机实测结果。

## 1. 先回答三个问题

1. **遮挡物从哪来？** 第一版用本帧主相机预深度。先拿完整 GBuffer 深度验证数学，再单独测预深度，再让剔除改变绘制。不能用本帧最终 GBuffer 决定是否生成它自己。
2. **什么时候能删掉一次绘制？** 只有当前相机下，物体最近的可能深度仍严格落在整块遮挡面之后。历史只能安排先后顺序。证据不足就画。
3. **什么算优化？** 在相同画质、相同场景和相同轨迹下，总 GPU 时间稳定下降，CPU、显存和最慢帧成本可解释。只减少 draw 数不算通过。现有视锥剔除保持默认。

首版粒度是主视图的静态网格实例。保留 Opaque 与 Mask，Blend 不写预深度且暂不做 HZB 查询。方向光的每级 caster 独立剔除。屏幕外物体仍可能向屏幕内投影。暂不引入 Meshlet、Visibility Buffer、专用异步队列、CPU 回读决策和 RHI 新业务接口。

## 2. 从一堵墙读懂算法

主相机是 Reverse-Z，近大远小，空白为 0。假设一个箱子的包围盒最近深度为 0.42，投影覆盖如下四块。每块存的是它覆盖的**全部像素里最远的深度**。

| 情况 | 四块的值 | 再取 min | 结论 |
|---|---|---:|---|
| 实心墙 | 0.81、0.76、0.71、0.69 | 0.69 | 箱子最近点也比墙远，可剔除 |
| 墙上开孔 | 0.81、0、0.71、0.69 | 0 | 洞里可能看见箱子，保留 |
| 箱子贴墙 | 0.81、0.76、0.71、0.42 | 0.42 | 深度相等，保留 |

因此不能平均深度，也不能只取最近的墙。粗一级会把额外的洞纳入范围，最多让我们多画一些。遮挡证据必须覆盖投影内部，即便四个角都落在墙上，中间仍可能有窗户。

### 为什么要分开维护深度

| 数据 | 从哪里来 | 怎么合并 | 用途 |
|---|---|---|---|
| 主深度 D32 | 当前视图实际光栅化 | Reverse-Z，清 0 | 可见表面真值 |
| Furthest HZB | 主深度或本帧遮挡物深度 | 设备 Z 取 min，保留 0 | 保守遮挡 |
| Closest HZB | 同上，有消费者时建 | 设备 Z 取 max | 调试、将来屏幕追踪 |
| GTAO 深度链 | [深度预过滤](../../shaders/lighting/render_gtao_depth.comp) | 线性视深、按距离加权 | 采样稳定性，不能证明遮挡 |
| SDSM 接收范围 | 本帧最终可见深度 | 排除天空，统计有效 min/max 和有效数 | 收紧阴影接收范围 |
| CSM 阴影图 | 四个光源视图 | 标准 Z，清 1，LessOrEqual | 方向光阴影测试 |

一个背景像素会令远端 HZB 顶层为 0。SDSM 直接读这个顶层就丢失了有效最远点。可以共用分块读取和调度，不能混用数值。已有 TAA/AO 历史深度也不能默认当作上一帧完整设备深度。

## 3. 源码对照与学习次序

### 3.1 Flower 的本帧方案

本机副本根目录 `F:/cpp project/flower/`，无可核实提交号。下面是源码走读，未运行 Flower。C++ 路径相对 `source/engine/renderer/`，Shader 相对 `install/shader/`。

| 顺序 | 打开文件 | 读完应该能解释 |
|---|---|---|
| 1 | `deferred_renderer.cpp` 的 `renderStaticMeshPrepass → renderTerrainGbuffer → renderHzb → renderStaticMeshGBuffer` | 谁先产生遮挡面，为什么预深度自身仍要付几何代价 |
| 2 | `pass/staticmesh_pass.cpp` 的两段 Compute 剔除和间接绘制 | 预深度命令与着色命令为什么可以不同 |
| 3 | `pass/hzb_pass.cpp`、`hzb.glsl:23–90` | 两张全尺寸 R32F 链，8×8 工作组，首级复制，逐级归约，奇数轴多取样 |
| 4 | `static_mesh.glsl:246–286,343` | 八角投影、按最长边选级、四次取样、最远遮挡面和物体最近点比较、原子追加 |
| 5 | `pass/ssao_pass.cpp`、`gtao_evaluate.glsl`、`gtao_temporal.glsl` | AO 使用远深度采样时的厚度和时域取舍，结合 [AR GTAO 方案](GTAO技术方案.md) 比较 |
| 6 | `sceneDepthRangeExcludeSky.glsl`、`pass/directional_lit_shadow_pass.cpp`、`shadow_directionalLit.glsl:125–182` | 排除天空、设备深度转线性、按 bSDSM 选固定或自适应范围、Practical Split 和逐级剔除 |

保留 Flower 清晰的资源流，另外验证两件事。归一化坐标恰为 1 时，整数取样位置必须落到 size−1 以内。四点查询只在选级后覆盖不超过 2×2 格时成立。Flower 的范围自适应不等于完整的样本分布优化，后续直方图版本单独命名、单独对照。

### 3.2 UE 的两条路径

[Epic UE 5.6 可见性文档](https://dev.epicgames.com/documentation/en-us/unreal-engine/visibility-and-occlusion-culling-in-unreal-engine?application_version=5.6) 的 HZB Occlusion 以对象边界查询层级深度。传统硬件查询、常规 HZB 和 Nanite 两阶段剔除需分别理解，不能从一个开关推断所有网格的执行流程。

对照本机 `F:/UE_5.6/Engine/`。从 `Shaders/Private/HZB.usf` 看最近和最远输出及低精度保守舍入。再读 `Nanite/NaniteHZBCull.ush` 的屏幕矩形、近面与深度比较，`Nanite/NaniteInstanceCulling.usf` 的 `WriteOccludedInstance`、Main/Post 分支，最后到 `Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp` 搜 `bTwoPassOcclusion`、`BuildHZBFurthest` 和 `CULLING_PASS_OCCLUSION_POST`。Main 将可能被遮挡的工作放进待复检队列，已画几何提供当前遮挡证据，Post 再决定哪些需要补画。AR 先学这个时序，粒度仍是实例。

### 3.3 论文和会议课

| 资料 | 对应练习 |
|---|---|
| [Greene、Kass、Miller，Hierarchical Z-Buffer Visibility，SIGGRAPH 1993](https://www.cs.princeton.edu/courses/archive/spr01/cs598b/papers/greene93.pdf) | 画一棵图像空间深度层级，手算墙洞反例。解释物体层级与 Z 层级的区别 |
| [GPU-Driven Rendering Pipelines，SIGGRAPH 2015](https://advances.realtimerendering.com/s2015/index.html) | 画出从实例到间接命令的生产和消费，指出回读会在哪一步阻塞 |
| [Wihlidal，Optimizing the Graphics Pipeline With Compute，GDC 2016](https://ubm-twvideo01.s3.amazonaws.com/o1/vault/gdc2016/Presentations/Wihlidal_Graham_OptimizingTheGraphics.pdf#page=72) | 比较预深度、已有遮挡物与计算剔除的调度代价 |
| [Karis 等，Nanite，SIGGRAPH 2021](https://advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf#page=19) | 看 Two pass occlusion culling。逐帧画出开门后被挡物体如何在同帧回来 |
| [Li，Smash the Scene，GDC 2025](https://media.gdcvault.com/gdc2025/Slides/Li_Xiaosheng_Smash%2Bthe%2BScene.pdf#page=55) | 比较破坏场景的多轮 Hi-Z 与 AR 静态实例，列出哪些复检不能省 |
| [Jimenez 等，GTAO 原文](https://research.activision.com/publications/archives/atvi-tr-16-01practical-realtime-strategies-for-accurate-indirect-occlusion) 与 [XeGTAO](https://github.com/GameTechDev/XeGTAO) | 区分可见性证明与遮蔽估计，用薄杆、转角、慢移测试深度 LOD |
| [Lauritzen，Sample Distribution Shadow Maps，SIGGRAPH 2010 讲义](https://www.intel.com/content/dam/develop/external/us/en/documents/sampledistributionshadowmaps-siggraph2010-notes-181237.pdf) | 比较固定分割、有效范围分割与样本分布分割，解释天空和离屏 caster 的不同处理 |

## 4. 实现顺序与资源契约

### T139　只观察，保留旧结果

先记录 Sponza 室内、门洞和开阔机位的总实例、视锥后数量、三角形、GBuffer 与全帧耗时。检查模型拆分粒度。若整栋建筑只是一两个大包围盒，先用可控的多实例走廊验证，不能靠拆细资产制造收益。

沿 [RenderPipeline](../../engine/render/src/RenderPipeline.cpp) 的 `cullIfEnabled`、`geometry`、`passes.gbuffer.addToGraph` 读到 [GpuCullPass](../../engine/render/src/passes/geometry/GpuCullPass.cpp)、[剔除着色器](../../shaders/geometry/render_scene_cull.comp) 和 [GBufferPass](../../engine/render/src/passes/geometry/GBufferPass.cpp)。当前 cullFrame 可与光栅 frame 分离，GBuffer 自建 D32 并清零。先在 GBuffer 后建立只供诊断读取的 HZB，不影响任何 draw。关闭时既不建图也不申请历史。

新增私有 `passes/geometry/HzbPass`，配套 `shaders/geometry/hzb.glsl`，沿用 [RenderContext](../../engine/render/src/passes/common/RenderContext.h) 的具名读写和 Compute。首版每级一次 dispatch，mip 0 为原尺寸 R32Float，逐像素复制设备 Z，后续每级读上一级并写新的子资源版本。只建远链，近链按调试或真实消费者启用。显式校验格式的 sampled/storage 能力。设备不支持时明确报告，普通模式继续可用。首版限定单样本单视图矩形，非零偏移需带 viewRect 映射或明确拒绝。

```text
levels = 1 + floor(log2(max(width,height)))
dstSize = max(1, srcSize >> 1)                  // 每个轴独立
lo = floor(i * srcSize / dstSize)
hi = ceil((i+1) * srcSize / dstSize)           // 开区间
dst[i,j] = min(src[loX:hiX, loY:hiY])
```

整数计算，CPU 参考用宽整数，Shader 验证乘积不溢出。5→2 覆盖 [0,3) 与 [2,5)，允许重叠。1×N 的单像素轴只取一次，无效 lane 不越界。非法深度令远链回到 0 并记诊断。必须独立比对每级内容，不能只看最终 1×1。第二版才尝试工作组共享内存合并前几级，跨组依赖用下一次 dispatch，禁止假设组间同步。非整除边界未证明等价时保留逐级版本。

**T139 初始 Sponza Frustum Culling 实测基线**（OpenSpec 见 [hzb-occlusion-culling](../../openspec/changes/hzb-occlusion-culling/proposal.md)，RelWithDebInfo / Vulkan 1.4 Heap / 1920×1080 / 120 帧采样，原始 JSON 在 `build/benchmarks/t139-frustum-baseline/baseline_summary.json`）：

| 机位 | 总实例 | 视锥后可见（中位） | GPU Cull (ms) | GPU Geometry (ms) | GPU 总帧中位 / P95 (ms) | CPU 总帧中位 (ms) |
|---|---:|---:|---:|---:|---:|---:|
| `sponza_atrium_open`（开阔中庭） | 25 | 25 | 0.028 | 0.930 | 1.613 / 2.071 | 2.949 |
| `sponza_corridor_indoor`（室内走廊） | 25 | 25 | 0.028 | 0.759 | 1.466 / 2.065 | 2.657 |
| `sponza_archway_occluded`（拱门遮挡） | 25 | 22 | 0.029 | 0.952 | 1.652 / 2.594 | 2.886 |

实测确认当前 Sponza 资产按材质合并为 **25 个大包围盒实例**（室内中庭几乎全部跨视野可见），符合上文“若整栋建筑只是一两个大包围盒，先用可控的多实例走廊验证”的预判；因此 T141/T143 性能验收必须补齐独立可控多实例遮挡走廊场景，不以 Sponza 25 实例的粗粒度作为唯一剔除收益结论。

### T140　保守查询，只输出判定

输入沿用实例局部包围盒、model 和当前实际光栅 viewProj。视锥可以保留现有保守裁剪矩阵，HZB 查询必须与产生深度的抖动、负高度 viewport、尺寸、方向相同。八个角全部处在合法裁剪深度时才做透视除法。相机在盒内、跨近远面、w 太小、非有限、投影退化、视图不匹配都直接保留。首版对部分出屏也保留，后续证明安全再裁矩形。

```text
uv = (0.5 + 0.5*x/w, 0.5 - 0.5*y/w)
nearest = max(z/w of eight corners)
rect = [floor(minUV*size)-guard, ceil(maxUV*size)+guard) intersect viewport
for each mip from fine to coarse:
    first = floor(rect.min * mipSize / size)
    last  = ceil(rect.end * mipSize / size) - 1
    if both spans <= 2 texels: break
furthest = min(texelFetch of every covered cell at chosen level)
occluded = valid && furthest > 0 && nearest + positiveBias < furthest
```

guard 初值 1 像素，正偏差按设备深度单位配置，默认从保守误差测试确定。比较使用严格小于，边界相等保留。每轴夹到合法下标，空矩形保留。不得使用线性采样或未覆盖内部的四角近似。可以用 log2 猜初级再核实覆盖。CPU 真值直接扫描原始像素矩形，逐像素最小值应大于等于层级查询所得值。允许多画，禁止把真值可见者剔掉。

诊断输出按实例记录原因、mip、矩形、nearest、furthest，仅在选择探针时申请。用无剔除参考的可见 ID 图与深度复核，独立于包围盒实现。此阶段输出预测剔除数，产品绘制列表保持原样。

### T141　接入本帧预深度与 GPU 命令

| 模式 | 主视图执行顺序 | 要分离的成本 |
|---|---|---|
| A 原路径 | Frustum → GBuffer 自清深度 | 原始成本，默认 |
| B 仅预深度 | Frustum → DepthPrepass → GBuffer 加载已有深度 | 多画一次几何与 Early-Z 的净效果 |
| C 同帧 HZB | Frustum → DepthPrepass → Furthest → OcclusionCull → GBuffer 加载已有深度 | C−B 是建链与剔除收益，C−A 是实际收益 |
| D 两阶段 | 历史预测 → 主批预深度 → 本帧 Furthest → 待定批复检 → 合并存活列表 → 一次 GBuffer | 少画预深度的收益减去历史与复检成本 |

**B 和 C 必须先证明深度一致。** 提取 GBuffer 与预深度共享的顶点位置计算、几何布局和绘制计划。先允许仅 Opaque 写预深度，Mask 在最终 GBuffer 正常写入。做完整预深度时 Mask 必须复用相同 UV、LOD、采样器、alpha 因子、cutoff、覆盖和剔面规则。无法保证一致则跳过该遮挡物。Blend 永不写入。不得把阴影 Standard-Z Pass 当主预深度。

首版 B/C/D 的 GBuffer 选择加载预深度、GreaterOrEqual、允许写入，保留所有颜色、速度、ID 的原有清除和输出。要增加明确的已有深度读写意图与 Graph 版本，不能 Clear 第二次。只有覆盖完整且证明深度逐像素相等后，才实验只读 Equal 变体。检查预深度留下而最终材质未覆盖的幽灵深度、共面平局与错误运动矢量。

**命令只在 GPU 流动。** 首版可对原实例数组再次 dispatch 并重做廉价视锥判断，随后测是否值得读候选列表或间接 dispatch。若用压缩列表，按有效 emitted 范围读，再由 firstInstance 回到原实例。沿用 20 B indexed indirect，counts[0] 为通过所有筛选且截断前的数量、counts[1] 为实际写出的数量，绘制读偏移 4。每个阶段使用独立清零的计数和输出。视锥外、遮挡、保守放行、溢出等诊断另存，不能改已有布局。最终捕获和遥测指向最终列表。

容量小于候选上界时，预深度可能留下无法着色的表面。生产路径必须先确保容量覆盖或在构图前退回既有安全路径，显式强制模式按项目能力契约报错。不得超设备间接绘制上限，不得静默截断。零实例不 dispatch，零容量与故障注入覆盖原始计数契约。原子追加没有顺序保证，比较 objectId/firstInstance 集合和命令内容，不按追加次序比字节。共面不同材质另测确定性。

**依赖检查。** 下表是 Graph 应生成的关系，Pass 作者声明用途，执行器负责屏障。先在现有 Graphics 队列验证。

| 生产 | 消费 |
|---|---|
| Transfer 清零计数 | Compute 原子读写 |
| Early/Late Depth 写 | Compute sampled read，随后 GBuffer Depth Load 和写 |
| Compute storage 写 mip i | Compute sampled 读 mip i，写不重叠的 mip i+1 |
| 全链最后各子资源写 | 查询读取实际可访问的完整 mip 范围 |
| Compute 写命令、计数和待定索引 | DrawIndirect 读命令与计数，或后续 Compute 读候选 |
| 最终深度及速度写 | GTAO、透明只读深度、TAA、历史导出及诊断读取 |

帧内纹理由 Graph 持有。绑定按 mip 视图声明，单 mip 视图的局部 LOD 为 0。沿用 Shader 清单、共享 Params、反射和 BindingTrace。校验 Heap 与 Set 读到同一逻辑资源、同一帧、同一子资源。Pass 主函数只展开输入、输出、调度和错误处理，避免新增全局 HZB Manager 或把算法塞到 RuntimeSession。

### T142　历史预测与当前帧复检

沿用 [ViewHistoryStore](../../engine/render/src/frame/ViewHistoryStore.h) 的按视图提交与取消语义，单独标识历史内容。推荐先存上一帧最终可见实例集合，按稳定身份和代次匹配，禁止直接复用紧凑行号。上一帧可见者用本帧变换先画预深度，未知、移动、新增者直接保留。其余待定者用本帧 HZB 复检，幸存者加入最终 GBuffer。首版主批全保留，避免重复发射。主批为空时全放行。

可选对照使用上一帧最终 HZB 配上一帧抖动矩阵和对应变换预测。预测遮挡只能进待定队列。禁止拿只包含主批的临时 HZB 冒充最终全场景历史。为简化与 TAA、速度、天空及后处理衔接，AR 首版只合并命令后着色一次，区别于 Nanite 的两轮光栅。

- 每个实例恰有一个归属。主批与待定批互斥，复检追加时保留已写数量，禁止第二次清零。若历史依赖回读才可工作，退回 C。
- 切镜、投影或尺寸变化、场景更换、视图销毁、模式切换、无匹配历史均走无历史路径。正常 TAA 抖动随帧保存，不得每帧重置。材质透明度、显隐与删除重建按稳定身份更新或保守失效。
- 未提交取消不推进历史。已提交后呈现失败按实际完成点退役，下一帧能否用历史另由视图连续性决定。不能因等待历史覆盖当前帧槽，也不能让一个视口读另一个视口的记录。
- 开门、移墙、绕柱急转、切相机测试要求首次显露就在当前帧出现。冻结历史和跳过复检只用于故障复现，不能成为产品选项。

### T143　验证、性能与发布决定

先保留 CPU 暴力参考，再做 GPU 小图，最后跑真实产品路径。每一轮先写能使错误实现失败的用例。

| 层级 | 必测反例 | 通过条件 |
|---|---|---|
| 深度链 | 1×1、1×7、5×3、17×9、1919×1079，最右下为唯一 0、中心针孔、全背景、近远交错 | 每级与独立 CPU 归约一致，单轴和边缘无越界 |
| 查询 | 跨格覆盖三列、中间有洞、等深、近面穿越、负 w、巨大包围盒、镜像缩放、抖动、UV=1 | 对照原图扫描和可见 ID，误剔为 0；另报漏剔率，实心墙必须确实剔除目标 |
| 命令与画面 | 候选乱序、空帧、溢出、共面、Mask 栅栏、透明物、离屏 caster、TAA 与速度 | 非平局 ID 与主深度保持一致，平局单列解释；阴影不断，未着色深度为 0 个；计数与集合正确 |
| 时序 | 多视图、两槽以上、重置、取消、提交后呈现失败、门后首次显露、跨帧删建 | 零漏画帧、零重复命令、无历史串用，Sync Validation 无错误 |
| 产品 | Off、B、C、D，CPU Direct 与 GPU Indirect 基线，Heap 主路径与 Set 对照 | 关闭无新增 Pass、历史与读回，能力不足可诊断，保存重开后模式可复现 |

接现有 Benchmark、Profiler、Render Settings，按需显示远/近 mip、查询矩形、选级热图、剔除原因和复检恢复数。明确标识相机、视图、提交帧和最终列表。统计异步分槽读回，正式计时禁用逐实例诊断、Validation、截图与同步等待。

**测量协议（建议初值）**：Sponza 室内/开阔、可控遮挡走廊、Lake Showcase。固定资产、相机轨迹、渲染尺寸、TAA 序列、阴影、GPU/驱动、VSync 与构建 ID。先 1080p 决策，再测 720p、1440p。每组预热 120 帧、测 600 帧、至少三轮交替 A/B/C/D，记录中位数、P95、轮间波动和原始结果。固定静止、慢移、快速转身和开门轨迹。分项包含预深度、建链、主剔除、复检、GBuffer、GPU 总帧、CPU 提交、峰值显存、实例与三角形数。总帧按实际时间戳区间统计，不能相加重叠区间。

默认放行建议要求全部正确性通过，目标遮挡场景总 GPU 中位数改善至少 5% 且超过轮间噪声，开阔场景 P95 回退不超过 3%。阈值先登记再测，属于项目目标。无收益保留 A，写清瓶颈和负结果。以 1920×1080 为例，单条全尺寸 R32F 满链约 10.55 MiB，近远双链约 21.1 MiB，另计多视图、历史、对齐和在途副本。

## 5. 对齐 Flower 的验收与后续阴影路线

**分开记录实现覆盖、画质实测、性能实测。** 源码包含某个 Pass 只能证明实现覆盖。先锁定 Flower 版本或保存关键源文件 SHA-256、开关、场景和捕获条件。相同 GPU、内部渲染分辨率、相机投影、太阳角度、采样预算和素材，关闭不相关效果，优先比较线性中间图。若无法在 Flower 运行相同输入，只能标记“源码对照”或“AR 内复现对照”，不能宣称超过 Flower。

| 对象 | 对齐要求 | 可验证的超越方向 |
|---|---|---|
| HZB | Flower 同帧预深度、远链和 GPU 压缩；补近链对照，核实奇数边界 | 保守覆盖与两阶段复检，报告误剔、漏剔、帧成本和开阔退化 |
| GTAO | 已有 AO-01～03、Temporal GTAO。比较 Flower 远链与 AR 加权链、旋转序列、厚度、空间与历史滤波 | 同半径、步数和分辨率比较薄杆、角落、远景、慢移。记录参考 AO 的 MAE、重投影有效区帧差和显露残影帧数；有预算再做 AO-04～06 |
| CSM | 关闭 Flower 的自适应范围，固定相同级数、总 texel、距离和滤波足迹；核实 AR 四级切换、Mask、离屏投影及透明接收 | 同轨迹比较静止世界点的阴影边缘漂移、跨级亮度跳变、漏光像素、每级耗时和总成本 |
| SDSM | 当前 AR 仍待开发。先对齐 Flower 的有效范围收紧与 Practical Split，保留固定 CSM | 再实验深度分布直方图。比较有效 texel 利用率、近远锯齿、分割波动、漏阴影与额外归约成本 |

T144 用同一条固定轨迹建立三组对照记录。AO 有条件时用离线同半径射线积分作为参考，缺少真值就只报稳定性和成本。阴影可用更高分辨率参考图和禁用时域滤波的直接阴影因子。建议在测量前为各指标登记等价容差与噪声带。关键正确性必须全部通过，画质及成本均在容差内才称对齐，至少一项稳定改善且其余不退化才称该场景超过。跨机、不同素材、单张截图均不足以下结论。

### T145　SDSM 独立切片

1. 首段只读最终深度，Compute 分块归约有效正视深 min/max/count，排除天空、非有限和无效值。空帧、范围退化或相机异常直接使用固定 CSM。画出本帧范围和候选分割，先不改产品阴影。
2. 在自适应模式下将依赖改为最终 GBuffer 深度 → 统计 → GPU 级联准备 → 逐级光源剔除 → 四层标准 Z 深度 → 延迟与透明光照。现有 [DirectionalShadow.cpp](../../engine/render/src/DirectionalShadow.cpp) 保留作 CPU 真值。当前管线需要 CPU 级联信息和每级 FrameGpu，须审计校验、光源矩阵、冻结视锥和采样方，确保都读同一版 GPU 结果。不得让 CPU 等待当帧统计。固定模式不新增同步与归约。
3. 统计的是可见接收面，不能据此删除相机外 caster。透明接收面不写主深度，需保守合并其视深范围或回退固定覆盖。保持相同最大距离定义、覆盖余量、投影稳定化与混合区。扩大范围立即生效，收缩限速并加滞回，切镜重置。检查室内到室外、天空占满、仅透明、窄缝及冻结/解冻。
4. 通过后再比较直方图分割、逐级 XY 紧包围与稳定性成本。它们不阻塞 HZB、固定 CSM 或毕业交付。

## 6. 交付方式

按 [现有 CSM 方案](E4b稳定四级CSM技术方案.md) 的验证分层组织。先在既有 OpenSpec 流程建立可见性变更，记录模式、失败语义、反例和退出标准。每个切片交付可读的调用链、测试、对应命令及原始证据路径。新增用例同步 CTest 和 `workflow/build-checks.json`，Shader 同步清单与共享 ABI 检查。开发只做增量验证，阶段完成再由用户执行双配置全量门禁并统一评审。不要把计划写成已测结果。

## 7. T141–T143 工程落地与 A/B/C/D 实测结果

### 7.1 落地架构与执行顺序

- **核心 Shader 与共享 ABI**：
  - [hzb_query_core.glsl](../../shaders/common/hzb_query_core.glsl)：T140/T141/T142 统一复用的视锥测试与保守 8 角点 HZB 遮挡判定（显式处理 `clip.w <= 0`、近远裁面穿越、负缩放镜像、TAA 抖动对齐、`rectGuardPixels` 膨胀、`clamp(0, mipSize - 1)` 越界保护与严格 `<` 深度比较）。
  - [depth_prepass.glsl](../../shaders/geometry/depth_prepass.glsl)（`render_scene_depth_prepass.{vert,frag}`）：与 `GBufferPass` 共享顶点变换、负高度视口、Reverse-Z `GreaterOrEqual` 及 `common/material_alpha.glsl::arEvaluateAlphaMaskDiscard`，独立于 Standard-Z `ShadowPass`；Blend 仍在独立透明桶，永不写入预深度。
  - [render_hzb_cull.comp](../../shaders/geometry/render_hzb_cull.comp)（T141 Mode C）、[render_hzb_twopass_classify.comp](../../shaders/geometry/render_hzb_twopass_classify.comp) & [render_hzb_twopass_retest.comp](../../shaders/geometry/render_hzb_twopass_retest.comp)（T142 Mode D 单源 `curVisibility ∈ {0=Culled, 1=Main, 2=Retest}` 状态机，保证 Main/Retest 严格互斥且不二次清零命令计数）、[render_hzb_debug_vis.comp](../../shaders/geometry/render_hzb_debug_vis.comp)（T143 4 种 HZB 可视化）。
  - 严格保持 20 B `SceneDrawCommand` 与 8 B `CullCounts`（`[0]=visible, [1]=emitted @ +4B`），`HzbCullStatsGpu`（32 B）异步分槽读回；当 `capacity < instanceCount` 或超 `maxDrawIndirectCount` 时在构图期拒绝，杜绝幽灵预深度。
- **独立两阶段历史所有权**：[OcclusionHistoryStore](../../engine/render/src/frame/OcclusionHistoryStore.h) 独立于 TAA/GTAO `ViewHistoryStore`，按稳定 `objectId` + 几何指纹 + `mat4` 相等匹配前帧可见性（新增/移动/重建/切镜/模式切换一律保守进入 Main），4 槽在途保护 + 提交后发布 + 取消帧保旧 + 延迟退役；正常 TAA 抖动不重置历史。
- **四种模式主视图执行链**（[RenderPipeline.cpp](../../engine/render/src/RenderPipeline.cpp)）：
  - **Mode A (`FrustumOnly`，默认)**：`GpuCullPass → GBufferPass (Clear 0.0)`；零额外 Pass、零 HZB 显存。
  - **Mode B (`DepthPrepass`)**：`GpuCullPass → DepthPrepassPass (Clear 0.0) → GBufferPass (LoadOp::Load)`；零 HZB 显存。
  - **Mode C (`HzbCurrentFrame`)**：`GpuCullPass → DepthPrepassPass → HzbPass::addBuildToGraph → HzbPass::addCullToGraph → GBufferPass (LoadOp::Load)`。
  - **Mode D (`HzbTwoPass`)**：`HzbPass::addTwoPassClassifyToGraph (prevVis → Main + curVis) → DepthPrepassPass (Main only) → HzbPass::addBuildToGraph (Main HZB) → HzbPass::addTwoPassRetestToGraph (Retest ∪ Main → finalCommands, update curVis) → GBufferPass (LoadOp::Load, finalCommands)`。
  - 所有模式下 CSM 方向光阴影剔除严格独立于主相机遮挡；关闭模式 `BindingTrace` 零 HZB Pass。

### 7.2 实测环境与 A/B/C/D 性能对照

- **环境与协议**：`NVIDIA GeForce RTX 4060 Laptop GPU`，Vulkan API `1.4.357`，`RelWithDebInfo`（无 Validation、独立于抓图），构建身份 `845fa2c3...`（本地增量构建，最终冻结身份待用户执行双配置 `python scripts/build_checks.py --full` 刷新），`PresentMode::Immediate`，CSM 4×2048 阴影，每组预热 60 帧 + 采样 180 帧；核心 1080p 场景均执行 3 轮交替顺序（`A→B→C→D`、`D→C→B→A`、`B→D→A→C`），原始 JSON/CSV 位于 `build/benchmarks/t143-occlusion-culling/`。

| 场景 / 分辨率 / 后端 | 实例 / 三角形 | 模式 | GPU 中位 (ms) | GPU P95 (ms) | 轮间波动 | Prepass (ms) | HZB Build (ms) | Occ Cull / Retest (ms) | Geometry (ms) | CPU Submit (ms) | 可见 / 剔除 | 相对 A |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 可控遮挡走廊 Static 1080p Heap | 514 / 1.18M | A Frustum | 1.999 | 2.478 | 0.98% | — | — | — | 0.659 | 3.354 | 461 / — | 基线 |
| 可控遮挡走廊 Static 1080p Heap | 514 / 1.18M | B Prepass | 1.999 | 2.477 | 1.21% | 0.298 | — | — | 0.413 | 3.382 | 461 / — | +0.0% |
| 可控遮挡走廊 Static 1080p Heap | 514 / 1.18M | C HZB | 1.849 | 2.263 | 0.40% | 0.284 | 0.086 | 0.014 / — | 0.191 | 3.248 | 40 / 421 | **-7.5%** |
| 可控遮挡走廊 Static 1080p Heap | 514 / 1.18M | D TwoPass | **1.585** | **2.026** | 0.75% | **0.061** | 0.084 | 0.008 / 0.007 | 0.191 | 2.950 | 40 / 421 | **-20.7%** |
| 可控遮挡走廊 CornerReveal+TAA 1080p Heap | 514 / 1.18M | A Frustum | 3.924 | 4.452 | 2.69% | — | — | — | 1.142 | 5.275 | 455 / — | 基线 |
| 可控遮挡走廊 CornerReveal+TAA 1080p Heap | 514 / 1.18M | B Prepass | 3.704 | 4.328 | 3.85% | 0.349 | — | — | 0.650 | 4.966 | 455 / — | -5.6% |
| 可控遮挡走廊 CornerReveal+TAA 1080p Heap | 514 / 1.18M | C HZB | 3.392 | 3.972 | 3.17% | 0.336 | 0.101 | 0.016 / — | 0.287 | 4.787 | 45.5 / 411 | **-13.6%** |
| 可控遮挡走廊 CornerReveal+TAA 1080p Heap | 514 / 1.18M | D TwoPass | **2.942** | **3.499** | 0.84% | **0.076** | 0.100 | 0.009 / 0.009 | 0.281 | 4.372 | 46 / 411 | **-25.0%** |
| 可控遮挡走廊 俯视 Overlook 1080p Heap | 514 / 1.18M | A / D | 2.015 / **1.818** | 2.580 / **2.255** | 0.78% / 0.52% | — / 0.214 | — / 0.086 | — / 0.015 | 0.804 / 0.380 | 3.490 / 3.264 | 512 → 268 (-244) | **-9.8%** |
| 可控遮挡走廊 Static 1440p Heap | 514 / 1.18M | A / C / D | 3.032 / 2.736 / **2.437** | 3.625 / 3.318 / **2.908** | 单轮 | — / 0.318 / **0.097** | — / 0.142 / 0.141 | — / 0.014 / 0.016 | 1.000 / 0.322 / 0.319 | 4.953 / 4.739 / 4.476 | 461 → 39 (-422) | **-19.6%** |
| 可控遮挡走廊 Static 1080p Set 1.3 | 514 / 1.18M | A / C / D | 1.981 / 1.849 / **1.576** | 2.446 / 2.251 / **1.967** | 单轮 | — / 0.286 / **0.061** | — / 0.086 / 0.084 | — / 0.014 / 0.015 | 0.639 / 0.191 / 0.190 | 3.374 / 3.271 / 2.953 | 461 → 40 (-421) | **-20.4%** |
| Sponza Atrium 1080p Heap | 25 / 262K | A / B / C / D | 2.541 / **1.883** / 2.018 / 2.008 | 2.939 / **2.340** / 2.485 / 2.527 | 1–5.6% | — / 0.202 / 0.198 / 0.197 | — / — / 0.093 / 0.093 | — / — / 0.016 / 0.017 | 0.946 / 0.387 / 0.395 / 0.394 | 3.770 / 3.264 / 3.414 / 3.410 | 25 → 24 (-1) | B **-25.9%** / D -21.0% |
| Sponza Archway 1080p Heap | 25 / 262K | A / B / C / D | 1.865 / **1.595** / 1.712 / 1.721 | 2.401 / **2.057** / 2.150 / 2.170 | 2.0–2.4% | — / 0.139 / 0.138 / 0.140 | — / — / 0.089 / 0.089 | — / — / 0.014 / 0.016 | 0.669 / 0.310 / 0.305 / 0.309 | 3.227 / 2.985 / 3.141 / 3.122 | 25 → 25 (0) | B **-14.5%** / D -7.7% |
| Feature Test 开放场景 1080p Heap | 30 / 7.98K | A / B / C / D | 0.920 / **0.884** / 0.994 / 0.982 | 0.950 / **0.907** / 1.013 / 1.006 | 单轮 | — / 0.055 / 0.050 / 0.050 | — / — / 0.089 / 0.088 | — / — / 0.015 / 0.015 | 0.289 / 0.195 / 0.196 / 0.198 | 2.081 / 2.028 / 2.176 / 2.244 | 27 → 27 (0) | C **+8.0%** / D **+6.7%** |

- **画质零误剔与显露核验**：
  - `capture_only` 在 `occlusion_test.json` 动态 `CornerReveal` 第 30 帧（1280×720 = 921,600 像素，含 Alpha Mask 镂空屏风、Blend 彩绘玻璃与 CSM 阴影）对比 Mode A：`B / C / D` 全部满足 **`max_channel_diff = 0`, `mae_u8 = 0.000000`, `diff_pixels = 0 / 921,600`**。
  - `occ_corridor_reveal_1080p` 180 帧中 Mode D 累计同帧恢复 **113** 次（65 帧发生恢复，单帧峰值 **21** 个新显露实例，中位复检 411 个实例），无漏画帧。
- **显存成本**：1080p 满链 Furthest HZB 额外占用 `11,058,620 B`（`10.55 MiB`），Mode D 历史缓冲额外仅 ~`12 KiB`（514 实例）；1440p 为 `19,672,940 B`（`18.76 MiB`）；Mode A/B 为 `0 B`。
- **瓶颈分析与产品默认决定**：
  - Mode C 的主要代价是**全场景预深度仍需绘制全部视锥可见实例**（`0.284–0.336 ms`）；Mode D 用前帧可见性将 Prepass 从 `0.284 ms` 压至 `0.061 ms`（`-78.6%`），因此比 Mode C 再快 `13.3%–14.3%`，且与 TAA 叠加后因 GBufferMotion 带宽大幅下降，总帧提速高达 **-25.0%**。
  - 在 Sponza（25 个粗粒度大包围盒）中，Early-Z（Mode B）带来 `-14.5% ~ -25.9%` 的显著过绘收益，但 HZB 因实例粒度太粗几乎零剔除（0–1 个），使 C/D 相对 B 付出 `+0.117 ~ +0.135 ms` 建链成本。
  - 在开放低负载场景 `feature_test`（30 实例、7.98K 三角形）中，Mode C/D 的 P95 分别较 A 回退 **`+6.6%` / `+5.9%`**，**超过 §4 预设的“开阔场景 P95 回退 ≤ 3%”默认放行门槛**。
  - **结论**：按预设客观标准，**保持 `OcclusionCullingMode::FrustumOnly`（Mode A）为产品默认模式**（零新增 Pass、零额外显存、开放小场景零退化），同时将 Mode B/C/D、`r.occlusion.mode` INI 持久化、4 种 HZB 可视化与异步 Profiler 完整交付编辑器与基准系统；高遮挡多实例场景推荐切换 Mode D（Two-Pass），粗粒度高过绘室内建筑推荐 Mode B（Depth Prepass）。

## 8. T144 Flower 与 UE 5.6 综合对照（源码走读与边界分层）

本节严格区分三类证据：**（1）源码对照**（已核对 Flower 本地源码与 SHA-256 指纹，**未运行 Flower 可执行程序**，绝不宣称跨引擎实测性能超越）、**（2）AR 内复现对照**、**（3）AR 本机实测**。

Flower 关键参考文件 SHA-256 前 16 位指纹（根 `F:/cpp project/flower/`）：
- `0c27223671832a16` `source/engine/renderer/pass/hzb_pass.cpp`、`0d1c3915c9d5fed9` `install/shader/hzb.glsl`
- `a6d17941fce34232` `source/engine/renderer/pass/staticmesh_pass.cpp`、`ede7692ec46ecbae` `install/shader/static_mesh.glsl`
- `8d101090ce4ce222` `source/engine/renderer/pass/directional_lit_shadow_pass.cpp`、`4963e735cdcb09cd` `install/shader/shadow_directionalLit.glsl`
- `711d372db76a1b12` `source/engine/renderer/pass/scene_depth_range_exclude_sky.cpp`、`7d152c5502956c15` `install/shader/sceneDepthRangeExcludeSky.glsl`
- `2bb02584e4a83f0b` `install/shader/gtao_evaluate.glsl`、`8a8f3ed483420777` `install/shader/gtao_temporal.glsl`

| 维度 | AR Engine（已实现与实测） | Flower（源码核对，未跨机实测） | UE 5.6（源码核对 `HZB.usf` / `NaniteHZBCull.ush`） | 差距与后续优先级 |
|---|---|---|---|---|
| **HZB 建链算法** | 全尺寸 `R32Float` 逐级精确整数区间归约 `[floor(i*S/D), ceil((i+1)*S/D))`（支持 1×N 退化与奇数边界）；Furthest 必建、Closest 按需；1080p 建链 `0.084–0.093 ms` | `hzb_pass.cpp` + `hzb.glsl` 逐级 8×8 同步产出 Closest+Furthest 双全尺寸链，支持奇数 3×3 扩展采样 | `HZB.usf` 起始半分辨率 + 单遍 4-Mip 共享内存归约（`MAX_MIP_BATCH_SIZE=4`），`RoundUpF16` 保守半精度舍入 | 后续可选做 AR 4-Mip LDS 合并建链以进一步压缩开放场景 `0.088 ms` 开销（中低优） |
| **遮挡剔除管线** | A（Frustum）/ B（Prepass）/ C（同帧 HZB）/ **D（Two-Pass 历史预测 + 本帧复检恢复）**，单次 GBuffer；可控走廊 1080p D 较 A 快 **-20.7% ~ -25.0%** | `staticmesh_pass.cpp` + `static_mesh.glsl` 仅实现 Mode C（全量 Prepass → HZB → GBuffer Cull），**无 Two-Pass 复检** | Nanite 两阶段光栅（Main + Post，Cluster/Instance 粒度，`bTwoPassOcclusion`）+ `InstanceCullingOcclusionQuery` | AR 已以实例粒度补齐 Two-Pass 闭环；未来大场景可演进至 Meshlet/Cluster 粒度 |
| **查询保守性** | 独立 `hzb_query_core.glsl`：检查 `clip.w <= 0`、近远裁面穿越、分轴选级、`rectGuardPixels`、`clamp(0, mipSize-1)`、全覆盖 `texelFetch`、严格 `<`；零误剔实测（0/921,600 差异像素） | `static_mesh.glsl:263-286` 未判 `clip.w <= 0`，按 `max(w,h)` 统一算边长，`texelFetch` 未夹紧至 `mipSize-1`（`UV==1` 存在越界读 0 风险），无 guard/bias | `NaniteHZBCull.ush` 显式区分 `bCrossesNearPlane`/`bCrossesFarPlane`，像素中心收紧 + `firstbithigh` 4×4/2×2 采样 | AR 在实例级保守边界上已完备且具备 CPU 64 位暴力参考回归 |
| **GTAO 空间** | T131.4/5 + AO-01～03：32/18/16 采样、XeGTAO/Flower 厚度对照、Compute Shared 16×16 Blur（`-52.5%`）、专用线性视深金字塔 | `gtao_evaluate.glsl` 直接采样 HZB 远链 + 固定 `slice/step` + 衰减厚度启发 | 独立 GTAO/SSAO 通道（半分辨率/全分辨率可选） | AO-04 半分辨率上采样留待需要时再做 |
| **Temporal GTAO** | TA-10：独立 `HistoryImagePool`、24 相位旋转/偏移、深度+速度拒绝、方差裁剪与自适应权重（Sponza 1080p `-37.6%` AO 耗时） | `gtao_temporal.glsl` 基于双线性邻域钳位 + 速度一致性混合（`blendWeight = 0.1`），深度/几何拒绝较简化 | 与 TSR/TAA 配合的多历史缓冲管理 | AR 已具备独立时域历史池与拒绝对照诊断 |
| **稳定四级 CSM** | E4b（T135–T138）：CPU 旋转不变包围球、Texel Snapping、4 层 `D32Sfloat` Array、逐级 GPU 视锥剔除、透明接收与跨级混合 | `shadow_directionalLit.glsl` GPU 计算 4 级 CascadeInfo + 逐级剔除 + 屏空间 `R8G8_UNORM` ShadowMask（含蓝噪声 PCF 与 Contact Shadow） | 完整 CSM + Virtual Shadow Maps (VSM) | AR 缺 GPU 自适应范围收紧（SDSM，归 T145）与 Contact Shadow |
| **SDSM 自适应阴影** | **待开发（T145 预研完成，见 §9）** | `sceneDepthRangeExcludeSky.glsl`（3×3 块 + `subgroupMin/Max` + 原子归约）→ `CASCADE_PREPARE_PASS` 按有效范围收紧 split | 可选 Depth Bounds / VSM 按需页分配 | 下一阶段重点演进项（T145） |
| **现代绑定与验证** | Vulkan 1.4 Descriptor Heap 主路径 + 1.3 Set 对照、`RenderGraph` 自动屏障、Sync Validation 与 80/80 反射契约 | Vulkan 1.3 Descriptor Set + Push Descriptor + 手工 `RHIPipelineBarrier` | RDG + RHI 抽象多后端 | AR 的图级自动同步与 Heap/Set 双后端回归体系更利于长期扩展 |

## 9. T145 SDSM 技术预研与接口依赖分析

> 完整实施技术方案、OpenSpec 契约与分切片验收已独立至 [T145 自适应级联阴影技术方案](T145自适应级联阴影技术方案.md) 与 [sdsm-adaptive-csm](../../openspec/changes/sdsm-adaptive-csm/proposal.md)，以下保留 T144 阶段完成的前置耦合分析记录。

参照 Flower（`sceneDepthRangeExcludeSky.glsl` + `shadow_directionalLit.glsl`）与 Lauritzen SIGGRAPH 2010 SDSM 讲义，审计 AR Engine 当前阴影管线（[DirectionalShadow.cpp](../../engine/render/src/DirectionalShadow.cpp)、[ShadowPass.cpp](../../engine/render/src/passes/lighting/ShadowPass.cpp)、[RenderPipeline.cpp](../../engine/render/src/RenderPipeline.cpp)、[PreparedView.cpp](../../engine/render/src/frame/PreparedView.cpp)），列出接入 SDSM 前必须解决的 **4 个真实耦合点与接口依赖**：

1. **深度依赖顺序翻转（核心耦合）**：
   - 当前 [RenderPipeline.cpp](../../engine/render/src/RenderPipeline.cpp) 中 `ShadowPass` 可以先于或独立于 `GBufferPass` 构建（仅依赖 CPU `PreparedView::shadowCascades`）；
   - SDSM 需要先读取**本帧最终主深度**（`GBufferPass` 产出，或完整 Prepass 深度）执行 `SceneDepthRangePass`（排除天空 `deviceZ == 0.0`、`NaN`/非法值，统计有效 `[minDeviceZ, maxDeviceZ, validPixelCount]`），随后由 GPU `CascadePreparePass` 写出 416 B `ShadowCascadeGpu` 缓冲，再驱动逐级 `GpuCullPass` → `ShadowPass` → `DeferredLightingPass` / `TransparentForwardPass`。
   - **架构影响**：当 `ShadowSplitMode::Fixed` 时保持既有顺序零新增同步；当 `ShadowSplitMode::SdsmMinMax` 时，`RenderPipeline` 需将 Shadow 分支移至主深度产生之后、`DeferredLightingPass` 之前，并保持 `RenderGraph` 自动推导 `DepthAttachmentWrite → ComputeRead → ComputeWrite(ShadowCascadeGpu) → ComputeRead(ShadowCull) / VertexRead(ShadowPass) / FragmentRead(Lighting)` 依赖。
2. **`ShadowPass` 与 `GpuCullPass` 从 CPU `FrameGpu` 切换为 GPU 生成级联矩阵**：
   - 目前 `ShadowPass` 与 `GpuCullPass` 读取的是 CPU 预填的每级 `FrameGpu`（内含 `viewProj` 与 6 条裁剪面）；
   - 接入 SDSM 后，新增 `ShadowCascadePrepPass`（Compute 32 线程，按有效线性 `[near, far]` + 滞回收缩限速 + 旋转不变包围球 + Texel Snapping，严禁 CPU 等待当帧回读），在 GPU 上直接写出每级光源 `FrameGpu`（或共享 `SdsmCascadeFrameGpu`）与最终 `ShadowCascadeGpu`，让 `GpuCullPass`、`ShadowPass`、`DeferredLightingPass`、`TransparentForwardPass`、`OitPasses` 全部消费同一份 GPU 级联缓冲，避免 CPU/GPU 矩阵版本分裂。
   - **安全复用**：`DirectionalShadow.cpp` 保留作为固定 CSM 与 SDSM 数学的 CPU 真值参考，冻结视锥（`freezeCamera`）模式下直接锁定 `ShadowCascadeGpu` 与视深范围。
3. **透明接收面与空帧/全天空退化保护**：
   - 透明物体不写入主深度；若只统计不透明深度，前景或远景透明物体可能超出收紧后的阴影范围。首版必须记录透明物体包围盒在主相机下的保守视深区间 `[transMinZ, transMaxZ]` 并经 Push Constants 传入 `CascadePreparePass` 与不透明深度范围求并集（空帧/全天空 `validCount == 0` 或范围退化时直接回退至固定 `DirectionalShadowSettings::maxDistance`）。
   - **稳定性**：范围扩大立即生效，范围收缩加时间滞回与最大收缩速率限制（存入独立轻量 16 B 历史缓冲或交由 `OcclusionHistoryStore` 同类视图历史域管理，切镜/Resize 立即重置），防止视野边缘物体进出导致阴影泳动。
4. **离屏 Caster 保护**：
   - 深度范围仅用于收紧**接收面**的沿相机视深分割 `[near, far]`，阴影相机的 Z-Near 仍必须沿用场景包围盒/光源方向回退扩展（类似 Flower 跳过前/后裁剪面 `for (int i = 0; i < 4; ++i)`），绝不能用屏幕内可见深度裁掉屏幕外投射阴影的物体。

