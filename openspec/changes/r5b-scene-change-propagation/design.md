# R5b：场景变化传播设计

## 状态与依据

依据 [场景分册](../../../docs/架构重塑/05-scene与assets.md)、[后续路线](../../../docs/架构重塑/R5之后的架构路线与方案规划.md) 与 [模块方案](../../../docs/modules/scene/README.md)。T85 已独立评审通过；T86 在本批接入 Runtime，待独立评审；T87–T88 为后续切片，尚未实现。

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
