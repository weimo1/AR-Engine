<!-- Generated from proposal.md; source-sha256: 4c62b99823e756649b55128676e1b444d868842edb642cd2c9437933a2658a5b. Do not edit. -->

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
