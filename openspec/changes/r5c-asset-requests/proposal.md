# R5c：不可变资产与异步请求

沿用 [资产分册](../../../docs/架构重塑/05-scene与assets.md) 和 [总体路线](../../../docs/archive/2026-12-05/路线规划/全引擎架构重塑总方案.md)。先固定作业与订阅生命周期，再拆不可变资产、版本仓库及产品接线。

T89 提供 AssetRequests：复用 glTF 解码、规范路径共享活跃作业、单订阅取消及主线程 pump。T90 拆不可变资产与版本仓库；T91 Runtime 统一请求；T92 人工验收。后续接口实施前补齐。首批保留 StaticMesh、同步缓存及 Runtime 环境任务，不涉及 GPU、数据库、热监控或调度器改造，不宣称性能收益。

<!-- AR:CONTRACT capability=engine-r5c-asset-requests -->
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

#### Scenario: 越根拒绝与关闭排空
- **WHEN** 运行 assets-static-gltf 中的越根路径与服务关闭用例
- **THEN** 越根或非 glTF 请求返回结构化错误；close() 无需 pump 即可取消并等待在途作业完成，关闭后新请求被拒、旧句柄失效且已交付的外部 CPU 结果保持有效

### Requirement: 独立资产与版本发布

AssetImporter SHALL 复用现有解码器产出独立几何、材质引用、纹理和环境数据；材质不内嵌像素，颜色用途随引用表达。AssetStore SHALL 在固定根内发布依赖闭包的不可变版本，expectedRevision 拒绝迟到候选，全部准备成功才替换当前版本，失败保旧且旧快照保持有效。

#### Scenario: 拆分、重载与卸载
- **WHEN** 运行 assets-immutable-and-versions
- **THEN** 同 PNG 的不同颜色用途共享像素，跨模型未变化纹理复用；成功重载推进修订、旧快照不变，坏输入/旧修订/跨根拒绝保旧；卸载使迟到候选失效，旧版本保活；HDR 复用既有校验
### Requirement: 统一异步版本发布

AssetRequests SHALL 通过同一调度器导入网格与 HDR 并在 pump 发布版本。默认复用当前版本的请求也必须 Pending 至订阅校验完成；Reload 接受后淘汰同资产旧作业，失败保留当前版本。全部订阅过期不得发布；unload 和 close 取消待交付且阻止迟到复活。该首段不代表 Runtime 产品入口已迁移。

#### Scenario: 缓存、重载、过滤与环境
- **WHEN** 运行 assets-static-gltf 中的版本请求用例
- **THEN** 缓存不重复解码且保留版本身份；失败/旧 Reload 不覆盖当前版本，过期请求不发布；网格与 HDR 共用关闭/取消协议，卸载阻止迟到结果复活
### Requirement: Runtime 可重试场景请求

Runtime SHALL 通过 request/poll 在所属线程提交候选场景，资产解码通过统一 AssetRequests；原阻塞入口驱动同一管线。活动场景 SHALL 仅在全部资产就绪且 PrepareRender 成功后替换；候选取消、资产失败或 GPU 拒绝保留原场景。新请求先订阅再移除旧请求，关闭服务先于借用任务池。

#### Scenario: 延迟提交、失败保旧与产品入口
- **WHEN** 运行 scene-hierarchy-and-migration 和 sample-skybox-and-pbr-parity 的场景请求用例
- **THEN** request 不内联发布；poll 准备失败保旧，重试成功推进场景代际；被取代/取消请求不发布，关闭使新请求拒绝；真实 Runtime 帧边界切换和阻塞入口兼容，Set/Heap 画面与资源检查不退化
### Requirement: 环境资产到 GPU 的分阶段发布

Runtime 环境 HDR SHALL 通过统一 AssetRequests/AssetStore 导入不可变 CPU 版本，再由共享 JobSystem 烘焙；后台不持 Runtime 指针。预设可直接烘焙。仅 GPU 发布成功 SHALL 替换活动环境身份、CPU 版本与天空设置；失败或旧场景结果保留旧画面。关闭 SHALL 先关闭资产服务和等待烘焙，再销毁共享池。

#### Scenario: HDR 版本、取消和失败保旧
- **WHEN** 运行 sample-skybox-and-pbr-parity 与 assets-static-gltf
- **THEN** Set/Heap 同路径 HDR 改写后重载产生新版本和正确画面，大小写 HDR 扩展名及显式根外绝对路径兼容；解码、烘焙和 GPU 拒绝保留活动身份/版本/画面；场景切换取消、关闭在途工作和同步 workerCount=0 同管线通过
### Requirement: 请求取消回收与拒绝状态隔离

新作业容量检查 SHALL 能回收已终态且无订阅的旧作业，不依赖活动场景驱动 pump；有订阅结果 SHALL 保留给带当前上下文的 pump 裁决。Runtime 未接受的新环境请求 SHALL 通过返回错误和诊断报告拒绝，保持已接受请求的状态与 ID。

#### Scenario: T93 请求生命周期回归
- **WHEN** 运行 assets-static-gltf、scene-hierarchy-and-migration 与 sample-skybox-and-pbr-parity 中的取消重试及 A 加载时 B 被拒用例
- **THEN** 无 pump 连续取消超过作业上限后仍能重新加载，仍有订阅的结果不提前发布；B 校验/begin 拒绝不改 A 的状态，A 可正常发布或按新场景取消，已接受请求的真实失败仍保旧并报告 Failed
<!-- /AR:CONTRACT -->
