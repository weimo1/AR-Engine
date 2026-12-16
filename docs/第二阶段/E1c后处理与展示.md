# E1c 后处理与 FeatureTest 展示

修订 2，2026-12-05，已按 R4 自治 Pass 与动态 `RenderGraph` 架构同步归属（不再扩建旧 `PresentationGraph` 或 RHI 私有效果资源）。依赖 [E1a](E1a环境与材质.md)、[E1b](E1b透明与多光源.md) 的线性 HDR 和材质，观测与退出沿用[公共架构](架构接口与诊断.md)。

## 当前进度（截至 `322ff7f`）

- **已完成**：`render::PostProcessSettings` / `ToneMapMode`（ACES / AgX / Reinhard / Khronos PBR Neutral）、自治 `BloomPass`（`engine/render/src/passes/postprocess/BloomPass.cpp` + `shaders/postprocess/render_bloom.frag`，13-tap Karis 降采样 + 3×3 Tent 加法上采样）、`FxaaPass`（`engine/render/src/passes/postprocess/FxaaPass.cpp` + `shaders/postprocess/render_fxaa.frag`，位于 `DisplayPass` 后、`OverlayPass` 前）、`RenderPipeline` 编排、`RuntimeSession::setPostProcess` 与编辑器 Render Settings 面板实时调参（Set 1.3 / Heap 1.4 逐像素等价）。
- **尚未完成**：GTAO 屏幕空间环境光遮蔽、后处理设置随场景持久化、Bloom/FXAA 专项数值边界夹具与 `FeatureTest` 综合展示场景。

## 代码与公开设置

| 实际 / 候选位置 | 职责 | 状态 |
| --- | --- | --- |
| `engine/render/include/render/View.h` | `ToneMapMode`、`PostProcessSettings` 与参数校验（`isValidPostProcessSettings`） | 已落地（待补 GTAO 字段） |
| `engine/render/src/passes/postprocess/BloomPass.cpp`、`FxaaPass.cpp`、`DisplayPass.cpp` | 自治效果 Pass，直接经 `render::RenderGraph` 声明瞬态资源、子资源 per-mip 读写与窄录制上下文，零修改 `ar_rhi` | 已落地 |
| `engine/render/src/passes/lighting/GtaoPass.cpp`（候选） | 空间 GTAO + 深度/法线保边滤波，输出 AO 供 `DeferredLightingPass` 间接光消费 | 尚未开始 |
| `engine/render/src/RenderPipeline.cpp` | 拼合 `GBuffer → (GTAO) → Lighting → Skybox → (Transparent) → (Bloom) → Display/ToneMap → (FXAA) → Overlay` | Bloom/ToneMap/FXAA 已落地 |
| `shaders/postprocess/render_bloom.frag`、`render_fxaa.frag`、`render_display.frag`、`render_gtao.frag`（候选） | 独立具名产品 Shader，与 `shaders/shared/PushConstants.h` 共享 Push DTO，Set/Heap 复用同一 SPIR-V | Bloom/FXAA/Display 已落地 |
| `engine/runtime`、`editor/EditorShell.cpp` | `RuntimeSession::setPostProcess`、Render Settings 实时控件及后续 `scene.json` 持久化 | 实时控制已落地，持久化待补 |
| `editor/content/feature_test`（候选） | 综合效果展示夹具，原 `showroom` 独立保留作为回归基线 | 尚未开始 |

```cpp
// 候选 render 设置 DTO，runtime 负责保存和发布
struct PostProcessSettings {
    bool bloomEnabled, aoEnabled, fxaaEnabled;
    float bloomThreshold, bloomIntensity;
    float aoRadiusMeters, aoStrength;
    ToneMapMode toneMap;
};
expected<ValidatedPostProcess, core::Error> validatePostProcess(
    const PostProcessSettings&, Extent2D);
expected<void, core::Error> setPostProcess(const PostProcessSettings&);
```

具体默认值在截图真值固定前决定。开关和频繁参数走 GPU 数据，只有实际算法维度走有限 Shader 变体。输入、曝光、tone map 设置与面板显示按版本一致。后处理不把 scene ECS 或 UI 对象传入 RHI。

## Graph 与资源安全

当前 PresentationGraph 的固定 image/pass 数组必须按消费者扩展。推荐用小型资源描述表和带 mip/layer/aspect 的用途记录，在现有 render::RenderGraph 算法上复用依赖校验；rhi 只接收可执行资源标识和屏障值。先支持一个主视口及已知效果；E4 CSM 可复用相同范围表达。

任何读取需有本轮写入或明确的有效导入状态。按每子资源追踪状态，读一个 mip 不能把整张图标成已初始化。Bloom 分别使用源和目标 mip，写后读插入相应依赖，同一级的读写若算法不安全则使用 ping-pong。帧槽资源在完成条件后复用。Format features、尺寸×像素字节、mip 链总内存检查有界溢出，VMA 分配失败保留旧资源或明确拒绝开启效果。

推荐首版持久按帧槽分配、关闭时跳过计算，内存随配置重建/关闭收敛； transient aliasing 只有显存实测要求时再做。工作台 Resize 复用 E2a 资源代数，关闭某效果不释放仍被在途帧采样的图像。

## 算法口径和调试输出

1. **GTAO。** 从本帧法线与 Reverse-Z 深度重建视空间位置，按米解释 radius，先得到原始 AO，再作深度/法线保边滤波。背景深度无有效表面时 AO=1。AO 在 Lighting 的间接分量应用，材质 AO 和屏幕 AO 的组合规则固定为一处。首版候选 spatial-only GTAO，不读取历史帧；相机快速移动的噪声与稳定性须实测。
2. **Bloom。** 在曝光/显示语义明确的线性 HDR 上提取高亮，候选使用 scene-linear threshold，逐级 downsample 和 upsample，相加后进入 tone map。mip 数 clamp 到 extent 可支持范围，1×1 或奇数尺寸都有定义。建议保留原 HDR，写独立 composite 目标以便调试对照。
3. **Tone map 与 FXAA。** Bloom 后统一曝光和选定 tone map，FXAA 在明确定义的 LDR 亮度/颜色空间处理，最终输出由目标 attachment 完成一次正确编码。方案候选使用线性 UNORM 中间纹理、shader 显式计算 gamma 亮度作边缘判断；实际 FXAA 实现及纹理编码在数值实验后固定。Overlay 在 FXAA 后画，避免 UI 文本被后处理。
4. **DebugView。** 法线/深度/AO/Bloom 调试视图只经过对应的可视化映射，独立于最终画面美术参数。读取当前可用资源，关闭 AO/Bloom 时相关预览显示不可用。保留最终输出和中间结果的抽样探针。

图形全屏与 compute 的取舍按格式能力和已有代码决定，E1c 首批保持单图形队列；算法名称、pass 命名和 GPU 时间戳必须对齐，让面板曲线能定位到真实工作量。

## 场景与验收真值

FeatureTest 用已固定许可与内容身份的资产，分区域放材质球、法线木箱、镂空网、透明片、发光柱与方向光。保存基准机位和每效果的开/关预设。每个数值断言使用自己的小夹具，综合场景用来观察交互和完整画面。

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
