# E1a 测试与验收计划

## 1. 新增专项 CTest 用例

| CTest ID | 目标可执行程序 | 标签 | 覆盖项 |
| --- | --- | --- | --- |
| `assets-hdr-and-pbr-material` | `ar_assets_tests` | CPU（无 `gpu`） | 有效 Radiance `.hdr` 线性浮点解码与 SHA-256 `contentIdentity`；超尺寸/溢出/超预算/NaN/负值/非 HDR 拒绝；受控降采样标志与数值校验；glTF 法线/自发光/AO/双面/共享 `KHR_texture_transform` 提取；多 UV/旋转/冲突变换/未知必需扩展拒绝；已有合法/非法 `TANGENT` 校验；缺切线硬边立方体 MikkTSpace 切线生成+拆点+索引重建；退化 UV 拒绝；48B `PackedStaticVertex` 与 128B `MaterialGpu` `static_assert` 与打包验证 |
| `render-environment-bake` | `ar_render_tests` | CPU（无 `gpu`） | 常量 HDR 经 diffuse & 全 mip specular 积分回到原常量（容差 `< 1e-3`）；六方向彩色 HDR 校验 6 面中心轴向与跨面边线连续性；亮点 HDR 校验 specular 粗糙度递增单调模糊与能量合理；同输入二次烘焙逐字节确定性；`CancelToken` 取消中止；超预算拒绝；FP16 打包尺寸核对 |
| `sample-skybox-and-pbr-parity` | `ar_runtime_tests` | `gpu` | 真实 RTX 4060 下 Set 与 Heap 双路径全等价：`VK_VALIDATION_VALIDATE_SYNC=1` 零错误；法线贴图平面/旋转/负缩放镜像实例切线手性探针；`doubleSided` 背面法线探针；AO 仅乘间接漫反射（直接光与自发光不受 AO 衰减）探针；自发光与 UV 变换探针；共享材质两实例独立 `castShadows`（一开一关）验证；Reverse-Z 天空盒仅覆盖 `depth == 0.0`、相机旋转改变天空而平移不变、强度/旋转帧边界更新与 IBL 同步；非默认环境镜面 mip 数（6 层与 3 层）真机动态 Graph/Set/Heap 同步验证；异步 `requestEnvironment`（连续双请求、加载中切场景取消、无效 HDR 拒绝、注入上传回滚保留旧环境、`workerCount == 0` 同步等价、关闭汇合零晚到回调）；8 通道 Debug View（含 Emissive/AO）与 `GpuFrameTimings::skyboxMs`；材质编辑共享/单实例覆写、多字段失败保留旧版及不触发 `SceneOutline` 重建 |

## 2. 同步扩展与回归的既有 CTest 用例

- `rhi-descriptor-heap-scene-layout`：更新 339 图像槽布局断言（每帧 6 附件槽 + 4 环境槽 + 2 阴影 + 65 Overlay）。
- `render-presentation-spec`：更新 4 目标 GBuffer（`EmissiveAo` `Rgba16Sfloat`）、40B 探针布局与 `decodeGBufferProbes` 解码 Emissive/AO 断言。
- `render-graph-plan`：覆盖 `PresentationImage::EmissiveAo`、`PresentationPass::Skybox`（`Depth` `ShaderRead` + `Hdr` `LOAD_OP_LOAD` 非丢弃屏障）、8 种 `DebugViewMode`，以及动态 `environmentSpecularMipCount`（3 层与 6 层每层 6 面子资源全覆盖断言与 `0`/`9` 非法拒绝）。
- `editor-layout-and-selection`：验证 `SceneOutline` 发布期预建（`noexcept` 零分配）、`EditorShell` Hierarchy 树索引缓存稳态零重建、连续材质/变换编辑不使 `SceneOutline` 与 Hierarchy 树索引失效、`buildFontAtlas` 尺寸上限修复及 Sky/Material Inspector 动作生成。
- `runtime-observation-settings`：补齐 `Emissive` / `AmbientOcclusion` Debug View 往返序列化。
- `sample-debug-views-and-overlay`：覆盖 8 通道 Debug View 互斥与 Set/Heap 逐字节一致。
- `sample-showroom-launch`、`sample-installed-package`、`sample-ibl-probes`、`sample-hdr-lighting-probes`、`sample-gbuffer-probes`、`sample-offscreen-viewport-parity`、`sample-editor-workbench`、`sample-four-config-benchmark-parity`：全量零退化，更新 `check_installed_app.py` 产品 Shader 清单纳入 `skybox.frag.spv`（14 个产品 Shader）。

## 3. 门禁与观测指标

- 开发切片期：增量构建 + 针对性 `ctest --test-dir build/Debug -C Debug -R "<用例>" --output-on-failure -j 4`。
- 收口门禁：统一根 `build/` 执行一次 `python scripts/build_checks.py`（Debug + RelWithDebInfo 双配置零警告、全部 CTest 122/122 通过，含 40 项 `gpu` 与 Sync Validation）。
- 性能与诊断记录：在验收报告中记录典型 `.hdr` 解码耗时、CPU IBL 烘焙总时长、主线程发布峰值及关闭新材质/天空盒时展示室基线帧时间差值。
