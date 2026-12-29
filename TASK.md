# 项目总任务

[构建与测试分级](README.zh-CN.md#运行测试与质量检查) · 日常 `--dev`，渲染 `--render`，提交前无参数双配置增量，里程碑与构建系统改动执行 `python scripts/build_checks.py --full`。本次构建优化待双配置原生验证。


更新：2026-12-28。唯一执行队列；整体目标、阶段顺序与长期方向只看 [开发路线](docs/开发路线.md)。执行规则见 [AGENTS.md](AGENTS.md)。

## 当前状态

**当前交接顺序**　现有评审批次 → RF1–RF4 → T146–T161。见[执行队列](#当前渲染批次收口与室外渲染交接)。下方早期阶段中的“接下来”仅描述当时顺序。

E1b、分层架构重构 P0/P1、T119–T122 与全引擎架构重构 **T123–T128（含联合复核补修）** 均已完成并通过最终 DSH 统一独立评审 **PASS**（双配置 clean-first 14/14 命令、Debug/RelWithDebInfo 各 166/166、GPU 每配置 65 项，input_hash `bccd3a5746272818a70885c802b09484b34704cf0128a4c536a5c2a1edd646b1`）。T105 已核验，T106 人工验收保留原状态。

当前已完成 [A1–A8 全引擎封装与接口重构](docs/架构重塑/分层改进/13-全引擎封装与接口设计.md)（范围 `7d268df..e9b1e64`，双配置 clean-first 全量门禁 16/16 命令、Debug/RelWithDebInfo 各 166/166、GPU 每配置 65 项、零警告零错误，input_hash `d457cf1629570db21dbe2eaa4f870f59c1d1c7a170dac41456f3430f8dc71a35`）以及 [S1–S10 效果开发接口与 Shader 系统重构](docs/架构重塑/效果开发接口技术方案.md)（双配置 clean-first 全量门禁 16/16 命令、Debug/RelWithDebInfo 各 166/166、GPU 每配置 65 项、零警告零错误，input_hash `fc4f69eef58d342eb166899b8df4778be370cf55c8a0f2ec62aaff5a966c853c`）。[N1–N7 应用层与基础系统重构](docs/架构重塑/引擎应用层与基础系统接口技术方案.md) 已收口。T131–T134 已有实现与实测。T135–T138 固定四级 CSM 待统一评审与视觉验收，新增开发从 [T139 HZB 基线](docs/第二阶段/HZB与GPU遮挡剔除技术方案.md) 开始，先不改变产品绘制。[D1–D2 单帧绑定捕获与查看](docs/架构重塑/分层改进/07-Bindless与Heap调试排查附录.md) 保留为独立工具任务。N5 的量化工作随 T134 执行。T106 单独等待人工验收。

## 任务队列

- [x] T103 修复异步缩略图生成期间的内容变化重排：旧结果指纹不符丢弃后若条目仍为 `Pending` 立即重新入队并在同轮 `pump()` 派发最新版本；新增受控交错测试（旧任务在途→源指纹变化→丢弃重排→新结果 `Ready`），Debug 增量零警告与编辑器 6/6 用例通过。
  - 旧结果指纹不符时不得留下没有作业的 Pending；最新内容重新排队，旧代次结果不能发布。
  - 用受控顺序验证“旧任务在途→源变化→旧结果丢弃→新结果 Ready”，兼顾刷新、关闭与可见项缓存上限；按影响运行编辑器用例。
- [x] T104 收口非隔离 glTF 导入事务：保留默认独立目录策略，非隔离分支改为两阶段事务（主文件与全部依赖先全量暂存、统一原子发布带覆盖备份与失败逆序回滚）；新增非隔离成功/冲突跳过/覆盖零临时文件残留及缺依赖原子拒绝测试，Debug 增量零警告与编辑器 6/6 用例通过。
  - 默认独立目录策略保留。非隔离模式必须完整暂存主文件与依赖、失败恢复旧资产；若不支持则在任何写入前明确拒绝，不维持名义事务。
  - 验证依赖复制/发布失败不留下新主文件或部分旧依赖被替换，冲突策略与结果提示一致。
- [x] T105 修复当前 Workflow checks 并核验最终输入（已完成：补齐 R5b/R5c Scenario 并派生 spec；已在 `main` 提交 `81688ee` 上经 GitHub Actions `Engine CI` run `50002865996` 核实三项 CI 全绿：`cpp-quality` 10s、`workflow-checks` 57s、`p0-cpu-build` 21m11s，证据产物 `p0-cpu-evidence-50002865996-1`）。
  - 为 R5b“持久数据与模块边界”、R5c“路径与关闭”补足符合实际语义的 Scenario，按既有工具派生，不手工改 source hash 或降低校验。
  - 运行项目/严格规范检查及受影响验证；经授权推送后核对同一提交的三项 CI。修复前不将远端状态写为全绿。
- [ ] T106 [人工] 确认编辑器与资产工作流收口，后续优先完善引擎渲染功能。
  - 核对 T103–T105 最终验证、阶段统一评审，以及导入/编辑/撤销/保存重开体验。此前用户确认正常的功能不要求无理由重复验收；这里只核新增修复与阶段出口。

## 用户追加：编辑器结构收口（2026-12-07）

- [x] T107 收口附件中五项真实遗留：帧值类型移出 EditorShell；场景创建/复制/删除/重命名/重挂统一命令执行；迁移旧历史测试后删除旧类；入口拆为 CLI / EditorApp / EditorWorkspace / 动作处理；编辑器经 Runtime 呈现值契约访问引擎。保持纯值类型复用，不宣称 ABI 隔离，也不为取消 rhi include 复制同字段 DTO。
  - 保存由 DocumentService 统一裁决；新建/打开/另存、多选与属性框架属于产品扩展，不以此次结构收口提前宣称已实现。
  - 以新 CommandService 验证旧历史覆盖的共享/独立材质、拖动/取消、混合撤销、重挂/子树删除恢复和保存重开；新增失败不写历史、缺少恢复数据不删除、创建快照发布前准备与命令入队不立即写入。
  - 结构收口版本已通过双配置干净门禁各 165/165、14/14 命令与零编译告警；随后新增预览切换回归实际复现 3 条失败断言，现保留各预览所有者直到依次提交/取消，最终双配置增量各 165/165、12/12 命令通过，identity-check/verify-inputs 通过，`build-*.log` 零告警零错误；最终结果见 `build/logs/p0-checks/results.json`，不以补修前的 `clcmd-*` 代替最终输入。文档检查 112 文档 / 901 链接通过。工程已完成；DSH 先 BLOCK 后复核 PASS，关闭补修证据见下文。本次提交排除独立展示场景/HDR 改动，不代表 T106 人工验收或远端 CI 通过。

T107 统一评审补修：DSH 因 UI 晚于 Runtime 析构给出 BLOCK，已改为 close 内显式取消/丢弃编辑、落盘偏好、注销缩略图、销毁 Shell/ImGuiContext、恢复光标，再关闭 Runtime；新增 Set/Heap 真实生命周期断言。空预览 builder 也已拒绝并保留恢复信息；原实现已通过 `EditorSelection&` 同步选区，新增 Shell 实际删除/恢复用例确认，无多余回写。RED 实测关闭 4 条、空 builder 6 条断言失败；修复后 Debug / RelWithDebInfo 受影响用例各 6/6（含 Set/Heap 工作台关闭与安装包），增量构建均零告警零错误；`build/logs/editor-review-fix-build-{Debug,RelWithDebInfo}.log` 含 EditorApp/EditorWorkspace/CommandService/测试的实际编译行，测试见同目录 `editor-review-fix-tests-*.log`。本批按阻断项复核规则增量验证，不引用此前 165/165 为补修后证据；用户提供的 DSH 复核已 PASS，四项逐条核实；T107 关闭。

T107 提交范围核对：未纳入既有展示场景/HDR、环境烘焙上限与本地 IDE 配置；共用的 CMake/启动文件按内容拆分，提交版本保留原 showroom 启动行为。拆分后 Debug / RelWithDebInfo 增量编译零告警，受影响用例各 6/6，证据为 `build/logs/editor-commit-build-*.log` / `editor-commit-tests-*.log`。本次只本地提交，不推送，不提前勾选 T105/T106。

## 后续顺序

### E1b 材质、透明与多光源（已完成 · DSH PASS `670f55c..e8d271d`）

按[开发路线第 3 节](docs/开发路线.md#3-执行顺序与阶段出口)完成 [E1b 透明与多光源](docs/第二阶段/E1b透明与多光源.md)，全部按 Heap 主路径与 Set 对照验证，最终双配置干净门禁各 164/164（14/14 命令，零告警）及 DSH 统一评审 **PASS**（最终树 `8f0d34037e7fd54166ba9c94f8d553eee8619034`；里程碑归档时补记最终提交 tree identity）。

- [x] T108（B1）实现 Alpha Mask 与镂空阴影（`a862be0`）：落地 `material_alpha.glsl` 统一裁剪与纯深度/Mask 双变体阴影管线，覆盖阈值边界、主视图与阴影开孔一致、动态切换编辑保存及 Set/Heap 对照。
- [x] T109（B2）统一材质和光照计算，接入点光源与聚光灯（`dd7a4bf`）：抽取世界空间共享 `surface.glsl` / `lighting.glsl` 与 64 盏 64B 局部光缓冲及编辑器 Gizmo/Inspector，覆盖衰减、锥角、容量边界与 Set/Heap 对照。
- [x] T110（B3）实现按视图从远到近排序的前向透明 Pass（`21e75d9`）：先修只读深度 `rhi::StoreOp::None`（`VK_ATTACHMENT_STORE_OP_NONE`）保证深度逐像素不变，落地三 PSO 统一远到近排序绘制、RenderWorld 透明桶与双面/镜像法线修正。
- [x] T111（B4）增加可选 Weighted Blended OIT（`8b673eb` / `19c4355`）：落地累积/合成双 Pass、独立混合能力门控（不支持显式拒绝无静默回退）、零可见跳过及 FP16 等比例缩放与 `+Inf` 饱和保护（16/32/64 层 500-nit 回归 < 2.5%）。
- [x] T112（B5）接通材质编辑与视图透明算法切换（`d587b42` / `19c4355` / `e8d271d`）：接通 Inspector 3 模式 AlphaMode/Opacity 与 Render Settings 算法切换、共享材质权威同步修复、CPU 剔除/排序计时拆分（OIT 不记排序耗时）与 GPU 计时字段收口。

### 分层架构重构（P0 / P1，已完成）

依据 [分层改进总索引](docs/架构重塑/分层改进/README.md) 按 P0 → P1 顺序逐步迁移，保留现有功能与画面；完成后以 GTAO 作为首个真实新效果验证新架构。

- [x] T113（P0 A）Graph 与 CPU 帧数据所有权（[01-Graph与帧数据](docs/架构重塑/分层改进/01-Graph与帧数据.md)）：引入白名单 `FrameArray<T>`、`RenderGraph::copyToFrame` 与 `RasterContext`/`ComputeContext::readArray`（`RgGraphIdentity` 实例身份+代次归属校验、溢出检查与 `FrameLinearArena` 有界分配失败错误传播）；全量迁 `GBufferPass` Direct、`ShadowPass` Direct、`TransparentForwardPass` 与 `OitAccumulationPass` 消除录制回调 `span` 借用；双配置增量零警告构建与 10/10 受影响用例（含 6 项 Heap/Set GPU 回归）全部通过（待 P0+P1 统一 DSH 评审）。
- [x] T114（P0 B）Scene 发布一致性与失败原子性（[02-Scene与编辑事务](docs/架构重塑/分层改进/02-Scene与编辑事务.md)）：以方向光与观察预设为首个真实链路引入 `LightingIntent`（`EditScene`/`Preview`）、`PreparedLighting`/`PreparedObservation` 与 `SceneCoordinator::publishLighting`/`publishObservation`，移除吞错 `acceptLighting`/`acceptObservation`；新增 `StaticSceneSession::contentRevision()`（不改几何 `revision()`）与 `applyDirectionalLight`（代次/修订/重入守卫与源写失败原子回滚）；双配置零警告增量构建与 5/5 受影响 CPU/GPU 用例全过（待 P0+P1 统一 DSH 评审）。
- [x] T115（P1 C）Runtime 与 Render 帧边界拆分（[03-Runtime与帧协调](docs/架构重塑/分层改进/03-Runtime与帧协调.md)）：新增 `render/ViewWork.h`、`ViewDrawLists.cpp` 与 `ViewWorkBuilder.cpp`（`buildViewDrawLists` / `prepareViewWork` / `appendSceneView`），将 CPU/阴影/透明绘制列表、光照打包、`WorldFrame` 准备与 `RenderPipelineInputs` 导入迁入 `render`；`RuntimeRenderer.cpp` 净减 142 行并保留既有提交后呈现失败不回滚守卫；双配置零警告构建与 6/6 受影响 CPU/GPU 用例全过（待 P0+P1 统一 DSH 评审）。
- [x] T116（P1 D）RHI 边界与共享绑定所有权（[04-RHI与资源所有权](docs/架构重塑/分层改进/04-RHI与资源所有权.md)）：`SharedSamplers` 与 `SharedSamplerSlots` 增加单调 `bindingEpoch`（幂等 `prepare/release`、重建递增、过期槽拒绝），`EffectPass` 与 `BloomPass` 落地 staged→commit 零泄漏与过期采样器拦截；`RuntimeRenderer::toRenderDebugView` 改为穷举 `switch` 显式报错；新增源码单向 `#include` 反向依赖测试与 GPU `SharedSamplers` 生命周期/过期拒绝测试（Heap 1.4 & Set 1.3），双配置增量零警告构建与 4/4 受影响 CPU/GPU 用例全过（待 P0+P1 统一 DSH 评审；计时 DTO 上移随 T118 合并完成）。
- [x] T117（P1 E）Pass 与 Shader 开发接口易用性（[05-Pass与Shader](docs/架构重塑/分层改进/05-Pass与Shader.md)）：抽取 `TransparentBindings`（`validateTransparent`/`declareTransparent`/`resolveTransparent`）消除 Sorted/OIT 重复校验、图声明与 PushConstant 组装（两处各净减 108 行，含乘法溢出保护）；补齐透明边界与 `ShaderLabPass` 同帧双次登记 GPU 回归（Heap 1.4 & Set 1.3），双配置增量零警告构建与 5/5 受影响 GPU 用例全过（待 P0+P1 统一 DSH 评审）。
- [x] T118（P1 F）Profiler 与编辑器诊断升级（[06-Profiler与编辑器](docs/架构重塑/分层改进/06-Profiler与编辑器.md)）：在 `FrameTelemetry` 新增拥有数据的动态 `PassSample`/`FrameProfile`（保留任意新增与同名多实例 Pass、缺失/非有限保持 `nullopt` 不伪造 0、未呈现帧保持 `presentedFrame == nullopt`、有界去重与缓存淘汰计数 `droppedFrameCount`），旧固定 `GpuFrameTimings` 从同一明细派生；经 `RuntimeSession::latestFrameProfile()` 接入 `RendererInfoPanel`（`Rec+Sub+Pres` 标注、`N/A` 语义、全量动态 Pass 行）与 `SceneViewPanel` Top-3 HUD；补齐 6 类 CPU 边界测试，双配置增量零警告构建与 4/4 受影响 CPU/GPU 用例全过（待全量干净门禁与 P0+P1 统一 Gemini 评审）。
  - T118 范围补充（见 [Bindless 与 Heap 调试排查附录](docs/架构重塑/分层改进/07-Bindless与Heap调试排查附录.md)）：保留现有 Debug View 及旧预设和像素验证，收口重复定义与菜单。复用 GPU Timestamp，完善 CPU 分段、Tracy 区域、资源名和 Pass Marker。Bindless / Heap 先用已有句柄信息、Set 与 Heap 对照、在途退役测试定位。完整 Graph Viewer、任意纹理检查器、全量 Bindless 浏览器、持续 GPU 读回和复杂追踪延期。可选槽位追踪另评估，不作为本轮通过条件。

核心重构（T113–T118）已完成并通过双配置干净门禁及 DSH 独立评审 **PASS**（`e8d271d..849a90e`，收口补丁 `659eac8`）。按 2026-12-13 全仓架构独立评审建议，在启动 GTAO 前先完成两批短平快收口：

### 全仓正确性收口与 GTAO 前置（T119–T122）

- [x] T119（A01 · P0）Swapchain 呈现同步与能力校验：窗口路径（`enableSwapchain`）严格校验 `VK_KHR_swapchain`、`VK_KHR_swapchain_maintenance1` 及 `swapchainMaintenance1` 特性，缺失时明确返回 `RequestedApiUnsupported`；`Swapchain::create` 与 `acquireNextImage` 强制基于 Present Fence 复用 `renderFinished` 信号量；双配置零警告增量构建与 Swapchain/Resize GPU 用例全过（待合批评审）。
- [x] T120（A02+A03 · P0/P1）JobSystem 零 Frame Worker 永久等待与队列容量背压：将同步执行判断下沉至 `isLaneSync(JobLane)`，消除 `workerCount == 0 && backgroundWorkerCount > 0` 永久等待；引入 `reservedPending` + `holdsLaneSlot` 在 `submitErased` 原子预占目标队列名额（含带前置依赖任务）；补齐 4 组并发与容量回归，双配置零警告构建与 `core-job-system-v2` 全过（待合批评审）。
- [x] T121（A04+A05+A06 · P1）编辑器与场景事务一致性：观察预设加载按 `sceneContentRevision()` 变化登记 Dirty；`CompoundCommand::execute` 拒绝空子命令、按 `appliedIndices` 精确逆序回滚并合并保留回滚错误；`StaticSceneSession::applyDirectionalLight` 先构造候选 `StaticRenderInput` 再提交；双配置零警告构建与受影响用例全过（待合批评审）。
- [x] T122（B01+B02 · GTAO 前置）Shader 公共深度/坐标数学库与 Tracy 开启实测：新增 `shaders/common/depth.glsl`（`arIsBackgroundDepth`/`arPixelToUv`/`arUvToNdc`/`arLinearizeDepthReverseZ`/`arReconstructViewPosition`/`arReconstructWorldPosition`），`reverse_z.glsl`/`effect_prelude.glsl`/`render_deferred.frag` 全量复用；补齐 `JobSystem` 容量预占 RAII 异常守卫；`AR_ENABLE_TRACY=ON` 下 `ar_engine_lib` 全量零警告编过；双配置 Shader 校验与延迟光照/局部光像素等价用例全过（待 T119–T122 集中评审）。

### 全引擎架构与接口整理（T123–T128）

按 [全引擎架构与头文件边界](docs/架构重塑/分层改进/10-全引擎架构与头文件边界.md) 执行。以[通用设计准则](docs/standards/软件架构与代码设计准则.md)为基础。沿用现有单库与六层 RHI，先稳定行为，再逐步移除旧依赖。

- [x] T123（H1 · 最终 DSH 统一评审 PASS）已完成全引擎源码审计、三条核心调用链与依赖基线梳理，输出定稿文档 [11-T123全引擎架构审计与目标设计](docs/架构重塑/分层改进/11-T123全引擎架构审计与目标设计.md) 并建立 OpenSpec 变更 `h-full-engine-arch-refactor`；外部独立审阅确认 4 项关键取舍（7 个 RHI 业务 DTO 迁出后直删、`StaticSceneRenderer.h` 迁入 `tests/support/render/`、legacy Shader 先立全量消费者清单并迁测试项至 `shaders/tests/`、C01–C11 区分缺陷/风险/契约按模块子提交处理）。
- [x] T124（H2 · 最终 DSH 统一评审 PASS）落地 `8186ea3`（Escape 未保存守卫）、`284b5ca`（轻值头拆离/AssetFileImport/StaticSceneRenderer 迁测试夹具，编辑器 `RenderGraph.h`/`Device.h` 依赖 22/26→0/27）、`7369a1d`（CVar 移动安全）、`5e61305`（ScenePrepareView 与 C08）、`12cf940`（loadSingleMesh 跨代 pump 隔离）、`d83d6b8`/`4815ae4`/`12e3ab5`（分层 INI+CVar 配置系统拆分为 Schema/IniCodec/RenderConfig、UTF-8 与保存容量终检、缓存快照借用）、`40853f8`（T123 第十节对齐与移除 `ICommandBackend::setNodeTransform`）及非阻塞异步网格预取与代次校验（C07）；已随 `50694ed..c1b362b` + 联合补修通过最终双配置 166/166 门禁与 DSH 统一评审 PASS。
- [x] T125（H3 · 最终 DSH 统一评审 PASS）分 8 个可独立回退子提交落地：`3b55020`（T125.1 QueueScheduler present 锁外部同步 + Swapchain 信号量安全复用）、`63b3cf3`（T125.2 RenderGraph 多读者 WAR 边 + 全局单调 graphGen + RgExecutionReceipt RAII）、`b14c80a`（T125.3 `RenderPipelineTypes.h`、Pimpl、`PassPrepareContext` 解耦、顺序短路与逆序回滚及失败注入测试）、`98d5822`（T125.4 `ViewWork` 透明模式校验 + `ViewWork.h` 脱重头）、`2f18b09` & `093e0ee`（T125.5 统一 `DebugViewMode`，7 个 RHI 业务 DTO 迁出并直删旧头，`rhi/Query.h` 仅留纯硬件查询）、`7ef7bbe`、`aaddcf8` & `361a8fa`（T125 收口：`test_render_scene_passes.cpp` generation 对齐、`RenderPipeline` 删除移动语义、`Renderer::activeFrameSlot()` + `ViewWork` 帧槽/过期帧校验、`QueueScheduler::lastSubmitted()` 保守退役 Receipt、`check_public_headers.py` 同步）；已随最终双配置 166/166 门禁与 DSH 统一评审 PASS。
- [x] T126（H4 · DSH 独立评审 PASS）分 4 个可独立回退子提交落地：`90e896f`（T126.1 `src/passes/lighting/GtaoPass.{h,cpp}`）、`46640f9`（T126.2 全部 20 个 Pass 拆入 `src/passes/{common,geometry,lighting,atmosphere,transparency,postprocess,output}/`，删除 `RenderPasses.h`/`ScenePasses.h`/`EffectPass.h`/`MipChainPass.h`）、`62bb4ee`（T126.3 下沉 `InstanceTable`/`InstanceBuffers`/`MaterialPool`/`MeshPool` 至 `src/world/`、`FrameBlackboard` 至 `src/passes/common/`）与 `636c5ac`（T126.4 重组 `engine/render/include/render/` 为 4 个根核心头 + 5 个领域子目录）；双配置全量 166/166 门禁零警告通过，DSH 复核 `361a8fa..68d8b2b` PASS。
- [x] T127（H5 · DSH 独立评审 PASS）分 2 个可独立回退子提交落地：`20e5a03`（T127.1 补全 `tools/shader_reflect/main.cpp` 全部 7 个漏注册生产 PushConstant DTO 并在 `tests/triangle/check_shader_reflect.py` 新增 `AR_GPU_PUSH_STRUCT` 全覆盖校验）与 `a21ad6f`（T127.2 将 `PushConstants.h` 拆分为 `shaders/shared/params/*Params.h`，21 个产品 Shader 归入 6 个效果目录，保持逻辑 ID 与 ABI 不变）；双配置全量 166/166 门禁零警告通过，DSH 复核 `361a8fa..68d8b2b` PASS。
- [x] T128（H6 · DSH 独立评审 PASS）落地 `75f054b`/`ef25394`（T128.1 全部 27 个测试 Shader 从 `shaders/legacy/` 迁入 `shaders/tests/`，零删减测试）、`f2efbd7`/`68d8b2b`（T128.2 + B1 修复：95/95 公开头严格 1-to-1 独立编译探针 + `check_public_headers.py` 自动覆盖守卫 + `check_cpp_quality.py` 全引擎单向依赖与编辑器头边界检查）及 `7b55869`（T128.3 去重 `render` 重复 `source_group`，核对 VS 目录树与 `.clangd`）；双配置全量 166/166 门禁及 `public-headers` 复测零警告通过，DSH 复核 `361a8fa..68d8b2b` PASS。
- [x] T124–T128 联合复核补修（最终 DSH 统一评审 PASS）：编辑器拖放/双击异步预取与命令能力隔离、场景编辑统一发布与回滚、实例流按需复制、Pass 初始化逆序释放与按视图构图（`ViewBuilder`）/共享表面读取（`SurfaceReads`）、渲染 GPU 测试按效果领域分组拆分；双配置 clean-first 全量门禁 14/14 命令（Debug 166/166、RelWithDebInfo 166/166、GPU 每配置 65 项、零警告零错误，input_hash `bccd3a5746272818a70885c802b09484b34704cf0128a4c536a5c2a1edd646b1`）与最终 DSH 统一评审 PASS。

### 架构收口与工程交付（T129–T130）

- [x] T129 架构最终收口（DSH 针对性复核 PASS，`c1b362b..41f486b`）：核实 `CommandService::onSceneGenerationChanged`/`clear`/`cancelPendingEdits` 与 `StaticSceneSession::cancelAllMeshPrefetches` 取消责任并在 `test_editor_workbench.cpp` 补齐 Pending 预取期间切换场景回归（不遗留订阅、不发布迟到节点、不污染历史、无重复取消）；完善 `scripts/check_cpp_quality.py` 相对 include 规范化与 `--worktree`（含未跟踪源码）检查及单测（5/5 通过）；同步 TASK/OpenSpec/模块文档并按职责拆分 7 笔提交（`f5f2ead`..`41f486b`）。
- [x] T130 工程交付（已完成）：已核对 `origin/main ← main ← refactor/t123-baseline` 全线性零分叉，快进合并并推送 `main`（`8a93a19` → 修复 OpenSpec strict 500 字符阈值的 `81688ee`）；本机双配置干净门禁 14/14 命令（Debug/RelWithDebInfo 各 166/166）通过，远端 GitHub Actions `Engine CI` run `50002865996`（`workflow_dispatch` on `81688ee`）三项全绿（`cpp-quality` 10s、`workflow-checks` 57s、`p0-cpu-build` 21m11s）；同步补齐双语 `README.md`/`README.zh-CN.md`。T106 人工验收继续保留原状态。

### CI 与工程验证体系重构（CI-1–CI-4）

按 OpenSpec `ci-engineering-refactor` 执行，清退 P0 阶段命名并建立长期架构与测试完整性门禁（不改动渲染算法与编辑器业务）：

- [x] CI-1 命名治理、工作流组织与触发范围（`ce8d8b6` · DSH PASS）：迁移至 `engine-ci.yml` 四阶段、抽离 `scripts/ci/install_{cmake,vulkan_sdk}.ps1`（统一读取 `workflow/toolchain.json`）、纯文档触发范围覆盖双语 README、同步徽章与文档。
- [x] CI-2 架构规则表与工程完整性检查（`923e4ab` · DSH PASS）：新增 `workflow/architecture-rules.json`、`check_cpp_quality.py` 规则加载与环检测、`scripts/validation/project_integrity.py` 接入 `workflow.py ci`（含全量 Engine/Editor 架构扫描、递归 Shader 校验与精确 CMake 登记识别）。
- [x] CI-3 测试契约去重、构建脚本与工具链整理（`82dbca0`、`b17044b` · DSH PASS）：清退 `p0-*` 命名至 `workflow/{toolchain,build-checks}.json` 与 `scripts/{ci,validation}/`，共享 `test_contract` 禁止子命令覆盖，`test_inventory.py` 接入统一构建入口在测试前执行（双配置 `inventory-*` 166/65 校验通过）。
- [x] CI-4 CI Summary、失败诊断、文档与最终验证（`179b069`、`b17044b` + 终审收口补强）：新增 `scripts/ci/write_summary.py` 全状态结构化摘要（正确传播上游失败、真实 `detail.counts` 与 `PASS/FAIL/SKIP/MISSING` 状态），本地 `python scripts/build_checks.py` **16/16** 命令通过（Debug/RelWithDebInfo 各 166/166、零告警）与 `workflow.py ci`（124/124 Python 单测 + 32/32 OpenSpec）全绿；远端 [Engine CI 50018848708](https://github.com/weimo1/AR-Engine/actions/runs/50018848708) 在 `448b7be` 四项通过。

### 全引擎封装与接口重构（A1–A8）

按[技术方案](docs/架构重塑/分层改进/13-全引擎封装与接口设计.md)第 6 节与 [OpenSpec](openspec/changes/engine-api-encapsulation/proposal.md)执行。A 是本轮切片号，保留既有 T 编号。每批针对性验证，阶段末统一 DSH，长编译由用户执行。

- [x] A1 资源契约与错误定位：新增私有 `passes/common/PassInputContracts.{h,cpp}`（`requireImage2D`/`requireColor2D`/`requireColorCube`/`requireBufferBytes`/`requireBufferElements<T>` 等，成功路径零堆分配、乘法溢出与零元素句柄保护、多 mip Cube 允许、字段级错误定位），迁移 `SkyboxPass` 与 `DeferredLightingPass` 并补 CPU/GPU 负向与多 mip 回归；双配置零警告编译、4/4 受影响 CTest（含 Set/Heap GPU 对照）与 `check_cpp_quality`/`project_integrity` 全过（待 A1–A8 统一 DSH）。
- [x] A2 受检构图：新增私有 `passes/common/CheckedGraphPass.h`（`addCheckedRasterPass`/`addCheckedComputePass`/`addCheckedTransferPass`，setup 前短路已有首错、注册后统一收敛错误并保留原始入口供底层负向测试），接入 `EffectPass`、`SkyboxPass`、`DeferredLightingPass` 与 `GpuCullPass`（返回 `std::expected<GpuCullOutputs, core::Error>` 并校验 `prepare`/缓冲前缀/零实例句柄，同步更新 `RenderPipeline`）；双配置零警告编译、5/5 受影响 CTest 与 `check_cpp_quality`/`project_integrity` 全过（待 A1–A8 统一 DSH）。
- [x] A3 几何绘制：新增私有 `passes/geometry/GeometryDrawPlan.{h,cpp}`（统一 `Direct`/`BatchedIndirect`/`IndirectCount` 决策、缓冲与范围校验、冻结绘制数组、声明与录制，保留过期/跨图 `counts` 拒绝不降级与具名间接常量），迁移 `GBufferPass`（-114 行）与 `ShadowPass`（-149 行，保留 Opaque/Mask VB/IB 去重与 Opaque 不读材质）并补纯 CPU 决策表测试；双配置零警告编译、5/5 受影响 CTest（含 Set/Heap GPU 与镂空阴影对照）与 `check_cpp_quality`/`project_integrity` 全过（待 A1–A8 统一 DSH）。
- [x] A4 效果接口：新增私有 `passes/common/RasterViewport.h`（保留 `renderArea.offset` 的正/负高度视口工具并补非零偏移 CPU 单测），迁移 `GBufferPass`/`ShadowPass`/`TransparentForwardPass`/`OitPasses`；`GtaoPass`/`TransparentBindings`/`TransparentForwardPass`/`OitPasses`/`BloomPass`/`MipChainPass` 统一复用 `PassInputContracts` 与 `addCheckedRasterPass`；核实 `ComputeEffectPass` 零生产/测试消费者（按约定不强迁）；双配置零警告编译、6/6 受影响 CTest 与 `check_cpp_quality`/`project_integrity` 全过（待 A1–A8 统一 DSH）。
- [x] A5 Scene、Assets 和 Runtime：`StaticScene` 提取私有前序子树遍历 `visitSubtreePreorder` 统一脏标与高度计算；`SceneCoordinator` 提取 `makePrepareBridge`/`resolveBridgeError` 统一跨层错误桥接与 `Save` 阶段映射；`RuntimeSession` 提取 `withSceneEdit`/`withSceneSession` 统一 13 个编辑门面权限入口；双配置零警告编译、4/4 受影响 CTest 与 `check_cpp_quality`/`project_integrity` 全过（待 A1–A8 统一 DSH）。
- [x] A6 Core、RHI 与帧执行：在 `RuntimeRenderer` 将原先手工配对 `disarm()` 的双局部帧恢复守卫收敛为单一具名阶段对象 `SwapchainFrameRecoveryGuard`（`PreAcquire → PostAcquire → Disarmed` 显式流转，绝不隐式提交/等待/呈现），保留独立 `WorldFrameGuard` 与既有 `FrameStagingRing::Reservation`；双配置零警告编译、5/5 受影响 CTest 与 `check_cpp_quality`/`project_integrity` 全过（待 A1–A8 统一 DSH）。
- [x] A7 Editor 和 Platform：按 `EditorApp::tickFrame` 既有阶段提取具名私有操作 `stepInteractiveStage`、`updateInteractiveCamera`、`presentFrameStep`，保持显式帧顺序、唯一命令写入口、Escape 退出守卫、脏场景切场景保护与逆序关闭，不引入无消费者事件系统；双配置零警告编译、4/4 受影响 CTest 与 `check_cpp_quality`/`project_integrity` 全过（待 A1–A8 统一 DSH）。
- [x] A8 全引擎清理与统一验收（`16db764`、`6a42d62`、`d324f07`、`e9b1e64`）：清退零消费者 `ComputeEffectPass` 并同步 `render`/`runtime` 模块文档；收口 `StaticScene` 预留遍历缓冲/`addNode` 异常安全/自动 ID 溢出保护与统一 `validateHierarchyPlacement` 深度校验、新增 `PassInputValidator`/`Image2DRequirement` 与 `DeferredLightingPass` 全分辨率 AO 尺寸约束、统一 `DisplayPass`/`OverlayPass` 受检构图与 `OverlayPass` 命令冻结、`SwapchainFrameRecoveryGuard` 匿名命名空间/不可复制/恢复诊断合并、`GeometryDrawOptions` 精简与 `EditorApp::InteractiveStageResult`；代码经 DSH 审查无代码级阻断项（原 B1 门禁证据缺口已于最终提交 `e9b1e64` 补齐：双配置 clean-first 全量门禁 16/16 命令、Debug/RelWithDebInfo 各 166/166、65 GPU、零警告零错误，`input_hash` `d457cf1629570db21dbe2eaa4f870f59c1d1c7a170dac41456f3430f8dc71a35`，按用户确认收口不再二次送审）。

### 视图与消费者接口重构（B1–B6）

- [x] B1–B2 统一视图输入，分离每帧的世界上传和每个视图的 CPU 准备。验证双视图一次提交、窗口尺寸变化、旧视图和不兼容光照拒绝。
- [x] B3–B4 GTAO、Bloom、FXAA、Shader Lab 收窄输入，管线接收结果。配置按效果组织，保留 INI 和 GPU 布局。
- [x] B5–B6 使用 [RenderFrame](docs/modules/render/README.md#一帧的世界与视图) 管理提交和自动取消。编辑器按[消费者权限](docs/modules/runtime/README.md#消费者权限)借用场景和视口接口。
- B1–B6 已由用户确认通过。重命名前的 validation 门禁 16/16，Debug 与 RelWithDebInfo 各 166/166，按用户要求跳过独立评审。B3 仅覆盖列明的后处理效果。跨帧历史与多视图遥测留到 B7，Compute 共享抽象等待 B8 的实际效果需求。

### 渲染接口后续整理

- [x] C1–C2 将 PreparedView、RenderFrame 拆成同名头与实现。作用域持有提交与取消权，手动接口仅用于独立图。双配置增量测试各 7/7，覆盖混用拒绝、帧槽回收、双视图、GTAO 和公开头。
- C3–C5 候选随实际效果推进。修改阴影、光照或透明阶段时收窄黑板权限。新增效果时按实际重复提取纹理、缓冲和 mip 辅助函数，并验证从配置到 GPU 输出的开发流程。

### 效果开发系统与 Shader 组织（S1–S4 工程基线）

以下为已完成的工程实现。保留变体展开、热重载预检、图资源版本、类型化绑定和原有回归。下轮不重复立项。最终门禁与评审按实际回执登记。

- [x] S1 Shader 变体组与统一展开：`scripts/compile_shader.py` 新增声明式 `variant_groups` 展开真源与 `--list-entries`（`cmake/ArShaders.cmake` 与 `scripts/validation/project_integrity.py` 共享同一展开逻辑，并纳入产品目录下未登记 `.glsl` 检查）；`shaders/shaders.json` 将 `gbuffer`、`shadow`、`transparent`、`overlay`、`bloom`、`gtao` 与 2 组测试变体共 8 组收口为单源多阶段/多变体 `.glsl`（保持 58 项总条目 / 25 项产品逻辑 ID 与 ABI 零破坏），统一 `arTexSize2D` 并清理重复 include；`RuntimeRenderer::reloadChangedShaders` 增加变更集磁盘/元信息预检保旧；`check_shader_pipeline.py` 与 `test_project_integrity.py` 补齐变体组展开、宏冲突、重复 ID、增量选择重编与失败回滚回归；RelWithDebInfo `ar_engine_shaders` + `ar_engine_lib` 零警告、`shader-build-pipeline` 与 `workflow.py ci` 全过（待 S1–S4 双配置全量门禁与统一 DSH）。
- [x] S2 具名输入契约与全屏操作收口：新增 `passes/common/RenderContext.h`（`Texture`/`TextureMip`/`Buffer` 只读视图、`TextureTarget`/`MipChain`/`BufferTarget` 唯一可写游标、一次性写入意图、编译期成员指针 `PushBindings`/`RasterBindingScope` 先预检后登记、`FullscreenProgram<Args>` 与 `buildEffect`）及 `PassSamplerSlot` 事务采样器；全部 10 个全屏 Pass（`BloomPass`、`MipChainPass`、`FxaaPass`、`GtaoDepthPass`、`GtaoPass`、`SkyboxPass`、`DeferredLightingPass`、`ShaderLabPass`、`DisplayPass`、`OitCompositePass`）全部迁移至线性 `render(RenderContext&, ...)`，补充 `RenderContext` 契约单测（重叠、混合不兼容、一次性意图、首错短路）。
- [x] S3 计算与几何按真实调用链复用系统校验与录制：新增 `passes/common/ComputePipeline.h`，迁移 `GpuCullPass` 至 `ComputeProgram<CullComputeArgs>` + `createBuffer<T>` + `ctx.clear` + `ctx.compute`（保留 `CullCounts` 偏移 4 契约与零实例/零容量语义），`FrameTelemetry` 读回切至 `addCheckedTransferPass`；提取 `GeometryDrawPlan.h` `PackedStaticVertex` 共享顶点布局，全部 5 个几何 Pass（`GBufferPass`、`ShadowPass`、`TransparentForwardPass`、`OitAccumulationPass`、`OverlayPass`）统一复用共享顶点布局、混合常量、`PassSamplerSlot` 与显式目标清值/保留语义（`clearReverseZ`、`clearStandardDepth`、`blendInto`）。
- [x] S4 清退旧实现、命名与文档回填：清退全部 0 消费者过渡/旧抽象（删除 `EffectPass.{h,cpp}`、`FullscreenFilter.h`、`FullscreenInputs.h`、`SurfaceReads.h` 并同步 `CMakeLists.txt`），回填 [效果开发接口技术方案](docs/架构重塑/效果开发接口技术方案.md) 真实源码入口与验证范围并同步模块/架构文档；双配置 clean-first 全量门禁 `python scripts/build_checks.py` **16/16** 命令通过（Debug/RelWithDebInfo 各 166/166、每配置 65 GPU、零警告零错误，`input_hash` `88da46278f769390163398ba9ff52c24e6b2068d69e5973b09c643186e76b302`，待统一 DSH 评审）。

### 全部 Pass 与 Shader 作者接口（S5–S10）

执行[效果开发接口技术方案 §7–§8](docs/架构重塑/效果开发接口技术方案.md#85-分批执行与退出条件)。按实际调用链分批交付，每批同步修改 C++、Shader、共享参数及回归。先用 GTAO 验证作者能直接读懂参数与资源，再逐组迁移。保持算法、画面和 GPU 接口行为。

- [x] S5 核对当前工作区、现有 OpenSpec、Pass 与展开后的全部 Shader。记录源码、阶段、变体、参数、Buffer、消费者及验证入口。定义新建、覆盖、叠加和显式绑定语义，补错误绑定与资源版本反例。（已完成：`RenderResources.h`、`RenderContext.{h,cpp}` 落地 `FullscreenDraw<Push>`/`ComputeDispatch<Push>` 显式成员绑定、单遍预检登记、必填/重复/系统字段冲突检测与 `SurfaceInput` 代次缓存；OpenSpec 已派生；`test_render_scene_passes.cpp` 新增 5 组纯 CPU 边界反例；本机 RelWithDebInfo `render-gbuffer-input-validation` 实测通过）
- [x] S6 GTAO 完整样例。深度链、求值、双边滤波逐节点列出常量、读写纹理和 Buffer。拆分 GTAO 参数头，Shader 顶部直达输入定义。实测禁用、开启、Mip 变体及非法输入，按 §8.5 走查。（已完成：`shaders/shared/params/GtaoParams.h` 独立拆分、3 个 GTAO Shader 顶部直达输入、`GtaoPass.{h,cpp}` & `GtaoDepthPass.{h,cpp}` 零 Traits/零壳转换收敛至唯一 `GtaoInput`；本机 RelWithDebInfo `render-gtao-parity` 双后端实测通过且用户已确认接口体验）
- [x] S7 其余全屏效果。Bloom、MipChain、FXAA、天空、延迟光照、ShaderLab、Display、OIT 合成。验证逐级读写、叠加、按需裁剪与颜色空间。（工程已完成：全部 8 个全屏 Pass 迁至 `FullscreenProgram<Push>` + `ctx.fullscreen(program)` 显式成员绑定，彻底删除全部 8 个 `StepArgs`/`FullscreenProgramTraits`，对应 8 个全屏 Shader 补齐顶部 IO 契约与直接 include；58/58 Shader 编译反射与静态质量检查通过；待 S10 双配置全量门禁统一实测）
- [x] S8 计算与传输。GPU Cull、清零、截图与遥测读回。验证越界、空输入、计数偏移和提交前后失败。用实际计算入口检验共用接口。（工程已完成：`GpuCullPass` 迁至 `ComputeProgram<gpu::RenderCullPushParams>` + `ctx.compute(m_cull)` 显式读写绑定，删除 `CullComputeArgs`/`ComputeProgramTraits`，保留零实例跳过 dispatch、零容量与 `CullCounts` +4B 偏移契约；`render_scene_cull.comp` 与 `GeometryParams.h` 补齐顶部/字段契约；`FrameCapture` 升级 `addCheckedTransferPass` 统一受检出口与失败回收；待 S10 双配置全量门禁统一实测）
- [x] S9 几何与输出。GBuffer、Shadow、排序透明、OIT 累积、Overlay。覆盖 Direct/Indirect、深度、遮罩、混合、绕序和逐绘制裁剪。（工程已完成：核对全部 5 个几何/输出 Pass，补齐 `gbuffer.glsl`、`shadow.glsl`、`transparent.glsl`、`overlay.glsl` 顶部阶段/输入/输出/Buffer 契约与直接 `MaterialGpu.h`/`FrameGpu.h`/`LightGpu.h` include，补全 `AtmosphereParams.h` 与 `LightingParams.h` 逐字段来源/单位注释；58/58 Shader 编译反射全过；待 S10 双配置全量门禁统一实测）
- [x] S10 全量核对产品、共享和测试 Shader、构建依赖、热重载、安装包及所有 Pass 消费者。清退冗余入口，汇总覆盖矩阵与验证缺口。长脚本由用户运行，收到结果后再登记。（工程实现、代码复核与最终双配置 clean-first 全量门禁均已通过：落地单一 `ShaderPushContract<Push>`、极简 `stage(shader, format)`、8 种类语义校验与非类型化 `bindBuffer` 字节保护；完成 `BindingTrace` 弱引用寿命安全、延迟录制字符串 owned/帧线性内存保活、Compute 写入禁止弱化契约下限与 `BufferWriteIntent&&` 按值移动拥有、`SurfaceInput` 私有 `ValidationSeal`、稳定 Shader 字段名与 `debugAlias` 分离、保守退役如实记为 `ConservativelyRetired`、全 16 个产品 Pass 覆盖按需 `BindingTrace`、同名 Pass 按变体名/出现序号消歧（含同帧混合 `SHADOW_OPAQUE`+`SHADOW_MASK` 回归）以及关闭追踪成本边界校准；最终双配置 clean-first 全量门禁 `python scripts/build_checks.py` **16/16** 命令通过（Debug/RelWithDebInfo 各 166/166、每配置 65 GPU、零警告零错误，`input_hash` `fc4f69eef58d342eb166899b8df4778be370cf55c8a0f2ec62aaff5a966c853c`），`workflow.py ci` 与 `check_cpp_quality.py --worktree` 全过；按用户指令分批提交成果并转入 N1–N7）

### 引擎应用层与基础系统接口（N1–N7）

S10 交接后按[技术方案与验收表](docs/架构重塑/引擎应用层与基础系统接口技术方案.md#8-执行顺序与验收)推进。N1–N4 优先，N5 的量化随 T134，N6–N7 以真实反例决定改动。资产与组件扩展独立立项，见待办池。

- [x] N1 编辑动作与保存。先验证聚焦拒绝、异步命令单次推进和保存失败。（工程已完成：`FreeCameraController::focusOnPoint` 统一相机取景数学，`editor/core/ViewportNavigation.{h,cpp}` 落地两阶段临时控制器准备+后端接受后交换事务覆盖聚焦与重置；`CommandService` 新增 `MaterialCommandView`/`NodeCommandView`/`HierarchyCommandView`/`LightingCommandView` 编译期最小权限视图与 `IMaterialCommand`/`INodeCommand`/`IHierarchyCommand`/`ILightingCommand` 叶子基类并拆分 `DeferredRenameCmd` 与 `DeferredHierarchyCommand`；落地含 `sceneGeneration`/`editRevision`/`hasPendingCommands`/`hasActivePreview`/`isDirty` 的 `FrameEditReceipt`、`commitPreviewsOnly` 与 `DocumentService::save` 统一保存裁决；F4 进一步将方向光并入 `ISceneLightingEdits` / `DirectionalLightEditCmd` / `makeDirectionalLightPreview`，移除临时 `recordExternalEditFailure` 平行路径，实现拖拽预览合并、Undo/Redo 与失败同帧阻断保存/保存退出；补齐聚焦拒绝保旧、Pending 连续保存单次推进、拖动中保存与撤销回保存点、陈旧/跨代回执拒绝、子树恢复选区与材质重映射、方向光预览合并/取消/失败阻断保存与真实 `processEditorActions` 回归；待 N1–N7 + F1–F4 双配置全量门禁与统一评审）
- [x] N2 输入、启动配置与 Runtime 门面。明确事件消费和快照寿命。（工程已完成：新增 `platform::EventPollPolicy`、`runtime::PresentFrameRequest` 与 `RuntimeSession::finishFrameWithoutPresent()`，`FrameCoordinator` 将 `pollFrameInput()`、`sampleWindowInput()` 与 `presentFrame(PollAtEntry)` 统一纳入 `m_frameInputPolled` 单次轮询守卫，防止 `sampleWindowInput` 绕过守卫或重复抽干事件队列，同时保留工具独立采样与跳过呈现能力；`WindowInputTracker::setFocused(false)` 与 `Window::Impl::handleFocus` 失焦同步释放 `CursorMode::Disabled` 鼠标捕获；`RuntimeConfig::forCapabilityQuery` 用 `std::optional<uint32_t>` 严格区分模式默认 API 与显式 API 冲突（交由 `RuntimeSession::start` 统一拒绝，绝不静默降级），配套 `forProductWindow`、纯无副作用 `editor/app/EditorStartup` 与 `assetJobs` 命名；补齐失焦释放、重复轮询/`sampleWindowInput`/`AlreadyPolled`/最小化暂停/跳过呈现、显式 API 冲突拒绝及启动优先级黄金回归；待 N1–N7 双配置全量门禁与统一评审）
- [x] N3 资产请求与加载。按完成情况补齐四个名额，核对取消与阻塞入口。（工程已完成：核实编辑器交互路径已 100% 走 `beginMeshPrefetch`/`pollMeshPrefetch` 零调用 `loadSingleMesh`/`spawnMeshNode`，明确 `loadSingleMesh` 仅限同步工具与测试入口；修复 `SceneAssetLoader::takeReady()` 四名额滑动窗口，收割终态后立即 `schedule()` 补齐空位（同时避免 UI 忙等并同轮收割缓存命中）；彻底分离三个取消生命周期——`StaticSceneSession::cancelOpen()` 仅调用 `cancelPendingOpen()` 不影响活动场景预取、成功切换场景在 `commitPrepared()` 后调用 `cancelAllMeshPrefetches()`、`closeAssetRequests()` 完整关闭清理全部请求；新增可控执行器 5 资产滑动窗口回归与 4 组 `StaticSceneSession` 取消隔离回归；资产缓存调度复杂度暂不改造、留待 T134 实测评估；待 N1–N7 双配置全量门禁与统一评审）
- [x] N4 场景发布。收敛完整替换与增量编辑的确认边界、失败保旧和错误来源。（工程已完成：`StaticSceneSession::State::confirmPublication` 统一全量替换（`commitPrepared`）与增量编辑（`accept`）的防重入/批次预检/准备/确认路径；`setNodeTransform`/`setNodeParent`/`setNodeVisibility` 引入非拷贝 `noexcept` RAII `ScopedSceneRollback` 守卫自动恢复旧权威状态并遵循既有“失败停止、脏变化允许重试”契约；`SceneCoordinator::renameNode`/`save` 统一经 `sceneError()` 保留来源路径；在 `test_scene_hierarchy.cpp` 补齐拒绝保旧、重试单次发布及 `ErrorCategory`/`ErrorStage`/`ErrorOrigin` 原样透传回归；同步迁移 `test_skybox_and_pbr_parity.cpp` 至 `PresentFrameRequest`；待 N1–N7 双配置全量门禁与统一评审）
- [x] N5 RenderWorld 编辑成本。随 T134 测量，按证据决定存储改造。（测量基建已完成、不提前改造存储：`InstanceTable::estimatedMemoryBytes()`、`WorldEditCostStats` 与 `RenderWorld::lastEditCost()` 零堆分配采集每次 `applyDelta` 的绑定数、变更行、实际 fork 流集合与候选表复制字节、冻结快照新分配字节、CPU 微秒耗时，并配合 `WorldFrame::uploaded` 观察各槽上传字节；在 `test_instance_buffers.cpp` 落地覆盖静止/单物体连续拖动（含预热与中位数/P95）/父节点子树/共享材质/透明重分类 5 类场景的确定性测量与旧快照保活回归；存储结构是否进一步改分页/列复用严格留待 T134 大场景实测数据决定；待 N1–N7 双配置全量门禁与统一评审）
- [x] N6 帧提交、呈现恢复和 RHI 退役。用提交前后故障验证交接。（工程已完成：逐项核对 `QueueScheduler`、`Swapchain`、`RetireQueue`、`FrameStagingRing`、`TransientBufferPool`/`TransientImagePool` 与 `AsyncUploader` 的同步与退役保护；`FrameCapture::onSubmitted` 禁止无效 `SyncPoint` 及重复覆写已提交完成点，`onAborted` 对误传已提交票据自动降级为安全退役；`RuntimeRenderer` 新增私有不可拷贝 `SubmittedFrameHandoff` 关联 `SyncPoint`/帧槽/`submittedFrame`/`CaptureTicket`/CPU 计时，在 `RenderFrame::submit()` 独占提交并恰好通知 `RenderWorld` 一次后先完成捕获交接再解除提交前保护，`present()` 返回可恢复 `OutOfDate` 时标记重建并经 `RetireQueue` 退役捕获缓冲而非触发提交前回滚或不可恢复锁死，致命错误锁存状态且关闭零泄漏；在 `test_frame_capture.cpp` 与 `test_runtime_session.cpp` 补齐单次 `SyncPoint` 绑定防重、`PostSubmitOutOfDate`/`PostSubmitFatalError` 故障注入与幂等关闭回归；待 N1–N7 双配置全量门禁与统一评审）
- [x] N7 Core 与跨模块契约。核对任务、内存、配置和错误归属，清退已迁移旧入口。（工程已完成：逐项核对 `JobSystem`（`completing`/`finalized`/`resultTaken`、析构期依赖注册、容量背压回滚）、`RenderConfigStore`/`IniCodec`（整层事务拒绝、结构化 `ConfigIssue` 文件/行号/键名、坏层不污染用户偏好）及跨模块旧入口消费者清单（确认 `RuntimeSession::presentFrame` 3 参兼容重载仍有大量老测试消费故保留轻量转发，其余无消费者过渡符号零残留）；在 `test_job_system_v2.cpp` 补齐捕获析构期间注册依赖的通知回归，在 `test_render_config.cpp` 补齐结构化 `file`/`line`/`key` 诊断与坏 `project.ini` 保留合法 `user.ini` 回归；同步更新 `docs/modules/render/README.md` 与 `docs/modules/runtime/README.md`；待 N1–N7 + F1–F4 双配置全量门禁与统一评审）
- [x] N1–N7 复审收口（F1–F4）。聚焦局部可读性、事务与边界整理（不扩建新全引擎重构）：
  - **F1 场景编辑事务统一与按职责拆分**（`11e1cb6`）：将原 ~2,180 行 `StaticSceneSession.cpp` 拆至 `engine/runtime/src/scene/{StaticSceneState.h, SceneEditTransaction.{h,cpp}, SceneHierarchyEdits.cpp, SceneMaterialEdits.cpp, SceneLightEdits.cpp, ScenePicking.cpp, StaticSceneSession.cpp}`，统一 `StaticSceneSession::State::EditTransaction` LIFO RAII 回滚与提取/确认；修复 `updateNodeLight` 回滚、`renameNode` 与 `removeNode` 误调 `acknowledgeChanges(*batch)` 清掉无关待提交变更的 3 处缺陷并补齐回归。
  - **F2 EditorActions 接口边界清理**（`28477a7`）：独立 `editor/app/EditorActions.h`（`EditorActionOutcome`、`EditorActionEnvironment`、`EditorActionContext`、`processEditorActions`），消除原 10 参数静态 `EditorApp::processActions` 与模糊 `bool` 返回值，拆分窄依赖子函数并恢复 `EditorApp` 单一公开 `run(...)` 入口。
  - **F3 输入帧 RAII 守卫**（`030cc9e`）：新增 move-only `ar::runtime::InputFrameScope` 与 `RuntimeSession::beginInputFrame()`，在 `EditorApp` 各提前返回/错误分支自动结束单帧输入周期并移除全部 4 处手工 `finishFrameWithoutPresent()`，补齐早退、移动与防双释放回归。
  - **F4 方向光编辑命令统一**（`c94d4c7`）：新增 `ISceneLightingEdits` / `LightingCommandView` / `ILightingCommand` / `DirectionalLightEditCmd` / `makeDirectionalLightPreview`，`RenderSettingsPanel` 滑块/取色接入预览合并、阴影复选框走单步命令，彻底移除临时 `recordExternalEditFailure` 平行路径。
  - **F1–F4 最终边界收口**（`afa3b72`、`2394e5b`）：① 观察预设与方向光撤销一致性——`applyViewportAndPresetActions` 加载预设前收敛活跃预览，经 `applyObservationSettings` 原子发布后若持久化内容变更，由 `CommandService::recordCommittedCommand` 将 `DirectionalLightEditCmd` 纳入撤销栈（重复加载同值不新增冗余步、失败不污染历史、移除栈外 `markSceneDirty()`）；② 方向光未设置状态恢复——`StaticScene::clearDirectionalLight`、`StaticSceneSession::applyDirectionalLight(std::optional<...>)`、`ISceneQueries::sceneDirectionalLightOverride()` 与 `ISceneLightingEdits::setDirectionalLightOverride(...)` 精确区分未设置（`nullopt`，JSON 省略 `directional_light`）与显式默认值，撤销/取消预览同步回退渲染后端默认光；③ `InputFrameScope` 生命周期——引入单调 `m_activeInputCycle` 代次令牌，明确单帧借用寿命，过期 scope 析构/移动赋值绝不干扰后续输入周期、调用 `present()` 明确返回 `InvalidState`；④ `SceneEditTransaction` 异常安全——所有编辑路径均先于权威修改注册栈上回滚状态、`RestoreShared` 延迟删除孤儿覆写材质以消除回滚堆分配、`~EditTransaction()` 捕获意外异常防 `std::terminate`、`restoreSubtreeSnapshot` 预留回滚向量（其同步 `loadSingleMesh` 预加载记为 T134 性能观察项）。
  - **本轮架构重构收口验证**：`2394e5b` 双配置 clean-first 全量门禁 `python scripts/build_checks.py` **16/16** 命令通过（Debug/RelWithDebInfo 各 166/166、每配置 65 GPU、零警告零错误，`input_hash` `8071d8e0ed0f2f0a352f8e9ef8414ee55ffbb5b1d454776c0a86e86d138b064c`）；用户已确认通过本轮架构阶段（未另行追加独立 DSH 评审），正式结束以架构为主的重构阶段，转入 T131 渲染算法开发。

### Bindless 与 Heap 调试工具（D1–D6）

[技术方案、排查手册与验收](docs/架构重塑/分层改进/07-Bindless与Heap调试排查附录.md)。沿用 T118 已有调试视图和 S 阶段追踪。首批 D1 → D2，随后 D3 服务 T131 学习和验收。D4–D6 按实际故障单独安排，不阻塞 GTAO。

**已有基础**　Set / Heap 共用 Bindless 接口，已有句柄代次、录制保护、延迟退役、BindingTrace 按需捕获、推送字节与资源版本反查、双后端和像素探针。已有 Debug 二进制的 `BindingTrace captures GTAO*` 抽样通过 451 条断言，仅为测试基线，未验证编辑器产品接线。

- [ ] D1 Runtime 单帧绑定捕获。复用 BindingTraceSession，关联录制编号、帧槽与真实提交点。验证取消、呈现重试、空匹配、截断及关闭，禁用时不新增 GPU 工作。
- [ ] D2 Editor Pass Inspector。显示后端、变体、参数、资源、视图范围与槽位，支持复制报告。用真实 GBuffer → GTAO 和同名 Shadow 变体验收。
- [ ] D3 Texture Viewer。按需捕获指定版本、Mip 与 Layer，首批支持深度、法线和 AO。验证异步退役、别名复用、切场景与关闭。
- [ ] D4 Bindless Inspector。按设备、类别、代次与提交查询有界槽位历史，核对 Set 数组和 Heap 布局，验证旧槽复用。
- [ ] D5 Graph Viewer。展示资源版本、依赖、屏障、裁剪与物理复用，验证仅查看时不改变图。
- [ ] D6 GPU 访问诊断。对选定像素或实例执行受控着色器插桩，验证动态材质索引、合法错图与越界处理，正式变体不写诊断缓冲。

### E1c 渲染验收与 E4b 稳定四级 CSM（T131–T138）

按 [开发路线](docs/开发路线.md#3-执行顺序与阶段出口) 恢复渲染算法开发：

- [ ] T131（E1c）GTAO 综合画质与性能验收：核对已有空间 GTAO 与双边滤波（Reverse-Z 视空间重建、法线空间/地平角积分、半径/衰减/屏幕边界、双边滤波/漏光/光晕/移动闪烁、对直接光/自发光/IBL 影响、Sponza/材质实验室/复杂模型对照、关闭裁剪、GPU 分项计时与设置保存重开）。
  - 首段已接入 [32 / 18 / 16 样本对照](docs/第二阶段/E1c后处理与展示.md)，保留 32 默认档。编辑器与 INI、GPU 折角探针及双后端对照通过，双配置增量各 7/7。多场景运动画质、GPU 分项耗时与阶段评审待完成。
  - [x] T131.3 [单次 Compute 深度预过滤](docs/第二阶段/E1c后处理与展示.md#t1313-单次-compute-生成-gtao-深度链)。保留 D32 直读与默认逐级 Raster，新增 `render_gtao_depth.comp`（8×8 单次 Dispatch 1–5 级归约）、`ComputeDispatch` 深度采样读与单 mip 存储纹理写契约、`GtaoDepthBackend::Compute` 能力查询与无静默回退拒绝、`CommandContext::recordedDispatchCount()` 及编辑器会话切换开关；补齐 CPU 奇数分区/契约单测与双后端 GPU 逐 mip 读回/三档 AO/BindingTrace 回归。双配置 clean-first 全量门禁 `python scripts/build_checks.py` 16/16 命令通过（Debug/RelWithDebInfo 各 166/166、每配置 65 GPU、零警告零错误，`input_hash` `06d22ff8ba05c214fcae0b3bc0e40eaa5bb394696c18e700d027f6904f0fdc60`），`check_cpp_quality.py --worktree` 与 `workflow.py ci` 全过，DSH 独立评审 **PASS**（性能、RenderDoc 抓帧及多场景验收归 T131.4；不支持 Compute 设备的独立硬件负向实测列为非阻断观察项）。
  - [x] T131.4 依照 [GTAO 技术方案](docs/第二阶段/GTAO技术方案.md) 完成全分辨率（Sponza 720p / 1080p / 1440p）与多场景（Sculpture Studio、Showroom）画质与性能实测。复用 `FrameTelemetry` 与 `ar_engine --benchmark` 新增 GTAO 三分项 GPU 计时、4 条确定性相机路径与独立 `capture_only` 无损 PNG 捕获；RTX 4060 Laptop / Vulkan 1.4.357 `RelWithDebInfo` 无验证层完成 Sponza 1080p 74 组与扩展矩阵（720p/1440p/Sculptures/Showroom）全量 ABBA 实测及 Set 1.3 抽查（`raster_32` vs `compute_32` 及 Heap vs Set 全场景 MAE = 0.0000），原始 CSV/JSON/PNG 保存在 `build/benchmarks/t131-4-sponza-1080p/` 与 `build/benchmarks/t131-4-extended/`，数据与结论见[E1c后处理与展示](docs/第二阶段/E1c后处理与展示.md#t1314-sponza-1080p-综合画质与性能实测)。
  - [x] T131.5 依据 T131.4 多分辨率/多场景实测冻结默认产品基线：保持 `Baseline32`（4×4）与 `depthMips = false`（开启深度链时默认 `Raster`，较 Compute 快 2.0–2.4×）；`Smooth Depth LOD` 实测负收益保持关闭；不支持 `R32Float` StorageImage 时显式拒绝不静默回退；`editor-render-config` 设置持久化回归通过（1/1 PASS），复跑与手动对照方法已记录于[E1c后处理与展示](docs/第二阶段/E1c后处理与展示.md#t1315-基础版本默认选型与冻结基线)。
  - [x] T131.2 [深度 LOD 对照实验](docs/第二阶段/E1c后处理与展示.md)已接入会话开关并随 T131.4/T131.5 完成多场景实测（实测负收益，维持默认关闭）；双配置构建、反射与双后端 GPU 回归均已通过。
  - [x] T131.1 [单像素推导与滤波前后对照](docs/第二阶段/E1c后处理与展示.md)与多场景移动观察已随 T131.4/T131.5 收口，构建与双后端 GPU 回归已随全量门禁验证通过。
  - 按用户确认的五步拆解推进：**T131.1** 算法复核与学习（GTAO 论文 / Intel XeGTAO / Flower AO / 本引擎 Shader 对照）→ **T131.2** Depth LOD 优化 → **T131.3** Compute Shader 单遍多 Mip 深度预过滤（保留旧路径对照）→ **T131.4** 多场景（Sponza / Buddha / Bunny / Dragon / 材质实验室）与 720p/1080p/1440p 画质与性能验收 → **T131.5** 确定产品默认方案。
- [x] GTAO 进阶 P0（AO-01～AO-03 工程实现、双后端等价性、双配置全量 `build_checks.py` 16/16 门禁及最终二进制 `5f919dd0...` 全套 290 份实测报告/摘要均已完成，保持 T131.5 冻结默认基线不覆盖，实验数据并入 T134；待 DSH 复核确认）。
  - [x] AO-01 薄物体与采样半径。抽离 [gtao_eval_core.glsl](shaders/common/gtao_eval_core.glsl) 对照原始极值、Flower 地平线衰减与 XeGTAO 视空间 Z 轴补偿，及 64/128/256 px 半径上限；补齐薄杆 vs 同高度厚墙及近景半径双后端 GPU 夹具（`render-gtao-parity` 通过，禁用态与基线逐位一致）并完成最终二进制 `5f919dd0...` Sponza/Sculptures 1080p 实测（`build/benchmarks/ao01-thin-and-radius/`）。结论：`XeGTAO Z-Comp (0.50)` 最克制，Flower 衰减易削弱雕像狭小褶皱，固定 4 步放大至 256 px 会跳过极近接触缝；维持 T131.5 冻结默认基线，保留会话对照开关，详见 [GTAO 技术方案](docs/第二阶段/GTAO技术方案.md)。
  - [x] AO-02 Compute Evaluate。新增 8×8 [render_gtao_eval.comp](shaders/lighting/render_gtao_eval.comp)（D32/Mips 双变体）共用 [gtao_eval_core.glsl](shaders/common/gtao_eval_core.glsl)，接入 `R8Unorm StorageImage` 能力检查与无静默回退拒绝；奇数/非整组尺寸（`1×1`/`1×7`/`17×9`/`65×37`/`64×64`）与最终二进制 `5f919dd0...` Sponza 1080p/1440p 双后端实测 Raw AO 全图 `max_diff = 0/255`（0 差异像素）。1080p 下单项略慢于 Fragment，1440p 略快；保持 Fragment 默认，详见 [GTAO 技术方案](docs/第二阶段/GTAO技术方案.md)。
  - [x] AO-03 Compute Blur。抽离 [gtao_blur_core.glsl](shaders/common/gtao_blur_core.glsl) 并新增同源三变体 [render_gtao_blur.comp](shaders/lighting/render_gtao_blur.comp)（Direct 0 B / Shared 8×8 2,880 B / Shared 16×16 8,000 B LDS，全线程一致屏障后屏蔽越界）；奇数/非整组与最终二进制 `5f919dd0...` Sponza 1080p/1440p 全 5 种组合 + 双后端实测 `max_diff = 0/255`（0 差异像素）。实测 `Compute Eval + Shared 16×16` 使 1080p/1440p Blur 分别提速 **52.5% / 43.5%**（1.347→0.640 ms / 2.518→1.423 ms）、整帧提速 **8.3% / 14.3%**（Direct 慢 13.5%–24.0%）；暂维持 T131.5 冻结基线，结论并入 T134，详见 [GTAO 技术方案](docs/第二阶段/GTAO技术方案.md)。
- [x] T132（E1c）[后处理系统技术方案](docs/第二阶段/后处理系统技术方案.md)：Bloom / FXAA / Tone Mapping / Exposure 数值正确性、工程实现与设置持久化综合验收（T132.1–T132.5 工程实现、双配置全量门禁 `16/16`、Debug/RelWithDebInfo 各 `170/170`、`input_hash = a20c0b90...`、最终二进制 `7d9c2b2a...` 42 项基准及统一 DSH 独立评审 **PASS**）。
  - [x] T132.1 HDR 与颜色空间全链路审查。完整追踪 `Scene.HdrColor (RGBA16F) → BloomChain (RGBA16F) → DisplayPass → PostProcess.DisplayLdr → FxaaPass → OverlayPass → Swapchain / EditorViewportColor (Rgba8Srgb)`，确认 Editor 视口 `decodeTexelSrgb = false` 无双重 decode、Overlay 严格后置零 UI 污染；修复 [render_fxaa.frag](shaders/postprocess/render_fxaa.frag) 在 UNORM 目标上的二次 `sqrt()` 亮度畸变（复用 `RenderFxaaPushParams::inputIsLinear` 保持 32 B ABI）与零阈值平坦区除零 NaN，补齐 sRGB vs UNORM（含 FXAA 高光斜边）、零阈值平坦区与 Overlay UI 隔离 GPU 回归。
  - [x] T132.2 Bloom 数值边界与工程修复。修正 [bloom.glsl](shaders/postprocess/bloom.glsl) `reduce13Tap` 使用 `1.0 / arTexSize2D(bloom.sourceSlot, 0)` 消除奇数分辨率步长偏差，并补齐 `sanitizeHdr` 拦截 `NaN`/`±Inf`/FP16 溢出防整链毒化；新增全黑、Karis 单亮点、色块、软阈值/硬阈值边界、NaN/Inf/负值、奇数与极小尺寸（`1×1`/`17×9`/`65×37`）、`mipCount = 1/3/5` 及 Heap/Set 一致性 GPU 回归。
  - [x] T132.3 Tone Mapping（ACES / AgX / Reinhard / Neutral）与 Exposure EV 数值防护与对照验证。在 [render_display.frag](shaders/output/render_display.frag) 补齐 `sanitizeLinearHdr`（`NaN`/负值归零、`+Inf` 钳位至 FP16 上限并限制曝光后上限）及 Emissive 调试视图防护，修复 `+Inf` 在 ACES/Reinhard/Neutral 下变 `0` 黑点缺陷；新增四曲线零输入、灰阶单调性、高光压缩、EV 2 次幂等价、RGB 色度与高饱和去饱和、NaN/±Inf 及 Emissive+Bloom 合成双后端 GPU 回归。
  - [x] T132.4 FXAA 3.11 色彩空间修正与确定性图案验证。核对感知 luma、局部对比度阈值、3×3 子像素混合、主边方向与 4 步端点搜索；新增浅斜率斜边平滑、纯水平/垂直边、1×1 棋盘格 `subpixelQuality` 对照、`1×1`/`2×2`/`17×9` 与视口贴边条及双后端逐字节一致 GPU 回归。
  - [x] T132.5 综合验收与多场景实测。在 [RenderConfigSchema.cpp](editor/app/config/RenderConfigSchema.cpp) 与 [RenderSettingsPanel.cpp](editor/ui/panels/RenderSettingsPanel.cpp) 补齐 `r.tonemap.mode` INI 持久化与非法范围整层原子拒绝（`editor-render-config` 通过）；扩展 [FrameTimings.h](engine/render/include/render/frame/FrameTimings.h) / [FrameTelemetry.cpp](engine/render/src/frame/FrameTelemetry.cpp) 与 [BenchmarkRun.cpp](editor/BenchmarkRun.cpp) 支持 `bloomMs`/`fxaaMs` 聚合及 `post_process.{bloom,fxaa,tone_mapping}` 配置；完成最终构建 `7d9c2b2a...`（`input_hash = a20c0b90...`）Sponza / Showroom / Sculpture Studio 三场景 1080p 42 项 Heap 1.4 实测与 Set 1.3 抽查（后处理合计 `0.338–0.536 ms`，5 Mips Bloom `0.137–0.156 ms`，Sponza Heap vs Set 逐像素 `MAE = 0.0000`, `MaxDiff = 0`，全部 43 份 JSON `build_identity` 校验 0 失配，归档于 `build/benchmarks/t132-postprocess/t132_report.json`；统一 DSH **PASS**）。
- [x] [原生 TAA 与时域渲染](docs/第二阶段/原生TAA技术方案.md)（T132 之后、T133 之前）。先确认 HDR、输出编码、FXAA 与 Overlay 对照，保留原默认。按 TA 顺序实施，TAAU 与 SDK 不在本批（TA-01～TA-10 全部完成工程实现、双配置全量门禁 `16/16` 与 `171/171`、零警告零错误，最终 `input_hash = 2f234748...` / RelWithDebInfo `build_id = 52eb6e5e...`，DSH 统一评审 **PASS**）。
  - [x] TA-01 运动矢量。新增 320 B `TemporalViewGpu`（TA-08 扩展 `skyReproject` 与 `historyAge`）与 80 B `InstancePrevTransformGpu`（保持 320 B `FrameGpu` ABI 不变）、32 B `RenderGeometryMotionPushParams`、`DeviceCaps::maxColorAttachments` 能力检查与同源变体 `render_scene_gbuffer_motion.{vert,frag}`（第 5 个 `RGBA16F` 附件打包 `(motionU, motionV, expectedPrevViewDepth, validCode)`，精确区分 `1.0` Motion+History 有效、`0.5` 仅 Motion 有效/前帧出屏越裁剪面与 `0.0` 无效）；按稳定 `objectId` + 几何指纹匹配前帧变换，修复 `RuntimeRenderer` 使用真实活动场景代次 `SceneCoordinator::generation()`（与 `staticSceneUploads` 彻底分离）；在 `render_display.frag` 与 `RenderSettingsPanel` 接入 `MotionDirection`/`MotionMagnitude`/`InvalidMotion`（绿/琥珀黄/洋红）三类旁路诊断；`render-temporal-foundation` 与 `sample-runtime-temporal-history` 通过双配置全量门禁（各 `170/170`，含 Vulkan Sync Validation；统一 DSH **PASS**）。
  - [x] TA-02 相机抖动。新增公开头 `render/frame/TemporalCamera.h` 与实现，提供 1-based 居中 Halton(2,3) 8 相位序列（支持暂停、固定相位与步进，默认关闭）、匹配 Reverse-Z 与负高度视口的 `makeJitteredProjection` / `applyCameraJitter`、带 1 px 保护边的保守未抖动剔除视锥 `makeConservativeCullProjection`；主视图 GBuffer/深度/光照/GTAO/天空/透明统一消费抖动主投影，CPU 与 GPU 剔除使用保守未抖动 `cullFrame`，阴影/Gizmo/拾取/UI 保持稳定；`render-temporal-foundation` 与 `public-headers`（96/96）通过双配置全量门禁（统一 DSH **PASS**）。
  - [x] TA-03 历史资源。新增 `Renderer` 私有 `ViewHistoryStore`（严格 `PublishedState`/`PendingCandidate` 两阶段发布与提交期零堆分配、分离 CPU 相机/对象与 GPU Color/Depth 有效性，准备期绝不提前退役旧图或污染已发布状态，Resize/Disable/分配失败取消完整保旧，活跃帧 `destroyViewHistory` 安全延迟至帧末）、私有 `TemporalViewPreparation`（基于 `TemporalRequirements` 按真实消费者激活，Off/FXAA 路径 O(1) 零对象遍历与零堆分配）与独立 `TemporalHistoryExportPass` + `render_temporal_history_depth.frag` + `TemporalParams.h`（彻底解耦 GTAO）；`render-temporal-foundation` 与 `sample-runtime-temporal-history` 通过双配置全量门禁（统一 DSH **PASS**）。
  - [x] TA-04 基础重投影。新增 8×8 Compute [TaaPass.cpp](engine/render/src/passes/postprocess/TaaPass.cpp)、[taa_core.glsl](shaders/common/taa_core.glsl) 与 [render_taa_resolve.comp](shaders/postprocess/render_taa_resolve.comp)（96 B `RenderTaaResolvePushParams`），将线性 HDR 与参考深度直接写回候选历史纹理零全屏拷贝（替代 TA-03 Copy 导出，绝不覆盖 TAA 历史）；支持固定输出网格重建（Bilinear / Blackman-Harris 3×3）、历史过滤（Bilinear / 修正第 3 采样点后的 5-tap Catmull-Rom 抗振铃）与 5 类非污染独立调试视图；补齐 `Camera Cut` 产品信号（Reset/Focus/Load Preset 断历史，WASD 连续）；`render-taa-resolve` 与 `sample-runtime-taa-parity` 通过双配置全量门禁（统一 DSH **PASS**）。
  - [x] TA-05 邻域裁剪。在 [render_taa_resolve.comp](shaders/postprocess/render_taa_resolve.comp) 与 [taa_core.glsl](shaders/common/taa_core.glsl) 实现 `None` / `RgbClamp` / `YcocgClamp` / `YcocgAabbClip`（零范围 AABB 安全保护与 Karis 亮度压缩），并接入 `PreClipHistory` / `PostClipHistory` / `ClipMagnitude` 诊断；`render-taa-resolve` 验证高动态（>100 nit）/饱和/近黑边界无 NaN 且残影压制 >95%；最终构建 `7d9c2b2a...` Sponza 1080p `corner_reveal` 首帧残差相对 TA-04 下降 **59.8%**（`16.587 -> 6.669` u8 MAE；统一 DSH **PASS**）。
  - [x] TA-06 方差限制。采用 FP32 3×3 一阶/二阶矩（$\mu \pm \gamma\sigma$ 与 3×3 AABB 求交，可调 `varianceGamma`），并加入 10×10 共享内存 Tile Cache（1.6 KB LDS，零分支 barrier）；`render-taa-resolve` 验证常量零方差平坦区无 NaN、$\gamma \in \{0.75, 1.25, 2.5\}$ 扫描与高光脉冲稳定性；最终构建 `7d9c2b2a...` Sponza 1080p `corner_reveal` 首帧残差降至 `5.821`（相对 TA-04 降 **64.9%**），1080p Resolve 实测 `0.663 ms`（统一 DSH **PASS**）。
  - [x] TA-07 显露与速度膨胀。实现预计旧视深 `expectedPrevViewDepth` 与 4 点历史深度一致性检验（`absTol + relTol * expectedZ`）、Reverse-Z 最近前景 `Center` / `Cross5` / `Box3x3` 同源速度膨胀（速度、预计深度与有效码来自同一前景像素）、天空分类及 `DisocclusionMask` / `DilatedVelocity` / `DepthDifference` / `RejectReason` 诊断；`render-taa-resolve` 验证前景移开立即拒绝旧绿史（`G: >1.2 -> <0.25`）；最终构建 `7d9c2b2a...` Sponza 1080p `corner_reveal` 首帧残差再降 **53.4%**（`5.821 -> 2.715`，相对 TA-04 累计降 **83.6%**；统一 DSH **PASS**）。
  - [x] TA-08 产品 Resolve。实现自适应 `historyWeight`（历史年龄坡道 + 像素速度 + 亮度对比 + 裁剪幅度 + 透明响应）、320 B `TemporalViewGpu::skyReproject` 远天纯旋转重投影（纯平移零速度）、Sorted 透明 2-MRT `R8Unorm` 响应遮罩（`render_scene_transparent_reactive.frag`）与 OIT 零显存复用 `1 - revealage`、`AntiAliasingMode { Off, Fxaa, Taa }` 严格互斥与 `r.aa.mode` INI 持久化（兼容遗留 `r.fxaa.enabled`）、编辑器 TAA 控制面板与 `taaMs`/`GBufferMotion` 计时统计；双配置全量门禁 `16/16`（Debug/RelWithDebInfo 各 `170/170`、`input_hash = a20c0b90...`）全部通过；最终构建 `7d9c2b2a...` 25 项基准全部 0 失配（Sponza 1080p Heap 1.4 vs Set 1.3 `MAE = 0.0 / MaxDiff = 0`，1080p 静止 8 帧时间标准差 `0.001257`，RTX 4060 1080p `TaaResolve` 实测 `0.671–0.796 ms`，720p `0.478 ms`，1440p `1.366 ms`，原始报告见 `build/benchmarks/ta04-08-taa/taa_report.json`；保留原默认 AA 不变；统一 DSH **PASS**）。
  - [x] TA-09 可选锐化。工程实现与三场景对照完成，修正均匀 HDR 过亮截断并验证三种滤波（UnsharpMask / CAS / RCAS）、未锐化 TAA 历史逐 bit 不变与 Heap / Set 一致性；默认关闭；通过双配置 171/171 全量门禁（`input_hash = 2f234748...`）与 DSH 统一评审 **PASS**。
  - [x] TA-10 Temporal GTAO。工程实现完成，独立 `HistoryImagePool` 隔离五类历史域，与 TAA 共享深度判定（AO 与共享深度采用抖动栅格、TAA 颜色采用固定网格），修复显露边缘、暂停切镜、相位单步与 Halton 7→6 轮廓显露/亚像素横移回归；通过双配置 171/171 全量门禁（`input_hash = 2f234748...`、RelWithDebInfo `build_id = 52eb6e5e...`）、Python 75/75（`build/logs/dsh-python-75.log`）与 DSH 统一评审 **PASS**；最终二进制 Sponza 1080p Heap 实测 Temporal 16 对 Spatial 32 的 GTAO 中位数 `4.226 / 6.768 ms`（`-37.6%`），整帧 GPU `8.907 / 10.606 ms`（`-16.0%`），旧版本报告保留为历史对照，详见[原生 TAA 技术方案](docs/第二阶段/原生TAA技术方案.md)与[T134 性能实验](docs/第二阶段/E1c后处理与展示.md#t134-性能实验)。
- [ ] T133（E1c）[Feature Test 图形效果验证场景](editor/content/SceneLibrary.md)。首版已接入 View → Demo Scenes（30 实例、2 机位、4 组同路径对照、安装包校验），工程实现已通过双配置 171/171 全量门禁（`input_hash = 2f234748...`）与 DSH 统一评审 **PASS**；人工交互视觉验收未确认，保持待验收。
- [x] T134（E1c）CPU / GPU / 显存及编辑性能基线测量。工程实现、双配置 171/171 全量门禁（`input_hash = 2f234748...`）、DSH 统一评审 **PASS** 与最终构建 `52eb6e5e...` 实测均已完成（Sponza 1080p Heap `scripts/measure_gtao.py` 3 轮：Off `4.034 ms` / Spatial 32 `10.606 ms` / Temporal 16 `8.907 ms`，AO `6.768 -> 4.226 ms` `-37.6%`，History VRAM `49.77 / 49.77 / 53.91 MB`；`InstanceTable` 单节点编辑 3 轮中位 24/1024/4096 行分别为 `4.80/5.70`、`266.60/341.10`、`1150.55/1520.40 µs`，增量补传 `320 B`），旧构建报告保留为历史对照，详见[实测与复跑](docs/第二阶段/E1c后处理与展示.md#t134-性能实验)。
  - [x] T134.1 跟踪一次 GTAO 深度写入到采样、AO 合成及资源退役，附一帧依赖图、同步证据与关闭时裁剪结果。
  - [x] T134.2 整理 GTAO GPU 对照与 RenderWorld 单节点编辑 CPU 成本，记录快照复制、上传字节、帧时间及一次优化前后对照。
  - [x] T134.3 首版作品集交付。提供 60–90 秒演示、同机位对照图、架构图、可复跑命令和测量结论。按[开发路线](docs/开发路线.md)决定是否提前试验 Hi-Z，结论不阻塞 T135。
- [ ] T135（E4b）[稳定四级 CSM](docs/第二阶段/E4b稳定四级CSM技术方案.md)（OpenSpec [e4b-stable-csm](openspec/changes/e4b-stable-csm/proposal.md)）：纯 CPU 级联分割、旋转不变包围球、纹素对齐与离屏光源视锥计算。（工程实现与 `render-directional-shadow` / `public-headers` 增量回归通过，本地提交 `0acda4d`；待全量双配置 `build_checks.py` 与统一 Gemini 评审。）
- [ ] T136（E4b）稳定四级 CSM：4 层 `D32Sfloat` 2D Array Shadow Depth 生产与逐级独立阴影剔除（保留 Single 基线与 Off 裁剪）。（工程实现与 `render-csm-parity` 含 `VK_VALIDATION_VALIDATE_SYNC=1`、CPU/GPU Cull 及 Heap/Set 双后端回归通过，本地提交 `c81b4f2`；待全量双配置 `build_checks.py` 与统一 Gemini 评审。）
- [ ] T137（E4b）稳定四级 CSM：416 B `ShadowCascadeGpu` DTO、共享 `common/shadow.glsl`（正视深选级、PCF、跨级混合、远端淡出）接入延迟光照及透明前向/OIT。（工程实现与 `shader-build-pipeline`、Deferred/SortedAlpha/OIT/`BindingTrace` 双后端 GPU 回归通过，本地提交 `c81b4f2`；待全量双配置 `build_checks.py` 与统一 Gemini 评审。）
- [ ] T138（E4b）稳定四级 CSM：编辑器控件与诊断（模式/参数/级联着色/逐层深度/冻结视锥/逐级耗时）、INI 持久化、多场景对照基准与 Set/Heap 回归。（Runtime/Editor/INI/Benchmark 工程实现、受影响增量 CTest 与 Sponza/Feature Test/Lake Showcase 1080p 实测及 Sponza Heap/Set 字节级抓帧核验已完成；待正式双配置 `build_checks.py` 刷新构建身份、统一 Gemini 独立评审及人工视觉验收。）

### 深度可见性与 Flower 对照（T139–T145）

按 [HZB 与 GPU 遮挡剔除技术方案](docs/第二阶段/HZB与GPU遮挡剔除技术方案.md) 实施。T139–T140 可与 CSM 评审并行。T141 接入主路径前先解决已有阻断。保持现有视锥剔除默认，长门禁由用户运行，阶段统一评审。正式展示与毕业交付优先。

- [ ] T139 基线与深度链。建立可见性 OpenSpec，记录 Sponza 和可控走廊负载。GBuffer 后用 Compute 建全尺寸 R32F 远链，保留背景 0。CPU 独立参考、每级 GPU 读回、奇数尺寸、针孔、关闭无资源。近链按需对照。（工程实现与增量验证已完成：新建 OpenSpec [hzb-occlusion-culling](openspec/changes/hzb-occlusion-culling/proposal.md) 并派生 spec；完成 Sponza 1080p Heap Frustum 基线测量并核实当前 Sponza 为 25 个按材质合并的大实例，原始数据在 `build/benchmarks/t139-frustum-baseline/baseline_summary.json`；新增私有 `engine/render/src/passes/geometry/HzbPass.{h,cpp}` 与同源变体 `shaders/geometry/hzb.glsl`（`render_hzb_copy.comp` / `render_hzb_reduce.comp`），逐级精确整数区间归约全尺寸 `R32Float` Furthest 链及按需 Closest 链、显式校验 `R32Float Sampled|StorageImage`、`HzbDiagnosticMode::Off` 默认零 Pass 零分配；CPU 64 位整数参考与 GPU 逐 mip 读回在 `1×1`/`1×7`/`5×3`/`17×9`/`1919×1079` 含针孔/最右下 0.0 双后端 Heap 1.4 / Set 1.3 + Sync Validation 全过；待双配置全量 `build_checks.py` 与统一独立评审。）
- [ ] T140 保守查询。八角投影、近面与抖动、矩形全覆盖、严格深度比较。先只生成诊断，原图暴力扫描与可见 ID 验证零误剔，实心墙确有剔除。（工程实现与增量验证已完成：新增共享 DTO [HzbOcclusionGpu.h](shaders/shared/HzbOcclusionGpu.h)（64 B `HzbOcclusionResultGpu` + 16 B `HzbOcclusionSummaryGpu`）与 `shaders/geometry/render_hzb_occlusion_query.comp`，精确匹配光栅 `FrameGpu::viewProj`（含 TAA 抖动与负高度视口 Y 翻转）、逐步保守提升 mip 至每轴覆盖 `<= 2` texel 并全覆盖 `texelFetch`、严格 `<` 比较、仅输出诊断不改产品 draw；`render-hzb-cpu-reference` 与 `render-hzb-pyramid-and-query-gpu` 覆盖实心墙、中心针孔、三列跨格、等深、近面穿越、负 w、镜像负缩放、TAA 抖动、UV=1、随机暴力模糊测试、可见 ID 真值图零误剔与 Off 逐字节一致，及 CSM/GTAO/TAA 同帧共存；待双配置全量 `build_checks.py` 与统一独立评审。）
- [ ] T141 同帧 GPU 剔除。依次对照原路径、仅预深度、预深度加 HZB。复用深度，核对 Mask、速度、间接命令和计数、阴影独立性与资源屏障。不得同步读回决定绘制。（工程实现与双配置增量验证已完成：抽离共享 [hzb_query_core.glsl](shaders/common/hzb_query_core.glsl)，新增独立 Reverse-Z [DepthPrepassPass.{h,cpp}](engine/render/src/passes/geometry/DepthPrepassPass.h) + [depth_prepass.glsl](shaders/geometry/depth_prepass.glsl)（复用 `arEvaluateAlphaMaskDiscard`，独立于 Standard-Z 阴影、Blend 不写预深度）与 [render_hzb_cull.comp](shaders/geometry/render_hzb_cull.comp)，接入 Mode A/B/C 执行链、GBuffer `LoadOp::Load` 深度复用、`capacity < instanceCount` 幽灵深度防护、零实例安全清除与 CSM 阴影独立性；双配置增量 `render-hzb-depth-prepass-and-cull-gpu`（Heap 1.4 + Set 1.3，`VK_VALIDATION_VALIDATE_SYNC=1`）通过；待全量双配置 `build_checks.py` 与统一独立评审。）
- [ ] T142 两阶段复检。上一帧仅分组，本帧决定最终可见性。覆盖开门当帧显露、多视图、切镜、取消与提交后呈现失败。无可靠历史走本帧路径。（工程实现与双配置增量验证已完成：新增独立于 `ViewHistoryStore` 的 [OcclusionHistoryStore.{h,cpp}](engine/render/src/frame/OcclusionHistoryStore.h)（稳定 `objectId`+几何指纹+`mat4` 匹配、4 槽在途保护、提交后发布、取消保旧、延迟退役、TAA 抖动不失效历史）与同源单状态机 [render_hzb_twopass_classify.comp](shaders/geometry/render_hzb_twopass_classify.comp) / [render_hzb_twopass_retest.comp](shaders/geometry/render_hzb_twopass_retest.comp)（Main/Retest 严格互斥、同帧本帧 HZB 复检直接追加至最终列表、单次最终 GBuffer）；双配置增量 `render-hzb-twopass-occlusion-gpu`（冷启动/稳态预深度跳过/TAA 抖动/多视图隔离/取消帧保旧/开门移墙同帧恢复零漏画/移动保守放行/切镜重置/干净关闭，Heap 1.4 + Set 1.3 + Sync Validation）通过；待全量双配置 `build_checks.py` 与统一独立评审。）
- [ ] T143 集成和决策。接调试视图、遥测和基准，Heap/Set 同输入验证，分离正式计时与同步验证。报告 A/B/C/D 总成本和误剔数，无稳定收益保持原默认。（工程实现与实测已完成：新增 [render_hzb_debug_vis.comp](shaders/geometry/render_hzb_debug_vis.comp) 4 种调试视图、Runtime/Editor `RenderSettingsPanel` & `RendererInfoPanel` 完整面板与异步分槽统计/VRAM 显示、`r.occlusion.mode` INI 持久化与原子拒绝、可控多实例遮挡场景 [occlusion_test.json](editor/content/showcase/occlusion_test.json)（514 实例，复用 showcase 资产）及 [BenchmarkRun.{h,cpp}](editor/BenchmarkRun.cpp) A/B/C/D 支持；RTX 4060 `RelWithDebInfo` 无验证层 1080p 3 轮交替实测：可控走廊高遮挡 Mode D 较 A 提速 **-20.7%**（`1.999 -> 1.585 ms`，Prepass `-78.6%`，剔除 421/461）、CornerReveal+TAA 提速 **-25.0%**（`3.924 -> 2.942 ms`，180 帧同帧恢复 113 次），1440p `-19.6%`，Set 1.3 `-20.4%`，动态抓图 B/C/D vs A 逐像素 `max_diff=0, MAE=0.000000`；但在 30 实例开放低负载 `feature_test` 上 Mode C/D P95 回退 `+6.6% / +5.9%`（超 `<=3%` 门槛，额外显存 10.55 MiB），Sponza 25 粗粒度实例上 Mode B 最优（`-14.5% ~ -25.9%`）而 C/D 相对 B 慢 `+0.125 ms`；因此保持 `FrustumOnly`（Mode A）默认，原始数据见 `build/benchmarks/t143-occlusion-culling/t143_occlusion_report.json`；待全量双配置 `build_checks.py` 与统一独立评审。）
- [ ] T144 Flower 对照。以同机同场景核对 HZB、GTAO、固定四级 CSM，冻结画质、时间与显存基线。无可比实测只记源码对照。SDSM 留出同一套测量条件。（源码走读、SHA-256 指纹锁定与 8 维分层对照已完成并写入[技术方案 §8](docs/第二阶段/HZB与GPU遮挡剔除技术方案.md#8-t144-flower-与-ue-56-综合对照源码走读与边界分层)：严格区分源码对照（未运行 Flower 可执行程序）、AR 内复现对照与 AR 本机实测，核对 Flower `hzb_pass.cpp`/`staticmesh_pass.cpp`/`static_mesh.glsl`/`directional_lit_shadow_pass.cpp`/`sceneDepthRangeExcludeSky.glsl`/`gtao_*.glsl` 与 UE 5.6 `HZB.usf`/`NaniteHZBCull.ush` 的算法与边界差异；待统一独立评审。）
- [ ] T145 [SDSM 自适应级联阴影](docs/第二阶段/T145自适应级联阴影技术方案.md)（OpenSpec [sdsm-adaptive-csm](openspec/changes/sdsm-adaptive-csm/proposal.md)）：保持 `ShadowSplitMode::Fixed` 为默认，新增排除天空的有效接收深度范围自适应模式 `AdaptiveRange`（Min/Max SDSM，不宣称为直方图完整 SDSM，直方图留作后续实验）。（T145.1–T145.6 工程实现、CPU/GPU 数值回归、双配置增量验证与多场景实测均已完成；待用户运行双配置全量 `python scripts/build_checks.py --full` 并完成统一独立评审。）
  - [ ] T145.1 有效主深度范围 GPU 归约（`SceneDepthRangePass`）：读取最终主深度（排除 `0.0/NaN/Inf/<0/>1`），共享内存工作组归约产出 `minDeviceZ`/`maxDeviceZ`/`validPixelCount`，支持奇数/任意尺寸、全天空与 HZB Two-Pass 最终深度，补独立 CPU 参考与双后端 GPU 回归。（工程实现与双配置增量 `render-sdsm-cpu-reference` / `render-sdsm-depth-range-gpu` Heap 1.4 + Set 1.3 + Sync Validation 全过；待全量门禁与独立评审。）
  - [ ] T145.2 GPU 级联构建（`CascadePreparePass`）：单源 `SdsmGpu.h` 与 416 B `ShadowCascadeGpu` + 4× `FrameGpu` 全 GPU 构建（Practical Split、旋转不变包围球、Texel Snapping、上游离屏 Z 扩展），登记 `shader_reflect` 并与纯 CPU 参考数值对拍。（工程实现与双配置增量 `shader-build-pipeline`（84/84）/`render-sdsm-cascade-prepare-gpu` Heap 1.4 + Set 1.3 + Sync Validation 全过；待全量门禁与独立评审。）
  - [ ] T145.3 自适应阴影管线接入：`Fixed` 默认零额外开销；`AdaptiveRange` 按 `Final GBuffer Depth → SceneDepthRange → CascadePrepare → Per-Cascade GPU Cull → ShadowPass → Deferred/Transparent/OIT` 统一消费同一 GPU 级联缓冲，验证 1/4 级联、Opaque/AlphaMask/Blend、4 种 HZB 模式、TAA Jitter、Resize 与 Heap/Set 双后端。（工程实现与双配置增量 `render-sdsm-pipeline-gpu` / `render-csm-parity` Heap 1.4 + Set 1.3 + Sync Validation 全过；待全量门禁与独立评审。）
  - [ ] T145.4 稳定性与独立历史所有权：新增 `ShadowRangeHistoryStore`（4 槽 `SyncPoint` 保护、提交发布/取消保旧、多视图隔离），实现扩张立即生效、收缩滞回与限速、Camera Cut/Resize/切场景重置、全天空/空帧回退 Fixed、透明接收面深度并集、离屏投影保护与冻结锁定。（工程实现与双配置增量 `render-sdsm-stability-gpu` Heap 1.4 + Set 1.3 + Sync Validation 全过；待全量门禁与独立评审。）
  - [ ] T145.5 编辑器、统一调试视图、遥测与 INI：`Render Settings > Shadows` 参数与实时范围/分割对照、`ViewModeCatalog` 5 种 SDSM 调试视图、`Renderer Info` 分项耗时与等待态、`RenderConfigSchema` 正式参数持久化（调试态不污染 INI/场景）。（工程实现与双配置增量 `editor-render-config` / `editor-layout-and-selection` / `editor-input-routing` / `app-benchmark-run` / `sample-editor-workbench` 全过；待全量门禁与独立评审。）
  - [ ] T145.6 多场景画质与性能实测：在 FeatureTest、Sponza、`occlusion_test.json` 及可控近/远接收面夹具分离计时与抓帧，对照 1080p `Fixed` vs `AdaptiveRange` 的 Median/P95、分项耗时、额外显存、分割演化与关键帧画质。（RTX 4060 `RelWithDebInfo` 无验证层 12 组正式计时 + 8 组独立抓帧已完成，报告归档于 `build/benchmarks/t145-sdsm/t145_sdsm_report.json` 并回填[技术方案 §6](docs/第二阶段/T145自适应级联阴影技术方案.md#6-实测数据与对比结论)：1080p SDSM 预处理仅 `0.033–0.048 ms`、额外显存 `2,256 B`、Heap vs Set 抓帧 `MAE=0.0000/MaxDiff=0`；Sponza/FeatureTest/Occlusion 纹素精细度提升 `1.5×–7.4×`，514 实例 `occlusion_test.json` 阴影耗时 `-63.9%`、整帧 `-23.4%`（叠加 Two-Pass `-42.6%`）；因粗粒度 Sponza/轻负载场景增加 `+0.08–0.24 ms`，维持 `ShadowSplitMode::Fixed` 默认并正式开放 `AdaptiveRange`；待全量门禁刷新构建身份与独立评审。）

### 当前渲染批次收口与室外渲染交接

执行顺序按本节。先收齐 T139–T145、EV1–EV4 现有差异及复审证据，保留原任务状态。

- 2026-12-29 独立评审阻断项（B-01–B-08）修复与局部架构收敛（A1–A3 / `OcclusionHistoryStore`）工程实施与增量验证已完成（不勾选下方 `[ ]` 项，不运行 `--full`）：
  - **B-01/B-02/B-05/B-07 + A3**：修复 `SceneViewPanel` 拖放目标紧跟 `ImGui::Image` 并避让 Profiler HUD、全 6 个设置页按字段增量写入合并与唯一 `stripId`、Render 公开单一真源 [DebugViewResolver.h](engine/render/include/render/frame/DebugViewResolver.h) 与 `ViewModeCatalog`/`ViewModeController` 职责拆分、真实 `shadowsAvailable()` 能力检查与 HZB `inspectedInstanceIndex` 入口、`F11`/失焦/关窗/切场景 Gizmo 收敛与 repeat 过滤、`FrameTelemetry` 可选槽位计数防覆写、移除编辑器私有 `SdsmGpu.h` 包含。
  - **B-03/B-04**：修复 SDSM 冻结/投影/切场景/解除冻结优先级与 `FreezeFrustum` 锁定范围一致性、`FrameCoordinator::clearFrozenShadowFrustum()` 同清 `freezeAdaptiveRange`；彻底移除 `ShadowRangeHistoryStore` 两处 `queues().wait()` 改为 RHI 延迟退役与 4-Slot 耗尽非阻塞回退，并修复 `ShadowRangeHistoryStore` / `OcclusionHistoryStore` 对 `queues().isComplete()` 的 `std::expected<bool>` 隐式布尔判断缺陷。
  - **B-06/B-08**：`build_identity.py` / `build_validation.py` / `dev.py` 引入 `<config>/build-completion.json` 完整构建回执（`--dev` 部分目标构建不再被 `--resume` 误认完整构建）；全部测试目标新增 `AR_DEFAULT_TEST_OUTPUT_ROOT` 防止直跑污染仓库根 `test-output/` 并清理既有残留目录。
  - **A1/A2/A3-perf**：抽取 [ShadowDraw.{h,cpp}](engine/render/src/passes/lighting/ShadowDraw.h) 精简 `ShadowPass.cpp`；将 HZB/SDSM 纯测试 CPU 参考拆离至 `tests/support/render/{Hzb,Sdsm}Reference.{h,cpp}`；`OcclusionHistoryStore` 改用平坦双缓冲开放寻址表实现稳态零每帧堆分配，并在 `AdaptiveRange` 跳过冗余 CPU `shadowCascadeFrames` 上传。
  - **待用户完成**：运行 `python scripts/build_checks.py --full --performance`，并在最终二进制上重跑 T143 与 T145 基准刷新性能报告后，按原评审流程交统一独立复审。

- [ ] RF1 [渲染帧收口方案](docs/架构重塑/分层改进/14-渲染帧与跨帧资源收口.md) · [验收源](openspec/changes/render-frame-lifecycle/proposal.md)。先固定正常帧及失败行为，再分离遮挡、阴影范围准备。保持 Renderer 的主流程可读。守卫覆盖至构图成功，补重复准备、局部失败与残图取消反例。
- [ ] RF2 统一三种历史的提交、取消、视图销毁和关闭。验证双视图、冻结、禁用、提交前失败与提交后呈现失败。单独验证冻结相机同号不同代与旧代迟到销毁。
- [ ] RF3 核对 HZB、TAA、SDSM 的 ComputeDispatch 复用。无重复或收益时允许保留现状。核对线程数与组数、逐 mip 依赖、错误绑定和重复派发。
- [ ] RF4 核验所有权、退役与性能，按根规则执行双配置 --full、统一独立评审及阻断复核。记录稳定版本与未验证项。提交和远程推送分别按授权处理。按[用例映射](docs/架构重塑/分层改进/14-渲染帧与跨帧资源收口.md#44-rf4-最小复测与交接)提交改前改后证据。
- [ ] T146 [室外渲染方案](docs/第二阶段/大气散射与体积渲染.md) · 建大气 OpenSpec，冻结 Flower 参考、公式、单位、质量与性能比较协议。
- [ ] T147 二维透射率 LUT 与参考积分。
- [ ] T148 多重散射 LUT 与分级失效。
- [ ] T149 Sky View LUT、太阳盘、天空合成及 HDRI 对照。
- [ ] T150 先验证三维纹理写入、采样与读回，再接空气透视。
- [ ] T151 天空捕获、预过滤与动态 IBL 分批发布。
- [ ] T152 大气调参、调试视图、同预算画质与分项成本验收。
- [ ] T153–T156 体积雾。依次完成解析参考、视锥密度与光照、积分与阴影、时域和透明合成验收。
- [ ] T157–T161 体积云。依次完成天气与噪声、步进、云影、低分辨率时域重建、与 Flower 同条件对照。三个室外阶段各自建变更、可独立关闭，保留毕业稳定版本。


### 编辑器 Scene View 与渲染调试工作台重构（EV1–EV4）

按 [编辑器开发方案 §8](docs/第二阶段/编辑器开发方案.md#8-scene-view效果设置与性能观察重组) 与 OpenSpec [editor-view-workbench-refactor](openspec/changes/editor-view-workbench-refactor/proposal.md) 连续推进，保持现有 Dear ImGui / ImGuizmo / DockSpace 与单向帧循环不变，不新增渲染算法。

- [ ] EV1 统一调试视图系统。建立编辑器私有 `ViewModeCatalog` / `ViewModeMenu`，统一 `DebugViewMode`、GTAO、Temporal、TAA、Sharpen、HZB 与阴影叠层，区分 Material AO 与 GTAO，实现互斥切换、一次回 Lit、能力检查、同帧按域合并编辑与失败保旧，不污染 `user.ini` 与场景文件。（工程实现与双配置增量验证已完成：新增 [ViewModeCatalog.{h,cpp}](editor/ui/viewport/ViewModeCatalog.h)（8 组 36 个真实调试视图、与 `DisplayPass` 完全一致的优先级解析、前提能力判定、同帧跨域合并写回 `ensure*Edit`、`applyViewModeSelection` 互斥与单键 `Lit` 清零、`inspectActiveFreezes`/`clearAllFreezes`）与 [ViewModeMenu.{h,cpp}](editor/ui/viewport/ViewModeMenu.h)（分组菜单+实时过滤，顶栏 `Render` 与视口工具栏共用），[EditorActions.cpp](editor/app/EditorActions.cpp) 补齐提交失败跨域原子回滚及关闭效果时活跃调试视图自动回 `Lit`；`editor-layout-and-selection` 与 `editor-render-config` 双配置全过；待全量 `python scripts/build_checks.py --full` 与统一独立评审。）
- [ ] EV2 Scene View 重构。实现紧凑顶部工具栏（`Camera ▾`、`Lit / View Mode ▾`、`Show ▾`、`Effects ▾`、`Move/Rotate/Scale`、`More ▾`）、按视图按需显示的上下文微调栏、冻结状态提示条与窄屏折叠；以扣除工具栏后的真实 `sceneViewRect` 驱动相机、拾取、Gizmo、拖入与 F11，阻止工具栏与弹窗穿透。（工程实现与双配置增量验证已完成：新增 [ViewportToolbar.{h,cpp}](editor/ui/viewport/ViewportToolbar.h) 并重构 [SceneViewPanel.{h,cpp}](editor/ui/panels/SceneViewPanel.cpp)，先绘制工具栏及按需上下文条（动态 HZB max mip 与尺寸、1-based 阴影层、GTAO 快切、冻结警示与 `Unfreeze`、`[Lit]`、`[Settings]`、`<560 px` 窄屏折叠至 `More ▾`）再计算真实 3D `sceneViewRect`，统一门控拾取/漫游/ImGuizmo 与 `showGizmo` 持久化；`editor-input-routing` 覆盖 1280×720 / 1920×1080 / 2560×1440 / 1.5x 高 DPI、工具栏/弹窗防穿透与关窗恢复拾取、F11 往返；双配置全过；待全量 `python scripts/build_checks.py --full` 与统一独立评审。）
- [ ] EV3 Render Settings 领域拆分。将原 1100+ 行单文件按 Lighting / Shadows / Ambient Occlusion / Visibility & Transparency / Anti-Aliasing / Post Processing & Experiments 拆分为效果导航、跨页搜索与独立领域详情页，100% 迁移既有参数与事务，隔离同名 `Depth Bias` ID，去除开发任务编号，收纳低频来源/重置至上下文菜单并固定 `Save Render Config` 操作区。（工程实现与双配置增量验证已完成：拆分 [RenderSettingsPanel.{h,cpp}](editor/ui/panels/RenderSettingsPanel.cpp) 与 `editor/ui/settings/` 下 6 个领域实现文件（[SettingsCommon.{h,cpp}](editor/ui/settings/SettingsCommon.h)、[LightingSettings.cpp](editor/ui/settings/LightingSettings.cpp)、[ShadowSettings.cpp](editor/ui/settings/ShadowSettings.cpp)、[GtaoSettings.cpp](editor/ui/settings/GtaoSettings.cpp)、[VisibilitySettings.cpp](editor/ui/settings/VisibilitySettings.cpp)、[AntiAliasingSettings.cpp](editor/ui/settings/AntiAliasingSettings.cpp)、[PostProcessSettings.cpp](editor/ui/settings/PostProcessSettings.cpp)），提供 25 条跨页搜索索引（清晰区分 Shadows/HZB `Depth Bias`）、宽屏分栏与窄屏面包屑导航、27 个托管键紧凑来源徽标+右键菜单重置、固定 `Save Render Config` 底栏及离页/关闭自动提交 `dir_light_*` 拖拽预览；`editor-input-routing` / `editor-render-config` / `editor-material-transactions` 双配置全过；待全量 `python scripts/build_checks.py --full` 与统一独立评审。）
- [ ] EV4 Renderer Info 与交互收口。按 Device/Backend、Frame Summary、GPU Pass Timings、Visibility、Shadows、Temporal、Memory 重组性能面板并支持点击 Pass 跳转对应设置页；保持简洁 Profiler 叠层与真实帧号/等待态，清退无消费者旧 UI，补齐多分辨率验证与实机截图。（工程实现与双配置增量验证已完成：重构 [RendererInfoPanel.cpp](editor/ui/panels/RendererInfoPanel.cpp) 为 7 分区并接线 `EditorShell::openRenderSettingsPage` 点击 Pass/分区直达所属设置页，保留真实帧号与 `waiting`/`n/a` 无同步 GPU 等待；`sample-editor-workbench` 实机 Vulkan 1.4 生成 6 张工作台验证截图至 `build/screenshots/ev-workbench/`（1080p Lit / HZB Furthest / GTAO Raw / CSM Shadow / TAA+RendererInfo 与 720p 紧凑布局）；Debug 与 RelWithDebInfo 增量构建零警告且 8/8 受影响 CTest（含 `public-headers` 与 `sample-installed-package`）全过，`check_cpp_quality --worktree` 80/80 0 失败；待全量 `python scripts/build_checks.py --full` 与统一独立评审。）

## 2026-12-06 编辑器整体审查：收口前修复

初次审查沿产品调用链静态核对，并复跑 Debug 编辑器相关 6/6；当时下列新失败顺序尚无专用实测。随后按用户授权完成以下修复与专用回归，验证记录见本节末尾。Gizmo 人工体验已获用户确认。

- Windows 关闭请求在 `editor/main.cpp:469` 直接退出，未进入 Dirty/保存提示。统一菜单、窗口 X/Alt+F4 的关闭裁决，取消关闭后须允许继续运行。
- `MaterialEditCmd::undo` 与 Inspector 取消预览都沿原 `InstanceOverride` scope 写回参数，未记录原共享/覆盖身份；应对首次覆盖的 Undo/Esc 使用 `RestoreShared`，验证后续共享材质修改仍传播。
- `CommandService::flush` 在 applyLatest 失败后仍可提交目标命令；取消时先销毁预览，再尝试回滚，回滚失败无法重试。以最后成功应用版本为提交依据，失败保留恢复信息；保存及 Save & Exit 必须检查 flush 结果。
- `markDirty` 的栈外修改只设置布尔值，后续按 savedCursor 重算会清掉尚未保存的方向光修改。将文档修订与撤销游标区分，或把所有持久化编辑纳入同一历史；验证“保存→改灯→编辑节点→Undo→关闭提示”。
- `ReparentNodeCmd` 先 setNodeParent 再 setNodeTransform，第二步失败时前一步已生效且历史不前进。将两步做成一次权威事务或完整回滚，execute/undo 均需失败注入验证。

上述五项已实现（随 T107 收口，独立评审结论见 T107）：

- 窗口 X/Alt+F4 与菜单退出共用 Dirty/活动预览裁决；取消原生关闭请求后可继续运行，纯画面退出时恢复工作台和视口输出模式。
- 材质预览与命令记录原共享/覆盖身份；首次覆盖取消/撤销恢复共享，恢复共享操作本身可撤销。
- 预览应用失败不写历史，回滚失败保留恢复回调供重试；保存与 Save & Exit 拒绝失败或未完成的事务，同帧较早的刷新错误不会被空刷新掩盖。
- 栈外持久化修改独立保留 Dirty，Undo 回到保存游标不会清除方向光修改。
- 重挂父节点与目标局部变换经一次 Runtime/Scene 候选发布；拒绝时恢复旧父节点与变换，执行/撤销失败不推进命令游标。

新增受控失败回归先实际失败（7 条断言），修复后命令事务、真实场景重挂回滚、窗口关闭取消与 Shell 退出裁决用例通过。最终双配置增量门禁各 165/165，14/14 命令成功，identity-check/verify-inputs 通过；本轮 `build-Debug.log` / `build-RelWithDebInfo.log` 无编译警告或错误，历史 `clcmd-*` 不作为本批编译证据。结果见 `build/logs/p0-checks/results.json`；文档检查 112 文档 / 903 链接通过。窗口提示的原生桌面交互尚未人工验收，不以隐藏窗口和 Shell 自动测试代替。

初次审查时 E-Arch-1 已有面板/Workbench/ImGuiBridge，E-Arch-2 仍有直接写入与旧历史测试。当前这两项及应用入口、文档保存服务的迁移见 T107；资产/节点统一选区与属性控件复用仍按真实需求推进，不按候选类名数量机械拆分。



## 待办池

### GTAO 条件研究

依照 [GTAO 技术方案](docs/第二阶段/GTAO技术方案.md)，以下仅在前置具备后转入执行队列。编号用于索引。

| 项目 | 启动条件与学习验收 |
| --- | --- |
| AO-04 | 全分辨率成本需要优化时，测半分辨率与深度感知上采样，检查轮廓与总成本 |
| AO-05 / AO-06 | 已排入 TA-10，执行状态只在上方维护 |
| AO-07 / AO-08 / AO-09 | 间接光阶段依次验证 Bent Normal、Multi-Bounce 与镜面遮蔽 |
| AO-10 | 画质比较需要定量依据时，对齐参考图语义，保留未参与调参的机位与误差图 |

### 其他待办

**资产与组件扩展**沿用现有 C++23 工程，按[资产与组件系统技术方案](docs/架构重塑/资产与组件系统技术方案.md)分别立项，不作为 GTAO 或 CSM 的前置条件。

- [ ] 编辑器 Render Debugger（独立后续任务）。基于既有 `BindingTraceSession` CPU 值语义快照与 `RenderGraph` 编译期信息，在编辑器提供交互式 Pass / Binding / 资源查看与过滤面板；不作为 S10 或 E1c/E4b 前置条件。
- [ ] 组件系统。显式登记组件、Inspector 编辑、增删撤销、场景迁移和保存重开，以新增独立组件验收。
- [ ] 资产系统。项目 GUID 与索引、依赖追踪、移动重连、独立材质与纹理版本、重导入和缩略图预算，以新增资产类型验收。

以下按实际消费者需要处理，不与当前队列并行铺开：


- GpuDrivenDemoPass 的 multiDrawIndirect/maxDrawIndirectCount 设备边界及旧用例替代覆盖映射需要复核；正常 RTX 样例不证明所有设备均支持。
- RHI 业务 DTO 彻底清退已于 T125 完成；多视图 `PassSample::viewId` 与 `ViewWork`/`ViewDesc` 统一请求按真实消费者需要排入后续切片。
- 异步创建模型的 `parentId` 能力、`InstanceTable` 首写整表复制与 CPU 编辑成本量化（含快照/缩略图/导入成本）按后续真实消费者与 T134 实测基线推进，不在架构收口阶段提前扩建；模型预览当前为 CPU 软件绘制，正式离屏预览按外观一致性或性能需求推进。
- 后处理设置持久化归 E1c。资源重新导入、选中轮廓/线框、多选/吸附等按展示场景暴露的需求排入后续切片。
- 其余历史评审观察和未补签的人工状态保留在下方历史快照；相关模块再次修改前，按范围复核，不能因归档视为已修复。

## 历史与完成记录

- [整理前任务与评审观察完整快照](docs/archive/2026-12-05/路线规划/TASK-整理前.md)：保留 T01–T102 的入口、结果及待办；旧 T97 的未勾选状态不在本轮补签。
- [路线历史归档](docs/archive/README.md)：旧方案保留确认上下文，当前执行顺序以开发路线和本文件为准。
- `d40895a` 至 `322ff7f`：静态库合并、编辑器工作台/材质/节点编辑、资产浏览与导入、后台缩略图、Bloom/FXAA 与色调映射的工程提交；独立评审范围以对应回执为准，不由提交存在推定 PASS。

- 2026-12-06 用户插入 Gizmo 修复：按 Flower 直接接入已安装 ImGuizmo，移除自写轴命中/平面与屏幕回退求解；标准 Z 操纵器投影与 Reverse-Z 渲染隔离，父逆转换及 TRS/shear 拒绝、松开合并/Esc/失焦取消保留。原生鼠标 X/Z 双侧往返回归通过；最终双配置干净构建零警告零错误、各 165/165 与输入身份通过，文档/格式检查通过。尚未提交，用户已确认手感正常，独立评审待合批；不表示 E-Arch-3/4 完成。
