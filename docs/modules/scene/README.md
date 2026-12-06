# scene 模块

状态：2026-10-23 局部职责边界已确认，T23 已实现平铺静态场景的保存、重开及同步提取。确认来源见[总体架构确认记录](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-23-架构确认记录) A2、A4。

scene持有权威场景数据：对象、层级、变换、相机、灯光及资产引用。GPU句柄和描述符槽位不进入场景权威数据；runtime读取scene并转换为render输入。render不回读EnTT或保留组件地址。

场景变化表达事实，render 消费者决定 GPU 记录、历史与缓存更新。T23 的标识、序列化、提取寿命和资产引用见下文。现有层级和世界变换缓存由 StaticScene 持有；R5b 开始提供组件变化快照，Runtime 增量消费在后续切片接入。

主契约及图 ARCH-DATA-02 维护于总体架构。T23 已验证多实例独立变换与 CPU 加载失败回滚。父子变换、场景编辑与 GPU 切换按对应阶段验证。

相机参数/关联变换与派生矩阵/历史的具体归属见R2 [architect建议](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-27-待确认的职责澄清建议)，待用户确认；不由模块入口自行扩大A2/A4确认。

## P3b 静态场景

首批方案覆盖稳定对象标识、实例变换、资产引用和保存重开。runtime 在同步阶段提取独立值数据，场景加载失败保留当前场景。类型关系、读写时序及验收详见 [P3b 技术方案](../../../openspec/changes/p3b-static-scene-assets/design.md)。

`scene::StaticScene` 封装 EnTT 和 JSON 文件读写，对调用方提供排序后的实例及相机值。`runtime::StaticSceneSession` 持有当前场景和不可变渲染输入，使用 T22 的 CPU 缓存解析资产。T23 的 CPU 提交点和 T24 的 GPU 就绪条件见同一技术方案。


## R5b 组件变化快照（T85 已独立评审 PASS：b0b1b20e）

设计与验收见 [R5b change](../../../openspec/changes/r5b-scene-change-propagation/design.md)。复用 StaticScene，不新建平行 ECS；EnTT 与 JSON 保持私有，不增加 render/assets/GPU 依赖。NodeId 继续沿用既有非零 uint64 和 v1/v2 文件格式。

StaticScene 持有父子索引、世界变换缓存、组件变化标记、场景修订和单消费者确认基线。加载产生全部节点初始变化；有效编辑按名称、本地变换、世界变换、层级与可见性标记。父节点移动沿对应子树传播，读取派生矩阵不会清除未消费变化。

prepareChanges 返回独占、可移动的 SceneChangeBatch，节点和矩阵是拥有式值副本；entries span 仅借用至批次移动或销毁。准备不消费，Runtime 下游接受后才 acknowledgeChanges。身份或确认基线不符时拒绝；确认旧快照仅清除其修订之前的条目，快照后的编辑保留，合并标记允许保守重复通知。

父子索引在加载时建立，在成功重挂载时维护；遍历暂存和待变化 ID 容量按节点数预留。当前节点集合固定，运行期增删和持久资产身份扩展不在 T85。编辑及准备/确认均沿用单 owner-thread 契约；无多消费者日志或跨线程 registry 访问。保存不写变更消费状态，重开建立新的初始批次。

T86 已经独立评审通过，StaticSceneSession 已让 StaticSceneSession 消费批次并在下游接受后确认，失败回滚保留未确认事实；兼容回调仍传完整渲染输入。T87 再接 RenderWorld 增量接口及主/阴影和分槽 GPU 验证，不将 T85/T86 的 CPU 结果当作 T87 完成。

可见性和 castShadows 目前是逐节点 MeshRenderer 属性，修改只通知该节点，不继承父节点可见性、不级联隐藏子树。运行期节点增删不在 T85，接入前必须同时维护父子索引和待变化 ID。
