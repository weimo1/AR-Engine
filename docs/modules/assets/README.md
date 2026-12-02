# assets 模块

## 状态与依据

依赖选型见 [ADR-0007](../../adr/0007-基础构建与第三方依赖选型.md)。[P3b 技术方案](../../../openspec/changes/p3b-static-scene-assets/design.md)中的 T22 已实现静态 glTF/PNG 加载；双配置测试和 DSH 独立评审已通过。

## 职责与模块关系

assets 解析、解码并缓存 CPU 资产。runtime 通过资产引用请求加载，scene 保存可持久化引用，render 管理 GPU 映射。解析器和解码器类型留在 assets 实现内部。

## 稳定契约与资源生命周期

资产引用在受控资产根下解析。解码并校验成功后发布不可变数据；实例可以共享数据。释放缓存后，仍由调用方持有的数据保持有效。失败返回资产引用和阶段，可修正后重试。

## 验证与实现边界

静态 glTF、外部 PNG 和 CPU 缓存见 [P3b 验证计划](../../../openspec/changes/p3b-static-scene-assets/test-plan.md)。[R5c 设计](../../../openspec/changes/r5c-asset-requests/design.md) 的 T89 增加独立 AssetRequests 服务：只共享活跃作业、独立取消、owner-thread pump 校验场景与目标修订后发布 CPU 结果。JobSystem 借用且后销毁；close 取消并等待，不依赖 pump。首批保留 StaticMesh 和同步入口，Runtime 尚未接入；版本仓库和资产拆分待后续，工程/独立评审状态见 TASK.md。
