# E1a 技术方案：HDR 环境、确定性 IBL、Reverse-Z 天空盒与完整 PBR 材质

日期：2026-11-26  
基线提交：`399dea7`（E2 离屏视口与停靠式编辑器工作台，Debug / RelWithDebInfo 双配置 119/119 零警告）  
规范依据：[第二阶段架构与开发计划](../../../docs/第二阶段架构与开发计划.md)、[架构接口与诊断](../../../docs/第二阶段/架构接口与诊断.md)、[E1a 环境与材质](../../../docs/第二阶段/E1a环境与材质.md)、[数学坐标与颜色规范](../../../docs/standards/数学坐标与颜色规范.md)、[类型与生命周期规范](../../../docs/standards/C++类型接口与资源生命周期规范.md)。

---

## 1. 模块边界、依赖方向与 E2 复核收口

本批严格维持既有单向依赖：`ar_core ← ar_rhi ← ar_render`、`ar_render → ar_assets`、`ar_scene` 不链接 `ar_assets`、`ar_runtime` 组合各层，ImGui 仅私有链接于应用层 `ar_engine`。

```mermaid
flowchart TD
    APP["ar_engine / examples/triangle/editor (ImGui 私有)"] --> RT["ar_runtime (RuntimeSession, StaticSceneSession, EnvironmentCoordinator)"]
    APP --> R["ar_render (值类型 / PresentationSpec / EnvironmentLighting)"]
    RT --> SC["ar_scene (EnTT 层级私有)"]
    RT --> AS["ar_assets (StaticAssetCache, EnvironmentAsset, TangentSpace)"]
    RT --> PL["ar_platform"]
    RT --> R
    RT --> CORE["ar_core (Error, Diagnostics, JobSystem, Profile)"]
    R --> AS
    R --> VK["ar_rhi (DeviceResources, ViewportResources, Presentation, Set/Heap)"]
    VK --> CORE
```

### 1.1 E2 提交后三项架构复核收口（Slice E1a-0）

| 复核发现 | 根因 | E1a-0 解决方案 | 验证方式 |
| --- | --- | --- | --- |
| `sceneOutline() const noexcept` 延迟构建可能抛 `std::bad_alloc` | `StaticSceneSession::sceneOutline()` 首次读取时分配 `vector`/`string` | 新增私有 `State::rebuildOutline()`，仅在真正影响概要内容的发布点（`open()`、`setNodeParent()`、`setNodeVisibility()`）递增值键 `outlineRevision` 并重建快照；`setNodeTransform()` 与 `updateNodeMaterial()` 仅递增场景 `revision` 而不使概要和 Hierarchy 树索引失效；`sceneOutline() const noexcept` 仅返回 `const SceneOutline&`，零分配 | `editor-layout-and-selection` 验证发布后即构建、稳态与连续材质/变换编辑期间 `buildCount` 均不变 |
| `Hierarchy` 面板逐帧重建树索引 | `EditorShell::Impl::drawHierarchyPanel` 每帧新建两张 `unordered_map` 并扫描全节点 | 在 `EditorShell::Impl` 缓存 `CachedHierarchyTree{sceneGeneration, revision, roots, childrenByNodeIndex, safeLabels}` 与可复用遍历栈，仅版本键变化时重建；同步在 `buildFontAtlas()` 中 `maxExtent >= 512` 时直接设 `TexMaxWidth/Height = maxExtent` | `editor-layout-and-selection` 验证稳态帧树重建计数为 1，切换 revision/generation 后精确递增 |
| `ViewportResources` 借用 `StaticSceneDraw` 分配/销毁通用附件 | `createAttachment` / `destroyAttachment` 定义在 `StaticSceneDraw` 上 | 将 `Attachment` 结构体与 `createAttachment` / `destroyAttachment` 下沉至 `DeviceResources`；`ViewportResources`、`Presentation`（阴影图）、`StaticSceneDraw`（环境贴图）统一调用 `DeviceResources`；`ViewportResources.h` 移除对 `StaticSceneDraw.h` 的直接依赖 | `public-headers`、全量编译及 `sample-offscreen-viewport-parity` 回归 |

---

## 2. 受控 Radiance HDR 解码（`ar_assets`）

### 2.1 文件组织与 STB 单编译单元收口

为避免 `StaticAssetCache.cpp` 与新增 `EnvironmentAsset.cpp` 重复定义 `STB_IMAGE_IMPLEMENTATION`，抽离 `engine/assets/src/StbImage.cpp`：

```cpp
#define STBI_ONLY_PNG
#define STBI_ONLY_HDR
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>
```

其他 `.cpp` 仅包含 `<stb_image.h>` 声明。无需新增任何第三方依赖。

### 2.2 公开接口与安全校验契约（`assets/include/assets/EnvironmentAsset.h`）

```cpp
namespace ar::assets {

struct HdrDecodeLimits {
    std::size_t maxFileBytes = 64u * 1024u * 1024u;     // 64 MiB 输入文件上限
    std::uint32_t maxWidth = 8192u;
    std::uint32_t maxHeight = 4096u;
    std::size_t maxDecodedBytes = 128u * 1024u * 1024u; // width * height * 3 * sizeof(float)
    // 非零且源图超出该阈值时执行确定性盒式降采样并在 DecodedEnvironment 显式标记；
    // 为 0 时超出 maxWidth/maxHeight 直接拒绝。
    std::uint32_t downscaleMaxWidth = 0u;
    std::uint32_t downscaleMaxHeight = 0u;
    // 有限高亮上限（默认 FP16 最大有限值 65504.F，避免半精度打包产生 Inf）。
    float maxRadianceClamp = 65504.F;
};

struct DecodedEnvironment {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t sourceWidth = 0u;
    std::uint32_t sourceHeight = 0u;
    bool downscaled = false;
    std::vector<float> rgb;          // 紧密排列线性浮点 RGB，长度 = width * height * 3
    std::string contentIdentity;     // 源字节 SHA-256 十六进制串
    std::filesystem::path source;
};

[[nodiscard]] std::expected<DecodedEnvironment, core::Error>
decodeHdrFile(const std::filesystem::path& source, const HdrDecodeLimits& limits = {});

[[nodiscard]] std::expected<DecodedEnvironment, core::Error> decodeHdrMemory(
    std::span<const std::byte> bytes,
    const std::filesystem::path& sourceLabel = {},
    const HdrDecodeLimits& limits = {});

} // namespace ar::assets
```

### 2.3 解码前后校验流水线

1. **文件/缓冲上限**：检查 `is_regular_file`、非空、`bytes <= limits.maxFileBytes` 且 `bytes <= INT_MAX`（防 `stb` `int len` 截断）。
2. **头校验与溢出防护（解码前）**：
   - `stbi_is_hdr_from_memory(ptr, len) != 0`；非 Radiance HDR 头部直接拒绝。
   - `stbi_info_from_memory(ptr, len, &w, &h, &comp) != 0`；校验 `w > 0 && h > 0 && comp > 0`。
   - 检查 `w <= limits.maxWidth && h <= limits.maxHeight`（返回带请求尺寸与上限的错误）。
   - 用 `uint64_t` 检查 `w * h * 3 * sizeof(float)` 无溢出且 `<= limits.maxDecodedBytes`。
3. **像素解码与有限性校验（解码后）**：
   - `stbi_loadf_from_memory(ptr, len, &actualW, &actualH, &actualComp, 3)`，使用 `unique_ptr<float, decltype(&stbi_image_free)>` RAII 释放。
   - 核对 `actualW == w && actualH == h`。
   - 直接在 `stb` 解码缓冲上原地校验全部 `3 * w * h` 个 float：遇 `std::isnan`、`std::isinf` 或 `value < 0.F` 立即拒绝并报告具体错误像素数与来源路径（零额外 `vector` 分配）；`-0.0F` 归一化为 `+0.0F`；若 `maxRadianceClamp > 0.F` 且 `value > maxRadianceClamp`，夹持至 `maxRadianceClamp`。
4. **显式可控降采样与内存峰值口径**：
   - `maxDecodedBytes`（默认 128 MiB）约束**单张解码线性浮点 RGB 图像**的字节上限（`width * height * 3 * sizeof(float)`）。
   - 不降采样时，数据从 `stb` C 缓冲拷贝入 `std::vector<float>` 后立即释放 `stb` 缓冲，短时进程峰值约 `2 × decodedBytes`（另加源压缩字节）。
   - 若 `limits.downscaleMaxWidth > 0 && limits.downscaleMaxHeight > 0` 且 `(w > downscaleMaxWidth || h > downscaleMaxHeight)`，确定性面积平均盒式滤波**直接读取已校验的 `stb` 缓冲**写入较小目标（至少 `1×1`）后立即释放 `stb` 缓冲，避免整图二次拷贝（峰值约 `1 × decodedBytes + downscaledBytes`），并设置 `downscaled = true`、`sourceWidth = w`、`sourceHeight = h`，在 UI 状态栏可见。
5. **内容身份**：对原始输入字节计算 SHA-256 存入 `contentIdentity`（稳定、无平台差异）。
6. **Tracy 观测**：入口埋点 `AR_PROFILE_SCOPE_N("Hdr.Decode")`。

---

## 3. 确定性 CPU IBL 烘焙与世界方向约定（`ar_render`）

### 3.1 世界坐标、立方体面朝向与等距柱状投影

沿用项目右手 Y-up 世界坐标系（`+X` 右、`+Y` 上、`-Z` 朝前、`+Z` 朝向观察者）与既有 `EnvironmentLighting.cpp` 的 Vulkan 立方体 6 面映射：

| Face 索引 | Vulkan 面 | 像素归一化 `(u, v) ∈ [-1, 1]²` 对应世界方向 `normalize(...)` |
| --- | --- | --- |
| 0 | `+X` | `( 1, -v, -u)` |
| 1 | `-X` | `(-1, -v,  u)` |
| 2 | `+Y` | `( u,  1,  v)` |
| 3 | `-Y` | `( u, -1, -v)` |
| 4 | `+Z` | `( u, -v,  1)` |
| 5 | `-Z` | `(-u, -v, -1)` |

等距柱状纹理 `(u, v) ∈ [0, 1]²` 采样公式（单位方向 `d = (dx, dy, dz)`）：
- `phi = atan2(dz, dx) ∈ [-π, π]`，`u = phi / (2π) + 0.5`（水平 `u` 按周期 `width` 环绕双线性插值，消除 `u=0/1` 竖直缝隙）。
- `v = acos(clamp(dy, -1, 1)) / π`（`v=0` 为 `+Y` 天顶、`v=1` 为 `-Y` 天底；竖直夹持在 `[0, height-1]`）。
- 验证点：`+X → (0.5, 0.5)`、`+Z → (0.75, 0.5)`、`-Z → (0.25, 0.5)`、`+Y → (*, 0)`、`-Y → (*, 1)`。

### 3.2 烘焙配置、积分归一化与取消点

```cpp
namespace ar::render {

inline constexpr std::uint32_t kEnvironmentBakeAlgorithmVersion = 1u;

struct EnvironmentBakeSettings {
    std::uint32_t skyboxExtent = 128u;
    std::uint32_t diffuseExtent = 32u;
    std::uint32_t specularExtent = 64u;
    std::uint32_t specularMipCount = 5u; // roughness stops: 0.00, 0.25, 0.50, 0.75, 1.00
    std::uint32_t diffuseSamples = 128u;
    std::uint32_t specularSamples = 128u;
    std::uint32_t brdfExtent = 32u;
    std::size_t maxBakeBytes = 64u * 1024u * 1024u;
};

struct BakedEnvironment {
    std::string sourceIdentity;
    std::string bakeIdentity; // algo=v1 + sourceIdentity + extents + sampleCounts
    std::uint32_t skyboxExtent = 0u;
    std::uint32_t diffuseExtent = 0u;
    std::uint32_t specularExtent = 0u;
    std::uint32_t specularMipCount = 0u;
    std::uint32_t brdfExtent = 0u;
    EnvironmentCubeMip skybox;
    EnvironmentCubeMip diffuse;
    std::vector<EnvironmentCubeMip> specular;
    std::vector<std::array<float, 2>> brdf;
};

struct PackedBakedEnvironment {
    std::string bakeIdentity;
    std::uint32_t skyboxExtent = 0u;
    std::uint32_t diffuseExtent = 0u;
    std::uint32_t specularExtent = 0u;
    std::uint32_t specularMipCount = 0u;
    std::uint32_t brdfExtent = 0u;
    std::vector<std::uint16_t> skybox;
    std::vector<std::uint16_t> diffuse;
    std::vector<std::uint16_t> specular;
    std::vector<std::uint16_t> brdf;

    [[nodiscard]] rhi::EnvironmentUpload uploadView() const noexcept;
};

[[nodiscard]] std::expected<BakedEnvironment, core::Error> bakeEnvironment(
    const assets::DecodedEnvironment& decoded,
    const EnvironmentBakeSettings& settings = {},
    const core::CancelToken& cancel = {});

[[nodiscard]] std::expected<BakedEnvironment, core::Error> bakePresetEnvironment(
    EnvironmentPreset preset,
    const EnvironmentBakeSettings& settings = {},
    const core::CancelToken& cancel = {});

[[nodiscard]] PackedBakedEnvironment packBakedEnvironment(const BakedEnvironment& baked);

} // namespace ar::render
```

- **积分归一化**：
  - **Diffuse**：使用确定性 Hammersley 余弦加权半球采样（PDF = $\cos\theta / \pi$），输出 $E_{\cos}[L] = \frac{1}{N}\sum L(\omega_i)$。对于常量辐射 $L \equiv C$，精确返回 $C$，与 `deferred_direct.frag` 中 `irradiance * ao * (1 - metallic) * (1 - F0) * baseColor` 能量一致。
  - **Specular**：Mip 0（`roughness = 0`）直接采样方向 $N$；Mip $m > 0$ 按 `roughness = m / (mipCount - 1)` 与 $\alpha = \max(r^2, 0.002)$ 做 Hammersley GGX 重要性采样并按 $\sum (N\cdot L)$ 归一化。常量辐射精确返回 $C$，高粗糙度单调平滑。
  - **BRDF LUT**：默认 `32×32` 确定性结果以进程级静态只读缓存复用，避免每次切换环境重复积分。
- **预算与取消**：烘焙前计算 `skybox + diffuse + specular + brdf` 的 CPU `float` 与 FP16 总字节，超过 `maxBakeBytes` 直接返回 `InvalidArguments` 预算错误；每个立方体面的每一行开始前轮询 `cancel.cancelled()`，触发时立即中止并返回 `InvalidState` 取消错误。
- **Tracy 观测**：入口埋点 `AR_PROFILE_SCOPE_N("Environment.Bake")`。

---

## 4. 完整 PBR 资产、切线生成与精确 GPU 布局

### 4.1 glTF 材质提取与扩展子集（`ar_assets`）

- 扩展 `assets::OpaqueMaterial`（所有新增字段均带兼容缺省值，保持旧 P3c/展示室零变化）：
  - `std::optional<TexturePixels> normalTexture;`、`float normalScale = 1.F;`（线性 UNORM）
  - `std::optional<TexturePixels> emissiveTexture;`、`std::array<float, 3> emissiveFactor{0.F, 0.F, 0.F};`（sRGB 贴图 × 线性因子，允许 `>= 0` 且 `<= 65504.F` 以支持 HDR 自发光）
  - `std::optional<TexturePixels> occlusionTexture;`、`float occlusionStrength = 1.F;`（线性 UNORM R 通道，`[0, 1]`）
  - `bool doubleSided = false;`
  - `std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};`（`scaleU, scaleV, offsetU, offsetV`）
  - `float alphaCutoff = 0.5F;`（E1b 预留）
- 扩展 `assets::StaticMesh`：`std::vector<std::array<float, 4>> tangents;`（非空时与 `vertices` 等长）。
- **扩展白名单与拒绝策略**：
  - `fastgltf::Parser` 启用 `fastgltf::Extensions::KHR_texture_transform | fastgltf::Extensions::KHR_materials_emissive_strength`。
  - 允许 `extensionsUsed` / `extensionsRequired` 仅包含 `KHR_texture_transform`、`KHR_materials_emissive_strength`；出现任何其他必需扩展（或未知 `extensionsRequired`）立即返回 `AssetStage::Parse` 错误。
  - **`KHR_texture_transform` 支持子集**：所有贴图必须使用 `TEXCOORD_0`（包括 `transform->texCoordIndex` 若设置也必须为 0），`abs(rotation) <= 1e-6`，`uvScale` 有限且非零、`uvOffset` 有限，且**同一材质上所有存在贴图的有效 `(uvScale, uvOffset)` 必须一致**；超出该子集时返回 `AssetStage::Material` 明确错误，绝不静默采错 UV。
- **CPU PNG 复用**：单次 `loadMesh` 与 `StaticAssetCache` 缓存按规范化路径共享已解码 `TexturePixels`（如 glTF 常见的 ORM 打包贴图同时作为 `metallicRoughness` 与 `occlusion` 时仅解码一次）。

### 4.2 切线验证与确定性切线生成（`engine/assets/src/TangentSpace.h/.cpp`）

1. **已有 `TANGENT`**：若 glTF primitive 提供 `TANGENT`，校验其为 `FLOAT VEC4`、数量与 `POSITION` 一致、全部有限、`|length(xyz) - 1.0| <= 0.005`、`|abs(w) - 1.0| <= 0.001`；不满足直接返回 `AssetStage::Geometry`。
2. **缺 `TANGENT` 且无 `normalTexture`**：不拆点、不生成切线；打包阶段写入安全缺省 `{1, 0, 0, 1}`，Shader 根据 `kMaterialFlagHasNormalMap == 0` 跳过法线贴图分支。
3. **缺 `TANGENT` 且存在 `normalTexture`**：
   - 若同时缺少 `NORMAL`，先按三角形面法线拆顶点补齐单位 `NORMAL`（跳过退化零面积三角形）。
   - 执行确定性 **MikkTSpace 语义切线空间生成**：
     - 逐三角形计算局部切线 $T_{\text{tri}}$、副切线 $B_{\text{tri}}$ 及行列式 $\det(\Delta UV) = \Delta u_1 \Delta v_2 - \Delta u_2 \Delta v_1$。
     - **退化 UV 策略（固定契约）**：若任何非退化三角形满足 $|\det(\Delta UV)| \le 10^{-12}$，无法定义有效切线空间，返回 `AssetStage::Geometry` 错误（`"degenerate UVs cannot generate tangent space for normal-mapped mesh"`），绝不写入 NaN 或随机切线。
     - 逐三角形角点正交化 $T_c = \text{normalize}(T_{\text{tri}} - N_c(N_c \cdot T_{\text{tri}}))$ 并计算手性 $w_c = (\text{dot}(N_c \times T_c, B_{\text{tri}}) < 0) ? -1 : +1$。
     - 按角点键 `(position, normal, uv, handedness_sign)` 及切线夹角阈值（$\cos\theta \ge 0.5$，对应硬边/UV 缝拆点）分组加权累加并重新正交归一化；不同组自动拆分顶点并重建 `indices`，拆分后重新校验顶点数与索引数不超过 `maxElements`。

### 4.3 `PackedStaticVertex`（48B）与 `MaterialGpu`（128B）精确字节表

#### `PackedStaticVertex` / `rhi::StaticVertex`（48 Bytes）

| 成员 | C++ 类型 | GLSL 类型 | Location | Byte Offset | Size |
| --- | --- | --- | --- | --- | --- |
| `position` | `std::array<float, 3>` | `vec3` | 0 (`R32G32B32_SFLOAT`) | 0 | 12 |
| `uv` | `std::array<float, 2>` | `vec2` | 1 (`R32G32_SFLOAT`) | 12 | 8 |
| `normal` | `std::array<float, 3>` | `vec3` | 2 (`R32G32B32_SFLOAT`) | 20 | 12 |
| `tangent` | `std::array<float, 4>` | `vec4` | 3 (`R32G32B32A32_SFLOAT`) | 32 | 16 |
| **Total** | | | | **48** | **48** |

#### `MaterialGpu` / GLSL `StaticMaterial`（std430, 128 Bytes = 8 × 16B）

| 组 | 成员（C++ / GLSL） | 类型 | Byte Offset | 语义 |
| --- | --- | --- | --- | --- |
| 0 | `baseColorFactor` | `vec4` | 0 | 线性 RGBA 基础色因子 |
| 1 | `emissiveFactorAndNormalScale` | `vec4` | 16 | `xyz`=线性自发光因子，`w`=`normalScale` |
| 2 | `metallicRoughnessAoCutoff` | `vec4` | 32 | `x`=metallic、`y`=roughness、`z`=occlusionStrength、`w`=alphaCutoff |
| 3 | `uvScaleOffset` | `vec4` | 48 | `xy`=UV 缩放、`zw`=UV 平移 |
| 4 | `textureSlots0` | `uvec4` | 64 | `x`=baseColor、`y`=metallicRoughness、`z`=normal、`w`=emissive（均 `uint32`） |
| 5 | `textureSlots1` | `uvec4` | 80 | `x`=occlusion、`yzw`=0 |
| 6 | `flags` / `alphaMode` / `materialId` / `flagsReserved` | `uvec4` | 96 | `flags`：`bit0`=HasNormalMap、`bit1`=HasEmissiveMap、`bit2`=HasOcclusionMap、`bit3`=DoubleSided |
| 7 | `reserved` | `uvec4` | 112 | 全 0 保留位 |

C++ 端对上述所有偏移量加 `static_assert` 保护；`StaticInstance`（160B）与实例 `castShadows` 保持在实例侧，材质与实例严格分离。

### 4.4 法线、切线手性（含负缩放镜像实例）与双面规则

在 `static_indirect.vert` 与 `gbuffer.frag` 中：
1. 视图空间几何法线：`viewNormal = normalize(mat3(frameView.view) * worldNormalMatrix * inNormal)`。
2. 视图空间切线：`viewTangent = mat3(frameView.view) * (mat3(instance.modelMatrix) * inTangent.xyz)`。
3. 镜像实例手性校正：`float detSign = determinant(mat3(instance.modelMatrix)) < 0.0 ? -1.0 : 1.0;` `float handedness = inTangent.w * detSign;`。
4. 片元正交化 TBN：
   - 先对 `N = normalize(viewNormal)` 处理双面翻转：若 `(material.flags & kFlagDoubleSided) != 0u && !gl_FrontFacing`，令 `N = -N`。
   - 对切线做 Gram-Schmidt 正交化：`T = normalize(viewTangent - N * dot(N, viewTangent))`（退化保护回退 `N`）。
   - `B = cross(N, T) * handedness`。
   - 采样线性 `normalTexture`：`vec3 tn = texNormal.xyz * 2.0 - 1.0; tn.xy *= normalScale; tn = normalize(tn);`
   - 最终视图空间着色法线：`N = normalize(T * tn.x + B * tn.y + N * tn.z)`。

---

## 5. 4 目标 GBuffer、Set/Heap 容量映射、Reverse-Z 天空盒与 RenderGraph

### 5.1 新增 GBuffer 附件（`EmissiveAo` `RGBA16F`）显存账单与探针布局

- 格式：`AttachmentFormat::Rgba16Sfloat` → `VK_FORMAT_R16G16B16A16_SFLOAT`（8 B/pixel），启动经 `vkGetPhysicalDeviceImageFormatProperties` 验证 `COLOR_ATTACHMENT | SAMPLED`（截图开启时加 `TRANSFER_SRC`）。
- 显存增量：
  - `1280×720`：单帧槽 `7.03 MiB`，双帧槽 `14.06 MiB` / 视口代。
  - `1920×1080`：单帧槽 `15.82 MiB`，双帧槽 `31.64 MiB` / 视口代。
- 清屏值：`{0.F, 0.F, 0.F, 1.F}`（`emissive = 0`，`AO = 1.0`）。
- `gbuffer.frag` 输出位置：
  - `location 0`: `preview`（仅 `!m_lighting` 时绑定）
  - `location 1`: `gBaseColor` (`Rgba8Unorm`)
  - `location 2`: `gNormal` (`Rgba16Sfloat`)
  - `location 3`: `gMaterial` (`Rg8Unorm`: `r=metallic, g=roughness`)
  - `location 4`: `gEmissiveAo` (`Rgba16Sfloat`: `rgb=linear emissive, a=AO`)
  - 设备校验：开启 GBuffer 时检查 `maxColorAttachments >= 5`。
- 探针扩展（`AttachmentProbeLayout` / `RawProbeCapture` / `GBufferProbe`）：
  - `sampleStrideBytes = 40u`，`attachmentByteOffsets = {0u, 8u, 16u, 20u, 24u, 32u}`（BaseColor 4B、Normal 8B、Material 2B、Depth 4B、Hdr 8B、EmissiveAo 8B）。
  - `GBufferProbe` 新增 `std::array<float, 3> emissive{0,0,0}` 与 `float ambientOcclusion = 1.F`。
- Debug View 扩展（8 通道 `kDebugViewModeCount = 8u`）：新增 `Emissive = 6u`（经 ACES + 曝光可视化线性自发光）与 `AmbientOcclusion = 7u`（灰度显示 AO）。

### 5.2 Set / Heap 图像槽与视图格式映射表

- **sRGB vs UNORM 视图策略**：`DeviceResources::createImage` 启用 `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` 并附带 `VkImageFormatListCreateInfo{R8G8B8A8_UNORM, R8G8B8A8_SRGB}`；`createImageView(ImageHandle, VkFormat)` 与 `DescriptorHeapTable::registerImage(ImageHandle, VkFormat)` 按贴图角色分别创建 `R8G8B8A8_SRGB`（BaseColor、Emissive）与 `R8G8B8A8_UNORM`（MetallicRoughness、Normal、Occlusion）。同一 `VkImage` 可安全挂接多个不同格式视图并共用 `bindingReferences` 保护计数。`gbuffer.frag` 在 GBuffer 模式下直接采样硬件解码后的线性值（消除软件 `linearColor` 重复计算，同时保持与 `srgb()` 参考容差 `< 1/255`）。
- **Set 路径（Vulkan 1.3）**：
  - `kStaticSceneImageLimit` 从 `64` 提升至 `256`（Set 0 binding 0 `images[]`，binding 1 `samplers[4]`）。
  - Deferred Lighting Set 0：binding 0..3=`BaseColor/Normal/Material/Depth`，4..6=`Diffuse/Specular/Brdf`，7=`ShadowMap`，8=`LightingFrame` UBO（256B），**9=`EmissiveAo`**。
  - Skybox Set 0：binding 0=`Depth`，1=`SkyboxEnvironment`（`samplerCube` + `m_environmentSampler`），2=`LightingFrame` UBO（256B）。
  - Display Set 0：binding 0..5=`Hdr/BaseColor/Normal/Material/Depth/ShadowDepth`，**6=`EmissiveAo`**。
- **Heap 路径（Vulkan 1.4，总计 `339` 图像 / `10` 缓冲 / `4` 采样器）**：

| Heap 图像槽区间 | 数量 | 用途 |
| --- | --- | --- |
| `[0, 256)` | 256 | 静态场景 Bindless 材质纹理（槽 0 为默认 1×1 白色） |
| `[256, 268)` | 12 | 双帧槽内部附件（每帧 6 槽：`+0 BaseColor, +1 Normal, +2 Material, +3 EmissiveAo, +4 Depth, +5 Hdr`） |
| `[268, 272)` | 4 | 环境纹理（`268=Diffuse, 269=Specular, 270=BRDF, 271=Skybox`） |
| `[272, 274)` | 2 | 双帧槽方向光 `ShadowDepth` |
| `[274, 339)` | 65 | Overlay（`274=Font, 275..276=ViewportColor[0..1], 277..338=User[2..63]`） |

缓冲槽 `[0, 10)` 与采样器槽 `[0, 4)` 保持不变（`env` 线性采样器 `maxLod = VK_LOD_CLAMP_NONE` 适配可变 specular mip 数）。

### 5.3 256B `LightingFrameGpu` 与 Reverse-Z 天空盒

```cpp
struct alignas(16) LightingFrameGpu {
    std::array<float, 16> inverseProjection{}; // offset   0
    std::array<float, 16> viewToWorld{};       // offset  64
    std::array<float, 16> lightViewProj{};     // offset 128
    std::array<float, 4> lightDirView{};       // offset 192 (xyz=dirView, w=intensity)
    std::array<float, 4> lightColor{};         // offset 208 (rgb=color, w=shadowEnabled)
    std::array<float, 4> shadowParams{};       // offset 224 (normalBias, depthBias, invRes, pcfRadius)
    std::array<float, 4> skyParams{};          // offset 240 (x=skyIntensity, y=skyRotationRad, z=maxSpecLod, w=skyboxEnabled)
};
static_assert(sizeof(LightingFrameGpu) == 256u);
```

- **Lighting 与 Skybox 共享世界 Y 轴旋转**（`shaders/common/environment_math.glsl`）：
  `vec3 rotateWorldY(vec3 dir, float radians)` 用 `angle = -radians` 旋转查询向量，使 Skybox 与 IBL 在同一旋转角与强度下完全对齐。
- **Reverse-Z Skybox 执行（`PresentationPass::Skybox`，位于 `Lighting` 与 `Display` 之间）**：
  - 复用 `fullscreen.vert` + 新增 `shaders/skybox.frag`（`product: true`）。
  - 按[渲染 Pass 设计规范](../../../docs/standards/渲染Pass设计规范.md)组织全部既有与新增 Pass：
    - 帧编排：[PresentationGraph.cpp](../../../engine/render/src/PresentationGraph.cpp) 按帧顺序调用 `engine/render/src/passes/{ShadowPass,GBufferPass,DeferredLightingPass,SkyboxPass,DisplayPass,OverlayPass}.h/.cpp`（共享逻辑图像声明位于 `FramePassResources.h`），关闭 Skybox 时 Display 直接消费 `DeferredLightingPass` 产出的 `Hdr`。
    - Vulkan 录制：`engine/rhi/src/vulkan/passes/{ShadowPass,GBufferPass,DeferredLightingPass,SkyboxPass,DisplayPass,OverlayPass}.cpp` 各自按效果名写入 RenderDoc / `VK_EXT_debug_utils` 区域标签（`Shadow`/`GpuCull`/`GBuffer`/`DeferredLighting`/`Skybox`/`Display`/`Overlay`），共用 `PassDebugUtils.h` 与 [PresentationPasses.cpp](../../../engine/rhi/src/vulkan/PresentationPasses.cpp) 的管线构建入口。
  - `PresentationGraph` 声明：`PresentationGraphInput::environmentSpecularMipCount` 传入已发布环境的实际镜面 mip 数（校验 `[1, 8]`），动态声明 `kEnvSpecularImage` 全部 `mip × 6 faces` 导入状态与间接读取范围；`Depth` 保持 `FragmentSample`（无需额外布局转换），`Hdr` 为 `ColorWrite` 且 `discard = false`（自动插入 `COLOR_ATTACHMENT_READ | WRITE` 屏障并以 `VK_ATTACHMENT_LOAD_OP_LOAD` 保留已光照前景），`SkyboxEnvironment` 在 `ShaderRead`。
  - `skybox.frag` 读取 `texelFetch(depthAttachment, pixel, 0).r`，若 `depth != 0.0` 则输出透明黑 `vec4(0,0,0,0)` 并由预乘 Alpha 混合（`ONE, ONE_MINUS_SRC_ALPHA`）逐 bit 保留前景 HDR（避免 SPIR-V 1.6 `discard` 引入 `DemoteToHelperInvocation` 特性依赖）；若 `depth == 0.0` 则用 `inverseProjection * vec4(ndc.x, -ndc.y, 1.0, 1.0)` 重建近平面视图射线，经 `mat3(viewToWorld)`（忽略平移）变换至世界方向并应用 `rotateWorldY` 与 `skyIntensity` 写入 `vec4(skyRadiance, 1.0)`（上限 `65504.0`）；最终曝光与 ACES 色调映射统一在 `Display` Pass 执行。
  - **GPU 时间戳**：`TimestampSlot` 扩展 `SkyboxBegin`/`SkyboxEnd`（总 `kTimestampCount = 16u`），`GpuFrameTimings` 新增 `std::optional<double> skyboxMs`。

---

## 6. 异步环境管线、运行期材质编辑与失败回滚矩阵

### 6.1 异步环境请求与取消时序

```mermaid
sequenceDiagram
    participant UI as Sky Inspector / 调用方
    participant RT as RuntimeSession (主线程)
    participant JS as core::JobSystem (Worker)
    participant VK as RHI Presentation
    UI->>RT: requestEnvironment(req)
    RT->>RT: 递增 requestId, 取消旧 CancelSource, 校验路径与预算
    RT->>JS: submit(decode -> bake -> packFP16, token, reqId, sceneGen)
    RT-->>UI: expected<EnvironmentRequestId> (status=Loading)
    JS->>JS: Hdr.Decode -> checkCancel -> Environment.Bake -> checkCancel -> packFP16
    JS->>RT: 写入有界 Mailbox (若已取消/代数过期/关闭则立即丢弃并释放 RAM)
    Note over RT: 每帧 presentFrame() 前或显式 pollEnvironmentUpdates()
    RT->>RT: 核对 requestId & sceneGeneration
    RT->>VK: Environment.Publish -> replaceEnvironment(upload, skySettings)
    VK->>VK: prepareEnvironment -> drainFrames -> 原子切换环境+skyboxVisible -> 销毁旧环境
    VK-->>RT: ok / rollback error
    RT-->>UI: environmentStatus() = Applied / Failed (保持旧有效环境)
```

- **`workerCount == 0` 等价**：`RuntimeConfig::environmentWorkerCount` 默认 `2`，测试可显式设为 `0` 使 `core::JobSystem` 在提交线程确定性同步执行，同一份状态机与回滚逻辑零分叉覆盖。
- **场景切换与会话关闭**：
  - `openStaticScene()` 成功后递增 `sceneGeneration`，立即取消旧场景未完成请求并在主线程与 worker 两侧丢弃旧代数结果。
  - `RuntimeSession::close()` 严格按序：① 标记 `shuttingDown` 并取消 `CancelSource` → ② `jobSystem->stopAccepting()` + `jobSystem->shutdown()` 汇合全部 worker → ③ 清空邮箱 CPU 缓冲 → ④ `rhi->close()` 排空 GPU 与销毁资源 → ⑤ 销毁窗口 → ⑥ `diagnostics->finish()`。

### 6.2 运行期材质编辑（共享 vs 单实例覆写）

- `StaticSceneSession` 为每个加载网格分配稳定 `materialId`，多实例默认共享同一 `materialId`。
- `RuntimeSession::findNodeMaterial(objectId)` 返回值类型 `MaterialSnapshot`（含 `sceneGeneration`、`materialId`、`affectedInstanceCount`、`isInstanceOverride`、各贴图存在标志及当前 `MaterialParameters`）。
- `RuntimeSession::updateNodeMaterial(MaterialEditRequest)`：
  1. 校验 `sceneGeneration` 与 `objectId`/`materialId`；
  2. 原子校验全部参数有限性与数值范围（任一字段失败立即返回错误，保留旧材质版本）；
  3. `SharedMaterial` 更新共享参数，`InstanceOverride` 为 `objectId` 分配新 `materialId`（复用同一网格与贴图，不影响共享伙伴）；
  4. 事务式 `prepareRender` 发布至 RHI，失败时回滚 CPU 材质表。
- `RuntimeSession::setNodeVisibility(objectId, visible, castShadows)` 透传至 `StaticSceneSession`，支撑共享材质下的单实例独立投影控制。

### 6.3 失败与回滚分类矩阵

| 失败场景 | 阶段 | 期望行为 |
| --- | --- | --- |
| HDR 路径越界/不存在/非 `.hdr` | `decode` | 拒绝请求，保留 active 环境，状态记录 `Failed(decode)` 与路径 |
| HDR 尺寸超限/溢出/超预算/NaN/Inf/负值 | `decode` | 解码前或扫描期拒绝，释放临时内存，保留 active 环境 |
| 烘焙超预算或被 `CancelToken` 中断 | `bake` | 立即终止并释放局部缓冲；取消记为 `Cancelled` 或被新请求覆盖 |
| 连续提交两张环境或加载中切换场景 | `bake`/`publish` | 旧请求取消并丢弃晚到结果，仅最新同代数请求生效 |
| GPU 上传失败或注入回滚失败 | `upload`/`publish` | `StaticSceneDraw::prepareEnvironment` 清理候选，`Presentation` 保留旧描述符与旧环境 |
| glTF 含未知必需扩展、多 UV/旋转/冲突 UV 变换或退化 UV 法线贴图 | `asset` | 返回明确 `AssetError`，不污染资产缓存，场景保持旧版本 |
| 材质编辑多字段中任一字段非法或 `sceneGeneration` 过期 | `validate` | 拒绝更新，保留旧材质版本与旧 revision |
| 关闭会话时仍有在途烘焙任务 | `close` | 取消并 join worker 后再释放 GPU 与结束诊断，零晚到回调 |
