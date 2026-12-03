# R5c 验证计划

T89 复用 CTest assets-static-gltf，无新增 GPU 用例；测试使用任务私有夹具，阻塞最多 5 秒，退出必释放。

- 等价路径共享；单取消保其他订阅；最后取消后不可加入。
- 旧句柄拒绝复用槽；取消中作业计容量。
- pump 前 Pending；旧 generation/编辑序列和删除目标 Stale；当前订阅共享不可变结果。
- 完成作业不再加入；越根/非 glTF 拒绝；缺文件保留 Read 错误，修正后重试。
- 停止接收的调度器使请求回滚；close 等待并使句柄失效，外部 mesh 保活。

先增量编译/受影响用例；因 CMake 新增源码/公开头探针，交付前一次双配置干净门禁零警告、全量 CTest。未覆盖 GPU/Runtime 接线、重载版本保旧、性能量化，不需要 RenderDoc。

T90 新增 CPU assets-immutable-and-versions：真实 glTF 拆分 RED，验证不同颜色用途共享像素、跨模型纹理复用、成功重载旧快照不变、坏输入保旧、旧修订/跨根拒绝、卸载防迟到复活/容量、HDR 已知像素和失败保旧。源码/公开头新增后一次双配置干净门禁；不含 Runtime/GPU 接线。

T91 首段复用 assets-static-gltf：缓存 identity RED，补 Reload 成功/失败/淘汰旧候选、全过期不发布、HDR 共享版本、unload 和容量。无 CMake/依赖/Shader 变化，双配置增量构建与回归；Runtime/环境烘焙/产品入口后段再迁移。

T91 第二段：以 scene-hierarchy-and-migration 锁定 request 延迟提交 RED，验证拒绝保旧、重试、取消、请求覆盖、借用池关闭和版本适配复用。sample-skybox-and-pbr-parity 验真实 Runtime request/present 提交与失败后旧画面保留；新增内部源码后一次双配置干净门禁。仅场景入口，不算环境烘焙迁移或 T92 通过。


T91 第三段：以 sample-skybox-and-pbr-parity 的 activeAssetVersion>0 复现旧入口 RED。新增同 .HDR 文件改写后 Reload、版本递增/身份变化/新像素、显式根外绝对 HDR、烘焙失败、GPU 拒绝与旧版本/旧画面保留；沿用双请求新胜、坏 HDR、场景切换取消、在途关闭与同步 workerCount=0 一次 poll。预设直接烘焙的单 poll 发布及版本清零也直接断言。Set/Heap 两后端及资源清理/Sync Validation 一并验证，assets-static-gltf 核对缓存 importMs=0。EnvironmentLoader 为新增 CMake 源码，功能连通后一次双配置干净门禁。无性能/RenderDoc/云端实跑承诺；T92 保留人工确认。


T93 补回归：assets-static-gltf 使用同步工作池、maxJobs=2，在无 pump 的 8 次取消/释放后正常发布；maxJobs=1 时终态有效订阅仍 Pending，由显式错误代次 context 判 Stale，不能被回收捷径提前消费。保留已有后台阻塞/在途取消仍占容量用例。scene-hierarchy-and-migration 连续 request/cancel 140 次（超过默认 128 作业）且空闲 poll，之后 open 成功。sample-skybox-and-pbr-parity 在同步模式下控制 A 已接受但未泵送，B 无效扩展名或 begin 因不存在的根被拒后状态逐字段不变；A 后续成功与场景取消各验证一次，Set/Heap 和真实解码/GPU 失败回归保持。无新增 CMake/依赖/Shader，按分级约定双配置增量构建及回归，不重跑干净构建；该 begin 拒绝不宣称实际调度队列故障注入。
