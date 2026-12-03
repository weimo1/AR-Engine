# assets 模块

## 状态与依据

依赖选型见 [ADR-0007](../../adr/0007-基础构建与第三方依赖选型.md)。[P3b 技术方案](../../../openspec/changes/p3b-static-scene-assets/design.md)中的 T22 已实现静态 glTF/PNG 加载；双配置测试和 DSH 独立评审已通过。

## 职责与模块关系

assets 解析、解码并缓存 CPU 资产。runtime 通过资产引用请求加载，scene 保存可持久化引用，render 管理 GPU 映射。解析器和解码器类型留在 assets 实现内部。

## 稳定契约与资源生命周期

资产引用在受控资产根下解析。解码并校验成功后发布不可变数据；实例可以共享数据。释放缓存后，仍由调用方持有的数据保持有效。失败返回资产引用和阶段，可修正后重试。

## 验证与实现边界

[AssetImporter](../../../engine/assets/include/assets/AssetImporter.h) 复用既有 glTF/HDR 解码器，产出几何、材质引用、纹理像素和环境 CPU 数据。[AssetStore](../../../engine/assets/include/assets/AssetStore.h) 在所属线程按根、依赖闭包和 expectedRevision 发布不可变版本；失败保旧，卸载推进修订但外部快照继续保活。颜色用途随材质引用表达，纹理按身份、尺寸与内容共享。Store 容量含卸载历史，不承诺帧时收益。

AssetRequests 以同一调度器处理网格/HDR，默认复用版本但 pump 才向有效订阅交付；Reload 提交接受后才淘汰旧作业，失败保留当前版本。JobSystem 借用且后销毁，close 先取消并等待。mesh 只是新版几何便捷引用，完整依赖从 meshVersion 读取；环境从 environmentVersion 读取。

[R5c 设计](../../../openspec/changes/r5c-asset-requests/design.md) 的 Runtime 场景通过私有 SceneAssetLoader 按窗口加载并适配现有渲染输入，旧同步 StaticAssetCache 只保留独立兼容 API。环境通过 EnvironmentLoader 请求 HDR 版本后另交 render 烘焙，不把 GPU 发布塞入资产层。HDR 引用接受 ASCII 扩展名大小写，glTF/PNG 规则不变。快照 importMs 为工作线程导入用时（不含排队/pump，缓存为 0），在任务终态后读取。P3b 兼容约束见 [原验证计划](../../../openspec/changes/p3b-static-scene-assets/test-plan.md)。工程和独立评审状态见 TASK.md，T92 已获人工功能确认；后续修复/工程状态见 TASK.md。


T93 回收边界：申请新作业前仅移除已终态且没有订阅者的作业，不要求仍有候选场景驱动 pump；仍在途的取消任务继续占容量。有订阅的终态结果不在请求入口消费，仍由 pump(context) 验证场景代次和编辑序列后发布。请求槽本身必须由调用者 release，与作业容量分开。此修复不改变四请求按波次推进或缓存策略。
