# 变更：CI 与工程验证体系重构（CI-1–CI-4）

## 问题与范围

T123–T129 全引擎架构重构与 T130 工程交付完成后，GitHub Actions 工作流（`.github/workflows/p0-cpu-build.yml`）及相关验证脚本仍沿用 P0 阶段命名，且存在工具安装脚本内联在 YAML、双配置测试清单重复维护、架构边界规则硬编码、以及缺少统一 CI Summary 等可维护性问题。

本变更聚焦工程基础设施（不修改渲染算法与编辑器业务），按四个可独立提交的切片完成重构：

1. **CI-1（命名治理、工作流组织与触发范围）**：将 `p0-cpu-build.yml` 迁至 `engine-ci.yml`，划分为 `Code Quality`、`Project Validation`、`Windows Build & Tests`、`CI Summary`；抽离工具安装脚本至 `scripts/ci/`；优化纯文档变更（含 `README.md`/`README.zh-CN.md`）触发范围且默认保守构建。
2. **CI-2（架构规则表与工程完整性检查）**：新增 `workflow/architecture-rules.json` 声明式模块依赖、第三方实现泄漏、Pass 自治与废弃聚合头回流规则，由 `scripts/check_cpp_quality.py` 加载执行；新增 `scripts/validation/project_integrity.py` 接入 `workflow.py ci`，复用公开头 1-to-1 覆盖校验并补齐 Shader Manifest、CMake 源文件登记与配置一致性检查。
3. **CI-3（测试契约去重、构建脚本与工具链整理）**：清退 `p0-*` 阶段命名（`workflow/toolchain.json`、`workflow/build-checks.json`、`scripts/ci/check_toolchain.py`、`scripts/validation/build_identity.py`、`scripts/validation/build_validation.py`、`build/logs/validation/`）；在 `build-checks.json` 引入共享 `test_contract` 消除双配置重复测试清单，并新增 `scripts/validation/test_inventory.py` 基于 `ctest --show-only=json-v1` 交叉校验测试注册与 GPU 标签一致性。
4. **CI-4（CI Summary、失败诊断与文档验证）**：新增 `scripts/ci/write_summary.py` 在任意前置状态（通过/失败/跳过/取消）下生成结构化 GitHub Actions Job Summary，补齐 Python 单元测试与文档同步。

## Capabilities

- `ci-engineering-validation`：长期可维护的引擎 CI 工作流、声明式架构边界门禁、共享测试契约与结构化结果摘要。

## 行为与验收

<!-- AR:CONTRACT capability=ci-engineering-validation -->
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
<!-- /AR:CONTRACT -->

## 影响与验收依据

- **主责范围**：`.github/workflows/engine-ci.yml`、`scripts/`、`workflow/`、`CMakeLists.txt`、`cmake/ArBuildIdentity.cmake`、`tests/CMakeLists.txt`、`README*.md`、`TASK.md`。
- **检查办法**：每切片执行对应 Python 单元测试与 `python scripts/workflow.py ci`；收口由用户在原生终端执行双配置 `python scripts/build_checks.py` 并进行统一 DSH 独立评审。
