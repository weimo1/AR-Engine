# R5c 资产请求设计

## 状态与依据

依据 [资产模块](../../../docs/modules/assets/README.md) 与 [资产分册](../../../docs/架构重塑/05-scene与assets.md)。T89 为 CPU 请求切片，不代表 Runtime、版本仓库或四类资产拆分完成。

## 职责与模块关系

```mermaid
flowchart LR
  Owner[owner-thread 调用方] --> Service[AssetRequests]
  Service --> Jobs[core::JobSystem]
  Jobs --> Decode[每作业 StaticAssetCache]
  Service --> Slots[SlotPool 请求]
  Slots --> Load[共享 Job]
```

上图为运行时调用与持有关系；编译依赖仅 assets → core，第三方类型私有。后台捕获根、路径、模式、错误盒，不捕获服务。请求持作业，作业只持句柄，无所有权环。规范根相对路径为固定根/模式服务内身份；jobId 仅诊断，不能代替未来持久 AssetId/AssetVersion。

## 接口与所有权

create 校验根和非零容量；requestMesh 返回独立句柄；snapshot 为拥有式值，mesh 仅 CpuReady 非空。release 使句柄失效，已复制 const mesh 可在 close 后存活。所有 API 仅 owner 线程；JobSystem 借用并后销毁。

cancel 对有效终态幂等，Pending 立即 Cancelled 并解除订阅，最后解除后不可再加入并发出取消。close 取消全部再等待终态，不依赖主线程泵；禁止从后台任务销毁服务或自等待。同步 IO 只在解码前后检查取消，不承诺强制中断或关闭时限。

去重线性化点为观察 joinable 且 task.done=false；其后完成仍可接入当前订阅，观察已完成/取消则不可加入。所有未 pump 作业占 maxJobs；T93 补充已终态且无订阅作业可在新作业容量检查前回收，有订阅结果仍等 pump(context)。请求直到 release 占 maxRequests。线性扫描有界作业集合，不宣称 O(1)。

## 并发与发布

```mermaid
sequenceDiagram
  participant Main as owner
  participant Req as AssetRequests
  participant Worker as JobSystem
  Main->>Req: request A/B 同路径
  Req->>Worker: 单个解码作业
  Main->>Req: cancel A
  Worker-->>Req: TaskOutcome（无服务回调）
  Main->>Req: pump(当前 generation/targets)
  Req-->>Main: A Cancelled，B CpuReady 或 Stale
```

generation=0 不检查场景，target=0 不检查目标；否则 generation 相等、target 存在且 editSequence 相等。targets ID 唯一由调用方保证，span 只借用到 pump 返回。不引入任意过滤回调。取消状态不被迟到结果覆盖。

业务错误以 core::Error 返回使 JobStatus=Failed，原 AssetError 写单写错误盒，owner 仅 done acquire 后读取；不嵌套 expected 伪造任务成功。提交拒绝清除候选作业/请求。首批不保证外部同时改写文件时的原子读取，只保证发布后的不可变所有权。

## 验证与边界

私有 glTF/PNG 夹具、单后台 worker 阻塞控制共享交错；同步 JobSystem 验证完成后不可加入。无生产测试钩子，Runtime 仍同步。见 [验证计划](test-plan.md)。

## T90：独立资产与事务版本发布

AssetImporter 固定 canonical 根和导入模式，每次仅局部解码状态；返回独立 MeshAssetBundle 或 EnvironmentAsset，不缓存/发布。AssetStore 在 owner 线程发布完整不可变版本闭包。复用既有 glTF/HDR 解码，不建立第二份解析器。

MeshAsset 仅几何、局部 AABB 和默认材质 AssetId；MaterialAsset 仅因子和纹理逻辑引用，不含像素；TextureAsset 持 RGBA8 字节，sRGB/线性用途在材质绑定，因此同 PNG 可同时作基础色和数据图。EnvironmentAsset 包装 DecodedEnvironment。AssetId 为固定根作用域内路径、类型和子资源编号，不是跨根全局身份。bundle 记录根并拥有完整依赖。

```mermaid
flowchart LR
  Caller --> Importer[AssetImporter：局部解码]
  Importer --> Bundle[完整候选闭包]
  Caller --> Store[AssetStore：owner 线程发布]
  Store --> Version[不可变版本]
  Version --> Mesh[几何]
  Version --> Material[材质引用]
  Version --> Texture[共享像素]
```

publish 核对根、身份、依赖闭包和 expectedRevision，全部准备成功才一次替换当前版本。glTF 及材质/纹理以一个版本闭包发布，不承诺纹理独立请求/版本。纹理按完整 AssetId、尺寸和内容复用；弱缓存不保活卸载数据，候选缓存与版本一起发布。unload 清当前版本并推进修订，迟到候选不能复活资产；外部 shared_ptr 保活旧闭包。修订单调，卸载留 tombstone，容量含 tombstone。T90 不改变 T89 请求载荷和 Runtime；T91 才将后台候选交 Store 发布。失败保旧，不声明磁盘快照原子性和性能收益。

## T91 首段：请求与版本库合龙（Runtime 前置）

单一 AssetRequests 调度器改用 AssetImporter，网格与 HDR 共用订阅、取消、根身份、pump 和关闭协议。成功结果为 MeshAssetVersion/EnvironmentAssetVersion，网格快照的 mesh 为新版 MeshAsset 几何只读便捷引用；不再用 StaticMesh 作为后台请求结果。Runtime 仍走原入口，兼容适配与产品切换留 T91 后段，不据本批宣称 T91 完成。

默认 UsePublished 优先捕获当前不可变版本，返回新的 Pending 请求，jobId=0，只有 pump 校验订阅后才 CpuReady。没有发布版本时共享活跃加载；若普通加载候选完成前已有其他作业成功发布，直接交付当前版本，禁止旧候选重写。后台完成作业本身仍禁止新订阅。

Reload 显式起新作业，接受提交后才将同资产旧作业标为 superseded、禁止加入；旧订阅在 pump 标 Stale。队列拒绝不影响旧作业。Reload 捕获 expectedRevision，提交/解码失败或全部订阅过期不改变当前版本；成功且至少一个订阅有效才发布一次。外部旧版本照常保活。不同 target 的 editSequence 过滤继续逐订阅执行，不用作业整体 sceneGeneration 取消新场景的订阅。

unload 取消该身份的全部待交付请求/作业，再撤销 Store 当前版本并推进修订；迟到结果不复活。Store 不对外暴露可变入口，候选只来自已验证的 Importer。关闭先取消并等待借用 JobSystem 的任务，再清请求与 Store；外部版本保持有效。maxRequests 包括缓存待交付和终态未释放请求，maxJobs 包括未泵出的取消/完成作业，但已终态无订阅项可由新请求回收；maxAssets 包括版本 tombstone。

## T91 第二段：Runtime 场景入口

StaticSceneSession 增加 requestOpen/pollOpen/cancelOpen，原 open 作为阻塞兼容适配驱动同一条管线，不保留另一份同步资产解码路径。scene JSON 校验仍在 owner 线程（有既定大小上限），网格解码经 AssetRequests 到借用的 JobSystem。Runtime 为场景与现有环境任务共享同一池，关闭顺序为场景请求服务先销毁，再停止/等待任务池，最后释放渲染/窗口。

私有 SceneAssetLoader 负责待加载候选、资产订阅、版本闭包与兼容 StaticMesh 适配；StaticSceneSession 只负责权威场景、提取和提交。新候选初始窗口订阅成功后才取消旧候选，先加新订阅再移除旧订阅以保留窗口中共享的作业；其余引用按四个在途请求的小窗口推进，不将所有场景引用同时塞入有界队列。窗口外旧作业可能取消后再请求，不宣称最优去重。提交失败只撤销新订阅，活动场景不变。请求 attempt ID 与成功后的 sceneGeneration 分开，pump 按当前候选 attempt 过滤。隐藏节点同样加载资源，维持恢复可见性的语义。

资产全部 CpuReady 后仅在 owner 的 pollOpen 调用 PrepareRender。CPU 版本发布不等于 GPU 场景发布；PrepareRender 成功后才确认候选 scene 的初始变化、切换活动输入并推进 sceneGeneration；失败或取消保留旧输入/相机/光照。旧输入和捕获继续持有原 CPU 数据。

为兼容现有 render::StaticDraw，版本闭包由一个私有适配器生成 StaticMesh，按版本复用；这会复制几何/像素，属于过渡成本，不宣称零拷贝或性能收益。完整 AssetVersion 由活动场景保活，适配器只使用弱缓存。后续 render 输入迁移另行收口，不在此批改 Shader/GPU ABI。

RuntimeSession 提供 requestStaticScene/pollStaticSceneUpdates、pending/error 查询，presentFrame 在帧边界 pump；首个场景尚未就绪时返回 Paused，初次加载失败时返回该错误以便重试。原 openStaticScene 保持阻塞返回约定，启动/基准沿同一路径。后台不调用 GPU 或写 Scene。当前仅场景入口迁移，旧环境烘焙的解码入口留 T91 下一段迁移，不代表 T91 整体完成。


## T91 第三段：环境资产、烘焙与 GPU 发布

私有 EnvironmentLoader 在 owner 线程持有 AssetRequests 和类型化烘焙任务。Runtime 只负责路径/配置检查、请求 ID/场景代际、帧边界 GPU 发布和状态；删除后台对 RuntimeSession::Impl 的捕获与共享 mailbox。HDR 先经 AssetImporter/AssetStore 得到不可变 EnvironmentAssetVersion，owner poll 再提交烘焙。预设直接烘焙，不虚构资产版本。解码、烘焙借用与场景相同的 JobSystem，后台只捕获请求值、取消令牌和版本强引用，不访问协调器/场景/GPU。

```mermaid
sequenceDiagram
  participant Runtime as Runtime owner
  participant Loader as EnvironmentLoader
  participant Assets as AssetRequests
  participant Worker as Shared JobSystem
  Runtime->>Loader: begin(id, sceneGeneration, request)
  Loader->>Assets: requestEnvironment(Reload)
  Assets->>Worker: import HDR
  Runtime->>Loader: takeReady()
  Loader->>Assets: pump + snapshot
  Assets-->>Loader: EnvironmentAssetVersion
  Loader->>Worker: bake(version lease)
  Worker-->>Loader: TaskOutcome<PackedBakedEnvironment>
  Loader-->>Runtime: owned prepared result
  Runtime->>Runtime: GPU upload success then active/version swap
```

请求接受成功后才取消旧候选；提交拒绝保留原候选。取消会释放 HDR 订阅、触发烘焙令牌；旧烘焙任务仍留跟踪表至终态，结果不再交付。场景成功切换取消当前环境请求，poll 再核对 request ID 和 sceneGeneration。workerCount=0 时一次 owner poll 可顺序完成资产交付、烘焙和 GPU 发布。CPU 版本可先发布，GPU 上传失败仍保持旧活动身份、版本、天空设置和画面。成功后的活动 CPU 版本由 Runtime 强引用保活，预设成功时清除。

保持既有路径语义：相对 HDR 受配置资产根约束，拒绝父目录穿越；显式绝对路径允许用户选择根外文件。Loader 将根内文件归入配置规范根，显式根外文件归入其规范父目录服务，每个服务的 AssetId 只在自己的根内有效，最多 16 个根上下文，不做跨根全局身份比较。HDR 扩展名接受 ASCII 大小写，glTF/PNG 规则不变。每次环境请求显式 Reload 读取磁盘，不自动复用旧解码。交付强版本给烘焙后卸载 Store 当前版本，避免保活每个历史 HDR 像素；tombstone 保留，因此版本号可跳号，activeAssetVersion 不能作全局 ID。未泵出的取消作业受原请求容量限制，应用需持续 poll。活跃及退休环境操作总数最多 64 项，超限拒绝新候选。

AssetRequestSnapshot.importMs 为工作线程导入耗时，单写共享统计在任务终态发布后读取，不含排队/pump 延迟；缓存交付为 0。烘焙同样在工作线程计时，不含主线程等待。资源上传计时仍在 Runtime。shutdown 先取消环境候选，再关闭场景服务、关闭环境服务并等待其烘焙，最后停止/等待共享池；不依赖继续 pump。不可变源版本和打包数据的所有权覆盖全部 CPU/GPU 准备期。不承诺中断同步 IO、关闭时限、滑动吞吐或帧时收益。


## T93：R5d 前置请求修复

T92 功能已人工确认，本节修复后续审查发现的两处组合问题，不回写历史测试为已经覆盖该反例。AssetRequests::request 仅在需要新作业时，按 done() 且 subscribers.empty() 回收 loads；不领取有订阅任务结果，不运行缺少当前代次的 pump，不删除在途任务。终态无订阅结果本就不应发布，作业所有者释放其拥有的 CPU 候选；已有发布版本不受影响。

未接受的环境请求不拥有状态：即时校验或 EnvironmentLoader::begin 失败只经返回错误和 runtime.environment.rejected 诊断报告。已有 EnvironmentStatus、latestRequestId、活动候选和版本不变；接受后才更新请求 ID/Loading，poll 的真实失败继续标记 Failed。这也保证场景切换按 Loading 取消旧候选。天空设置仍为可选覆盖，不改变原有“未提供则保留”语义。

T93 复用既有 CTest 标签，新增小容量无 pump 取消循环、终态有效订阅不被消费、真实场景连续取消后重开，以及同步 worker 模式下 A 等待 owner poll 时拒绝 B 后 A 正常发布/场景取消。begin 拒绝用受控的不存在资产根触发，未注入实际 JobSystem 队列关闭；既有服务提交拒绝回归继续保留。四并发滑动优化、CPU 全量快照优化和协调器迁移不在本修复内。
