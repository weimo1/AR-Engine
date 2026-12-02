# R5b 验收

- T85：scene-hierarchy-and-migration，含初始 Added、父节点移动仅对应子树、冻结快照、准备后编辑再确认旧快照、放弃与重试、跨场景/旧基线/移动后源批次拒绝、相同或非法输入不升版、名称/可见性标记、重挂载与保存重开。
- 回归：scene-static-roundtrip、既有层级/KeepWorld/循环拒绝、公开头；必要时扩大到相机与产品场景，但不以这些用例冒充新批次已产品接线。
- T87–T88：RenderWorld 局部记录、主/阴影视图一致及慢槽补传另随接线补齐，不计入 T86 通过范围。

- T86：scene-hierarchy-and-migration 新增 Runtime 消费用例：14 节点场景移动父节点只提取对应 3 节点；拒绝保留旧输入、权威回滚及未确认变化，重试后清除；回调内重入 visibility/open 拒绝；相同值不回调且计数 0；隐藏恢复计数 1、稳定 ID 与保存重开。回归包含共享/独立材质、像素和编辑器，不宣称 RenderWorld 不再接完整候选。
