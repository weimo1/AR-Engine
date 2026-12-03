# R5d 验收计划（工程状态见 TASK）

| 切片 | 验证动作 | 可观察结果 |
| --- | --- | --- |
| T93 请求修复 | 先小 maxJobs/受控完成：取消次数超过容量后再接受有效请求；再走场景 request/cancel/reopen。A 尚在 Loading 时提交校验无效或调度被拒的 B，随后令 A 完成或切换场景 | 终态且无订阅作业被回收，有效订阅仍由原 context 裁决；B 返回错误且 A ID/状态不变，A 成功发布或按新场景取消，不出现容量永久堵塞 |
| T94 场景协调 | 复用 scene-hierarchy-and-migration、sample-skybox-and-pbr-parity。打开 A，编辑父节点，打开 B 时拒绝 GPU 准备，再重试 | 失败时 A 的相机、子树位置、阴影像素与版本一致，成功才切 B；已有局部上传量及保存重开行为保持 |
| T95 资产协调 | 连续打开并取消带网格场景直到超过作业容量，等后台结束后再打开；A 环境加载中立即拒绝 B；测试同一 HDR 重载及场景切换 | 能重新接受有效场景；B 返回错误，A 状态仍为 Loading 且能发布；旧代次或发布失败保留原身份、版本和天空 |
| T96 帧协调 | 使用真实 Heap 产品路径与显式 Set 对照固定机位。覆盖 resize、暂停恢复、获取图像后放弃、提交成功后呈现重试、在途关闭及重复 close | 图像按原容差，帧槽使用点与截图对应提交帧；无静默降级、提前退役或新增同步错误。清理一次，重复调用返回同一结束结果 |
| T96 旧入口清退 | 迁移前后比较 P0 查询和失败报告、退出分类及原公开头消费者；核对安装包启动与基准 | 每条被删除的分支均有相同输入的替代证据。剩余分支列出消费者和保留原因 |

T93 复用 assets-static-gltf、scene-hierarchy-and-migration 和 sample-skybox-and-pbr-parity；仅有源码推导不能算修复验收。四请求吞吐、CPU 快照/分配和资产复制是测量项，不是此批承诺的性能提升。

每个功能切片完成后集中运行受影响用例，独立评审针对其暂存树。里程碑或构建链改动依根规则做双配置检查。表中列出完整阶段出口；首段实际覆盖与未覆盖范围见下文及 TASK，不以首段通过推定整表完成。


T94 首段为请求发布状态的行为保持迁移：复用 scene-hierarchy-and-migration、assets-static-gltf、sample-static-scene-pixels、sample-skybox-and-pbr-parity 与 public-headers。Set/Heap 产品用例继续验证候选资产失败/GPU 拒绝保旧像素、重试发布/恢复；补 ObservationSettings 快照前后一致及 OutputFailed/Output 类别与阶段保持。未新增功能 RED，不把编译失败当成红测。新增 SceneCoordinator.cpp/CMake 源后一次双配置干净门禁，T94 编辑/派生状态迁移仍待后段，不以本段作为全部 R5d 通过。


Runtime 合批验证（用户要求完成后统一评审）：T94 移除可变会话借用并迁移编辑/发布状态；T95 迁移环境状态及场景/环境统一关闭；T96 迁移 Window、输入、帧状态/显示设置与 beforeFrame 入口。27 个受影响 Debug 用例已覆盖相机/阴影/编辑器视口、取消/重试、初始化失败/关闭与公开头；最终按 CMake 源变更执行两配置完整门禁，结果由 TASK 记录。保留现有旧 RHI 查询与负向用例作兼容证据；未将部分兼容分支仍存在描述为全部清退完成。未新增 Shader/效果，不新造功能红测。

验收前边界修补：复用 sample-skybox-and-pbr-parity，验证空资产根在入口返回结构化错误、Unicode 非 HDR 扩展名不抛本地代码页转换异常，拒绝前后环境状态相同；创建隐藏窗口后给 FrameCoordinator 传入双空后端，验证在 beforeFrame 发布回调之前返回 InvalidState，且不锁存帧错误。配置根规范化失败必须立即返回，候选路径解析不得覆盖根解析错误；未构造两次文件系统查询之间的故障交错。该批不改变绝对 HDR 路径允许显式根外文件的既有语义。
