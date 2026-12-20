# 引擎应用层与基础系统接口重构

## 范围

沿编辑交互、启动配置、资产交付、场景发布、帧提交与基础契约真实调用链收敛接口所有权、事务边界与失败语义。保留已稳定的 Pass、Shader、RenderGraph 与双后端绑定架构。详见[技术方案](../../../docs/架构重塑/引擎应用层与基础系统接口技术方案.md)。阶段进度见 [TASK](../../../TASK.md)。

## Capabilities

- `app-and-core-interfaces`：编辑器、平台、运行时、场景、资产、帧提交与核心基础系统的接口及事务契约。

<!-- AR:CONTRACT capability=app-and-core-interfaces -->
## Purpose

让开发者沿应用入口即可回答状态所有者、输入有效期、失败点、失败保留版本与结果交接归属。

## ADDED Requirements

### Requirement: 编辑器动作、最小权限与保存回执

系统 SHALL 通过两阶段事务应用相机聚焦与重置，限制叶子命令仅访问所需权限视图，并由当前修订的帧内编辑回执唯一裁决保存许可。

#### Scenario: 聚焦拒绝与 Pending 连续保存
- **WHEN** 运行时拒绝相机聚焦更新，或在异步命令 Pending、活动预览或回执陈旧时触发保存
- **THEN** 相机保留旧状态且不提示成功，异步命令同轮仅推进一次，非法或陈旧保存被拒绝且不推进保存点。以 render-free-camera、editor-material-transactions、editor-scene-picking-and-gizmo 和 sample-editor-workbench 验证

### Requirement: 单次输入消费与启动配置解析

系统 SHALL 明确同帧事件的单次采样与失焦释放规则，以具名启动入口解析配置并隔离探测与正常产品运行路径。

#### Scenario: 同轮事件消费与失焦释放
- **WHEN** 交互帧已采样平台事件并发生窗口失焦、队列溢出或使用不同启动配置进入会话
- **THEN** 同轮不二次抽干事件队列，失焦后释放按键和光标捕获，启动配置解析保持原默认值与优先级。以 platform-input-state、editor-input-routing 和 editor-render-config 验证

### Requirement: 资产四名额滑动窗口与阻塞边界

系统 SHALL 在资产加载四名额上限内按单项完成立即补位，区分作业、订阅和版本寿命，并隔离同步阻塞入口。

#### Scenario: 慢首项与第五项补位
- **WHEN** 五项资产加载中首项暂停而第二至第四项先完成，或加载中途发生取消与切场景
- **THEN** 任一时刻在途数不超过四且第五项在空位释放后立即补位，取消或切场景不污染新状态。以 assets-static-gltf、assets-immutable-and-versions 和 scene-hierarchy-and-migration 验证

### Requirement: 场景发布统一确认与帧提交交接

系统 SHALL 统一场景完整替换与增量编辑的错误来源和最后确认边界，并在帧提交前后严格区分未提交取消、已提交保护与呈现重建。

#### Scenario: 发布失败保旧与提交后呈现异常
- **WHEN** 候选场景发布被后端拒绝，或主帧 GPU 提交成功后发生呈现失败与视口重建
- **THEN** 旧场景的选区、修订、相机和画面保持不变，已提交资源按真实完成点保护且不提前退役。以 scene-static-roundtrip、sample-static-scene-heap-gbuffer、sample-resize 和 render-frame-capture 验证
<!-- /AR:CONTRACT -->

## 验收

N1–N7 按技术方案第 8 节分批交付并补充针对性回归，N5 仅建立编辑成本测量方案并将存储改造留待 T134 实测决定。最终双配置全量门禁由用户执行，阶段结束后按固定提交范围统一评审。
