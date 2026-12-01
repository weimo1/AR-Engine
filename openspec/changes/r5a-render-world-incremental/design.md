# R5a 技术方案：实例增量版本与 RenderWorld 逐步接线

## 1. 状态与依据

用户已授权沿 Phase 5 继续。长期边界见 [render 模块](../../../docs/modules/render/README.md)、[04 分册](../../../docs/架构重塑/04-render与RenderGraph.md)、[05 分册](../../../docs/架构重塑/05-scene与assets.md)、[06 分册](../../../docs/架构重塑/06-runtime与editor.md)。本变更按 [模块模板](../../../docs/modules/模块设计模板.md)明确职责、接口、状态与验证。T80 是可独立审查的 CPU 切片，其余类型为后续切片候选。

## 2. 职责、依赖与边界

render 不依赖 scene/platform/editor，不包含 Vulkan。Runtime Extract 负责把场景 ID 和已解析资源转换为值；InstanceTable 不解析文件、不推进帧钟、不提交 GPU。

```mermaid
flowchart LR
    S[scene 权威值] --> X[Runtime Extract]
    X --> I[render InstanceTable]
    I --> P[帧槽上传计划]
    P --> U[后续 T81 GPU 资源持有者]
    U --> R[RHI stores / uploader / retire queue]
    U --> G[RenderGraph 与自治 Pass]
```

这是数据流图。编译依赖仅 runtime → scene/assets/render/rhi、render → core/rhi/assets；不存在 scene → render 的编译依赖。

## 3. T80 类型与接口

InstanceTable 以 core::DenseSlotMap 管理 ObjectId/版本元数据与 RenderInstanceHandle，SoA 保存 model、normal columns、bounds、draw fields。对象 ID 是单场景非零 uint64，运行期 handle 不持久化。clear/重建表的句柄由 core pool 所有者代数隔离。

候选公开接口：create(frameSlotCount)、upsert(objectId, InstanceGpu)、erase(handle)、find(objectId)、indexOf(handle)、read(handle)、prepare(slot, fullUpload)、validate(plan)、commit(plan)。输入是经 Extract 几何解析后的 GPU 实例值，表校验有限值和包围盒顺序；mesh/material 范围校验由后续资源池衔接，T80 不伪造资源池。

```mermaid
classDiagram
    InstanceTable *-- DenseSlotMap : 稳定句柄与紧凑索引
    InstanceTable *-- SoAColumns : 变换 法线 包围盒 绘制字段
    InstanceTable *-- SlotVersions : 每槽已提交版本
    InstanceTable --> InstanceUploadPlan : 生成不可变快照
    InstanceUploadPlan *-- UploadRanges : 索引区间与快照偏移
    InstanceUploadPlan *-- InstanceGpu : 160B 打包记录
```

计划不可复制，移动后源失效；保存表身份、slot、基线版本、源版本、有效实例数量、合并区间和仅脏记录的自有快照。getter 返回只读 span，借用期至计划移动/销毁。表不可复制或移动，按 owner thread 使用。plan 不持有表引用，跨表提交必须拒绝。

## 4. 差分与确认规则

| 操作 | CPU 状态 | 对各槽的影响 |
| --- | --- | --- |
| 新建/修改实例 | 提升表版本，记录该行版本 | 尚未确认该版本的槽需同步 |
| 删除中间行 | swap-and-pop 所有列，修正 DenseSlotMap | 移动行标脏，有效数量变化 |
| 删除最后行 | 缩小有效数量 | 数量版本需同步，不清写已无消费者的尾部字节 |
| prepare | 生成自有快照，不改变已提交版本 | 可以放弃并重试 |
| commit | 仅接受本表、合法槽及相同基线的计划 | 该槽确认到计划源版本 |
| prepare 后再编辑 | 新编辑版本更高 | 提交旧快照不会清除新编辑 |
| 旧计划乱序提交 | 拒绝已落后于该槽基线的计划 | 不回退版本 |
| GPU 缓冲扩容 | 后续 T81 强制全量计划 | 每槽分别补传，不复用未完成旧缓冲 |

prepare 扫描 CPU 行版本并按紧凑索引顺序合并连续脏记录；首版 O(N) 扫描，输出/上传量 O(脏记录)。这不是零扫描或零分配方案，T80 不宣称帧时收益；后续根据测量决定是否引入稀疏脏队列。SoA 只改变 CPU 存储，GPU ABI 沿用共享 InstanceGpu，不修改 Shader。bounds 保持既有 mesh 局部坐标语义，与 modelMatrix 共同参与剔除，不把世界 AABB 混入同一字段。

```mermaid
sequenceDiagram
    participant C as 调用方
    participant T as InstanceTable
    participant G as T81 GPU 槽持有者
    C->>T: upsert / erase
    C->>G: 槽旧提交完成后请求更新
    G->>T: prepare(slot)
    T-->>G: 不可变上传快照
    Note over G: validate(plan) 后录制上传，当前槽串行使用
    alt 提交成功
        G->>T: commit(plan)
    else 录制或提交失败
        Note over T,G: 放弃快照，不推进已提交版本
    end
```

commit 表示 GPU 提交成功，不表示 GPU 已完成。帧槽可写与 GPU 延迟释放仍由 FrameClock / SyncPoint / RetireQueue 负责。T80 单测用成功确认/不确认建模，不把 CPU 测试当真机安全证据。T81 必须在上传前 validate，且同一槽不能乱序提交两个计划；CPU commit 的拒绝不能撤销已经提交的 GPU 工作。

## 5. 后续切片与失败边界

T81 添加每槽 GPU 实例缓冲与上传字节统计，验证两槽连续编辑和失败重试。T82 才引入网格/材质池，固定资源句柄与实例引用。T83 组合五个子池、接入真实产品的 Extract/Prepare/Execute，随后删除旧 StaticScene 资源实现。scene DirtySet、统一 AssetRequest 与 Runtime 三协调器分别在后续 R5 变更落地，不同时大改。

单条输入校验失败保持表值和版本。分配异常沿现有 C++ 约定传播，插入先预留所有列容量、建立可回滚 ID 入口再发布句柄，不能留下半行。候选整场景发布和 GPU 部分失败属于后续资源层，不在 CPU 表中制造虚假的成功状态。

## 6. 验证与实现边界

T80 用 render-world-instance-table 锁定双槽差分、范围合并、snapshot 后编辑、放弃/重复/乱序确认、强制全量、swap-and-pop、旧句柄与跨表计划、非法数值及空表数量同步。CMake/公开头/命令表登记与双配置门禁按工程约定执行。T81–T83 用例尚未实现，不提前计入已通过清单。
