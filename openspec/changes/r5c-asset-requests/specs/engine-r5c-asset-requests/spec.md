<!-- Generated from proposal.md; source-sha256: 43eabd77ef0bd6aa2f5e1417cbabfdbb2c33a028f107bce263a5510db26573ed. Do not edit. -->

## Purpose

资产模块通过 JobSystem 解码，订阅者具有独立取消和发布条件，后台不访问场景或 GPU。

## ADDED Requirements

### Requirement: 活跃作业与独立订阅

AssetRequests SHALL 按固定根、模式和规范路径共享未完成且未取消的作业；每次请求有独立代际句柄。取消一个不得影响其他订阅；最后取消后不可再加入该作业。完成作业不得重新加入；首批不缓存完成结果。未泵出作业（含完成/取消）及未释放请求分别受容量上限约束。

#### Scenario: 共享、取消与旧句柄
- **WHEN** 运行 assets-static-gltf 中的请求用例
- **THEN** 等价路径共享，单取消不影响另一个；最后取消后新请求使用新作业；复用槽拒绝旧句柄，取消中作业仍计容量

### Requirement: CPU 发布与过期

后台 SHALL 只生成不可变 CPU 结果，除显式取消外仅 owner-thread pump 改变订阅终态。发布核对当前 generation、目标存在和 editSequence；过期为 Stale 且不携带 mesh。旧订阅不得阻止同作业的新订阅成功。失败保留 AssetError，修正后可重试。

#### Scenario: 发布、过滤与重试
- **WHEN** 运行 assets-static-gltf 中的请求用例
- **THEN** 后台完成但 pump 前仍 Pending；旧场景、旧编辑和删除目标 Stale，当前订阅共享 CpuReady 结果；缺文件失败后修正可重试

### Requirement: 路径与关闭

请求 SHALL 复用同步加载器的根约束，拒绝越根及非 glTF 引用。服务仅 owner 线程使用，每作业私有解码器；JobSystem 必须后销毁。关闭 SHALL 取消并等待已接受工作而不依赖 pump，关闭后拒绝请求、旧句柄失效，外部 CPU 结果继续有效。
