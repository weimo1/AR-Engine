<!-- Generated from proposal.md; source-sha256: 89a002ddfb20c676827de66d77c3509d301b61e54b9b52ecc60344c6fe143f0e. Do not edit. -->

## Purpose

建立不依赖历史 P0 阶段命名的长期引擎 CI 与工程验证体系，以声明式规则机械守护模块依赖、头文件与 Pass 边界、Shader Manifest 与公开头覆盖以及 CTest 注册一致性，同时保持公开命令行入口稳定与本地 GPU / 云端 CPU 清晰边界。

## ADDED Requirements

### Requirement: 统一 Engine CI 工作流与保守构建触发范围（CI-1）
仓库 SHALL 使用 `.github/workflows/engine-ci.yml` 组织 `Code Quality`、`Project Validation`、`Windows Build & Tests` 与 `CI Summary` 四个阶段，工具安装逻辑 SHALL 抽离至 `scripts/ci/` 并复用统一版本配置，仅纯文档/OpenSpec/README 改动时跳过 Windows 构建，未知或新增文件默认保守构建。

#### Scenario: 工作流结构、工具安装与触发范围验收
- **WHEN** 仅修改 `README.md`/`README.zh-CN.md`/`docs/**`/`openspec/**`/`TASK.md`、修改源码/构建脚本或触发 `workflow_dispatch`
- **THEN** 纯文档改动跳过 Windows 构建，源码/构建/未知文件或手动触发均执行完整 Windows 构建与测试，且 CMake/Vulkan SDK 安装从 `workflow/toolchain.json` 读取版本与 SHA256

### Requirement: 声明式架构规则与项目完整性校验（CI-2）
`scripts/check_cpp_quality.py` SHALL 从 `workflow/architecture-rules.json` 加载模块依赖、公开头第三方实现防泄漏、Pass 自治与废弃聚合头回流规则；`scripts/workflow.py ci` SHALL 执行 `scripts/validation/project_integrity.py`，校验公开头 1-to-1 探针覆盖、Shader Manifest 完整性与 CMake 源文件登记。

#### Scenario: 架构边界违规与工程完整性回归验收
- **WHEN** 运行 `scripts/tests/test_check_cpp_quality.py`、`scripts/tests/test_project_integrity.py` 及 `python scripts/workflow.py ci`
- **THEN** 相对路径绕过、反向依赖、公开头泄漏 Vulkan/EnTT/ImGui、废弃聚合头回流、遗漏 Shader/探针/CMake 源文件均被准确拒绝，当前仓库全部通过

### Requirement: 共享测试契约与 CTest 注册交叉验证（CI-3）
`workflow/build-checks.json` SHALL 通过共享 `test_contract` 统一声明 `required_cases` 与 `gpu_cases` 并展开到双配置 CTest 命令；`scripts/validation/test_inventory.py` SHALL 基于 `ctest --show-only=json-v1` 校验实际注册用例与预期契约无缺失、无重复、无未登记且无 GPU 标签漂移；公开入口 `scripts/build_checks.py` 与 `scripts/dev.py` SHALL 保持兼容。

#### Scenario: 测试契约展开、漂移拦截与脚本迁移验收
- **WHEN** 运行 `scripts/tests/test_build_validation.py`、`scripts/tests/test_test_inventory.py` 及本地 `python scripts/build_checks.py`
- **THEN** 共享契约正确展开并保持 `--no-gpu` 过滤语义，缺失用例或 GPU 标签漂移被明确拦截，双配置干净构建与 166/166 CTest 全过

### Requirement: 全状态结构化 CI Summary（CI-4）
`scripts/ci/write_summary.py` SHALL 汇总 Commit SHA、Build ID、工具链、缓存命中、双配置构建耗时/告警/测试计数、GPU 排除说明、失败命令与失败用例及证据位置，并在前置 Job 失败、取消或合法跳过时准确区分并展示原因。

#### Scenario: 正常、失败与跳过状态摘要生成验收
- **WHEN** 运行 `scripts/tests/test_ci_summary.py` 覆盖全绿、构建失败、测试失败与纯文档合法跳过四种输入
- **THEN** 生成的 Markdown Summary 准确呈现各项指标与状态原因且不因缺失中间产物崩溃
