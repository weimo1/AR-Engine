# R5b：场景变化传播设计

## 状态与依据

依据 [场景分册](../../../docs/架构重塑/05-scene与assets.md)、[后续路线](../../../docs/架构重塑/R5之后的架构路线与方案规划.md) 与 [模块方案](../../../docs/modules/scene/README.md)。T85 复用 StaticScene，接口是本批实现目标；T86–T88 为后续切片，尚未实现。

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
