# 全引擎封装与接口重构

## 范围

沿真实调用链减少重复决策，明确错误、借用和提交时点。保持单库、图同步、Shader ABI 和双绑定。详见[技术方案](../../../docs/架构重塑/分层改进/13-全引擎封装与接口设计.md)。阶段进度见 [TASK](../../../TASK.md)。本次不实现新效果或更换后端。

## Capabilities

- `engine-api-encapsulation`：渲染、运行时和编辑器的接口及所有权约束。

<!-- AR:CONTRACT capability=engine-api-encapsulation -->
## Purpose

统一图资源访问、几何录制、场景发布和提交恢复的接口，保留必要的渲染与编辑决策。

## ADDED Requirements

### Requirement: 输入契约和构图错误

系统 SHALL 在构图时校验资源用途及容量，指出出错字段，并在注册失败时传播首错。图句柄、令牌及回调不得跨越规定的生命周期。

#### Scenario: 坏输入和失败构图
- **WHEN** 向已准备的 Skybox 提供不匹配深度或向构图入口注入注册失败
- **THEN** 调用者得到原分类和可定位原因，不能消费未写输出，取消后下帧可重试。以 render-skybox-background-parity 和 render-graph-gpu-exec-and-rollback 验证

### Requirement: 几何与效果声明

系统 SHALL 为 GBuffer 和 Shadow 统一选择直接、已知数量分批与计数绘制，声明和录制消费同一计划。各效果保留自己的附件、清值、资源范围和着色策略。

#### Scenario: 计数和资源范围
- **WHEN** 已知数量跨越单批上限，或可见数与实际发射数不同，并在主视图与阴影中使用相同网格
- **THEN** 绘制数、偏移、深度与原契约一致，无额外无用依赖。以 render-gbuffer-direct-indirect-parity、render-shadow-depth-parity、render-gtao-parity 验证

### Requirement: 资产交付与编辑发布

系统 SHALL 只允许当前有效的候选在准备成功后推进场景状态和编辑历史，订阅取消不影响其他有效订阅者。

#### Scenario: 异步编辑被拒绝或过期
- **WHEN** 创建网格未完成时切场景，或后端拒绝场景编辑
- **THEN** 旧结果不污染新场景，失败保留原有输入与历史。以 assets-static-gltf、scene-hierarchy-and-migration 和 sample-editor-workbench 验证

### Requirement: 帧生命周期和可观察结果

系统 SHALL 区分未提交预约、实际 GPU 提交和呈现结果，按完成点保护在途资源，编辑器关闭前停止未完成编辑。

#### Scenario: 已提交后呈现失败
- **WHEN** 主帧提交成功后发生呈现失败或需要重建窗口资源
- **THEN** 不得回滚已提交使用记录、提前复用或重复提交。以 render-world-multiframe-no-hazard、sample-resize 和 render-graph-zero-heap-steady-state 验证相关路径并补缺失反例
<!-- /AR:CONTRACT -->

## 验收

A1–A8 按技术方案第 6 节逐项验证，保留自动化证据和未覆盖项。最终按固定差异统一评审。若需要新增模块、公开 ABI 变化或改变对外行为，先列影响与替代方案。
