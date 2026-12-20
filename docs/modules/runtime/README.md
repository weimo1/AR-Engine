# runtime 模块

## 消费者权限

- 命令系统借用 [SceneEdits](../../../engine/runtime/include/runtime/SceneEdits.h) 中的查询、材质、节点和层级接口。RuntimeSession 直接实现这些接口，`sceneEdits()` 返回借用引用。命令执行期间按需使用 CommandEnv 的对应字段，不能通过它关闭会话或提交帧。
- 工作区呈现完成后通过 [IViewportResources](../../../engine/runtime/include/runtime/PresentationTypes.h) 调整视口、登记和注销缩略图。该接口不包含场景编辑或下一帧呈现能力。
- 会话持有者负责关闭。两个借用接口都随会话销毁失效。场景、资产与窗口的权威状态仍分别留在各自协调器中。

## 编辑命令与场景发布

编辑器从内容浏览器拖入或双击网格，命令队列通过 [RuntimeSession](../../../engine/runtime/include/runtime/RuntimeSession.h) 的 pollMeshSpawn 发起预取。未完成时保留队首命令，阻止保存以及后续队列操作越过该请求。取消和切换场景要释放未完成的订阅。成功发布后才建立撤销记录。同步创建仍供工具和测试使用。

[SceneCoordinator](../../../engine/runtime/src/SceneCoordinator.cpp) 负责校验变换请求的场景代次，几何、层级和灯光编辑共用 publishEdit，并通过统一错误桥接（`makePrepareBridge`/`resolveBridgeError`）保留上游渲染错误与 `Save` 阶段分类。场景接受候选后才更新已发布相机、光照和边界。材质更新有独立的准备契约。RuntimeSession 通过 `withSceneEdit`/`withSceneSession` 统一检查会话及渲染后端可用性，[RuntimeRenderer](../../../engine/runtime/src/RuntimeRenderer.cpp) 使用单一阶段守卫 `SwapchainFrameRecoveryGuard` 管理提交前恢复。

[命令接口](../../../editor/core/CommandService.h) 将场景查询、材质编辑、节点属性和层级操作分开。运行时适配器统一实现这些接口。新命令的具体修改函数应只接收所需能力，读操作使用只读查询引用。


## 窗口与呈现

窗口会话由 runtime 持有 platform Window、诊断会话及 RHI。创建窗口后将原生句柄、instance 扩展名和帧缓冲尺寸传给 RHI。帧入口先轮询窗口事件，收到关闭请求就停止出帧。最小化、零尺寸或交换链需重试时等待窗口事件，并返回暂停状态。调用方只计数已呈现的帧。其余呈现失败记录为本次运行的主错误并停止提交。关闭时先关闭 RHI，再销毁窗口，最后结束诊断。如果 RHI 报告仍持有呈现资源，则窗口随呈现资源保留到进程退出。纯查询会话沿用无窗口路径。

P0技术方案修订：4，2026-11-06。组合接口按 2026-11-04 授权收口并已实施（见文末实现状态）；不增加游戏框架或P0帧循环。

状态：模块组合职责与目录已确认；2.1 runtime 组合已实现（2026-11-06），两配置各 49/49 用例通过。这里是长期设计入口。

- 目录：engine/runtime/include/runtime、engine/runtime/src；公开头不增加 ar 路径层。
- 职责：组合当前阶段需要的基础和图形能力；具体初始化、关闭、接口及所有权按已确认方案实施，不默认增加游戏玩法、编辑器或完整应用框架。
- 依据与方案：[总体架构](../../archive/2026-12-05/路线规划/总体架构与技术路线.md)、[P0 proposal](../../../openspec/changes/bootstrap-engine-p0/proposal.md)、[P0 design](../../../openspec/changes/bootstrap-engine-p0/design.md)。模块边界不自动决定 DLL、namespace 或构建 target。
- 在途变更及执行入口：[模块与变更索引](../../workflow/模块与变更索引.md)。

跨模块生命周期和必要时序图在具体方案明确后按 [模块模板](../模块设计模板.md) 补充；图和实现不得假定其他未确认模块已经存在。

## 场景与渲染交接

2026-10-23已确认：runtime内的提取适配读取scene，转换为render输入；render不直接访问EnTT容器或保存组件地址。初期同步提取与调用，不据此批准独立渲染线程、快照队列或具体帧数。确认来源及跨模块主契约见[总体架构确认记录](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-23-架构确认记录)A2、A4。

持久渲染记录、各视图与缓存由render管理；runtime负责组合与交接，不接管全部内部实现。未来线程交接、背压、借用期与错误传播待方案。资产详细设计延期，P0范围保持不变。

## Tick与任务编排的后续讨论

2026-10-26补记：固定核心阶段自动Tick、受控应用回调、声明式渲染pass和完成通知已获用户确认（C1）；具体阶段接口、执行线程和注册/注销机制仍待设计。worker并行录制不自动意味着独立渲染线程或跨帧场景队列。

runtime驱动核心阶段，应用在约定时点修改scene；提取交接后本次输入保持稳定。worker读取稳定输入，依赖计划在render内Graph生成、rhi执行；runtime组织这些阶段，不另行规划pass资源依赖。细化提交协调和完成/回收职责见R1待确认建议。取消及关闭原则已确认（C2），任务和接口实现、失败汇合细则仍待设计。已确认GPU Driven与帧配置见[总体架构B1—B4](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-24-gpu-driven并行录制与dynamic-rendering确认记录)，不改变P0。

## 取消、切换与关闭

来源与完整主契约见[总体架构C1/C2](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-26-tick生命周期graphshader与绑定确认补记)。取消请求、CPU结束和GPU资源退役分开；请求身份/版本拒绝晚到结果，已开始回调有结束或存活保障。停止入口及调度后汇合CPU使用，再满足GPU/呈现完成条件，按依赖释放模块，诊断最后关闭。初期场景切换采用保守顺序，重叠加载后续设计。设备失败不等待不可能出现的正常完成；具体异常清理未定，未实现验证。

A2/A4的scene权威、runtime提取、render派生边界保留。场景相机具体参数及关联变换、派生矩阵/历史的字段归属属于R2 architect建议，待用户确认；见[待确认建议](../../archive/2026-12-05/路线规划/总体架构与技术路线.md#2026-10-27-待确认的职责澄清建议)。

2026-11-03 P0修订：先不建设独立ArProbe；模块静态库由CTest公共入口集成测试调用，P1再接独立渲染程序。公共入口、阶段范围和验收方式见 [P0 方案](../../../openspec/changes/bootstrap-engine-p0/design.md)。

## P0 启动、结果与关闭技术方案（候选）

### 接口与数据所有权

runtime负责把core诊断和rhi查询组成可调用会话，不解释每个Vulkan函数，也不把日志文本当成状态。能力、错误及摘要字段以[P0 proposal](../../../openspec/changes/bootstrap-engine-p0/proposal.md)为唯一源；本节只说明候选C++接口如何承接。

公开头拟为RuntimeConfig.h、RuntimeSession.h，放在include/runtime；RuntimeSession只以不透明类型和工厂出现，私有Impl不进入公开头。配置可以包含rhi公开值类型，通过真实PUBLIC依赖表达，不复制一套LoaderSource。构建身份从编入BuildInfo取得，不能作为任意调用方字符串覆盖；测试的预期sidecar仍独立核对。

| 候选类型/签名 | 所有权和语义 | 失败及有效期 |
| --- | --- | --- |
| RuntimeConfig | 拥有QueryMode、诊断配置、rhi QueryConfig；没有窗口/场景/帧循环参数 | mode/API/device预校验，失败不加载Vulkan；不隐式降级API |
| StartFailure | 拥有主错误、cleanup_errors、可用的部分能力报告及结束结果；报告可能未查询 | 返回前rhi回滚、诊断结束；不能留悬空指针或日志引用 |
| RuntimeSession::start(const RuntimeConfig&) | 推荐expected<unique_ptr<RuntimeSession>,StartFailure>；成功后唯一拥有诊断与rhi会话 | 诊断创建失败不进入rhi；rhi失败须保留最早原因，诊断次级失败独立记录 |
| report() const | 候选const CapabilityReport&，runtime拥有的只读快照 | 不借用rhi内部数据；close不使该快照失效，会话销毁后引用失效 |
| close() | 返回core::EndResult（含diagnostic_errors与cleanup_errors），正常路径先关闭rhi再finish诊断 | 调用方必须处理结束状态；repeat-close只返回缓存结果，不再触发资源释放 |
| destructor | 先释放rhi，再释放诊断 | 不抛异常；未显式close不伪造完整成功摘要，不替代调用方处理EndResult |

推荐在成功start返回前复制rhi报告，避免公开接口依赖rhi关闭后的引用。代价是一次启动期值复制；替代是转移报告所有权，但会使rhi报告接口和关闭协议更复杂，P0暂不推荐。Session本体不复制/不移动，由unique_ptr保持稳定地址。

### 查询模式与设备选择

`QueryMode`固定为`inspect / require_product / development`，放在`RuntimeConfig`，不放进`rhi::QueryConfig`；rhi只报告事实。`inspect`接受requested_api为1.3或1.4，查询完整即成功，低于1.4时报告product=false；`require_product`要求requested_api=1.4，查询完整但产品资格不足时返回`StartFailure{result=unsupported, category=api_version_unsupported}`并保留部分报告；`development`要求显式requested_api=1.3，禁止隐式降级，查询完整即成功但product=false。requested_api与模式不符返回`invalid_arguments`。设备选择用rhi的`FirstEnumerated`或`ExplicitIndex`；索引越界`invalid_arguments`，无设备`initialization_failed/device_not_found`，都不静默换设备。`require_product`不自动改选另一台满足1.4的设备；需要时由调用方显式指定索引。

### 部分失败与结束结果

state为构造中→open→closing→closed。只有成功start的会话可交给调用方；失败由局部所有者完成回滚并返回StartFailure，不需要调用方猜哪些模块已经建立。单一owner线程串行执行，暂不提供回调、取消任务或并发start/close接口。

普通配置错误在诊断创建前发生时，StartFailure依然拥有Error，但不能承诺存在JSON文件。诊断已建立时才输出结构化事件；报告按not_queried表示未执行阶段，不以补造空数组掩盖失败。系统查询成功但产品资格不足时，inspect可以形成正常会话；require-product按契约返回unsupported并收尾。

关闭先收集rhi清理结果，再调用诊断finish。已有查询错误不因清理失败被覆盖；业务错误放primary_error，输出错误放diagnostic_errors，清理错误放cleanup_errors。如果此前成功而清理失败，应转为失败并在cleanup_errors中保留stage=cleanup、category=cleanup_failed的事实，不临时映射为版本不足。最终输出失败按core结束契约优先体现在result，primary_result保留原业务结果。重复close返回缓存的EndResult，不再次清理、不再次写摘要。

能力报告由runtime编码为capability_json，随RunSummaryInput交给core写摘要；core不包含rhi类型，也不解释能力内容。测试先核对实际返回对象，再读取该编码路径生成的文件；不允许测试自己生成一份预期报告冒充受测输出。文件失败时以返回结果和最低限度stderr为证据，不能坚持读取不存在的摘要。

### 关系、构建与验证

跨模块所有权与时序引用[P0 design](../../../openspec/changes/bootstrap-engine-p0/design.md)的P0-OWN-02、P0-SEQ-02，不复制第二套关系图。runtime不拥有第二个原始instance或OS库句柄；rhi借用诊断的有效期由runtime的销毁顺序保证。P0没有GPU提交，帧资源与GPU同步在P1方案另定。

ar_runtime链接rhi/core，外部调用方只包含公开头；第三方日志/JSON/volk实现不泄漏到公开签名。测试可执行文件实际调用start/report/close，P1独立渲染程序再使用同一组合入口，不恢复ArProbe产品工具。

实施顺序：配置校验→诊断建立→rhi打开及报告快照→成功会话/失败收尾→close结果→两配置CTest。验证引用[P0测试计划](../../../openspec/changes/bootstrap-engine-p0/test-plan.md)：真实加载失败、部分回滚、System查询、输出失败、cleanup失败、重复close及身份核对；重复close断言返回缓存结果、无第二次清理/摘要，不声称当前已有测试。

本轮已按用户2026-11-04授权收口候选接口：QueryMode、DeviceSelection、无设备/索引越界、cleanup_errors、CloseResult幂等及summary归属均按上文固定；仍不把方案文档当成代码实施授权。保留P0查询profile，具体渲染feature和应用CLI/退出码留P1。

## 三项复核后的组合边界（2026-11-04，候选）

runtime报告是自有快照，close后值不变、仍可读，直到RuntimeSession销毁才失效；与rhi报告借用的失效严格区分。测试不得访问销毁后引用制造UB。

runtime编码为optional UTF-8对象文本capability_json，core校验语法/顶层对象后嵌入summary.capability，而非字符串双重编码。无查询为nullopt；编码失败/非法JSON/非对象都按P0契约输出失败，尽力写capability:null并保留原错误，不空串/空对象兜底。编码失败注入应在真实编码器边界验证；OOM不承诺完整摘要。

无论清理成功与否，close都使会话terminal closed；EndResult另含resources_released及residual_resources，cleanup_errors独立保留。重复close和close后析构均不再清理或重写摘要，残留状态不允许新rhi会话。业务success但cleanup失败且没有输出失败时result=initialization_failed，primary_result仍success；输出失败优先output_failed。具体清理及隔离状态以[P0契约](../../../openspec/changes/bootstrap-engine-p0/proposal.md)“本轮三项复核修订”为唯一源。

## MF-01/MF-02启动和摘要承接（候选）

runtime编码失败显式传RunSummaryInput.capability_encoding_error，不能仅传nullopt；完整身份/主结果/清理事实和JSON组合以P0 proposal字段表为准。双字段冲突固定summary/internal_error及output_failed，保留原业务Error。

有效配置先创建诊断再rhi open；隔离拒绝返回StartFailure.initialization_failed，primary_error为cleanup/cleanup_failed，origin=internal/1；没有RhiSession，不调用close，本次资源已释放=true、残留和cleanup_errors为空。正常finish诊断不解除既有进程隔离。诊断create失败为output_failed且未执行隔离检查；finish失败保留隔离主错误但最终output_failed。

## 2026-11-06 实现状态（2.1 runtime 组合）

已落盘：`engine/runtime/include/runtime/RuntimeConfig.h`（`QueryMode{Inspect,RequireProduct,Development}`、`RuntimeConfig{mode, diagnostics, query}`）与 `RuntimeSession.h`（`StartFailure{endResult, report, diagnosticsAvailable}`、`RuntimeSession::start`、`report()`、`close()`、不可复制/不可移动、PIMPL）；`engine/runtime/src/CapabilityJson.{h,cpp}` 与 `RuntimeSession.cpp`。`ar_runtime` 静态库链接 `ar_core`、`ar_rhi`、`ar_cxx23`、`ar_cxx_flags`，nlohmann/json 仅私有。

行为与上文候选一致的部分：requested_api 与模式不符在加载 Vulkan 前拒绝（`invalid_arguments/validation`，诊断未建立）；诊断创建失败返回 `output_failed` 且不进入 rhi；`Inspect` 接受 1.3/1.4 且查询完整即成功；`RequireProduct` 要求 1.4，产品资格不足时返回 `unsupported/api_version_unsupported` 并保留报告；`Development` 要求显式 1.3、成功但 `product=false`；`report()` 是 runtime 自有快照，close 后值不变；`close()` 先 rhi 后 finish，重复调用返回缓存 EndResult；析构只释放 rhi 再释放诊断，不写摘要。

capability 编码：按 D1 字段顺序输出（`schema_version/run_id/build_id/source/input_hash/configuration/mode/product_target/requirement_profile/loader_api/device_api/api_variants/instance_create/extensions_query_status/extensions/features/capability_source/variant_supported/effective_api/judgments/product_target_supported/device_name/driver_version/descriptor_heap/renderer_runtime_validated/result/errors`）；成功会话一定给对象文本，编码异常时改传 `capability_encoding_error{stage=summary, category=output_failed}`，不产出空对象。

已知差异与限制：

- `rhi::QueryConfig.requiredDeviceExtensions` 仍是候选接口外的新增字段（自 2026-11-05 起未决），runtime 只透传，不解释。
- 报告不含 `run_id/build_id/schema_version/mode` 的运行时副本，这些字段只在编码的 capability_json 与 `summary.json` 中出现。
- `runtime-device-index-invalid` 中 instance 已为枚举而创建，rollback 时销毁；用例断言的是"没有 runtime 会话、没有换设备、设备索引为 invalid_arguments"，不是"未创建 instance"（Vulkan 枚举需要 instance）。
- 未实现：取消/超时后的强制回收、`CapabilityReport` 中的 feature 精确判定、P1 帧循环与 GPU 提交。

2026-11-06 评审修复（F1–F9）后：`runtime-require-product`、`runtime-mode-mismatch`、`runtime-diagnostic-create-failure` 补上了此前零覆盖的三条路径（产品资格不足、模式与 requested_api 不符、诊断创建失败）；capability_json 的 `descriptor_heap` 改为 `{status: …}` 对象而非字符串；rhi 回滚残留经 `QueryFailure.residualResources` 转发到 `RunSummaryInput.residualResources`，被拒启动的 `report.result` 不再默认 success。rhi 侧同批修正：实例释放失败时保留实例与模块、不 `volkFinalize()`/不卸库，并因此隔离进程；`shutdown` 记录 1→2→3 次序供测试断言。stub 加载器改为每次调用重读 `AR_RHI_FIXTURE_SPEC`，使同一进程内的 SECTION 互不继承行为。

验证（2026-11-06，`python scripts/build_checks.py --phase test --test-file tests/runtime/test_runtime_session.cpp`）：16 条命令全部 exit 0；两配置各 49/49（core 13 + rhi 18 + runtime 16）；`clcmd-*` preview=9、latest=0、ehsc=9、c4530=0、Debug `mdd=9/md=0`、RelWithDebInfo `md=9/mdd=0`、errors/warnings=0；身份 Debug `8a9ec718…`、RelWithDebInfo `a79b070b…`、input_hash `56bda280…`。


## R5b：场景增量提取（T86 已独立评审 PASS：b61e4f1c）

当前产品已由 RuntimeRenderer 组合 render::Renderer/RenderWorld，本节以 [R5b 设计](../../../openspec/changes/r5b-scene-change-propagation/design.md) 为准，不将上面的 P0 历史状态用于当前入口判断。

StaticSceneSession 拥有权威 StaticScene、已解析资产/材质映射与已发布的不可变 StaticRenderInput。打开先完整建立候选，在 PrepareRender 接受后确认初始 SceneChangeBatch 并发布；失败保留原活动场景。编辑从未确认批次取得冻结节点与世界矩阵，仅重建受影响节点对应 draw；材质编辑按共享/独立材质 ID 补充受影响节点。隐藏与重新显示按稳定 objectId 删除或插回，顺序仍按 ID 排序。

PrepareRender 同步返回 expected 错误，不得重入打开或编辑。回调参数为完整候选输入；此时 scene 已暂存本次编辑，input() 仍是上次发布快照，不能把两者视为同版。拒绝时回滚权威编辑，不替换 input、不确认变化；重试从最终权威值重新提取。旧 shared_ptr 输入始终保持原值。

lastExtractionNodeCount 记录最近成功提取实际处理的节点数，失败保留原统计，无变化成功调用记 0 且不触发回调或推进 Runtime revision。兼容输入仍复制完整 draw 向量，材质共享查找仍扫描映射，不承诺整条链路 O(K)、零分配或帧时改善。T86 阶段保留完整候选，T87 已增加存量资源 delta 入口，首次资源仍走完整候选；未扩展资产异步与 GPU 提交协议。


R5b T87 已通过独立评审（0cf79183），在 PrepareRender 期间提供 pendingRenderDelta() 借用，回调外为空，不能跨回调保存裸指针；delta 向量归提取候选所有。现代产品编辑调用 RuntimeRenderer::applyStaticSceneDelta，首次资源/资产替换回退完整候选。RuntimeSession 的 setNodeTransform/setNodeParent/setNodeVisibility 共享边界与光源预计算，再接受世界候选；材质同样转发局部变化，捕获及帧槽事务仍归 render。

## R5c：场景资产请求与帧边界提交

按 [R5c 设计](../../../openspec/changes/r5c-asset-requests/design.md)，StaticSceneSession 的 requestOpen/pollOpen 分离 CPU 加载与 PrepareRender 发布；open 驱动同一管线保持阻塞兼容，不再自己调用同步资产缓存。私有 SceneAssetLoader 管候选、四请求窗口及版本闭包，已验证的 CPU 版本经过过渡适配生成 StaticMesh，按版本复用；有复制成本，不声称零拷贝或热路径性能收益。

RuntimeSession 暴露 requestStaticScene/pollStaticSceneUpdates 与 pending/error 查询，presentFrame 在帧边界推进。资产失败、取消或 GPU 准备拒绝时活动场景/相机/光照不替换；成功才更新场景代际并处理旧环境请求。首个场景未就绪时帧循环 Paused，失败可查询错误并重试。Scene JSON 仍在所属线程校验，后台不触碰权威 ECS 或 GPU。

场景与环境借用同一 JobSystem。私有 EnvironmentLoader 通过 AssetRequests 导入 HDR 版本，owner poll 再提交只捕获值和版本的类型化烘焙任务，Runtime 在帧边界上传并仅在成功后替换活动身份、activeAssetVersion 和天空设置。预设不产生资产版本（0）；HDR 修订按根/路径作用域，可因卸载跳号。Loader 对交付的源版本转移强引用后卸载 Store 像素，活动 CPU 版本保留至下次成功替换。失败、取消和场景代际过期不替换旧 GPU 环境。兼容相对根路径和显式根外绝对 HDR，支持 .hdr 大小写，最多 16 个规范根上下文/64 个活跃及退休环境操作总数，超限拒绝候选。

关闭先取消环境，再关闭场景服务与环境服务并等待烘焙，最后停止共享池，随后关闭后端/窗口；后台不捕获 Runtime 指针，不依赖继续 pump。解码时间来自 AssetRequestSnapshot.importMs（缓存为 0），排队与泵送延迟不混入解码/烘焙 CPU 时间。外部旧快照继续有效。工程和独立评审状态见 TASK.md；T92 已获人工功能确认；新发现问题的修复另在 TASK.md 记录。


T93 请求拒绝与状态归属：requestEnvironment 的校验或 begin 拒绝只返回 core::Error 并记录 runtime.environment.rejected，不改变已接受请求的 ID、状态或活动候选。EnvironmentStatus 描述最近已接受请求；尚无请求时保持 Idle。调用方应使用返回错误反馈本次未接受的输入，不从旧请求状态读取该错误。已接受请求随后解码/烘焙/上传失败仍由 poll 标记 Failed。因拒绝而保留 Loading 后，场景切换仍能取消旧候选。




Runtime 连续收口后，SceneCoordinator 已持有发布快照并迁移编辑/材质/保存/查询，临时 session() 借用已移除；AssetCoordinator 持有环境请求和版本状态，并短借用场景协调器完成共享池前的关闭；FrameCoordinator 持有 Window、输入、显示设置及帧错误，执行窗口恢复、暂停/重试、截图解码。组合根保留启动/关闭与同步后端适配，协调器不保存 Runtime 指针。新增组件的完整所有权及旧 RHI 查询/测试保留原因见 [R5d 设计](../../../openspec/changes/r5d-runtime-coordinators/design.md)。本轮 Runtime 统一 DSH 已覆盖 18/18 文件并 PASS（范围 7523fb1..d0e2cfa，树 a6e569d3）；双配置最终各 180/180，干净编译证据为 clcmd-*.log。T97 人工验收尚未完成，未据此宣布旧 RHI 全清零或性能改善。


### 编辑器关闭与重挂事务（2026-12-06）

`RuntimeSession::cancelCloseRequest()` 在 owner 线程清除尚未接受的原生窗口关闭标志，供编辑器执行保存/丢弃/取消裁决。它不关闭设备、撤销 GPU 提交或销毁窗口；非编辑器调用方仍可直接接受 `FrameStatus::Closed`。

`setNodeParent` 可携带拥有式可选 `localTransform`。提供时覆盖 mode 推算的局部 TRS，父关系与局部变换在同一场景候选内校验，经一次 Prepare/发布；任何失败均恢复旧父关系和局部变换，旧 input、公开 revision 和 GPU 发布保持原样。编辑命令执行与 Undo 使用这条原子路径，不组合两次公开可失败写入。


Runtime 呈现纯值入口为 `runtime/PresentationTypes.h`，它精确复用既有 RHI 值契约，不复制 DTO、不隔离 ABI；窗口帧输入独立在 `runtime/FrameTypes.h`。`spawnMeshNode` / `duplicateNode` 可借用 `undoSnapshot` 输出指针：仅同步调用期间借用，在候选发布前构造恢复快照、成功后移动交付；失败时不改调用方原快照。

### 应用层与基础系统接口收口（N1–N7 与 F1–F4）

- **编辑动作、最小权限与保存回执（N1 / F2 / F4）**：`ViewportNavigation` 以临时控制器两阶段准备并在后端接受后交换状态完成聚焦与重置；`editor/app/EditorActions.h` 独立承载 `EditorActionOutcome` / `EditorActionEnvironment` / `EditorActionContext` / `processEditorActions`，`EditorApp` 仅保留单一公开 `run(...)` 入口；`CommandService` 提供 `MaterialCommandView`/`NodeCommandView`/`HierarchyCommandView`/`LightingCommandView` 最小权限视图与叶子基类，输出含 `sceneGeneration`/`editRevision`/`hasPendingCommands`/`hasActivePreview`/`isDirty` 的 `FrameEditReceipt`；方向光编辑统一经 `ISceneQueries::sceneDirectionalLightOverride()`、`ISceneLightingEdits::setDirectionalLightOverride()`、`DirectionalLightEditCmd` 与 `makeDirectionalLightPreview` 纳入命令历史（精确区分场景未设置 `nullopt` 与显式默认值，滑块拖拽合并预览、阴影开关单步撤销、观察预设原子加载经 `recordCommittedCommand` 进入同一撤销栈，重复加载同值不新增冗余步，失败自然污染当帧回执），`DocumentService::save` 严格按当前修订回执裁决保存与保存退出（拒绝失败同帧写旧盘，绝不二次推进异步队列）。
- **单帧输入消费、RAII 守卫与启动配置（N2 / F3）**：`platform::EventPollPolicy`、`runtime::PresentFrameRequest`、`RuntimeSession::beginInputFrame()`（返回 move-only `InputFrameScope`）与 `finishFrameWithoutPresent()` 明确事件轮询所有权，`FrameCoordinator` 以单调 `m_activeInputCycle` 代次令牌统一管理 `pollFrameInput()`、`sampleWindowInput()` 与 `presentFrame(PollAtEntry)` 防重抽守卫（`sampleCameraInput()` 仅只读采样；`InputFrameScope` 仅单帧非拥有借用 `RuntimeSession*`，调用方须在 `RuntimeSession` 销毁前释放，过期 scope 的析构与移动赋值绝不干扰后续输入周期，调用 `present()` 明确返回 `InvalidState`）；失焦同步释放 `CursorMode::Disabled`；`RuntimeConfig::forCapabilityQuery` 以 `std::optional` 区分模式默认 API 与显式冲突（交由 `RuntimeSession::start` 统一拒绝，绝不静默降级），配套 `forProductWindow`、纯无副作用 `EditorStartup` 与 `assetJobs` 命名。
- **资产四名额滑动窗口与取消隔离（N3）**：`SceneAssetLoader::takeReady()` 在收割终态后立即补位，保证在途上限 ≤4 且不空占名额；彻底分离三个取消生命周期：`StaticSceneSession::cancelOpen()` 仅调用 `cancelPendingOpen()` 保护当前活动场景预取、成功切换场景在 `commitPrepared()` 后调用 `cancelAllMeshPrefetches()`、`closeAssetRequests()` 完整关闭清理全部请求；`loadSingleMesh` 仅保留给同步工具、测试与子树恢复（`restoreSubtreeSnapshot` 同步加载及资产缓存调度复杂度测量均留待 T134 实测评估）。
- **场景编辑事务、发布与帧交接（N4 / N6 / F1）**：`StaticSceneSession` 实现按职责拆至 `engine/runtime/src/scene/{StaticSceneState.h, SceneEditTransaction.{h,cpp}, SceneHierarchyEdits.cpp, SceneMaterialEdits.cpp, SceneLightEdits.cpp, ScenePicking.cpp, StaticSceneSession.cpp}`，统一由 `StaticSceneSession::State::EditTransaction` 管理 LIFO RAII 回滚、增量提取与 `confirmPublication` 防重入确认（全部编辑路径先于权威修改注册栈上回滚状态、`RestoreShared` 延迟删除孤儿覆写材质以消除回滚堆分配、`~EditTransaction()` 吞并意外异常避免 `std::terminate`，且保留无关待提交变更供重试，避免局部回滚或删改误清整批脏记录）；`RuntimeRenderer` 在 `RenderFrame::submit()` 独占提交并恰好通知 `RenderWorld` 一次后，经私有不可拷贝 `SubmittedFrameHandoff` 关联完成点、帧槽、提交号与捕获票据，先完成捕获交接再解除提交前守卫，呈现可恢复 `OutOfDate` 与致命错误均不触发提交前回滚。
