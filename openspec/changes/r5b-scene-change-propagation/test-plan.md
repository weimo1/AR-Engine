# R5b 验收

- T85：scene-hierarchy-and-migration，含初始 Added、父节点移动仅对应子树、冻结快照、准备后编辑再确认旧快照、放弃与重试、跨场景/旧基线/移动后源批次拒绝、相同或非法输入不升版、名称/可见性标记、重挂载与保存重开。
- 回归：scene-static-roundtrip、既有层级/KeepWorld/循环拒绝、公开头；必要时扩大到相机与产品场景，但不以这些用例冒充新批次已产品接线。
- T87–T88：RenderWorld 局部记录、主/阴影视图一致及慢槽补传另随接线补齐，不计入 T86 通过范围。

- T86：scene-hierarchy-and-migration 新增 Runtime 消费用例：14 节点场景移动父节点只提取对应 3 节点；拒绝保留旧输入、权威回滚及未确认变化，重试后清除；回调内重入 visibility/open 拒绝；相同值不回调且计数 0；隐藏恢复计数 1、稳定 ID 与保存重开。回归包含共享/独立材质、像素和编辑器，不宣称 RenderWorld 不再接完整候选。

- T87：render-world-env-transactional-swap 增加 Heap/Set delta 用例，核对 160B 主/阴影实例、0 材质及几何/纹理复制、慢槽旧值、冻结快照、非法/注入失败保旧、活跃帧拒绝、隐藏恢复代数失效、共享材质 128B、陌生资产拒绝。sample-skybox-and-pbr-parity 在产品入口增加纯父组+两个实例，一次移动主实例 320B/阴影实例 160B，两槽画面相同、恢复逐字节一致、Set/Heap 移动画面逐字节相同；初始未准备隐藏节点首次显示走完整候选。原共享/独立材质像素与局部字节断言继续执行。

最终验证：t87-full-gate.log 保存首次 Debug C4324 停止；修复后 t87-final-gate.log 为 12 条成功命令，Debug 使用 build-Debug.log 增量构建（不采用修复前 clcmd-Debug.log），RelWithDebInfo 使用 clcmd-RelWithDebInfo.log 干净构建；两配置 CTest 各 179/179、无失败/跳过，identity/verify-inputs 均通过。
