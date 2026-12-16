# E1b Alpha Mask、透明与多光源

修订 2，2026-12-11。对应 [T108～T112](../../TASK.md#后续顺序)，以下为待实施方案。基础颜色、材质、帧样本和错误沿用 [E1a](E1a环境与材质.md) 与[公共架构](架构接口与诊断.md)。本批使用单图形队列与已有主视图，Point/Spot 首版提供有界数量的非阴影直接光。

## 代码架构

| 候选位置 | 类型/数据与职责 |
| --- | --- |
| scene/StaticScene.h 及序列化私有实现 | 按稳定 ID 增加 PointLight/SpotLight 组件，局部姿态、颜色、intensity、range、锥角；scene 持权威值 |
| runtime 场景提取 | 产生拥有值的 LightSnapshot{sceneGeneration,revision,lights}，把层级世界变换求成光位置与方向 |
| render/LightData.h/.cpp | 规范单位、衰减、光源类型，打包 GPULight；frame light count 与 capacity 分开校验 |
| render/DrawClassification.cpp（候选） | 用 alphaMode/doubleSided 等分不透明、Mask、Blend 绘制列表；仅排序混合路径按视图排序 |
| rhi/私有资源 | 提供附件格式和独立混合能力查询、管线创建、命令录制与资源退役。透明算法选择归 render |
| shaders/common/lighting.glsl、surface.glsl（候选） | 前向和延迟共用表面解释、直接光与 IBL 计算 |
| editor 组件面板 | 显式位置/方向/范围/锥角控件，编辑后调用 runtime 校验入口 |

光源与材质字段用 tagged value/enum 处理有限类型；解码、分类、排序、打包分别用普通函数。以组合的 RenderFeatures 选择实际 Pass 和管线变体，避免每类灯建一个全局单例或每对象虚调用。

## 推荐接口与数据布局

```cpp
enum class LightKind { Point, Spot };
struct LocalLight {
    uint64_t objectId;
    LightKind kind;
    array<float, 3> worldPosition;
    array<float, 3> worldDirection;
    array<float, 3> color;
    float intensity, range, innerConeRadians, outerConeRadians;
};
// runtime 公开语义，实际组件 DTO 在 change 中固定
expected<void, core::Error> updateLight(uint64_t id, const LightSettings&);
expected<void, core::Error> setLightEnabled(uint64_t id, bool enabled);
```

Point 使用位置，Spot 同时使用归一化方向及 inner/outer 半角。候选 GPU 布局四个 16B 字段组 positionRange、directionCosOuter、colorIntensity、params（含 cosInner/type/启用等），总 stride=64B；具体整数编码、成员偏移与 GLSL 同批 static_assert + 数值读回验证。color/intensity 为线性非负有限值，range 正且有限，inner≤outer 且在定义的有效半角范围；0 光源只读零计数，不访问未绑定元素。

建议 Point/Spot 的 intensity 遵循 glTF 灯光约定并明确转换；方向光沿现有规范。原方向光场景不因默认单位改变亮度。加载与 UI 共用校验函数，超容量明确拒绝并保留原快照。首版线性遍历有限 lights，容量在 CPU 预算、Shader 和 Set/Heap 布局测试一致定义。Clustered/Tiled 在真实光源数造成瓶颈时另行设计。

## 图与混合规则

```mermaid
flowchart LR
    S["Opaque + Mask Shadow"] --> L["Deferred Lighting"]
    G["Opaque + Mask GBuffer"] --> L
    L --> SKY["HDR 场景色（含可选天空盒）"]
    SKY --> T{"可见 Blend 与视图模式"}
    T -->|无 Blend| P["ShaderLab / Bloom / Display"]
    T -->|排序| F["TransparentForward"] --> P
    T -->|加权| A["OitAccumulation"] --> R["OitComposite"] --> P
    SKY --> R
    G -->|只读深度| F
    G -->|只读深度| A
```

材质的 `AlphaMode`（Opaque、Mask、Blend）决定分类。视图的 `TransparencyMode`（SortedAlpha、WeightedBlendedOIT）仅决定如何绘制 Blend。每帧只构建选中的分支，更新 FrameBlackboard 中的 HDR 场景色版本。透明在可选天空盒之后、ShaderLab 与 Bloom 之前执行。两种路径共享表面参数、光源、IBL 和阴影采样，主深度均以只读附件参与 Reverse-Z 测试。

Mask 的 base alpha = factor×texture alpha，按同一 cutoff 在 GBuffer 与 Shadow discard。透明表面首版不生成方向光透明投影，仍可接收不透明/Mask 阴影；具体支持在 UI 和场景校验明确。

### B3 排序混合

默认方案增加一个前向 Raster Pass。Blend 在每视图以相机空间深度从远到近排序，相同键用 objectId 确定顺序。推荐首版按 primitive/实例中心排序，接受交叉三角形排序的适用限制，夹具避免把无序交叉玻璃当真值。透明保持主深度 Reverse-Z 比较并关闭深度写；可读写 HDR color，Graph 分别声明深度只读和颜色附件加载读/写。透明 shader 可用深度硬件测试，是否同时采样主深度由实际用途决定，禁止把采样与 attachment 状态混淆。

候选统一用预乘 alpha 的线性 HDR 输出，颜色混合 ONE / ONE_MINUS_SRC_ALPHA。纹理取样与表面计算先完成，再乘 alpha 一次；shader 和 blend state 成对验证。透射/折射独立需求，首批 Blend 夹具按有色透明表面与已知 alpha 验收。

### B4 加权混合顺序无关透明

采用 [Weighted Blended OIT](https://jcgt.org/published/0002/02/09/) 近似多层混合。Graph 管理两个与主视图匹配的瞬态附件，透明几何只绘制一遍。不要求结果与精确排序逐像素相同。

1. **累积 Pass**。使用线性 HDR 表面颜色 C、透明度 a 和正的有限权重 w。权重依据线性视距和透明度计算，核对 Reverse-Z 近远方向及高亮多层累积的数值范围。Accum（RGBA16F，清零）以 ONE / ONE 加法累积 `vec4(C * a, a) * w`。Revealage（R16F，清一）输出红通道 a，以 ZERO / ONE_MINUS_SRC_COLOR 得到各层剩余透过率的乘积。
2. **合成 Pass**。全屏读取上述两图，令 `opacity = 1 - revealage`，颜色为 `accum.rgb / max(accum.a, epsilon)`。输出预乘 opacity 的颜色和 opacity，加载已有 HDR 附件并按 ONE / ONE_MINUS_SRC_ALPHA 混合。空像素保留背景，避免同时采样和写入同一 HDR 子资源。

启用前确认设备已开启 `independentBlend`，两种格式都支持所需的颜色附件、混合及采样用途。能力不足时禁用 OIT 选项并显示原因，显式请求返回错误、保留原模式。不得静默把排序路径计作 OIT。零可见 Blend 时跳过排序、两个 OIT 附件和所有透明 Pass。

### B5 编辑器与对照

Inspector 编辑材质模式、基础透明度及 Mask 阈值，沿用撤销、重做与场景保存。Render Settings 切换当前视图算法，在帧边界生效，保持相机、选区和材质不变，不写入材质历史。资源准备失败保留原模式，已提交帧引用的资源按完成点退役。

## 分类、GPU 与局部编辑

主相机和光视图分别取有效对象。visible 与 castShadows 按已定实例语义提取；Mask shader 需要材质与 alpha 贴图，阴影绑定声明也包含这些真实访问。双面对象按 pipeline/cullMode 分组，反面法线与镜像实例在照明路径一致。

CPU 路径可先使用有序透明列表，GPU Driven 继续处理不透明/Mask；Set 和 Heap 共享绘制分类，OIT 跳过透明排序。自动化对照须记录实际各类 draw 数，零 Blend 时跳过透明 Pass。模式和分组限制写进 proposal，不能声称首批已实现 GPU 透明排序。

光源数据按帧槽上传，在槽完成后写入并按内存类型 flush；GPU lights 与 lightCount 同版发布。UI 连续调节 light，更新记录只作用于之后尚未录制的帧。E1 先支持有界参数写回；实例变换/材质整套编辑与撤销在 E3 复用同一版本发布边界。

## 安全、Profiler 与验收

- 输入拒绝 NaN、负强度、非法锥角、无穷范围和灯数超限；shader 对距离接近零、内外锥相等作有定义处理，避免除零和 NaN 扩散。
- alphaMode、双面、光源计数改变时准备有效候选再发布；缺资源和创建失败保留旧路径，旧贴图等在途引用完成后释放。
- Tracy 记 Draw.Classify、Transparent.Sort、Lights.Extract/Upload；GPU 记 Deferred/Transparent，导出灯数、透明数、CPU 排序时间与带宽。
- Alpha Mask 棋盘夹具在深度与阴影中开孔一致；两个同材质实例分别启用投影；Mask cutoff 边界有明确像素。
- 两层不相交半透明片用解析 alpha 验算，切相机改变远近次序，前景不透明物挡住透明。双面背视及零透明分支覆盖。
- OIT 用单层已知颜色、透明度为零、交叉双色面及多层高亮输入。固定相机后反转透明绘制顺序，按浮点容差对照 HDR，检查无非有限值、背景不变、深度不改写。用高不透明度叠层记录近似误差。
- 反复切换两种算法并调整窗口大小，检查材质和选区不变、旧帧安全释放。固定输入采样 CPU 排序与 GPU 各 Pass 时间，分别列出附件理论容量和实际可测的资源占用，截图与计时分开。
- Point/Spot 用轴上/锥边/范围内外数值夹具，确认前向/延迟相同表面计算一致。0、1、容量上限与超上限分别验收。
- Set/Heap 同一输入对照可见列表、HDR 探针与最终图，Debug Sync Validation。候选 ID sample-alpha-mask-and-transparent、sample-multi-light-parity 在实施 change 登记。

## 范围边界

首版采用有界光源循环，保留 CPU 排序作为对照。光源容量、OIT 权重与误差容限在各自实施方案中依据测试场景确定。逐像素链表（PPLL）、深度剥离、物理透射与折射留作后续研究。
