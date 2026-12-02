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
