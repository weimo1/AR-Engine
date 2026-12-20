# 效果开发体验与 Shader 工程重构（S1–S10）

## 范围

围绕单源多变体 Shader 工程、Pass 作者显式资源绑定接口、按效果拆分共享参数头、Compute/Transfer/Geometry 公共能力与全引擎清退收口推进 S1–S10 重构（S1–S4 已建立工程基线，S5–S10 覆盖全部 Pass、全部产品/共享/测试 Shader 与作者入口）。保持单静态库、Vulkan 1.4 Descriptor Heap 主路径、Vulkan 1.3 Descriptor Set 对照、动态 RenderGraph 与既有资产/配置/Shader ABI 兼容。详细架构与设计边界见 [效果开发接口技术方案](../../../docs/架构重塑/效果开发接口技术方案.md)（§1、§6、§7、§8）与 [RHI封装与Pass开发接口 §11](../../../docs/架构重塑/RHI封装与Pass开发接口.md)，阶段任务见 [TASK](../../../TASK.md)。

## Capabilities

- `effect-dev-and-shader-system`：单源多变体 Shader 工程、组合式 Pass 作者接口与资源读写语义约束。

<!-- AR:CONTRACT capability=effect-dev-and-shader-system -->
## Purpose

降低新增与维护渲染效果的样板成本，让 Shader 变体组织、全屏/计算/几何 Pass 的输入输出与写入语义直观明确，并保持确定性构建、热重载安全与全引擎一致的领域命名。

## ADDED Requirements

### Requirement: 声明式 Shader 变体组与事务构建

系统 SHALL 支持在 `shaders/shaders.json` 中以变体组声明同源多阶段/多宏变体，使构建脚本、CMake 安装配置与项目完整性检查共享同一展开真源；每个展开变体保持独立逻辑标识、增量缓存指纹与产物文件；任意变体编译、校验或反射失败时 SHALL 保留全部已发布旧产物并明确指出失败变体。

#### Scenario: 同源变体展开、缓存隔离与失败保旧
- **WHEN** 同一 `.glsl` 源通过变体组展开为多个逻辑变体，修改其公共 include，或向任一变体注入编译/校验失败
- **THEN** 展开产物与独立声明一致；仅受影响变体重新编译，无关 Shader 命中缓存；任一变体失败不覆盖已发布 `.spv`/`.armeta`/`shader-manifest.json`，热重载预检失败同样保留旧版本。以 shader-build-pipeline、shader-reflect-rejects-offset-drift、shader-reflect-rejects-push-overflow 与 Python 完整性单测验证

### Requirement: 统一组合式全屏 Pass 作者接口与显式资源语义

系统 SHALL 为全屏与多级滤镜效果提供单一组合式作者接口，使调用点显式表达新建目标、覆盖已有目标、保留混合目标与同帧 Mip 链读写语义，自动完成输入校验与槽位绑定，并清退重复的虚基类全屏入口。

#### Scenario: 全屏与多级滤镜迁移及边界拒绝
- **WHEN** Bloom、FXAA、GTAO、ShaderLab、OIT Composite、Skybox、DeferredLighting、Display 等效果通过组合式接口登记，或收到失效采样器代次、格式/尺寸不匹配与重准备失败
- **THEN** 像素输出与既有基线一致，错误输入被首错短路拒绝，重准备失败保留旧管线。以 render-bloom-and-tone-map-parity、render-fxaa-and-debug-view-parity、render-gtao-parity、render-oit-and-transparency-parity 与 render-display-and-overlay-parity 验证

### Requirement: Compute 与 Geometry 公共能力分层

系统 SHALL 为 Compute Pass 提供统一的管线准备、工作组派发与读写契约校验，并为 Geometry Pass 提取可复用的顶点布局、绑定与只读深度声明辅助，同时保留各几何效果的深度约定、透明排序与混合状态差异。

#### Scenario: 计算裁剪与几何渲染路径一致
- **WHEN** 执行 GPU 裁剪计算以及 GBuffer、Shadow、TransparentForward、OitAccumulation、Overlay 几何绘制，或向计算入口传入越界/空输入
- **THEN** 正确路径输出与直接/间接绘制基线一致，坏输入与失败重准备按既有错误语义拒绝并保旧。以 render-gbuffer-direct-indirect-parity、render-shadow-depth-parity、render-oit-and-transparency-parity 与 render-gbuffer-input-validation 验证

### Requirement: 全引擎命名一致性与接口可读性

系统 SHALL 清理跨层命名歧义、缺少单位或空间的字段与冗余转发，并在重构文档中提供可对照的效果开发示例，不破坏已有场景 JSON、INI 配置、资产格式与 Shader ABI。

#### Scenario: 架构边界与工程契约零回退
- **WHEN** 完成 S1–S10 全部重构并执行静态架构边界、公开头覆盖、项目完整性与双配置门禁检查
- **THEN** 所有公开头保持独立编译、单向依赖与零警告构建，全部自动化用例通过。以 `scripts/workflow.py ci`、`scripts/check_cpp_quality.py` 与 `scripts/build_checks.py` 验证

### Requirement: 显式成员绑定作者接口与按效果参数组织（S5–S10）

系统 SHALL 为全屏与计算 Pass 提供基于共享 Push 类型的显式局部绑定接口（如 `ctx.fullscreen(program)` 与 `ctx.compute(program)`），使作者在同一处声明程序变体、标量常量、纹理/深度/缓冲/采样器绑定与新建/覆盖/叠加写意图，消除每效果重复的 `Args`/`Traits` 模板样板与内外壳转换；单遍记录同时驱动预检、RenderGraph 依赖声明与录制槽位解析，析构不触发绘制，重复绑定、缺失必填绑定、跨图/过期资源及重叠读写 SHALL 在构图阶段报错定位并阻断节点登记与版本推进；共享参数头与 Shader 顶部 SHALL 按效果组织，确保 C++ 绑定字段、共享参数头与 GLSL 读取点一一可追踪。

#### Scenario: 显式绑定校验、GTAO 纵向样例与全量 Pass/Shader 覆盖
- **WHEN** 通过显式成员绑定接口运行 GTAO（含深度链、求值、双边滤波及独立 `GtaoParams.h`）、其余全屏/多 Mip、计算/传输与几何/输出 Pass，或注入重复绑定、缺失必填绑定、跨图/错误格式与重叠子资源读写
- **THEN** 合法路径保持像素、裁剪、深度、混合与双后端（Heap 1.4 / Set 1.3）基线一致且热路径零额外堆分配；非法绑定与版本反例在预检期精准报出 Pass/字段/预期与实值且不登记节点或推进版本；所有旧过渡 `Traits` 与冗余入口在消费者迁完后清退。以 `render-gbuffer-input-validation`、`render-gtao-parity`、`render-bloom-and-tone-map-parity`、`render-gpu-vs-cpu-cull-parity`、`render-gbuffer-direct-indirect-parity` 与 `shader-build-pipeline` 验证

### Requirement: 单一 Shader 资源契约、延迟字符串保活与写入容量保护

系统 SHALL 为共享 Push 结构体提供单一编译期资源契约（`ShaderPushContract<Push>`），强语义区分纹理、缓冲、采样器与标量，自动提供已知结构体字节下限与极简 `stage(shader, format)` 准备入口；Compute 缓冲写入 SHALL 禁止弱化契约下限并校验元素容量、溢出与零容量占位；`SurfaceInput` SHALL 封装私有验证凭证；延迟录制动态名称 SHALL 拥有或 intern 至 Graph 帧内存。

#### Scenario: 单一契约、延迟字符串与写入下限边界校验
- **WHEN** 向 `stage`、`FullscreenDraw`、`ComputeDispatch` 或 `SurfaceInput` 注入标量误绑、种类错配、超容量声明、过短缓冲、整数溢出、临时动态字符串或篡改元数据
- **THEN** 非法输入均被显式拒绝，合法零容量与临时动态名称在延迟录制期全程安全有效。以 `render-gbuffer-input-validation` 与 `render-gtao-parity` 验证

### Requirement: 按需 Binding Trace 弱引用寿命与全产品 Pass 覆盖

系统 SHALL 通过弱引用解耦 `BindingTraceSession` 与 `RenderGraph`/`RgExecutionReceipt` 寿命，始终保留真实 Shader 字段名（与调试别名、RG 资源名分离），支持按变体名或出现序号消歧同名 Pass，将保守退役记为 `ConservativelyRetired` 而非 `Submitted`，覆盖全部 16 个产品渲染 Pass；关闭追踪时录制期零逐绘制堆分配与字符串格式化，构图期保留帧线性内存字符串保活。

#### Scenario: 弱引用寿命、保守退役、同名变体查询与全产品 Pass 追踪
- **WHEN** 在 Heap 1.4 与 Set 1.3 下运行 `GBufferPass`、混合 `ShadowPass`（同帧 `SHADOW_OPAQUE` + `SHADOW_MASK`）与 `GtaoPass`，并在 `execute` 后销毁追踪会话、切换新会话、或未显式关闭回执触发保守退役
- **THEN** 会话销毁与切换不影响提交和资源退役，保守退役记为 `ConservativelyRetired`，`findPassByVariant`/`findPassAt`/`findBindingByVariant`/`findBindingAt` 无歧义命中目标变体与字段，双后端语义一致。以 `render-gbuffer-input-validation` 与 `render-gtao-parity` 验证
<!-- /AR:CONTRACT -->

## 验收

S1–S4 基线与 S5–S10 全量重构按独立可回退切片实施并登记于 [TASK](../../../TASK.md)，最终以固定提交范围、最终 Tree SHA 与双配置全量门禁证据进入统一独立评审。
