<!-- Generated from proposal.md; source-sha256: 38444b52658ff804e477f6ac83a9549659a5d83590264c43f1c462a67f9341d1. Do not edit. -->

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
