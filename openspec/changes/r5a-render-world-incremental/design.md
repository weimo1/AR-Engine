# R5a 技术方案：实例增量版本与 RenderWorld 逐步接线

## 1. 状态与依据

用户已授权沿 Phase 5 继续。长期边界见 [render 模块](../../../docs/modules/render/README.md)、[04 分册](../../../docs/架构重塑/04-render与RenderGraph.md)、[05 分册](../../../docs/架构重塑/05-scene与assets.md)、[06 分册](../../../docs/架构重塑/06-runtime与editor.md)。本变更按 [模块模板](../../../docs/modules/模块设计模板.md)明确职责、接口、状态与验证。T80 为已审查的 CPU 切片，T81/T82 已完成工程实现与验证、按用户约定待集中评审；T83 组合及产品接口仍为候选。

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

## 7. T81 GPU 实例帧槽

InstanceBuffers 是 InstanceTable 的 GPU 平级持有者；二者由后续 RenderWorld 组合，T81 不接 Runtime 或替换旧产品入口。Device 与表必须比 InstanceBuffers 活得更久。它是所绑定表的唯一提交确认者，外部不得同时直接 commit 表计划。owner thread 上调用 update(slot, completed)，completed 必须来自真实 QueueScheduler（旧快照只会保守拒绝）。

每槽独立持有 DeviceLocal SSBO、CpuToGpu 持久映射暂存缓冲、有效数量/版本以及SyncPointSet。不是共享 FrameStagingRing 的全局待提交队列，单次失败不会留下其他任务必须清理的上传项。暂存和目标容量一起按倍增增长；初次/增长强制全量，其余只打包、flush 并复制 plan 的合并区间。首版按槽保留等容量暂存空间，增加了显存/映射内存占用，不宣称帧时或总内存收益。

```mermaid
classDiagram
    InstanceBuffers --> InstanceTable : 借用 唯一确认者
    InstanceBuffers --> Device : 借用
    InstanceBuffers *-- Slot : 每槽独立
    Slot *-- DeviceLocalBuffer
    Slot *-- MappedStagingBuffer
    Slot *-- SyncPointSet : 上传及消费者完成点
```

update 先核对槽所有提交已完成，再 prepare/validate；候选分配不替换活动缓冲。录制 Graphics Copy 前用 AllCommands/MemoryRead|MemoryWrite → Copy/TransferWrite，之后 Copy/TransferWrite → AllCommands/MemoryRead。CommandContext 的 scope guard 在异常或失败时先 discard 再回收候选。submit 成功后才发布候选并 commit 表计划；提交失败不推进表基线，下一轮重新生成脏计划。增长旧缓冲通过 BufferStore/RetireQueue 销毁，不直接处理 Vulkan。数量变化而无脏字节时仍提交空命令并确认数量；无任何变化时不提交。

返回 ready 是上传 Graphics 提交点。首版消费者只允许 Graphics（recordUse 拒绝其他物理队列），Graph 导入状态对应 AllCommands/MemoryRead；不支持跨队列族共享/所有权转换。消费者提交后必须 recordUse(slot, point)，下一次 update 前不允许保留尚未提交的消费者录制；recordUse 保护内容重写，RHI 自身的 pin/RetireQueue 保护 native 销毁，这两者不能替代。view 的 buffer 借用期到成功增长或销毁，调用方不得销毁/改写它。不支持多写者、并发修改与任意跨队列所有权接管。

```mermaid
sequenceDiagram
    participant C as 调用方
    participant B as InstanceBuffers
    participant T as InstanceTable
    participant Q as Graphics 队列
    C->>B: update(slot, 真实完成快照)
    B->>B: 检查所有旧消费者完成
    B->>T: prepare(full if grow), validate
    B->>Q: Copy 提交
    alt 提交成功
        B->>T: commit(plan)
        B-->>C: view + ready + uploadedBytes
        C->>Q: Graphics 消费 view
        C->>B: recordUse(消费者提交点)
    else 失败
        B->>B: discard 候选，保留旧槽与版本
    end
```

验收用 Graphics GPU copy 读回有效前缀，在 Heap 1.4 与 Set 1.3 Device 各跑相同契约。暂存/SSBO 层没有描述符分支，真正的着色器消费接线仍属 T83。提交失败注入仅在 test hooks 开启时，于录制完成、调用 submit 前拒绝；验证不发布候选、不确认版本和可重试，不声称注入真实驱动失败或设备丢失。过期完成快照用于确定性验证拒绝覆盖，不能据此断言 GPU 在该瞬间仍未完成。

## 8. T82 网格与材质池

本批按本轮确认的 R5 路线及 [04 分册](../../../docs/架构重塑/04-render与RenderGraph.md)拆开几何范围、材质身份与帧槽镜像，产品 Extract 接线留 T83。MeshPool 按非零资产 UUID + 非零不可变版本取得 MeshAllocation，同一版本必须复用同一不可变 CPU 资产。两个 Mega Buffer 使用 SpanAllocator 分配顶点/索引元素范围，追加上传不改已发布范围。首版容量显式固定、范围只增不复用；耗尽返回错误，换世界时建立候选池，不在仍有间接命令引用时复用地址。MeshAllocation 的共享租约持有几何缓冲及 CPU 资产，可比池活得更久，RHI 管 native 退役。

MaterialPool 按非零 uint64 材质身份返回稳定行号；共享身份 upsert 修改共享记录，clone(sourceId, overrideId) 明确建立独立覆盖。首版同一世界内行号不删除/复用，避免旧实例引用另一份材质。CPU 当前记录及每槽已发布记录分别持有不可变 Texture 版本。纹理按不可变 CPU 源指针和角色复用，颜色角色 sRGB、数据角色线性；新源版本先完整上传并登记候选绑定，失败不改 CPU 材质。各槽在旧消费者完成后，按记录版本只上传受影响 128B 行；发布成功才替换该槽纹理租约。慢槽继续持有旧纹理与旧参数，全部引用消失后通过 RHI 退役绑定及图像。

InstanceBuffers 与 MaterialPool 的实际 GPU 复制逻辑归同一个 render 私有 GpuRecordSlots：DeviceLocal/映射暂存双缓冲、倍增、Copy 屏障、SyncPoint 使用跟踪及提交前拒绝恢复。它不认识实例、材质或 CPU 表；上层分别在成功提交后确认 CPU 版本。抽取仅因已有两个真实使用者，不扩展 RHI 或新增公开通用容器。

```mermaid
classDiagram
    RenderWorld --> MeshPool
    MeshPool --> MeshAllocation : 不可变范围租约
    MeshAllocation --> GeometryBuffers : 共享所有权
    RenderWorld --> MaterialPool
    MaterialPool *-- CurrentMaterialRecords
    MaterialPool *-- PublishedSlotRecords
    CurrentMaterialRecords --> TextureVersion
    PublishedSlotRecords --> TextureVersion
    MaterialPool --> GpuRecordSlots
    InstanceBuffers --> GpuRecordSlots
```

验收新增 render-world-mesh-pool-reuse、render-world-material-slot-versions（GPU），核对两后端：重复获取不重传、索引/vertexOffset、版本与容量拒绝、失败后范围回滚；共享材质更新与独立覆盖、128B 局部复制、慢槽旧参数及纹理读回、候选上传/提交失败保旧与重试、所有者关闭无残留。上传量为逻辑 copy 字节数，不等同总线流量或帧时收益。CPU 记录扫描/租约快照仍为 O(N)，未声明零分配。

T82 追加 Mega Buffer 子范围在 Graphics 上复制，避免把已归 Graphics 的独占缓冲再次交给 Transfer 而遗漏队列族交接。提交前失败回收预约范围；提交后的等待失败则保留未发布范围至池关闭，不允许覆盖可能在途的字节。MaterialPool 的更新是单资源事务；T83 必须另行保证实例、材质及环境的组合发布原子性，不能把分别成功的上传当作完整世界成功。

顶点容量以面法线回退后的 PackedStaticVertex 元素计。textureUploadBytes 统计成功发布的纹理候选字节；失败候选在析构清理上传队列时也可能发生实际复制，该失败成本不计入此成功发布统计，不据此计算总带宽或性能收益。


## T83：组合发布与产品接线

RenderWorld 组合 CPU InstanceTable、MeshPool、MaterialPool、私有 LightPool 与 EnvironmentPool。RuntimeRenderer 负责候选替换和帧协调，不再拥有实例、材质或光源 GPU 缓冲。旧 SceneResources 的实际调用者迁移后删除；既有验证入口仍有调用的旧 RHI 示例不在本批强删。

候选世界 fork CPU 表与缓存，共享同组几何缓冲的追加分配状态，复用不可变几何及纹理租约；旧资产入口尚可被修改，因此仅在内容变化时冻结 CPU 副本。材质纹理按格式、尺寸、内容哈希与完整字节比对复用，不以哈希单独认定相同。旧捕获持有 WorldSceneSnapshot，不借用后续可编辑表。

每帧槽将主实例、投影实例、材质和光源的所有差分录入同一次 Graphics 提交。录制或提交前失败丢弃整组候选；仅提交成功后确认全部 CPU 版本与 GPU 分槽元数据。慢槽保留原版本。不同候选分支重新使用同一 GPU 槽时，按槽已发布快照身份识别分支变化并强制补传，避免旧 CPU 基线掩盖 GPU 已被其他分支修改的事实。

prepareFrame 发布上传提交；onSubmitted 记录最终渲染消费者。cancelFrame 不撤销已经提交的上传，也不丢弃其完成点。Runtime 在复用槽前调用 waitForSlot，等待该槽上传及读者完成后刷新完成值，再准备新帧，不使用 Device idle。环境先完整上传成功再替换共享租约，失败保留旧环境；已准备的帧持有各自环境租约。

RuntimeSession::lastWorldUpdateStats 返回最近一次接受候选的几何/纹理字节和最近一次准备帧的各表复制字节。这是成功路径逻辑复制量，失败候选清理可能产生的复制不计入，不等于总线带宽或帧时收益。普通因子修改应仅复制受影响的 128B 材质行；几何和纹理保持复用。本批 CPU 内容比较及候选整理仍为 O(N)，不声明零分配或帧耗时改善。

共享几何缓冲的候选必须共享范围分配器；不能复制分配状态后分别向同一缓冲追加，否则兄弟候选会覆盖彼此的范围。提交前失败归还预约；成功上传后的范围仍不回收，即使该候选最终未发布，也保留到共享池释放或后续容量增长换池。


### 收口后资源创建复核

GpuRecordSlots 仅在独立 upload() 首次调用时创建其 CommandContext；组合事务的 stage(externalCommand, ...) 不创建私有录制器。MaterialPool 保留独立分槽 update() 供直接使用者，GPU 镜像延迟至首次 update()，RenderWorld 的 fork/snapshot 路径只创建 CPU 记录与纹理租约，不建立闲置 GPU 镜像。未 update 的合法槽 view 返回空缓冲，recordUse 返回未上传错误。

窗口 extent 改变只影响 buildCameraData 的投影，不改变同一 StaticCamera 的 view。packLightGpu（含 legacyViewSpace）仅依赖 view，故 acquire 后尺寸变化的 CPU 重新打包与此前上传字节相同；无需额外上传或改变光源存储。测试分别验证横竖宽高比下值不变、相机旋转下 legacy 光源值变化。内部准备函数命名只表示 CPU 剔除与打包，避免暗示其执行 GPU 上传。
