# F0：第二阶段基础建设（Shader 工程、并发观测底座与层级场景）

依据 [第二阶段架构与开发计划](../../../docs/archive/2026-12-05/路线规划/第二阶段架构与开发计划.md) 与 [ADR-0007](../../../docs/adr/0007-基础构建与第三方依赖选型.md)，本变更在 P7 冻结基线（`f66ffcc`）之上分三个独立可验收子切片打牢第二阶段基础设施，共用 F0 双配置门禁与 DSH 独立评审：

1. **F0-1 · Shader 声明式构建、产物身份与配置隔离（首刀）**：
   - 将着色器编译从 `examples/triangle/CMakeLists.txt` 抽离到 `cmake/ArShaders.cmake`、`shaders/shaders.json` 与 `scripts/compile_shader.py`，建立 `shaders/common/` 共享头文件目录。
   - 严格区分**逻辑变体身份**（pass/stage/入口/目标环境/规范宏）与**实际产物身份**（含传递 `#include` 哈希、编译配置 profile、`glslc`/`spirv-val` 工具版本与最终 SPIR-V SHA-256）；输出按配置隔离至 `${CMAKE_BINARY_DIR}/shaders/<CONFIG>/` 并生成 `shader-manifest.json`。
   - 校验通过后原子发布，失败时不破坏已有好产物；保留 `check_installed_app.py` 独立 13 产品 Shader 安装白名单校验。
   - 顺手收敛两项 P7 非阻断待办：`main.cpp` 先解析 `--output` 再求值默认输出目录；`check_installed_app.py` 断言全新安装树不含预存 `output/`。
2. **F0-2 · ADR-0007 依赖补齐、Tracy、`core::JobSystem` 与并发环形日志**：
   - 在 `vcpkg.json` 补齐 `tracy`、`imgui[docking-experimental]`、`imguizmo`（全部走 `x64-windows-static-md` 静态链接与 `SYSTEM` 头文件包含）。
   - 新增开关 `AR_ENABLE_TRACY`（默认 `OFF`）与 `core/Profile.h` 剖析宏；落地 `core::JobSystem`（固定 worker 池、`submit`/`parallelFor`/`waitAll`/取消令牌/`workerCount == 0` 同步退化）与线程安全 `DiagnosticSession` 有界内存环形日志缓冲，并明确“停提交 → 递增代数取消 → 等 worker 退出汇合 → 丢弃过期结果 → GPU 退役 → `finish()` 诊断”的关闭协议。
3. **F0-3 · 层级化 `scene`（稳定 ID、v1→v2 迁移与环拒绝）**：
   - 保留现有非零 `uint64_t` 稳定 `ObjectId`（EnTT entity 仅作内部运行时句柄），`ar_scene` 维持不链接 `ar_assets`。
   - 落地最小真实组件集：`Name + Parent/Hierarchy + Transform + MeshRenderer`（含实例级 `visible`/`castShadows`），支持 v1 无父节点迁移为根、v2 拒绝自环/祖先环与失效父引用、重设父节点支持保留局部或世界变换，打通“展示室打开 → 编辑父节点 → 子节点/剔除/阴影同步更新 → 保存重开”。

非目标：不在 F0 引入 E2 Docking 面板/离屏视口、不引入独立渲染线程或 GPU 多队列、不在 F0-3 提前创建尚未消费的 `PointLight`/`Sky`/`PostProcess` 空壳组件。

<!-- AR:CONTRACT capability=engine-f0-foundation -->
## Purpose

建立第二阶段所需的三项基础工程底座：配置隔离且产物可追溯的声明式 Shader 构建管线、带明确关闭与取消协议的线程池/并发环形日志/可选 Tracy 剖析底座，以及向下兼容 v1 的层级化稳定 ID 场景数据模型。

## ADDED Requirements

### Requirement: 声明式 Shader 构建、双身份可追溯与失败保护

Shader 构建系统 SHALL 从单一声明式清单驱动 `glslc` 编译与 `spirv-val` 校验，递归追踪传递 `#include` 依赖，输出按构建配置隔离的 SPIR-V 产物及清单（区分逻辑变体身份与实际产物身份），并仅在校验通过后原子发布；编译或校验失败 SHALL 保留既有已发布好产物且返回非零退出码。

#### Scenario: 传递 include、产物身份、失败保护与双配置安装隔离
- **WHEN** `shader-build-pipeline` 测试执行声明式编译、修改多层传递 `#include` 头文件、故意触发 `spirv-val` 失败，以及在同一构建树下交替构建 Debug 与 RelWithDebInfo 并分别安装
- **THEN** 相同宏不同声明顺序产生一致的逻辑变体身份、传递头文件修改触发精确重编并更新产物身份、`spirv-val` 失败后既有好产物与清单保持完整可辨认、安装包严格取到对应配置构建的 13 个产品 Shader 且初始不含 `output/` 目录

### Requirement: 显式 `--output` 优先于默认回退探测

`ar_engine` SHALL 在求值默认输出回退链前先解析命令行显式 `--output` 参数；当显式 `--output` 已提供且有效时，即使默认候选目录均不可写，程序仍 SHALL 正常使用该显式输出目录。

#### Scenario: 显式输出绕过不可写默认回退与 USERPROFILE 中间级回退
- **WHEN** `app-paths-and-showroom-cli` 验证显式 `--output` 提取、`USERPROFILE` 中间级回退以及 `selectDefaultOutputDirectory` 优先级
- **THEN** 显式 `--output` 不触发默认候选目录创建或失败，且 `USERPROFILE` 中间级在 `<exeDir>/output` 与 `LOCALAPPDATA` 不可写时被准确选中

### Requirement: 固定线程池、并发环形日志与有序关闭协议

`ar_core` SHALL 提供开关化 Tracy 剖析宏（`AR_ENABLE_TRACY` 默认 `OFF`）、有界固定线程池 `JobSystem`（支持取消与 `workerCount == 0` 同步模式）以及线程安全的 `DiagnosticSession` 内存环形日志缓冲；后台资产任务在场景切换或会话关闭时 SHALL 按请求代数丢弃过期结果，并保证全部 worker 退出汇合后才执行 `DiagnosticSession::finish()`。

#### Scenario: 后台资产解码取消、单线程等价与环形日志并发读取
- **WHEN** `core-job-system-and-log-ring` 使用多线程池与 `workerCount == 0` 分别执行后台资产解码、途中取消/递增场景代数并关闭会话
- **THEN** 过期结果被安全丢弃、所有 worker 退出后诊断完整收尾、内存环形缓冲无界增长受控且不丢失最后错误分类

### Requirement: 层级化场景稳定 ID、环拒绝与 v1 兼容写回

`ar_scene` SHALL 维持不依赖 `ar_assets`，沿用非零 `uint64_t` 稳定对象标识实现 `Name + Parent + Transform + MeshRenderer` 层级场景模型，将 v1 场景无缝迁移为根节点，显式拒绝环与失效父引用，并支持重设父节点时选择保留局部或世界变换。

#### Scenario: v1 展示室迁移、父节点变换传播与保存重开
- **WHEN** `scene-hierarchy-and-migration` 加载 v1 展示室、建立父子层级、编辑父节点变换、校验非法环/失效父引用并保存重开
- **THEN** 子节点世界变换正确传播至渲染提取、剔除与阴影输入，环与无效父引用返回明确错误，保存重开后层级、稳定 ID 与世界变换完全一致
<!-- /AR:CONTRACT -->
