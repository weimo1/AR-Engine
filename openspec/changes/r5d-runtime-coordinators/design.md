# R5d Runtime 职责收口技术方案

**先做 T93 请求修复，再做 T94–T96 三个职责迁移切片，T97 人工收口，共用现有 ar_runtime 静态库。** 对外保留 RuntimeSession 门面。新增类型作为 engine/runtime/src 内的私有组合对象，接口名为候选。依据为 [RuntimeSession 实现](../../../engine/runtime/src/RuntimeSession.cpp)、[RuntimeRenderer 接口](../../../engine/runtime/src/RuntimeRenderer.h)、[R5c 设计](../r5c-asset-requests/design.md) 和 [Runtime 长期分册](../../../docs/架构重塑/06-runtime与editor.md)。T89–T91 的 180/180 属前批工程证据。

## 执行前置与范围

T92 本轮已获用户确认功能正常。保留 Scene/Assets/Runtime/RenderWorld 的现有职责；人工通过与新审计问题分开记录。T93 已通过独立评审并提交 7523fb1；用户改为 Runtime 工程收口后统一评审。T94–T96 已接通场景、资产和帧协调，最终验证/提交状态见 TASK，不把工程完成记作独立 PASS。

| 顺序 | 内容与边界 |
| --- | --- |
| T93 | 原位修复两处生命周期组合问题，不以拆协调器代替修复；先功能 RED 再接线 |
| T94 | 迁移场景状态与事务，资产加载暂仍沿既有组件 |
| T95 | 交接加载职责和关闭所有者，同一请求只有一个 pump/release/close 方 |
| T96 | 迁移帧入口，再逐旧消费者给替代证据；没有证据不删除 |
| T97 | 人工核对产品链及剩余兼容清单，通过后进入 Pass 小试点/展示细化 |

### T93：两处生命周期修复

AssetRequests::request 在作业容量检查前有机会移除 task.done() 且 subscribers.empty() 的项。不得销毁仍在途任务、不得提前处理有订阅但尚待 pump(context) 的候选，也不通过无场景上下文 pump 让有效订阅误判过期。以小 maxJobs 及受控 worker 完成构造重复请求/释放循环，次数超过容量后仍能接受有效请求；再由 StaticSceneSession 组合入口复验取消后重开。request 返回、任务完成与订阅发布是不同事实。

Runtime 的即时校验/调度拒绝只通过返回 core::Error 和诊断事件报告，不更改此前已接受请求的 EnvironmentStatus、latestRequestId 或活动候选。已接受 A 的状态由 A 的解码/烘焙/发布结果推进；无 A 时仍保持 Idle 或最后已接受请求状态。UI 需显示 B 的拒绝时先使用现有错误反馈，不为此默认增加另一个请求状态机。用受控 A 未完成时拒绝 B 的校验和调度场景断言 A 仍 Loading、场景切换能取消 A、或 A 正常发布；真正接受后失败仍标记该请求 Failed。

四请求按波次补充不是本批阻断修复。用可控慢任务量化补充行为后再评估滑动窗口；CPU 表 fork/快照与旧 StaticMesh 复制保留实测要求，不借收口重构宣称 O(K) 或帧时收益。容量 64 指活跃与退休环境操作总数，不能写成额外 64 个退休项；可在触及所属接口时同步注释。

## 现有调用与迁移边界

start 按 query.enableGBuffer 选择 RuntimeRenderer 或 RhiSession。现代产品路径已经通过 RuntimeRenderer 组合 Renderer、RenderWorld 和视口组件。另一分支仍承担查询与兼容呈现，直接 RHI 测试还使用 RhiSession 的初始化失败、能力报告与清理协议。因此以调用分支和可观察结果为清退单位。三个协调器也无需分别实现一套现代／旧后端选择逻辑。

```mermaid
flowchart TD
  Session[RuntimeSession 组合根] --> S[SceneCoordinator]
  Session --> A[AssetCoordinator]
  Session --> F[FrameCoordinator]
  S --> SS[StaticSceneSession 权威场景与 Extract]
  SS --> SL[SceneAssetLoader]
  A --> EL[EnvironmentLoader]
  A -.关闭时借用.-> S
  F --> W[平台 Window]
  SL --> AR[AssetRequests / AssetStore]
  EL --> AR
  F --> RR[RuntimeRenderer 或现存兼容入口]
  RR --> RW[Renderer / RenderWorld / RHI]
```

图为目标所有权和调用关系。协调器通过门面传递候选值、准备回调与发布结果，避免彼此保存父会话指针。JobSystem 的任务池由组合根拥有，服务只借用；窗口和诊断同理由组合根控制关闭。后台只输出拥有式 CPU 结果，所有活动状态在 owner 线程写入。

## 一、场景协调与事务边界

建议 SceneCoordinator.h/.cpp 接收公开的 requestStaticScene、pollStaticSceneUpdates、openStaticScene、节点编辑和保存转发。持有 StaticSceneSession、当前已发布场景代次、候选源路径与错误。场景树、权威变换、DirtySet 继续由既有场景对象持有。首切片继续使用 StaticSceneSession 已有的 SceneAssetLoader，下一切片才交接加载职责。

候选调用形状为 requestOpen(path) → requestId；pollOpen(prepareRender) → expected<bool, Error>；edit(command, prepareDelta) → expected<void, Error>。openStaticScene 兼容入口驱动同一 request/poll。准备渲染前完成相机、包围盒、光照和可失败的 CPU 分配；渲染候选成功后以不会失败的移交动作一次更新活动值。准备失败时保持旧相机、活动代次、变化基线与画面。存量编辑沿用 applyStaticSceneDelta 及现有回退条件。一次场景切换成功后才通知资产协调器废弃旧代次的订阅。

## 二、资产协调与请求所有权

建议 AssetCoordinator.h/.cpp 组合已有 SceneAssetLoader 和 EnvironmentLoader。前者跟踪场景依赖的订阅与不可变版本，后者负责 HDR 解码、预设烘焙和取消。复用 AssetRequests 的根作用域、版本仓库和队列限额。把同步 StaticSceneSession 独立调用者保留为薄适配，允许其独占一套加载服务；产品组合中同一请求只能由一个对象 pump、release 和关闭。

建议分离 begin、takeReady 和 acknowledgePublication。场景候选移交给 SceneCoordinator，环境候选经现有 replaceEnvironment 准备上传。只有接受 begin 后才推进 latestRequestId；仅成功发布才推进 activeRequestId、版本租约与天空设置。未被接受的请求由返回值和诊断报告错误，保持进行中请求的 ID 与状态一致。请求 A 取消、请求 B 接管共享资产时，先取得 B 的订阅再释放 A。无人订阅且已终止的作业即使没有活动场景也要有回收机会；回收操作不得消费仍需按场景代次判断的结果。

错误日志带请求 ID、场景代次与阶段。容量拒绝、解码失败、烘焙失败和 GPU 发布失败在发生层记录原因，避免层层重复输出像素或逐帧 INFO。新场景加载器是否需要额外公共接口由现存独立调用者决定；首选内部组合与拥有式结果，不增加全局服务注册表。

## 三、帧编排、关闭与兼容清退

建议 FrameCoordinator.h/.cpp 接管 presentFrame 的帧阶段、窗口暂停/恢复、观察设置快照、截图请求和完成帧统计转交。组合根保留 start、report、close 及外部输入 API。沿用现有 FrameParams 和 RuntimeRenderer 的 configureViewport、presentFrame、截图和 FrameTelemetry。Pass 的录制、RenderGraph 的同步推导、RHI 的实际提交与资源退役留在各自所有者。仅当帧协调确实需要区分底层已经提交的结果时，在私有返回值携带提交事实和呈现状态，保留既有公开 FrameStatus。

```mermaid
sequenceDiagram
    participant F as 帧协调
    participant S as 场景协调
    participant A as 资产协调
    participant R as RuntimeRenderer
    F->>S: 泵场景候选并准备场景或 delta
    S-->>F: 活动场景代次
    F->>A: 以当前代次裁决环境候选
    A-->>F: 已就绪环境或失败原因
    F->>R: 发布合格候选并执行帧
    R-->>F: 呈现状态或错误
```

环境发布成功后由资产协调更新状态，再构造本帧快照。资源提交与呈现是两个裁决点。未提交的录制可放弃；已经提交后即使窗口过期仍保留资源使用点、统计帧号和读回归属。暂停时保持现有窗口事件等待与显式 poll 的行为。借用的 Overlay 和截图指针限同步调用期，异步工作只带拥有式结果。

关闭依次停止接收请求、取消并释放订阅、汇合解码和烘焙、关闭共享任务池、收尾帧与设备、按现有残留策略处理窗口、最后 finish 诊断。缓存 EndResult，重复 close 与析构沿同一路径。主失败、清理错误与残留资源沿现有契约分别保留。启动部分失败仅回收已构造部分。

### 清退判据

| 现有消费者 | 替代或保留依据 |
| --- | --- |
| GBuffer 产品及展示程序 | 现代 RuntimeRenderer 已存在。核对 Heap 显式请求、Set 对照、真实窗口、截图、resize、UI 和基准 |
| 未启用 GBuffer 的查询及兼容呈现 | 逐配置盘点实际调用。查询保留 inspect/development/require_product 的版本判定、报告及退出分类；兼容呈现另需等价画面。某分支尚无替代时，集中保留该适配 |
| 直接调用 RhiSession 的负向测试、公开头及构建目标 | 先迁真实行为用例，再检查应用、工具、测试、CMake 和安装头的引用。已有公开 C++ 入口若需取消兼容，列出使用者与替代入口交用户决定 |

推荐顺序为先保留具体后端并集中路由，再按等价证据移除旧实现。一次性删除的代价是把查询、呈现和关闭回归混在同一差异里。以旧调用者消失、单一状态写入者及失败路径等价作为验收；文件行数仅作导航。


## 与后续计划的界线

本批不实现 Gizmo、Undo、纹理替换持久化、多光源、后处理或通用 Shader 参数系统。已有协调器分册里的这些长期目标只作后续设计依据，不全部塞进 T95。延迟光照具名资源组是 R5d 出口后的独立 render 私有试点，见候选文档 `docs/架构重塑/RHI封装与Pass开发接口.md`；若局部方案更简单就保持局部，不为凑类型层级增加基类。展示及后续顺序由 `docs/架构重塑/R5之后的架构路线与方案规划.md` 统一。


## T94 首段历史记录：已被下节连续收口接替

本首段只迁移 StaticSceneSession 的唯一所有者、候选 source/verifyRollback、最近加载错误及 request/poll 裁决；不据此宣布 T94 整体完成。SceneCoordinator 是 runtime 私有具体类型，不持 RuntimeSession、窗口、RHI 或 Renderer 指针。Prepare 回调仅同步借用，参数携带冻结的 verifyRollback，返回 core::Error；内部适配 StaticSceneSession 的回调并在失败时保留原渲染错误类别/阶段，非 GPU 错误继续按来源路径结构化转换。新请求被拒不覆盖旧候选信息；接受成功后才替换候选路径并清旧错误；poll 成功才清错误并允许外层提交派生状态。

Runtime 目前仍负责渲染候选准备、相机/光照/边界提交、编辑、帧入口和环境代次通知。协调器临时提供 session() 的同步借用供旧编辑/查询路由继续使用，唯一所有权不外移，后段 T94 再收口这些路由；不增加第二份活动场景或错误缓存。组合根在共享 JobSystem 之前关闭所拥有的场景资产服务，成员声明顺序保证协调器先于借用池析构。公开 RuntimeSession 与独立 StaticSceneSession API 保持兼容。

本批是行为保持重构，不伪造功能 RED；沿用既有场景候选失败/取消/重试与 T93 回归，新增产品断言核对资产/GPU 拒绝后相机/光照观察快照不变及 GPU 上传注入错误的 OutputFailed/Output 未被转成 InvalidArguments。公开头和 CMake 构建验证私有头自包含。新增编译单元后按规则一次双配置干净门禁；后段编辑事务、派生状态唯一发布者与旧后端清退尚未验收。


## T94–T96 连续收口：实际所有者与兼容边界

2026-12-03 用户要求 Runtime 完成后统一评审。此前 T94 首段仅为迁移中间状态；当前 session() 可变借用已删除，下面是连续实施后的接口与边界，旧首段记录不作为当前全貌。

| 状态/资源 | 唯一所有者 | 发布或借用边界 |
| --- | --- | --- |
| StaticSceneSession、候选来源、错误、活动相机/边界/光源/实例数 | SceneCoordinator | poll/edit 的 Prepare 返回拥有式 ScenePublication；StaticSceneSession 接受成功后才替换发布快照。准备回调同步借用 delta，不保存 Runtime/后端指针 |
| 节点编辑、材质编辑、保存和场景查询 | SceneCoordinator | 几何命令为封闭 variant；材质回调只准备 GPU 候选，权威回滚/确认仍沿用 StaticSceneSession；不暴露会话的可变指针 |
| 环境请求 ID/代次/状态、活动 HDR 版本、天空设置、EnvironmentLoader | AssetCoordinator | 仅 begin 接受后 Loading、GPU 发布成功后 Applied；拒绝状态隔离及 T93 回收语义保持。Runtime 提供同步 GPU 发布回调，后台无协调器/Runtime 捕获 |
| 场景 SceneAssetLoader 与资产服务 | StaticSceneSession，经 SceneCoordinator 所有 | 场景服务独占 pump/release，不将其另接到 AssetCoordinator 的第二个泵。A.close 显式短借用 S，统一先取消环境、关场景、等环境解码/烘焙；共享池仍由组合根持有，最后停止 |
| Window、帧错误、显示设置、输入快照、暂停/呈现重试和探针解码 | FrameCoordinator | 每帧只借用明确的 FrameBackend（现代/兼容两个具体指针）及场景/资产快照，beforeFrame 回调同步推进场景与环境；不存父会话、不新增多后端 HAL |
| 配置、诊断、后端、共享 JobSystem、启动/关闭及缓存 EndResult | RuntimeSession 组合根 | 成员逆序为 scenes→assets→jobs→后端→frame/window→诊断；显式 close 先关闭任务生产者再关 GPU 与 Window，残留 Presentation 时沿原隔离策略保留 HWND |

相机、方向光和观察预设的公开校验/同步后端适配仍在门面，成功后通过 acceptCamera/acceptLighting/acceptObservation 更新 SceneCoordinator 的值；显示参数由 FrameCoordinator 持有，帧开始时读取同一所属线程快照。GPU 准备和投影/阴影派生在 Runtime 的同步适配回调中调用既有 render 函数，协调器不自行录制 GPU。全部对外 API 保持兼容，不按 300 行指标机械改写公开门面。

### 旧消费者盘点与保留

- `query.enableGBuffer` 的实际产品路径经 RuntimeRenderer→Renderer/RenderWorld，Heap 是产品路径，显式 Set 为对照；帧编排已归 FrameCoordinator。
- 非 GBuffer 的 inspect/development/require_product 查询与兼容呈现仍使用 RhiSession，其版本/扩展/失败分类、报告和残留清理被 tests/rhi/test_rhi_session.cpp、tests/runtime/test_runtime_session.cpp 等直接消费。
- RuntimeConfig、RuntimeSession 公开值类型及独立 RHI 测试仍引用旧头；本批没有取消这些公开 API 的用户授权，也没有全部查询/兼容模式的新 Device 替代证据，所以集中保留现存适配，不宣称 RhiSession/Presentation 已清零。不删除仍被 CMake 和这些消费者使用的实现。
- 当前完成的是职责迁移、实际产品接线与兼容出口盘点。逐分支替代查询接口、独立纹理热替换/Undo、新的渲染效果及 RHI 公共接口抽象均不混入本批。

工程阶段先做受影响用例；新增编译单元归入这轮 Runtime 合批收口的一次双配置干净门禁。统一 DSH 以最终树/固定范围审查，T97 人工仍需在统一评审后确认。未做性能/分配量测量，不把代码迁移声明为帧时改善。
