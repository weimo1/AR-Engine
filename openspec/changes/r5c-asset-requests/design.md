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

去重线性化点为观察 joinable 且 task.done=false；其后完成仍可接入当前订阅，观察已完成/取消则不可加入。所有未 pump 作业占 maxJobs；请求直到 release 占 maxRequests。线性扫描有界作业集合，不宣称 O(1)。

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

unload 取消该身份的全部待交付请求/作业，再撤销 Store 当前版本并推进修订；迟到结果不复活。Store 不对外暴露可变入口，候选只来自已验证的 Importer。关闭先取消并等待借用 JobSystem 的任务，再清请求与 Store；外部版本保持有效。maxRequests 包括缓存待交付和终态未释放请求，maxJobs 包括未泵出的取消/完成作业，maxAssets 包括版本 tombstone。
