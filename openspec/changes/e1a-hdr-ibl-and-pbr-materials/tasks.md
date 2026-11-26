# E1a 实施清单

## Slice E1a-0：E2 复核收口与 RHI 附件下沉
- [x] 0.1 将 `SceneOutline` 构建前移至 `StaticSceneSession` 发布点并按 `outlineRevision` 窄化失效粒度，保证 `sceneOutline() const noexcept` 真正零分配；在 `EditorShell::Impl` 中按 `(sceneGeneration, revision)` 缓存 Hierarchy 树索引并修正 `buildFontAtlas` `TexMaxWidth/Height`。
- [x] 0.2 将 `Attachment` 结构与 `createAttachment`/`destroyAttachment` 从 `StaticSceneDraw` 下沉至 `DeviceResources`，`ViewportResources` 与 `Presentation` 直接调用 `DeviceResources`。

## Slice E1a-1：HDR 解码、完整 PBR 材质/切线与确定性 CPU IBL 烘焙
- [x] 1.1 抽离 `engine/assets/src/StbImage.cpp`（PNG + HDR），实现 `assets/EnvironmentAsset.h/.cpp`（头校验、溢出/预算防护、原地有限非负像素校验、直读 `stb` 缓冲可控降采样、SHA-256 `contentIdentity` 与 `Hdr.Decode` Tracy scope）。
- [x] 1.2 实现 `engine/assets/src/TangentSpace.h/.cpp`（确定性切线生成、接缝拆点、索引重构、退化 UV 拒绝）并扩展 `StaticAssetCache` 提取 `normal`/`emissive`/`occlusion`/`doubleSided`/`KHR_texture_transform` 子集及未知必需扩展拒绝。
- [x] 1.3 扩展 `PackedStaticVertex` / `rhi::StaticVertex` 至 48B（含 `tangent vec4`）、扩展 `MaterialGpu` 至 128B（`static_assert` 偏移锁定）并更新 `StaticSceneDrawData` / `StaticSceneRenderer`；在 `ar_render` 实现确定性 `bakeEnvironment` / `bakePresetEnvironment` / `packBakedEnvironment`（含 `CancelToken` 与 `Environment.Bake` Tracy scope）。
- [x] 1.4 编写并跑通纯 CPU 验收用例 `assets-hdr-and-pbr-material` 与 `render-environment-bake`。

## Slice E1a-2：4 目标 GBuffer、完整 PBR 着色、Reverse-Z 天空盒、按效果 Pass 拆分与 Set/Heap 等价
- [x] 2.1 扩展 `PresentationSpec`（4 目标 GBuffer 含 `EmissiveAo` `Rgba16Sfloat`、40B 探针、8 通道 `DebugViewMode`）、`PresentationGraph`（`PresentationImage::EmissiveAo`、`PresentationPass::Skybox`、动态 `environmentSpecularMipCount`）与 `ObservationSettings`，并按《渲染 Pass 设计规范》将全部既有与新增 Pass 拆分至 `engine/render/src/passes/*` 与 `engine/rhi/src/vulkan/passes/*`（含 RenderDoc 区域标签）。
- [x] 2.2 扩展 `DeviceResources` 支持 `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` + sRGB/UNORM 按用途视图、`kStaticSceneImageLimit = 256`、`DescriptorHeapLayout` 339 图像槽（6 附件/帧 + 4 环境含 Skybox）、`StaticSceneIndirect` 128B `Material` SSBO 与 `EnvironmentUpload` 可变尺寸/独立 Skybox 立方体。
- [x] 2.3 新增 `shaders/common/environment_math.glsl` 与 `shaders/skybox.frag`（预乘 Alpha 混合保留前景 HDR，登记 `shaders/shaders.json` `product: true` 与 `check_installed_app.py`），升级 `shaders/common/static_scene_types.glsl`、`static_indirect.vert`、`gbuffer.vert`、`gbuffer.frag`、`deferred_direct.frag`、`display_sdr.frag`；接入 `Presentation` Skybox Pass、`LightingFrameGpu`（256B）、`SkySettings` 与 `GpuFrameTimings::skyboxMs`。
- [x] 2.4 更新并跑通 `rhi-descriptor-heap-scene-layout`、`render-presentation-spec`、`render-graph-plan`（含 3/6 层 mip 全覆盖）、`runtime-observation-settings` 与 `shader-build` / `shader-build-pipeline`。

## Slice E1a-3：异步环境管线、运行期材质编辑、Editor UI 与端到端 GPU 验收
- [x] 3.1 在 `ar_runtime` 新增 `EnvironmentTypes.h` 与材质编辑值类型，接入 `core::JobSystem`（支持 `workerCount == 0` 同步模式）实现 `requestEnvironment`/`pollEnvironmentUpdates`/`environmentStatus`/`setSkySettings`/`findNodeMaterial`/`updateNodeMaterial`/`setNodeVisibility`，严格落实请求代数取消、场景切换丢弃、回滚与 `close()` 有序关停，埋入 `Environment.Publish`。
- [x] 3.2 在 `examples/triangle/content/showroom/generate_assets.py` 增加确定性 `studio_sky.hdr`（不影响既有 showroom 场景），在 `EditorShell` 与 `main.cpp` 集成 Sky & Environment 与 Material Inspector 控件（含共享实例数、单实例覆写、可见/投影切换与 Skybox GPU 计时展示）。
- [x] 3.3 编写并跑通真机 GPU 用例 `sample-skybox-and-pbr-parity`（含 6/3 层非默认 mip）及既有展示室/调试视图/编辑器工作台回归。

## 收口与评审
- [x] 4.1 格式化改动 C++ 文件，登记新增 CTest 至 `tests/CMakeLists.txt` 与 `workflow/p0-checks.json`，运行统一根 `build/` 双配置完整门禁 `python scripts/build_checks.py`（122/122 零警告全绿）及三项架构复核收口修复后受影响 8/8 双配置复测通过。
- [x] 4.2 仅暂存 E1a 文件，转交 DSH 独立评审（零快照 v3 模式，终树 `f2d99d28` 增量复核 PASS），更新 `TASK.md` 并按规范提交。
