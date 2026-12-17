# 变更：全引擎架构重构与头文件边界整理（T123–T128）

## 问题与范围

依据 [10-全引擎架构与头文件边界](../../../docs/架构重塑/分层改进/10-全引擎架构与头文件边界.md) 与 [11-T123全引擎架构审计与目标设计](../../../docs/架构重塑/分层改进/11-T123全引擎架构审计与目标设计.md)，在 `refactor/t123-baseline`（`50694ed`）之上按 **T124 → T125 → T126 → T127 → T128** 分阶段执行全引擎架构整理：

1. **T124（H2 · Runtime/Editor/Assets/Core 整理 + 分层 INI/CVar 配置专项）**：优先修复按 `Escape` 绕过未保存确认弹窗（C09）；拆离轻量只读值头（`FrameProfile.h`、`EnvironmentSettings.h`、`SharedSamplerSlots.h`）斩断重型头传递污染；将 `editor/AssetImporter.h` 重命名为 `AssetFileImport.h`；将零生产消费者的 `StaticSceneRenderer.h` 迁入 `tests/support/render/`；修 `CVarRegistry` 移动安全（C11a，保留 `AssetStore` tombstone 容量契约）；引入显式 `ScenePrepareView` 核销 `pendingRenderDelta()` 反查并拆分修复发布一致性与 `active.versions` 滞留（C08）；先隔离 `loadSingleMesh` 跨代 `pump` 干扰再推进异步预取与主线程提交（C07）；落地基于显式 `CVarRegistry` 与分层 INI（`config/rendering.ini` + `<output>/editor/config/user.ini` + 按需导出 `default.ini`）的渲染参数配置体系（覆盖 Bloom/FXAA/GTAO 首版 10 键，保持渲染热路径零字符串查询）。
2. **T125（H3 · RHI/RenderGraph/RenderPipeline 重构）**：核实并修复 Swapchain 队列同步与信号量安全复用（C01/C02）、RenderGraph 多读者 WAR 边（C03）、`RgExecutionReceipt` 生命周期与跨图 `instanceId`（C04）；`RenderPipeline` Pimpl 化与顺序短路准备/逆序回滚（C05/C06）；统一 `ViewDesc` 单一真源；将 7 个 RHI 残留业务 DTO 公开头按真实职责迁回 `render`/`runtime` 并删除无兼容义务的旧头。
3. **T126（H4 · Pass 自治、独立效果目录与 Render 模块物理目录重构）**：以 `GtaoPass` 为首例迁入独立私有目录/头，分组迁移全部 Pass 至 `src/passes/{common,geometry,lighting,atmosphere,transparency,postprocess,output}/`（私有头与实现相邻）并核销 `RenderPasses.h` 与 `ScenePasses.h`；同步整理整个 `engine/render/` 公开头、私有头与物理目录——根目录突出 4 个核心入口（`Renderer.h`、`RenderPipeline.h`、`RenderWorld.h`、`View.h`），其余公开头按 `graph/`、`scene/`、`lighting/`、`frame/`、`presentation/` 五个领域目录组织，按直接与传递消费者核实后将 `InstanceTable`/`InstanceBuffers`/`MaterialPool`/`MeshPool`/`EffectPass`/`FrameBlackboard`/`SharedSamplerSlots`/`MipChainPass` 等内部实现头下沉至 `src/`（不增无必要转发头与大聚合头），同步更新 CMake、公开头探针、测试、VS 目录与 clangd 编译数据库。该目录分层原则作为全引擎后续模块的统一标准。
4. **T127（H5 · Shader 工程与参数契约）**：在 `ar_shader_reflect` 补全 7 个漏注册生产 PushConstant DTO 并增加自动覆盖验证（C10）；按效果拆分 `PushConstants.h` 与产品 Shader 目录，保持逻辑 ID 与共享 ABI 不变。
5. **T128（H6 · 架构验证、legacy Shader 迁移与全量验收）**：建立完整 legacy Shader 消费者清单，有测试价值的（含 6 个 `rhi_*`）迁入 `shaders/tests/`，完成消费者迁移后再清理无使用旧实现（严禁删减测试）；补齐 100% 公开头自包含探针并扩展 `check_cpp_quality.py` 单向依赖检查；实测干净/增量编译并完成双配置门禁与统一 DSH 评审。

**明确非目标**：不拆多物理静态库、不引入通用 `IPass` 虚基类或全局事件总线、不更换 Shader 语言（保持 GLSL → SPIR-V）、不提前为未来 TAA/CSM/GI 建空抽象、不改变磁盘场景格式或主视图 Reverse-Z / Heap+Set 双路径契约。

## Capabilities

- `full-engine-arch-refactor`：全引擎头文件边界收敛、核心模块正确性收口、Pass 自治与 Shader 工程整理。

## 行为与验收

<!-- AR:CONTRACT capability=full-engine-arch-refactor -->
## Purpose

收敛 AR Engine 跨模块公开头边界、消除隐藏的重型传递依赖与同名概念冲突，修复审计定位的编辑器保护、场景准备事务、异步加载跨代干扰、RHI/RenderGraph 同步与管线准备回滚缺陷，并以独立效果 Pass 与分效果 Shader 参数契约支撑后续渲染功能扩展，同时保持 Vulkan 1.4 Descriptor Heap 与 1.3 Descriptor Set 双路径等价及全量回归零退化。

## ADDED Requirements

### Requirement: 编辑器退出保护、轻量只读值头与场景准备显式契约（T124）
`editor`、`runtime`、`render` 与 `core` SHALL 保证按 `Escape`（未被 UI/Gizmo 消费时）与窗口关闭按钮共用同一未保存场景/活动预览确认裁决；只读帧统计、环境设置与共享采样器槽位 SHALL 独立于 `RenderGraph.h`、`rhi/Device.h` 与 `core/JobSystem.h`；`StaticSceneSession` 场景准备回调 SHALL 通过显式 `ScenePrepareView` 传递 `input` 与可选 `delta` 且在 GPU 发布前完成可失败的本地确认校验；`SceneAssetLoader::loadSingleMesh` SHALL 不得因跨代 `pump` 干扰在途异步场景打开请求；`StaticSceneRenderer.h` SHALL 迁至 `tests/support/render/` 并保留原有投影契约。

#### Scenario: Escape 退出保护、轻值头隔离、显式准备回调与跨代加载隔离验收
- **WHEN** 在存在未保存场景修改或活动预览时触发未消费的 `Escape`；独立编译 `FrameProfile.h`/`EnvironmentSettings.h`/`SharedSamplerSlots.h`；通过 `ScenePrepareView` 执行打开/编辑/失败重试/重入与节点删除；在异步 `requestOpen` 在途期间触发 `loadSingleMesh`
- **THEN** `Escape` 触发未保存确认弹窗而不直接退出；轻量值头零传递依赖重型头；失败保留旧状态且 `removeNode` 释放无引用版本；在途 `requestOpen` 不被误判为 `Stale` 丢弃

### Requirement: 分层 INI 与 CVar 渲染配置体系（T124 配置专项）
应用配置层 SHALL 基于显式拥有的 `core::CVarRegistry` 与分层 INI（类型默认 → 场景基准 → 项目 `config/rendering.ini` → 用户 `<output>/editor/config/user.ini` → 会话临时编辑）管理 Bloom/FXAA/GTAO 首版 10 个渲染键，完整校验 UTF-8/BOM/CRLF、类型与数值边界（拒绝 NaN/Inf/越界/重复键并整层回退，保留未知键原文，损坏用户文件禁止覆盖），经 `RuntimeSession::setPostProcess` 一次提交类型化 `PostProcessSettings` 快照（渲染 Pass 热路径零字符串查询、零文件 I/O），并支持显式保存、清除个人覆盖恢复继承、恢复工厂值与按需导出 `default.ini`，且不污染场景 `Ctrl+S` 与撤销历史。

#### Scenario: 分层覆盖、未保存退出、显式保存、清除继承与失败保旧验收
- **WHEN** `editor-render-config` 验证普通/Showcase 基准与 `rendering.ini`/`user.ini` 分层叠加、未保存修改重开恢复、显式保存与清除单键恢复继承、UTF-8/BOM/CRLF/未知键保留/重复键与越界值整层拒绝、`r.gtao.radiusMeters=8` 合法保留与 `17` 拒绝、损坏文件拒绝覆盖以及会话应用失败/文件替换失败保旧
- **THEN** 优先级、来源追踪、原子保存与失败保旧均确定一致，隔离输出目录互不串扰，无覆盖输入与原基线完全等价且渲染热路径零字符串查询

### Requirement: RHI 业务 DTO 迁出、RenderGraph 同步完整性与 RenderPipeline 隔离（T125）
`rhi` 公开头 SHALL 仅保留设备、资源、绑定、管线、命令、同步与硬件计时类型，7 个历史业务 DTO 公开头迁移至 `render`/`runtime` 后 SHALL 直接移除；`RenderPipeline` 公开头 SHALL 不包含具体 Pass 类定义，`prepareCore` SHALL 按顺序短路准备并在任意阶段失败时逆序回滚本次已注册资源且不污染已可用格式；`RenderGraph` SHALL 维护多读者到后续写入者的完整 WAR 依赖、保护未提交/未中止 `RgExecutionReceipt` 并拦截跨图实例句柄；`Swapchain::present` SHALL 满足 Vulkan 队列外部同步与呈现信号量安全复用规范。

#### Scenario: 管线失败即停回滚、多读者 WAR 依赖与 RHI 业务头清退验收
- **WHEN** 在核心 Pass 中途、可选 OIT 与第二种输出格式准备时分别注入失败；在 `RenderGraph` 构造多读者后接覆盖写的测试图与未提交 `RgExecutionReceipt`；在单队列与双路径下验证 Swapchain 呈现与 Resize
- **THEN** 同组后续 Pass 不执行且旧格式保持可用；多读者 WAR 顺序正确且无瞬态槽泄漏；`rhi` 公开头零反向依赖 `render`/`runtime` 且双配置编译与 GPU 回归全过

### Requirement: Pass 自治与 Render 模块物理目录重构（T126）
效果 Pass SHALL 以 `GtaoPass` 为首个样例按效果类别组织为独立私有头文件与实现（位于 `src/passes/<category>/` 且头与实现相邻），核销 `RenderPasses.h` 与 `ScenePasses.h`；`engine/render/include/render/` SHALL 按 4 个根目录核心入口（`Renderer.h`、`RenderPipeline.h`、`RenderWorld.h`、`View.h`）与 5 个领域子目录（`graph/`、`scene/`、`lighting/`、`frame/`、`presentation/`）组织，内部实现头下沉 `src/`，不新增无必要转发头与大聚合头。

#### Scenario: GTAO 独立迁移与 Render 物理目录分层验收
- **WHEN** 迁移 `GtaoPass` 及全部 20 个 Pass、下沉内部实现头并重组 `engine/render/include/render/` 后同步 CMake、公开头探针、VS 目录与 clangd
- **THEN** GTAO 开关裁剪、Heap/Set 对照、热重载失败保旧与全量回归均通过，根目录仅保留 4 个核心入口头

### Requirement: Shader 参数分治、测试 Shader 迁移与全仓边界门禁（T127–T128）
`ar_shader_reflect` SHALL 覆盖全部生产 PushConstant DTO 并自动校验零遗漏，各效果参数拆分至 `shaders/shared/params/` 且保留 `shaders.json` 逻辑 ID；有测试价值的旧 Shader SHALL 迁入 `shaders/tests/` 并在不删减测试的前提下移除旧目录；全部公开头 SHALL 实现 100% 1-to-1 自包含探针覆盖，并接受 `check_cpp_quality.py` 规范化路径后的单向依赖静态检查。

#### Scenario: 反射全覆盖、测试 Shader 迁移与双配置门禁验收
- **WHEN** 拆分 PushConstants 与产品 Shader 目录并执行 `ar_shader_reflect` 覆盖校验、迁移旧测试 Shader 至 `shaders/tests/` 并运行公开头探针与双配置干净门禁
- **THEN** 全部生产 PushConstant 覆盖零遗漏、95/95 公开头独立编译通过、无反向依赖违规且双配置全量 CTest 全部通过
<!-- /AR:CONTRACT -->

## 影响与验收依据

- **主责模块**：`engine/{core,assets,scene,rhi,render,runtime}`、`editor`、`shaders`、`tools/shader_reflect`、`tests`。
- **长期设计依据**：[10-全引擎架构与头文件边界](../../../docs/架构重塑/分层改进/10-全引擎架构与头文件边界.md)、[11-T123全引擎架构审计与目标设计](../../../docs/架构重塑/分层改进/11-T123全引擎架构审计与目标设计.md)、[12-INI与CVar配置系统实施方案](../../../docs/架构重塑/分层改进/12-INI与CVar配置系统实施方案.md)。
- **检查办法**：切片阶段执行 Debug / RelWithDebInfo 增量构建（零警告）+ 受影响 CTest；涉及 CMake / Shader 管线或 T128 收口执行双配置干净门禁 `python scripts/build_checks.py` 与 DSH 独立评审。
- **阶段收口状态（2026-12-17）**：T123–T128 及联合复核补修已完成双配置 clean-first 全量门禁（14/14 命令、Debug/RelWithDebInfo 各 166/166、零警告零错误，input_hash `bccd3a5746272818a70885c802b09484b34704cf0128a4c536a5c2a1edd646b1`）并通过最终 DSH 统一独立评审 **PASS**；T129 补充异步预取切场回归与 `check_cpp_quality.py` 相对路径规范化/工作区扫描并按职责拆批提交。
