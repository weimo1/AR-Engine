# E1b Alpha Mask、透明与多光源

修订 1，2026-11-26，architect 推荐设计。基础颜色、材质、帧样本和错误沿用 [E1a](E1a环境与材质.md) 与[公共架构](架构接口与诊断.md)。本批使用单图形队列与已有主视图，Point/Spot 首版提供有界数量的非阴影直接光。

## 代码架构

| 候选位置 | 类型/数据与职责 |
| --- | --- |
| scene/StaticScene.h 及序列化私有实现 | 按稳定 ID 增加 PointLight/SpotLight 组件，局部姿态、颜色、intensity、range、锥角；scene 持权威值 |
| runtime 场景提取 | 产生拥有值的 LightSnapshot{sceneGeneration,revision,lights}，把层级世界变换求成光位置与方向 |
| render/LightData.h/.cpp | 规范单位、衰减、光源类型，打包 GPULight；frame light count 与 capacity 分开校验 |
| render/DrawClassification.cpp（候选） | 用 alphaMode/doubleSided 等分不透明、Mask、Blend 绘制列表；每视图透明排序 |
| rhi/私有资源 | 分帧 light SSBO/UBO 与描述符、Mask/Blend 管线、间接或直接命令消费；Vulkan 编码保持薄边界 |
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
    S["Opaque + Mask Shadow"] --> G["Opaque + Mask GBuffer"]
    G --> L["Deferred Lighting"]
    L --> SKY["Skybox"]
    SKY --> T["Forward Blend"]
    T --> P["HDR 后处理与 Display"]
    C["每视图 Blend 排序"] --> T
    LIGHT["同版 LightSnapshot + 材质/IBL"] --> L
    LIGHT --> T
```

Mask 的 base alpha = factor×texture alpha，按同一 cutoff 在 GBuffer 与 Shadow discard。透明表面首版不生成方向光透明投影，仍可接收不透明/Mask 阴影；具体支持在 UI 和场景校验明确。

Blend 在每视图以相机空间深度从远到近排序，相同键用 objectId 确定顺序。推荐首版按 primitive/实例中心排序，接受交叉三角形排序的适用限制，夹具避免把无序交叉玻璃当真值。透明保持主深度 Reverse-Z 比较并关闭深度写；可读写 HDR color，Graph 分别声明深度只读和颜色附件加载读/写。透明 shader 可用深度硬件测试，是否同时采样主深度由实际用途决定，禁止把采样与 attachment 状态混淆。

候选统一用预乘 alpha 的线性 HDR 输出，颜色混合 ONE / ONE_MINUS_SRC_ALPHA。纹理取样与表面计算先完成，再乘 alpha 一次；shader 和 blend state 成对验证。透射/折射独立需求，首批 Blend 夹具按有色透明表面与已知 alpha 验收。

## 分类、GPU 与局部编辑

主相机和光视图分别取有效对象。visible 与 castShadows 按已定实例语义提取；Mask shader 需要材质与 alpha 贴图，阴影绑定声明也包含这些真实访问。双面对象按 pipeline/cullMode 分组，反面法线与镜像实例在照明路径一致。

CPU 路径可先使用有序透明列表，GPU Driven 继续处理不透明/Mask；两种绑定共享同一排序输入。自动化对照须记录实际各类 draw 数，零 Blend 时跳过透明 Pass。模式和分组限制写进 proposal，不能声称首批已实现 GPU 透明排序。

光源数据按帧槽上传，在槽完成后写入并按内存类型 flush；GPU lights 与 lightCount 同版发布。UI 连续调节 light，更新记录只作用于之后尚未录制的帧。E1 先支持有界参数写回；实例变换/材质整套编辑与撤销在 E3 复用同一版本发布边界。

## 安全、Profiler 与验收

- 输入拒绝 NaN、负强度、非法锥角、无穷范围和灯数超限；shader 对距离接近零、内外锥相等作有定义处理，避免除零和 NaN 扩散。
- alphaMode、双面、光源计数改变时准备有效候选再发布；缺资源和创建失败保留旧路径，旧贴图等在途引用完成后释放。
- Tracy 记 Draw.Classify、Transparent.Sort、Lights.Extract/Upload；GPU 记 Deferred/Transparent，导出灯数、透明数、CPU 排序时间与带宽。
- Alpha Mask 棋盘夹具在深度与阴影中开孔一致；两个同材质实例分别启用投影；Mask cutoff 边界有明确像素。
- 两层不相交半透明片用解析 alpha 验算，切相机改变远近次序，前景不透明物挡住透明。双面背视及零透明分支覆盖。
- Point/Spot 用轴上/锥边/范围内外数值夹具，确认前向/延迟相同表面计算一致。0、1、容量上限与超上限分别验收。
- Set/Heap 同一输入对照可见列表、HDR 探针与最终图，Debug Sync Validation。候选 ID sample-alpha-mask-and-transparent、sample-multi-light-parity 在实施 change 登记。

## 取舍与顺序

先 Mask 及其阴影，再共享 light packing 与两种光源，最后 Blend。推荐有界线性灯循环和 CPU 透明排序，换取可解释的首批真值与成本，付出灯数增长时的着色成本及交叉透明限制。实际光源容量、混合策略和排序粒度是本批须确认的具体选择。
