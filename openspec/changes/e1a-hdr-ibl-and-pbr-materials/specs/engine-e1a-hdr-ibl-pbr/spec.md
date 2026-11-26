<!-- Generated from proposal.md; source-sha256: 869c69699a16baec87e0f3941b012b7b86a030a50b53747534af1db5d5787f19. Do not edit. -->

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
