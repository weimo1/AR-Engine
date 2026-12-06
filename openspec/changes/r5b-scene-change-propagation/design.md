# R5b：场景变化传播设计

## 状态与依据

依据 [场景分册](../../../docs/架构重塑/05-scene与assets.md)、[总体路线](../../../docs/archive/2026-12-05/路线规划/全引擎架构重塑总方案.md) 与 [模块方案](../../../docs/modules/scene/README.md)。T85/T86 已独立评审通过；T87 已接入产品 delta 并独立评审 PASS（0cf79183）；T88 已由用户确认验收通过。

## 职责与非目标

scene 持有权威数据、世界变换缓存及未确认的变化事实；Runtime 是唯一 Extract 确认者。render 管运行期句柄、GPU 表及在途帧槽。T85 不修改 GPU ABI、不拆资产、不扩大到多消费者日志或运行期节点增删。

## 模块关系与依赖

```mermaid
flowchart LR
  Runtime --> Scene[StaticScene]
  Runtime --> Render[RenderWorld]
  Scene --> Private[私有 EnTT 与 JSON]
```

上图为调用依赖，scene 不反向依赖 runtime/render。现有非零 uint64 节点 ID 持久化，避免在未迁文件和调用者前替换成新 UUID。

## 稳定契约与所有权

SceneChangeFlags 覆盖 Added、Name、LocalTransform、WorldTransform、Hierarchy、Visibility。SceneChange 拥有 SceneNode 值及列主序世界矩阵。SceneChangeBatch 不可复制、可移动，提供只读 span 与 base/revision。私有共享身份令牌只用于同一场景校验，不代表实体身份；场景移动后令牌仍随 Data 保留，移动后的源批次不可确认。

prepareChanges 重算所需派生矩阵并复制快照，不清除事实。acknowledgeChanges 要求身份匹配、base 等于当前确认版本、base<=revision<=当前修订；只清除该快照版本及以前的条目。快照后再次修改的条目保留合并标记，允许保守重复通知，禁止丢更新。单个 Runtime 确认者，不提供多订阅者广播。

```mermaid
classDiagram
  StaticScene *-- Data
  Data *-- DirtyEntries
  StaticScene ..> SceneChangeBatch : prepare / acknowledge
  SceneChangeBatch *-- SceneChange
  SceneChange *-- SceneNode
```

加载时初始化父子索引，后续重挂载维护索引。变换修改沿对应子树标记，读取 worldMatrix 只更新派生缓存，不消费 DirtySet。prepare 仅枚举待消费 ID，批次按 ID 排序确定输出顺序。相同值、非法输入与失败重挂载不推进修订。

## 关键时序与线程

```mermaid
sequenceDiagram
  participant R as Runtime（后续 T86）
  participant S as StaticScene
  R->>S: setLocalTransform(parent)
  S->>S: version++，标记本节点与后代
  R->>S: prepareChanges()
  S-->>R: 独占不可变批次 V
  alt 下游接受
    R->>S: acknowledgeChanges(V)
  else 下游失败
    R->>R: 保留或丢弃批次，下次重新 prepare
  end
```

owner-thread，与现有场景编辑保持相同串行契约，不在本批引入后台 ECS 访问。CPU 接受与 GPU 分槽提交不是同一确认边界；T86 的提取失败不得先清 scene 变化，T87 再固定 RenderWorld 接受与分槽补传协议。

## 错误与可观测性

沿用 FileError/Validate；跨场景、过期批次、版本耗尽拒绝且不修改确认版本。准备时世界矩阵非有限则返回错误并保留变化。批次 span 借用至批次移动或销毁，不能保留组件地址。

## 验证与实现边界

T85 在既有 scene-hierarchy-and-migration CTest 下新增有业务含义的 CPU 场景，避免逐辅助函数建测试。局部编译 ar_assets_tests/公开头并验证层级、往返与现有场景编辑消费者。无 CMake/依赖变更，不重复全量干净重编；没有 GPU 或性能结论。

## 在途演进

T86 增量 Extract、T87 RenderWorld applyDelta 及像素/上传量、T88 人工验收依次推进；删除、资产引用替换和完整 Scene 命名在真实调用需要时另补契约。当前不把未来接口写成已交付。


## T86：Runtime 增量提取与发布

沿用 StaticSceneSession::Active，保持现有 PrepareRender(const StaticRenderInput&) 调用约定。初次 open 完整解析全部节点/资产，准备初始 SceneChangeBatch，在回调接受后确认批次并一次发布 Active。失败候选不替换当前场景。

编辑先取得 SceneChangeBatch，对每个变化节点用其冻结世界矩阵与节点值更新按 objectId 排序的 draw；逐节点可见性可删除/插回原 ID，资源与材质值来自 Active 的已解析映射。材质值当前仍归 Runtime，按共享/独立材质 ID 明确列出受影响节点，与场景批次合并去重，不伪造 Scene 组件通知。

候选仍拥有完整 StaticRenderInput，以兼容现有 RenderWorld 接口和捕获寿命；复制 draw 向量仍是 O(N)，局部插删也可能移动元素。增量只承诺实际节点提取/矩阵读取的范围，lastExtractionNodeCount 记录最近成功提取处理的节点数，不代表 GPU 上传或 CPU 耗时收益。T87 再引入 render 增量入口。

State 的 publishing 标记只覆盖 PrepareRender 回调；回调可读候选 scene 与仍未替换的已发布 input，二者在准备阶段不保证同版；新渲染值以回调参数为准。回调通过 expected 返回错误，不能重入 open、变换、重挂载、可见性或材质编辑。接受后确认批次并发布输入；失败只回滚编辑权威值，保留变化记录，重试按最终权威值重新提取。通过回滚产生的修订可能被保守再次通知，不表示编辑成功。

无变化时保留原 input，不调用回调、不推进 Runtime revision。初始 open 与后续成功候选更新提取统计；失败不覆盖最近成功统计。本切片不增加 GPU 命令或更改帧槽提交边界。


## T87：产品 delta 与存量资源

StaticSceneDelta 拥有 upserts/removed，只在 PrepareRender 回调内通过 pendingRenderDelta 借用，回调外返回空。首次 open 无 delta；兼容回调仍提供完整候选供边界/阴影视图计算及新资源回退。Runtime 不把 Scene 私有批次或 EnTT 传入 render。

RenderWorld 保留对象绑定及冻结资产租约。supportsDelta 仅接受已知 objectId 和原资产身份，applyDelta 处理参数及显隐变化，不检查可变原始资产的全部字节；资产内容变更必须走完整 create。隐藏后保留绑定以支持零几何重传恢复，实例句柄仍按删除/重建代数规则失效。初始未准备的隐藏资产首次显示时回退完整候选。

候选实例表、材质池（仅材料有变化时）和冻结快照在发布前独立准备；任何校验或候选失败保留旧表、句柄和快照。局部入口不 fork 几何池、不扫描/重新打包其他网格。CPU 表 fork、冻结快照构造仍有 O(N) 拷贝，材质索引候选可能 O(M)，本阶段不声称整条操作 O(K) 或性能改善。

GPU 仍按各槽最后确认版本差分，同次提交后确认。Runtime 先验证新边界与光源状态，再接受 RenderWorld 候选，成功后发布活动边界/光源配置；新增显式变换/重挂载入口供后续编辑器调用。运行期删除节点和资产异步仍为后续任务。


T87 复用 StaticMeshGeometry 的材质解释和逆转置算法，不重写材质/法线语义。对象绑定保留原资产身份和已验证 GPU 范围；delta 只更新同资源参数，材质冲突/重复 ID/非法变换拒绝，全部 CPU 候选和快照分配结束后才交换发布。supportsDelta 是资源适用性查询，不能代替 applyDelta 合法性/活跃帧校验。初次引入未准备对象由 RuntimeRenderer 显式完整替换。

产品 RuntimeSession 增加变换/重挂载入口，与可见性共享 editGeometry：先准备边界及光源状态，再接受渲染候选，随后发布 Runtime 派生状态。现代 Renderer 使用该顺序；保留的旧 RhiSession 兼容路径仍有独立 setDirectionalLighting 调用，其驱动失败原子性不在本批承诺。
