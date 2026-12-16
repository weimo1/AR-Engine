<!-- Generated from proposal.md; source-sha256: 31a38d2ac1e13fc0ef51e5b7e186a84117e4a5141ab314a7b14a8bddef1e5007. Do not edit. -->

## Purpose

收敛 AR Engine 跨模块公开头边界、消除隐藏的重型传递依赖与同名概念冲突，修复审计定位的编辑器保护、场景准备事务、异步加载跨代干扰、RHI/RenderGraph 同步与管线准备回滚缺陷，并以独立效果 Pass 与分效果 Shader 参数契约支撑后续渲染功能扩展，同时保持 Vulkan 1.4 Descriptor Heap 与 1.3 Descriptor Set 双路径等价及全量回归零退化。

## ADDED Requirements

### Requirement: 编辑器退出保护、轻量只读值头与场景准备显式契约（T124）
`editor`、`runtime`、`render` 与 `core` SHALL 保证按 `Escape`（未被 UI/Gizmo 消费时）与窗口关闭按钮共用同一未保存场景/活动预览确认裁决；只读帧统计、环境设置与共享采样器槽位 SHALL 独立于 `RenderGraph.h`、`rhi/Device.h` 与 `core/JobSystem.h`；`StaticSceneSession` 场景准备回调 SHALL 通过显式 `ScenePrepareView` 传递 `input` 与可选 `delta` 且在 GPU 发布前完成可失败的本地确认校验；`SceneAssetLoader::loadSingleMesh` SHALL 不得因跨代 `pump` 干扰在途异步场景打开请求；`StaticSceneRenderer.h` SHALL 迁至 `tests/support/render/` 并保留原有投影契约。

#### Scenario: Escape 退出保护、轻值头隔离、显式准备回调与跨代加载隔离验收
- **WHEN** 在存在未保存场景修改或活动预览时触发未消费的 `Escape`；独立编译 `FrameProfile.h`/`EnvironmentSettings.h`/`SharedSamplerSlots.h`；通过 `ScenePrepareView` 执行打开/编辑/失败重试/重入与节点删除；在异步 `requestOpen` 在途期间触发 `loadSingleMesh`
- **THEN** `Escape` 触发未保存确认弹窗而不直接退出；轻量值头零传递依赖重型头；失败保留旧状态且 `removeNode` 释放无引用版本；在途 `requestOpen` 不被误判为 `Stale` 丢弃

### Requirement: RHI 业务 DTO 迁出、RenderGraph 同步完整性与 RenderPipeline 隔离（T125）
`rhi` 公开头 SHALL 仅保留设备、资源、绑定、管线、命令、同步与硬件计时类型，7 个历史业务 DTO 公开头迁移至 `render`/`runtime` 后 SHALL 直接移除；`RenderPipeline` 公开头 SHALL 不包含具体 Pass 类定义，`prepareCore` SHALL 按顺序短路准备并在任意阶段失败时逆序回滚本次已注册资源且不污染已可用格式；`RenderGraph` SHALL 维护多读者到后续写入者的完整 WAR 依赖、保护未提交/未中止 `RgExecutionReceipt` 并拦截跨图实例句柄；`Swapchain::present` SHALL 满足 Vulkan 队列外部同步与呈现信号量安全复用规范。

#### Scenario: 管线失败即停回滚、多读者 WAR 依赖与 RHI 业务头清退验收
- **WHEN** 在核心 Pass 中途、可选 OIT 与第二种输出格式准备时分别注入失败；在 `RenderGraph` 构造多读者后接覆盖写的测试图与未提交 `RgExecutionReceipt`；在单队列与双路径下验证 Swapchain 呈现与 Resize
- **THEN** 同组后续 Pass 不执行且旧格式保持可用；多读者 WAR 顺序正确且无瞬态槽泄漏；`rhi` 公开头零反向依赖 `render`/`runtime` 且双配置编译与 GPU 回归全过

### Requirement: Pass 自治、Shader 参数分治与全仓边界门禁（T126–T128）
效果 Pass SHALL 以 `GtaoPass` 为首个样例按阶段组织为独立私有头文件与实现，核销 `RenderPasses.h` 与 `ScenePasses.h`；`ar_shader_reflect` SHALL 覆盖全部生产 PushConstant DTO 并自动校验零遗漏，各效果参数拆分至效果目录同时保留 `shaders.json` 逻辑 ID；有测试价值的旧 Shader SHALL 迁入 `shaders/tests/` 并在全部消费者迁移后清理无使用旧实现；全部公开头 SHALL 实现 100% 自包含探针覆盖并接受单向依赖静态检查。

#### Scenario: GTAO 独立迁移、反射全覆盖与双配置全量门禁验收
- **WHEN** 迁移 `GtaoPass` 及全部 Pass、拆分 PushConstants 并执行 `ar_shader_reflect` 覆盖校验、迁移 legacy Shader 消费者并运行双配置干净门禁与公开头探针
- **THEN** GTAO 开关裁剪、Heap/Set 对照、热重载失败保旧、安装包与双配置全量 CTest 全部通过，公开头 100% 独立编译通过且无反向依赖违规
