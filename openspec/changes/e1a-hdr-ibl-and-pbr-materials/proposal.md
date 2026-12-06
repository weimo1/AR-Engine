# E1a：HDR 环境、确定性 IBL、Reverse-Z 天空盒与完整 PBR 材质

依据 [第二阶段架构与开发计划](../../../docs/archive/2026-12-05/路线规划/第二阶段架构与开发计划.md)、[架构接口与诊断](../../../docs/第二阶段/架构接口与诊断.md) 与 [E1a HDR、IBL 与 PBR](../../../docs/第二阶段/E1a环境与材质.md)，本变更在 E2 冻结基线（`399dea7`）之上交付第一批真实渲染质量能力，同时收口 E2 提交后架构评审指出的三项工程改进，保持单 Vulkan 后端、Vulkan 1.3 Descriptor Set 与 Vulkan 1.4 Descriptor Heap 双路径等价、独立便携安装包零第三方 DLL，以及既有 P3c–P7 展示室与四配置基准零退化。

## 范围与交付切片

1. **E1a-0 · E2 复核收口与 RHI 附件所有权下沉**
   - **`SceneOutline` 真正零分配 `noexcept`**：将 `SceneOutline` 构建前移至 `StaticSceneSession::open()` 及 `setNode*()` 成功发布后执行，`StaticSceneSession::sceneOutline() const noexcept` 与 `RuntimeSession::sceneOutline() const noexcept` 只返回已构建快照，消除 `noexcept` 边界下潜在分配异常导致 `std::terminate` 的接口缺陷。
   - **Hierarchy 面板树索引缓存**：在 `EditorShell::Impl` 中按 `(sceneGeneration, revision)` 缓存根节点列表、子节点邻接表与净化标签文本，稳态 UI 帧零 `unordered_map` 分配、零全场景重复扫描；同步按 `maxAtlasExtent >= 512` 约束 `TexMaxWidth/Height` 避免误判超限。
   - **RHI 通用附件下沉至 `DeviceResources`**：将 `Attachment` 结构与 `createAttachment` / `destroyAttachment` 从 `StaticSceneDraw` 下沉至 `DeviceResources`，使 `ViewportResources` 直接依赖 `DeviceResources` 持有深度/GBuffer/HDR/离屏颜色附件，消除视口层向静态场景绘制对象借用附件接口的耦合。

2. **E1a-1 · Radiance HDR 解码、完整 PBR 资产提取与确定性 CPU IBL 烘焙**
   - **受控 HDR 解码（`ar_assets`）**：新增 `assets/EnvironmentAsset.h/.cpp` 及统一 `StbImage.cpp`（同时启用 `STBI_ONLY_PNG` 与 `STBI_ONLY_HDR`），以 `stbi_loadf_from_memory` 将 `.hdr` 解码为线性浮点 RGB `DecodedEnvironment{width, height, sourceWidth, sourceHeight, downscaled, rgb, contentIdentity}`；解码前校验文件大小、头尺寸、溢出乘法与内存预算，解码后逐像素校验有限性与非负性，对超预算输入按策略显式拒绝或执行 UI 可见的降采样。
   - **完整 PBR 材质与切线空间（`ar_assets` + `ar_render`）**：扩展 `OpaqueMaterial` 提取 `normalTexture`/`normalScale`、`emissiveTexture`/`emissiveFactor`、`occlusionTexture`/`occlusionStrength`、`doubleSided`、`uvScaleOffset`（支持 `KHR_texture_transform` 共享 `TEXCOORD_0` 缩放平移子集，显式拒绝多 UV 集、旋转、跨贴图不一致变换及未知必需扩展）；验证 glTF 已有 `TANGENT` (`FLOAT VEC4`, 单位长度与 `±1` 手性)，缺切线且使用法线贴图时执行确定性切线生成（按法线/UV/手性接缝拆顶点并重建索引与容量复核，退化 UV 显式报 `AssetStage::Geometry` 错误）；`PackedStaticVertex` / `rhi::StaticVertex` 扩展为 48B（含 `tangent vec4`），`MaterialGpu` 扩展为 128B（8×16B，C++/GLSL `static_assert` 对齐校验）。
   - **确定性 CPU IBL 烘焙（`ar_render`）**：新增 `bakeEnvironment(DecodedEnvironment, EnvironmentBakeSettings, CancelToken)` 与 `bakePresetEnvironment(...)`，支持可配置分辨率的 `skybox`、`diffuse` irradiance、`specular` 预过滤 mip 与缓存化 BRDF LUT，固定等距柱状→立方体世界朝向约定、接缝双线性环绕、roughness→LOD 与积分归一化，批次间轮询 `CancelToken` 响应协作取消，保留旧 `bakeEnvironmentLighting(EnvironmentPreset)` 接口零破坏。

3. **E1a-2 · 4 目标 GBuffer（Emissive+AO）、完整 PBR 着色、Reverse-Z 天空盒与双路径对齐**
   - **第 4 张 GBuffer 附件（`RGBA16F`）**：`PresentationSpec` 声明 `gbufferFormats[4]`，第 4 目标为 `AttachmentFormat::Rgba16Sfloat`（RGB=线性自发光，A=环境遮蔽 AO，清屏 `(0,0,0,1)`），扩展 `GBufferProbe` 与 40B 探针布局及 8 通道 `DebugViewMode`（新增 `Emissive` 与 `AmbientOcclusion`）。
   - **Set/Heap 容量与 sRGB/UNORM 视图规划**：`kStaticSceneImageLimit` 提升至 `256` 与 `kHeapSceneImageLimit` 一致；`DeviceResources` 以 `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` 支持按用途创建 `R8G8B8A8_SRGB`（BaseColor/Emissive）与 `R8G8B8A8_UNORM`（MetallicRoughness/Normal/Occlusion）视图并安全共享底层 `VkImage`；Heap 图像槽扩展至 `339`（每帧 6 附件槽 + 4 环境槽含 Skybox + 2 阴影 + 65 Overlay）。
   - **完整 PBR 与 Reverse-Z 天空盒**：更新 `gbuffer.frag` / `static_indirect.vert`（TBN 切线正交化、负缩放镜像实例手性校正、`doubleSided` 背面法线翻转、法线/自发光/AO/UV 变换输出）与 `deferred_direct.frag`（AO 仅乘间接漫反射、直接光与自发光独立、共享 256B `LightingFrameGpu` 的 `skyParams`）；新增 `shaders/skybox.frag`（产品 Shader，`product: true`）与 `PresentationPass::Skybox`，在 Lighting 后 Display 前写入 `Hdr`（`LOAD_OP_LOAD`）且仅覆盖主深度 `depth == 0.0` 的背景像素，相机旋转影响采样方向、平移不影响，并与 IBL 共用世界 Y 轴旋转、强度与原子发布版本；扩展 `GpuFrameTimings::skyboxMs`。

4. **E1a-3 · `JobSystem` 异步环境管线、材质运行期编辑与编辑器控制面板**
   - **异步环境请求与事务发布（`ar_runtime`）**：`RuntimeSession` 持有受控 `core::JobSystem`（支持 `workerCount == 0` 同步确定性模式与后台线程模式），提供 `requestEnvironment`、`pollEnvironmentUpdates`、`environmentStatus` 与帧边界 `setSkySettings`；连续请求、切场景自动递增代数并取消旧请求、丢弃晚到结果；主线程通过 `replaceEnvironment` 事务回滚协议原子切换 Skybox 与 IBL；`close()` 严格遵循拒新任务→取消→汇合 worker→释放 GPU→关闭诊断顺序；埋入 `Hdr.Decode`、`Environment.Bake`、`Environment.Publish` Tracy scope。
   - **运行期材质编辑与实例隔离（`ar_runtime` + `examples/triangle/editor/`）**：提供 `findNodeMaterial`、`updateNodeMaterial`（支持 `SharedMaterial` 与 `InstanceOverride` 复制覆写、多字段原子校验失败保持旧版）及 `setNodeVisibility`；在 `EditorShell` 的 Inspector 中集成 **Sky & Environment**（HDR 路径/预设/内置 `studio_sky.hdr` 异步加载、loading/applied/error 状态、显示开关、强度与旋转）与 **Material**（显示共享材质受影响实例数、一键新建单实例覆写、实时调节基础色/金属度/粗糙度/自发光/法线强度/AO 强度/双面/UV 变换及 `visible`/`castShadows`）。

## 明确非目标

- 不在本变更实现 E1b 的 `MASK`/`BLEND` 透明排序、前向透明 Pass 或点光源/聚光灯。
- 不在本变更实现 E1c 的 Bloom / SSAO / Color Grading 后处理或大规模 E1 综合展示场景。
- 不在本变更引入 GPU Compute 实时 IBL 烘焙、EXR/KTX2 解码或新的 vcpkg 第三方库。
- 不向 `core`/`rhi`/`render`/`runtime` 公开头泄露 ImGui / Vulkan / EnTT 类型。

<!-- AR:CONTRACT capability=engine-e1a-hdr-ibl-pbr -->
## Purpose

为 AR Engine 建立受控内存预算的 Radiance `.hdr` 解码与确定性 CPU IBL 烘焙、支持 Set/Heap 双路径等价的 Reverse-Z 天空盒、48B 切线顶点与 128B 完整 PBR 材质（法线贴图、自发光、AO、双面、共享 UV 变换）、4 目标 GBuffer（`EmissiveAo` `RGBA16F`）以及基于 `core::JobSystem` 的异步环境加载与材质运行期编辑能力，同时收口 E2 架构复核改进并维持既有展示室与便携运行包零退化。

## ADDED Requirements

### Requirement: 受控 HDR 解码与内存预算校验

`ar_assets` SHALL 提供带文件上限、头尺寸校验、溢出检查与解码预算控制的 Radiance `.hdr` 线性浮点解码器；对无效头部、超预算尺寸或含 NaN/Inf/负辐射值的输入 SHALL 返回带来源路径的明确错误，或按调用方策略执行可观察的确定性降采样，并输出稳定的 `contentIdentity`。

#### Scenario: HDR 解码边界、非有限像素拒绝与受控降采样验收
- **WHEN** `assets-hdr-and-pbr-material` 对有效 HDR、超尺寸/超预算、非 HDR 头、NaN/负值像素及显式降采样夹具执行解码
- **THEN** 有效输入返回准确线性浮点 RGB 与确定性 `contentIdentity`，非法输入被明确拒绝且无越界分配，降采样结果保留源尺寸与标志

### Requirement: 完整 PBR 材质提取、切线空间生成与 GPU 布局对齐

`ar_assets` 与 `ar_render` SHALL 从 glTF 提取 `normal`、`emissive`、`occlusion`、`doubleSided` 与共享 `TEXCOORD_0` 缩放平移子集，显式拒绝多 UV、旋转、跨贴图不一致变换与未知必需扩展；已有 `TANGENT` SHALL 校验单位长度与 `±1` 手性，缺切线且使用法线贴图时 SHALL 执行确定性切线生成（含拆顶点重建索引，退化 UV 拒绝）；`PackedStaticVertex`（48B）与 `MaterialGpu`（128B）SHALL 通过编译期偏移断言锁定。

#### Scenario: 完整 PBR 提取、切线拆点、退化 UV 拒绝与布局打包验收
- **WHEN** `assets-hdr-and-pbr-material` 加载含全通道贴图、双面、共享/冲突 UV 变换、未知必需扩展、合法/非法切线、缺切线硬边立方体及退化 UV 的 glTF 并执行 `packStaticSceneDrawData`
- **THEN** 合法 PBR 资产正确提取并生成正交单位切线与重构索引，非法扩展/冲突 UV/退化 UV 返回明确错误，48B 顶点与 128B 材质布局全部通过编译期校验

### Requirement: 确定性 CPU IBL 烘焙与协作取消

`ar_render` SHALL 提供纯函数 `bakeEnvironment`，按固定世界朝向与等距柱状→立方体双线性环绕映射生成 `skybox`、`diffuse` irradiance、`specular` 预过滤 mip 与 BRDF LUT，保证常量积分守恒、跨面连续、粗糙度单调模糊及逐比特确定性，并在批次间响应 `core::CancelToken` 提前终止。

#### Scenario: 常量能量守恒、六方向轴向接缝、粗糙度 LOD 与取消中断验收
- **WHEN** `render-environment-bake` 对常量 HDR、六方向彩色 HDR 与高动态范围点光源 HDR 执行烘焙、重复确定性对照及预设取消令牌测试
- **THEN** 常量 HDR 的 diffuse 与各 mip specular 在容差内回到原常量，六面中心与跨面边线符合 Vulkan 立方体朝向且无接缝反转，高粗糙度 mip 相对 mip 0 显著模糊且分布守恒，重复烘焙结果逐字节一致，取消令牌触发后立即中止并返回取消错误

### Requirement: 4 目标 GBuffer、完整 PBR 着色与 Reverse-Z 天空盒双路径等价

`ar_rhi` 与 `ar_render` SHALL 将通用附件创建/销毁下沉至 `DeviceResources`，新增每帧槽 `RGBA16F` `EmissiveAo` 附件（AO 仅乘间接漫反射，直接光与自发光独立）并扩展探针与 8 通道 Debug View；在 Lighting 后 Display 前以 `PresentationPass::Skybox` 仅覆盖主深度 `depth == 0.0` 背景（旋转敏感、平移不变，与 IBL 共享方向/强度/Y 轴旋转），在 Set（256 槽）与 Heap（339 槽、sRGB/UNORM 按用途视图）下保持等价。

#### Scenario: 完整 PBR 探针、负缩放切线手性、双面法线、天空盒与双路径等价验收
- **WHEN** `sample-skybox-and-pbr-parity` 在 Set 与 Heap 下分别验证法线贴图、旋转与负缩放镜像实例、`doubleSided` 背面法线、AO/自发光/UV 变换探针、8 通道 Debug View、Reverse-Z 天空盒旋转/平移/强度更新及 `GpuFrameTimings::skyboxMs`
- **THEN** Set 与 Heap 在 4 目标 GBuffer 探针、HDR/SDR 输出与 Debug View 上保持同容差等价，负缩放切线手性与双面法线符合参考，天空盒仅覆盖 `depth == 0.0` 且 Debug Sync Validation 零错误

### Requirement: 异步环境发布、运行期材质编辑与独立实例投影

`ar_runtime` SHALL 通过 `core::JobSystem`（兼容 `workerCount == 0` 同步模式）执行异步环境加载/烘焙、请求代数取消、场景切换丢弃、失败回滚保活旧环境及关闭前汇合 worker，在主线程原子切换 Skybox 与 IBL；并 SHALL 提供带 `sceneGeneration` 校验的共享材质更新、单实例覆写及独立实例 `castShadows` 开关，多字段失败时保留旧材质版本。

#### Scenario: 异步取消回滚、同步模式等价、共享材质独立投影与材质覆写验收
- **WHEN** `sample-skybox-and-pbr-parity` 执行连续双环境请求、加载中切场景、无效 HDR 与上传失败回滚、`workerCount == 0` 同步对照、会话关闭汇合，以及共享材质两实例的独立 `castShadows` 与 `SharedMaterial`/`InstanceOverride`/非法多字段材质更新
- **THEN** 晚到与失败请求均不破坏当前活动环境，关闭后零晚到回调与零资源残留，单实例投影切换与单实例材质覆写不影响共享材质伙伴，非法编辑保持旧版
<!-- /AR:CONTRACT -->
