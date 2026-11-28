# E1a HDR 环境、IBL 与 PBR 材质

修订 1，2026-11-26，architect 推荐设计。依赖 F0 请求取消、E2 观察视口和[公共架构与诊断](架构接口与诊断.md)。沿用 GLSL/SPIR-V、VMA、fastgltf、stb、GLM、Set/Heap 与主视图 Reverse-Z。

## 现状与目标边界

当前 render/EnvironmentLighting 与 runtime::replaceEnvironment 提供程序化 Constant/Directional 环境。render/StaticSceneDrawData 有 position/uv/normal、baseColor/metallic/roughness。本批增加 HDR 文件输入、可检查的环境烘焙以及法线、自发光、AO 与切线。现有材质缺省值保持原展示室可复现，alpha 的分类与光源扩展在 [E1b](E1b透明与多光源.md) 定义。

## 代码目录与模式

| 候选文件或已有入口 | 职责 |
| --- | --- |
| assets/include/assets/EnvironmentAsset.h、src/EnvironmentAsset.cpp | DecodedEnvironment{width,height,pixels,contentIdentity}，stbi_loadf 解码为线性浮点 RGB；预算与数值校验 |
| assets 的 glTF 材质解析及 StaticAssetCache | 提取 tangent、normalTexture、emissive、occlusion、doubleSided 和 UV 参数；按内容与用途缓存，CPU 图像可共享 |
| render/EnvironmentLighting.cpp 或拆 EnvironmentBake.cpp | 确定性 CPU 烘焙纯函数，输出 RHI 可上传的 cube/mip 数据与烘焙身份；批次可检查取消 |
| render/StaticSceneDrawData.h/.cpp | 扩展 PackedStaticVertex 的 tangent vec4、GPU 材质打包，记录所有字段的偏移和 shader 对应声明 |
| runtime 私有 EnvironmentRequest/ScenePublish | 请求→结果→验证代数→主线程上传→发布；复用已有 replaceEnvironment 的回滚入口 |
| rhi/资源与管线私有文件 | 上传环境和额外贴图，写采样描述符、GBuffer emissive/AO 输入与 GPU 材质。按帧完成保活旧引用 |
| editor/SkyPanel、MaterialInspector | 显式 UI 控件生成环境请求或参数值，显示 loading/applied/error 和实际版本 |

解码与烘焙采用纯数据变换，替换采用事务式发布；只有当前成功候选成为 active。缓存 key 包含源内容、解码用途、烘焙参数/算法版本。场景与材质记录资产引用，runtime 解析，render 不拿解码器或 EnTT。

## 推荐接口与状态

```cpp
// assets 与 render 各自持有 CPU 数据，示意签名
expected<DecodedEnvironment, core::Error> decodeHdr(
    const filesystem::path& source, const DecodeLimits& limits);
expected<BakedEnvironment, core::Error> bakeEnvironment(
    const DecodedEnvironment&, const BakeSettings&, core::CancelToken);
// runtime 的应用入口，资源与参数分开校验
expected<RequestId, core::Error> requestEnvironment(const EnvironmentRequest&);
EnvironmentStatus environmentStatus() const; // 拥有值，含请求、场景代数、状态
```

提交失败、解码失败、烘焙失败、上传失败和发布失败均返回可区分原因。BakedEnvironment 拥有完整数据，包含源 identity、方向约定、面尺寸、各 mip 尺寸和字节跨度；RHI 同步消费或持有至上传完成。request 返回成功仅表示接收请求，UI 用 status 显示实际生效。关闭或切场景后晚到结果按 requestId/generation 丢弃并释放 CPU 内存。

推荐首先 CPU 确定性烘焙，沿用现有任务池和上传接口，便于与公式测试对照。输出至少含 diffuse irradiance、预过滤 specular cube/mips 与 BRDF LUT（可共享固定 LUT）。高分辨率烘焙成本按测量控制，后续 GPU 烘焙可复用同一输出语义。面朝向、立方图接缝、roughness→LOD 和积分归一化写进对应 OpenSpec，不能仅用“看起来有反射”验收。

## 材质与 GPU 数据

解码前检查文件头可识别的尺寸和通道，对 width×height×channels×sizeof(float) 做溢出与预算检查；解码后再次核对实际返回值、有限像素与字节数。CPU 解码队列限制并行峰值内存，分辨率超过当前烘焙预算时明确拒绝或采用在 UI 可见的降采样设置。取消标志在解码器不支持中途停止时只能在调用前后生效，关闭需等待该受控调用返回；按最大输入测量等待时间。

| 输入 | 采样解释与缺省 | 所有权 |
| --- | --- | --- |
| BaseColor、Emissive | sRGB 纹理采样转线性；无贴图用 factor，emissive 缺省黑 | 材质 |
| MetallicRoughness、Normal、AO | 线性采样；MR 使用 B/G，AO 用 R；normal 解码后按强度处理并归一化 | 材质 |
| tangent vec4 | xyz 方向，w 决定副切线手性；局部切线与法线变换后正交化，镜像实例考虑手性 | 网格顶点 |
| visible、castShadows | 稳定 ID 关联的实例标志 | MeshRenderer / 实例 |
| doubleSided、alphaMode/cutoff | 控制表面/管线语义；双面背面法线处理与裁剪规则同步 | 材质 |

glTF 已有 tangent 则验证并使用，缺 tangent 且需要 normal map 时候选采用 MikkTSpace。若失败，明确拒绝该材质法线贴图或返回导入错误；最终策略在用例中固定。切线生成若要求按面角拆顶点，重新构造索引并重算容量，不能只给原顶点数组塞方向。UV 变换与法线切线空间一并验收，输入扩展必须列支持子集和未知必需扩展的拒绝行为。[glTF 2.0](https://registry.khronos.org/glTF/specs/2.0/glTF-2.0.html)

C++/GLSL 的 Vertex/Material 定义各有固定 stride 与成员 offset 的 static_assert/反射或读回验证，不能直接 memcpy CPU 业务类。新增纹理先规划 Set/Heap 场景容量，按 map 用途创建 sRGB/UNORM 视图，重复用途共享底层像素的策略要与现有 Image 保护规则一致。

建议增加每帧槽的 emissive/AO 附件或等价布局，render 的 PresentationSpec 统一声明格式、清屏、输出和解码。具体选择候选 RGBA16F 用 RGB 存线性 emissive、A 存 AO，启动查格式支持并以算出的显存增量定稿。AO 影响间接漫反射，直接光和自发光独立处理；不在多个阶段重复乘 AO。旧 GBuffer 探针同步扩展。

## GPU 布局与参数更新

建议 MaterialGpu 的起始布局为 8 个 16B 字段组，stride=128B，分别在 offset 0/16/32/48/64/80/96/112 放 baseColorFactor、emissiveFactorAndNormalScale、metallicRoughnessAoCutoff、uvScaleOffset、纹理索引组 0、纹理索引组 1、flags 与保留字段。flags 和索引使用 uint32，float 与整数不作隐式重解释。保留字段仅用于明确 16B 布局，写零。PackedStaticVertex 候选 position3+uv2+normal3+tangent4 共 48B，逐成员和 Shader vertex attribute location 核对。法线/反面/实例变换规则须在数值探针验证后冻结。

以上是布局推荐，需与当前 SSBO 索引及 Set/Heap 映射表同批定稿。每种实际读取的贴图写出 Shader stage、set/binding 或 Heap 映射、数组容量和默认纹理。新增实例标志进入 InstanceGpu，保持主视图和光视图按各自规则读同一版本。若 assets 使用多个 UV 集或不同 map 变换，当前单一 uvScaleOffset 只支持明确的共同 UV 子集；超出范围应拒绝或先扩布局，不能静默采样错误坐标。

环境和材质两种替换分别有请求状态。Sky 参数建议先提供强度和旋转的帧边界 setter，复用 active 环境；贴图更换走 requestEnvironment。材质参数编辑使用带 objectId/materialId 和 sceneGeneration 的 runtime 操作。共享材质的编辑在 UI 显示影响的实例数；仅修改一个实例时使用显式覆写或复制材质，再发布新索引。多字段失败时保持旧材质版本。

## Skybox 与帧同步

```mermaid
sequenceDiagram
    participant UI as Sky Inspector
    participant RT as runtime
    participant W as worker
    participant VK as RHI
    UI->>RT: requestEnvironment
    RT->>W: 解码与烘焙，token + identity
    W-->>RT: 拥有完整候选数据
    RT->>RT: 核对请求代数与预算
    RT->>VK: 准备上传与描述符候选
    VK-->>RT: ready
    RT->>VK: 帧边界发布
    VK->>VK: 等旧版本最后使用后退役
```

Skybox 在不透明光照后、透明前写 HDR，只覆盖主深度为空的背景，使用对应 Reverse-Z 规则。相机旋转影响采样方向，平移不改变无限远天空。环境贴图、light rotation 与 IBL 用同一世界方向约定；曝光统一在最终显示应用。Graph 声明 HDR 的加载写与环境采样，深度读取按真实访问声明。

发布新环境后，当前帧只能同时看到同一版本的天空和 IBL。旧描述符与图像在最后引用帧完成后重置/释放。预算包含解码 float 图、烘焙 cube/mips、候选上传与旧环境；超预算保留 active 并提示实际请求大小。

## 验收、观测与实施顺序

先验证资产解析与纯 CPU 烘焙，再做 GPU 材质探针和 Skybox，最后接异步 UI、取消和保存重开。候选测试 assets-hdr-and-pbr-material、render-environment-bake、sample-skybox-and-pbr-parity 在阶段 proposal 固定。

- 常量 HDR 经 diffuse 积分回到预期常量；六方向颜色夹具检查轴与接缝；粗糙度 mip 的能量与模糊趋势用数值对照。
- 固定平面法线贴图、AO 与 emissive 探针；旋转/负缩放实例、切线生成及共享材质的独立投影标志。
- Set/Heap GBuffer/HDR/最终图同容差对照。关闭新功能的旧默认场景按原基准复核。
- 加载过程中切场景、连续请求两张环境、上传失败、无效 HDR 尺寸/NaN/无权限；旧环境继续显示，关闭后无晚到回调。
- Tracy 记录 Hdr.Decode、Environment.Bake、Environment.Publish；GPU 扩展 Skybox/Lighting 区间。报告烘焙总时长、主线程发布峰值、显存峰值和关闭新材质输入时的基线差值。

## 取舍

推荐先确定性 CPU IBL 和受控分辨率，再按等待时间决定 GPU 化。新增 GBuffer 附件带来带宽成本，选择独立 attachment 与重新打包 Material 需在本批用实际格式与探针测量后定稿。MikkTSpace 只为缺切线且实际用法线贴图的资产引入。
