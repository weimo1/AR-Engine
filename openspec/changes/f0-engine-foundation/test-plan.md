# F0 验证计划

## F0-1：Shader 工程、产物身份与 CLI 清理

| 用例名 | 类型 | 覆盖内容 |
| :--- | :--- | :--- |
| `shader-build`（更新） | CPU / CMake | 校验当前配置 `${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/` 全部 26 个 `.spv` 经 `spirv-val` 通过，且 `shader-manifest.json` 字段完整、真实文件哈希与 `spirv_sha256` 一致 |
| `shader-build-pipeline`（新增） | CPU / Python | 1）宏插入顺序无关产生一致 `logical_variant_id`；2）多层传递 `#include`（A→B→C）修改触发精确重编并更新 `artifact_identity`；3）故意注入非法 SPIR-V/校验失败时保留既有已发布好 `.spv` 与清单；4）同生成树 Debug（`-g`）与 RelWithDebInfo（`-O`）产物配置隔离且 `cmake --install --config` 严格取到指定配置；5）非法/冲突宏与缺失 include 被显式拒绝 |
| `app-paths-and-showroom-cli`（扩展） | CPU / Catch2 | 新增显式 `--output` 绕过默认目录回退探测断言，以及 `selectDefaultOutputDirectory` 的 `USERPROFILE` 中间级回退直接断言 |
| `sample-installed-package`（更新） | GPU / Python | `verify_installed_layout` 增加“安装目录初始无 `output/`”断言，并继续以独立白名单校验 13 个产品 Shader 与双路径出图 |

## F0-2：依赖、Tracy、JobSystem 与并发日志

| 用例名 | 类型 | 覆盖内容 |
| :--- | :--- | :--- |
| `core-job-system-and-log-ring`（新增） | CPU / Catch2 | `JobSystem` 多线程与 `workerCount == 0` 对跑同一后台资产解码任务、途中取消与场景代数丢弃、worker 退出后 `DiagnosticSession::finish()` 完整性、并发 `emit` 与定容环形日志缓冲截断语义 |
| `AR_ENABLE_TRACY=ON/OFF` 联编检查 | Build | 验证两种开关均可 0 警告编译；默认 `OFF` 安装包保持零第三方 DLL |

## F0-3：层级场景稳定 ID 与迁移

| 用例名 | 类型 | 覆盖内容 |
| :--- | :--- | :--- |
| `scene-hierarchy-and-migration`（新增） | CPU / Catch2 | v1 展示室无损迁移、父节点变换向子节点世界矩阵与提取结果传播、`setParent(KeepLocal/KeepWorld)`、环与无效父引用拒绝、实例 `visible`/`castShadows` 持久化及 v2 保存重开往返一致 |
| 既有全量回归 | CPU + GPU | 双配置全量 CTest（含展示室、阴影、四配置基准与独立安装包）0 警告全绿 |
