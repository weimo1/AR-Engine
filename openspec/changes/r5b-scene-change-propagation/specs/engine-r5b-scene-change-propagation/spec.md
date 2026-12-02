<!-- Generated from proposal.md; source-sha256: 17a661a8bbd6b642ef1a8bd7f7b420b594cc21565644bd63e7c2e722ef6dc008. Do not edit. -->

## Purpose

权威场景生成按稳定 ID 的组件变化快照，移动父节点只标记对应子树。消费者失败可重试，确认旧快照不得丢失快照之后的新编辑。

## ADDED Requirements

### Requirement: CPU 变化与消费确认

StaticScene SHALL 持有场景修订、已确认修订及按组件合并的待消费变化；提供只读拥有式批次。加载产生全部节点初始 Added/WorldTransform，变换、层级、名称、可见性成功编辑分别产生对应标记，无效或相同值修改不推进修订。世界矩阵计算不得清除待消费事实。

#### Scenario: 父节点修改、延迟确认与重试
- **WHEN** 运行 scene-hierarchy-and-migration 中的变化快照用例
- **THEN** 初始节点、子树传播、冻结值、放弃重取、快照后编辑、旧基线与跨场景确认、移动后源批次失效、无效编辑及保存重开符合设计，既有层级用例不退化

### Requirement: 持久数据与模块边界

变更批次 SHALL 不包含 EnTT、GPU 句柄或资产像素；NodeId、名称、父子及本地变换继续使用现有文件格式。批次消费状态 SHALL 不写入场景文件。T85 不宣称 Runtime 或 GPU 已按变更批次消费。
### Requirement: Runtime 可重试增量提取

Runtime SHALL 在打开成功后确认初始场景批次；编辑时仅根据待变化节点及明确受影响的材质节点构建新的渲染值，保留既有完整 StaticRenderInput 回调。下游拒绝时不替换活动输入、不确认批次，并按现有编辑接口回滚权威值；下次提取合并未确认变化。回调中重入打开或编辑 SHALL 拒绝，避免确认正在变化的版本。

#### Scenario: 子树提取、拒绝后重试与产品兼容
- **WHEN** 运行 scene-hierarchy-and-migration 中的 Runtime 增量消费用例和既有场景/材质回归
- **THEN** 父节点编辑只处理对应变化子树、回调失败保留旧输入与未确认事实、重试成功后确认、无变化不调用回调、共享材质与隐藏恢复保留稳定 ID；准备回调内编辑拒绝，旧快照不变
