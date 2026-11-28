# F0 技术设计

代码职责、现有接口与待补的并发/发布验证见[详细基础方案](../../../docs/第二阶段/F0基础与并发.md)，后续视口与画质共用的诊断契约见[架构接口与诊断](../../../docs/第二阶段/架构接口与诊断.md)。

## 1. 子切片边界与模块依赖

F0 按 `F0-1 → F0-2 → F0-3` 三个独立可定位子切片实施，不改变 `core ← rhi ← render` 与 `ar_scene` 不链接 `ar_assets` 的既有边界：

```mermaid
flowchart LR
  S["F0-1: cmake/ArShaders.cmake\nscripts/compile_shader.py\nshaders/shaders.json + common/"] --> B["${CMAKE_BINARY_DIR}/shaders/<CONFIG>/\n*.spv + shader-manifest.json"]
  C["F0-2: ar_core\nProfile.h + JobSystem + 环形日志"] --> RT["ar_runtime\n请求代数取消与关闭汇合"]
  SC["F0-3: ar_scene\nEnTT 层级 + 稳定 uint64_t ID"] --> RT
```

## 2. F0-1：Shader 声明式构建与产物身份

### 2.1 清单与共享头
- **清单**：`shaders/shaders.json`（`schema_version: 1`），列出全部 26 个具名变体：`id`、`source`、`stage`、`entry`、`target_env`、`defines`（映射）、`extra_flags`、`product`（布尔，标记 13 个产品 Shader）。
- **共享目录**：`shaders/common/`（首个抽离 `static_scene_types.glsl` 与 `reverse_z.glsl`），`glslc` 固定传入 `-I shaders` 与 `-I shaders/common`。
- **配置隔离**：所有 `.spv` 与 `shader-manifest.json` 输出到 `${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/`；`Debug` profile 附加 `-g`，`RelWithDebInfo`/`Release` profile 附加 `-O`，避免同一生成树双配置构建互相覆盖。

### 2.2 双重身份与传递 include 追踪（兼容 VS MSBuild）
- 当前实现选择由 `scripts/compile_shader.py` 收集依赖并计算内容身份，由每次构建的轻量检查决定是否调用编译器。Visual Studio 生成器的 DEPFILE 支持应按固定 CMake 版本核对，本方案不以“VS 不支持”作为选择脚本的依据。脚本当前按字面量 include 收集依赖，其支持子集与中断恢复验证见详细基础方案。执行流程为：
  1. 解析 C++ 绑定容量常量（`SetBindingLimits.h`）并与清单宏合并，按 key 排序归一化，拒绝重复/冲突宏与非法宏名；
  2. 递归解析每个源码中的 `#include "..."`（含多级传递 include），拒绝缺失头文件与循环 include，收集有序传递依赖文件及其 SHA-256；
  3. 计算 **逻辑变体身份 `logical_variant_id`** = `sha256(canonical({id, source, stage, entry, target_env, canonical_defines, extra_flags}))`；
  4. 计算 **输入指纹 `input_fingerprint`** = `sha256(canonical({logical_variant_id, profile, profile_flags, glslc_version, spirv_val_version, source_sha256, includes_sha256}))`；
  5. 若已发布 `.spv` 存在、其真实字节 SHA-256 与清单记录一致且 `input_fingerprint` 未变，则跳过重编；否则并行编译至 `<id>.spv.<pid>.tmp` → 运行 `spirv-val --target-env <env>` → **双成功后**计算 `spirv_sha256` 与 **实际产物身份 `artifact_identity`** = `sha256(canonical({input_fingerprint, spirv_sha256}))`，通过 `os.replace` 原子发布并写出 `shader-manifest.json`；
  6. 编译或 `spirv-val` 任一失败时删除 `.tmp`、输出完整错误诊断、返回非零退出码，**绝不覆盖已发布的好 `.spv` 与有效清单**。
- `install(FILES ...)` 按 `${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/<product>.spv` 安装产品 Shader，并同步在 `tests/triangle/check_installed_app.py` 保留独立的 13 产品 Shader 白名单及“全新安装树不含 `output/`”断言。

### 2.3 `main.cpp` CLI `--output` 先行解析
- 在 `AppPaths` 新增 `extractExplicitOutputArg(args)`（纯函数）：`wmain` 先扫描参数，若含显式 `--output` 则绕过 `defaultOutputDirectoryFor(*exeDir)` 直接解析与校验显式路径；未提供 `--output`（或 `--benchmark`）时才求值便携优先默认回退链。

## 3. F0-2：ADR-0007 依赖、Tracy、`JobSystem` 与并发日志关闭协议

- **依赖**：`vcpkg.json` 补齐 `tracy`、`imgui[docking-experimental]`、`imguizmo`；新增 `option(AR_ENABLE_TRACY "..." OFF)`，第三方头统一 `SYSTEM` 引入。
- **关闭与所有权协议**：
  - `DiagnosticSession::emit` 内部加轻量锁并写入定容内存环形缓冲（默认 2,048 条），提供只读快照拷贝接口；
  - `core::JobSystem` 持有固定数量 worker 线程（`workerCount == 0` 时在调用线程同步执行），任务仅捕获值数据、`CancelToken` 与请求代数，不持可变场景或诊断会话裸引用；
  - 会话关闭顺序：`stopAccepting()` → 递增场景代数并置取消 → `shutdown()`（现有 JobSystem 接口，汇合 worker）→ 丢弃过期代数结果 → GPU 资源按完成条件退役 → `DiagnosticSession::finish()`。普通场景切换只取消旧场景请求并递增代数，线程池可继续存活。

## 4. F0-3：层级化 `scene` 与稳定 ID

- 内部继续使用 `EnTT`，但所有外部 API、父子引用与 JSON 持久化统一使用非零 `uint64_t` 稳定 `ObjectId`；`ar_scene` 维持仅依赖 `EnTT`、`nlohmann_json`（及按需 `ar_core` 错误类型），**不链接 `ar_assets`**。
- 组件集限定为真实消费项：`Name`、`Hierarchy(parent, children)`、`Transform(position, quaternion rotation, scale, cached worldMatrix)`、`MeshRenderer(assetRef, visible, castShadows)`。
- 迁移与校验：v1 场景无 `parent` 字段自动迁移为 `parent = 0`（根节点）；v2 加载或 `setParent` 时遍历祖先链拒绝自环、祖先环与不存在的 `parent`；`setParent(id, newParent, KeepLocal | KeepWorld)` 显式处理变换守恒。
