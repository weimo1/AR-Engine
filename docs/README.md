# AR Engine 文档索引

更新：2026-12-05。当前文档、调研和历史资料分开维护；归档不改变已确认决定，也不把草案升级为规范。

## 开始阅读

**日常计划只看两份：[开发路线](开发路线.md) 决定目标、先后与阶段出口，[TASK](../TASK.md) 记录当前任务和执行结果。** 旧路线统一进入[历史归档](archive/README.md)，不再从多份文件选择排期。

| 想了解什么 | 入口 |
| --- | --- |
| 整体目标、阶段顺序、长期方向与学习方式 | [开发路线](开发路线.md) · [Flower 帧图、Pass 实现顺序与 GDC 复现](开发路线.md#4-长线方向与前置关系) |
| 当前做到哪、下一步与未关闭问题 | [项目总任务](../TASK.md) |
| Agent 怎么干活 | [AGENTS](../AGENTS.md)，无人值守见[自动运行](workflow/自动运行.md) |
| 项目做什么、哪些选型已确认 | [需求](../渲染引擎需求.txt)、[ADR](adr/) |
| 新项目如何设计、命名、管理资源和评审 | [软件架构与代码设计准则](standards/软件架构与代码设计准则.md)，可单独复制，含开工模板和 AI 指令 |
| 模块职责、接口与所有权 | [模块设计](modules/README.md)、[抽象与封装规范](架构重塑/00-引擎抽象与封装规范.md) |
| 本轮全引擎接口重构、设计取舍与验收 | [A1–A8 全引擎封装与接口设计](架构重塑/分层改进/13-全引擎封装与接口设计.md) |
| 如何设计编辑、资产、场景与帧提交接口 | [引擎应用层与基础系统接口技术方案](架构重塑/引擎应用层与基础系统接口技术方案.md) |
| 怎样扩展资产与组件 | [资产与组件系统技术方案](架构重塑/资产与组件系统技术方案.md) |
| 如何排查纹理错绑和槽位复用 | [Bindless 与 Descriptor Heap 调试技术方案（D1–D6）](架构重塑/分层改进/07-Bindless与Heap调试排查附录.md) |
| 怎样开发效果 Pass | [效果开发接口技术方案（S1–S4 基线与 S5–S10 重构）](架构重塑/效果开发接口技术方案.md)、[Pass 规范](standards/渲染Pass设计规范.md)、[RHI 与 Pass 开发接口](架构重塑/RHI封装与Pass开发接口.md) |
| 怎样重构渲染调用链、亲手验证新算法 | [渲染架构改进与效果实验指南](架构重塑/渲染架构改进与效果实验指南.md) |
| 按模块分配架构改进、核对候选接口和迁移验收 | [分层改进总索引](架构重塑/分层改进/README.md) · [TAA 与超分](架构重塑/分层改进/09-TAA与超分.md) · [全引擎架构与头文件边界](架构重塑/分层改进/10-全引擎架构与头文件边界.md) |
| 效果算法与专题技术设计 | [公共架构与诊断](第二阶段/架构接口与诊断.md)、[E1b](第二阶段/E1b透明与多光源.md)、[E1c](第二阶段/E1c后处理与展示.md)、[GTAO 技术方案](第二阶段/GTAO技术方案.md)、[编辑器](第二阶段/编辑器开发方案.md)；技术正文保留，过时目录按实际模块核对，不作为排期 |
| 怎样启动、构建与调试 | [VS 启动与入口](workflow/VisualStudio启动与应用入口.md) |
| 怎样设计、复核和追踪问题 | [架构改进与验收](架构重塑/架构改进问题与迁移验收.md)、[AI 协作验证](架构重塑/AI协作中的架构抽象与代码验证.md) |
| 外部引擎与 Shader 参考 | [Flower 参考](Flower参考与代码抽象演进.md)、[Shader 与 PSO](第二阶段/Shader与PSO管理.md) |
| 当批范围与验收 | `openspec/changes/<id>/`，模块对应见[变更索引](workflow/模块与变更索引.md) |
| 检查与独立评审 | [SDD](workflow/SDD与CodeReview接入指南.md)、[DSH](workflow/DSH独立代码评审规程.md)、[评判标准](workflow/独立评审评判标准.md) |
| 旧路线、阶段记录与确认上下文 | [历史归档](archive/README.md) |

### 文档分层

| 层 | 位置 | 写什么 | 谁改 |
| --- | --- | --- | --- |
| 规则 | AGENTS.md、standards/ | 怎么干活、代码和提交规范 | 用户确认后改 |
| 产品与选型 | 需求、ADR、总体架构 | 做什么、用什么、模块边界 | 用户决定，架构讨论时改 |
| 模块设计 | modules/<模块>/README.md | 职责、接口、所有权、失败处理 | 实现改变长期契约时同步改 |
| 里程碑 | openspec/changes/<id>/ | 本阶段范围与验收用例名 | 开始一个阶段时写 |
| 进度 | TASK.md | 任务队列、一行结果、待办池 | 每个任务完成时改 |
| 实现事实 | 代码、测试、提交信息 | 实际行为 | 每次提交 |

同一件事只写在一层。进度不写进模块文档或 change；实现细节不写进需求。

## 已确认的技术决策

选型确认与引擎集成通过是不同状态。

| ADR | 决定 |
| --- | --- |
| [0001](adr/0001-Vulkan内存分配采用VMA.md) | Vulkan 内存使用 VMA |
| [0002](adr/0002-Shader采用GLSL与SPIR-V.md) | GLSL → SPIR-V |
| [0003](adr/0003-主视图采用Reverse-Z.md) | 主视图 Reverse-Z |
| [0004](adr/0004-诊断日志采用spdlog.md) | spdlog 与薄诊断封装 |
| [0005](adr/0005-数学库采用GLM.md) | GLM 及已核实的 Flower 数学/颜色约定 |
| [0006](adr/0006-Windows构建采用VisualStudio2026.md) | VS 2026 / MSVC；实际 C++23 标准开关待探针 |
| [0007](adr/0007-基础构建与第三方依赖选型.md) | CMake/MSBuild/CTest、vcpkg 与基础依赖 |

## 工程规范

| 文档 | 确认范围 |
| --- | --- |
| [AI 任务规则](standards/AI任务执行规则.md)、[技能约束](standards/AI技能约束.md) | 有效任务协议与技能边界 |
| [C++ 目录与格式](standards/C++目录命名与格式规范.md)、[类型与生命周期](standards/C++类型接口与资源生命周期规范.md) | 目录规范修订2已确认，取消公开头ar路径层；类型规范按原确认范围执行 |
| [数学、坐标与颜色](standards/数学坐标与颜色规范.md) | Flower 对应约定按文中确认范围执行 |
| [错误、异常与日志](standards/错误异常断言与日志规范.md) | spdlog/诊断方向已定；错误策略仍有草案 |
| [Shader 与数据契约](standards/Shader编译与数据契约规范.md) | 语言/工具已选；详细编译工作方式仍为草案 |
| [构建与依赖](standards/构建工具链与依赖管理规范.md) | 工具方向已定；版本/CRT/预设待集成 |
| [并发与 GPU 同步](standards/并发线程与GPU同步规范.md) | 草案 |
| [测试与验收](standards/测试与验收规范.md) | 方法草案；Catch2 已选 |
| [Git 交付](standards/Git提交审查与合并规范.md) | 细则草案；远程保护尚未启用 |
| [Git 提交信息](standards/Git提交信息规范.md) | 新提交的类型、模块、正文与 commit-msg 格式门槛 |
| [CI 资源与费用](standards/CI资源与费用约束.md) | 控制成本方向已定，具体额度未配置 |
| [架构与设计图](standards/架构与设计图规范.md) | 图示建议，按设计复杂度采用 |

## 变更、技能与参考

给外部 AI 阅读源码时，运行 `python scripts/export_sources.py`。脚本在 `build/source-export/<时间>/` 生成带路径和原始行号的 UTF-8 TXT，全部 TXT 放在同一输出目录，以模块名和卷号区分，单卷仅包含同一模块，默认最多约 600 KiB。先发送 `00_README.txt`，再按模块和编号发送正文；一次最多上传十个文件时分模块发送。可用 `--modules rhi render` 选择模块，或用 `--max-kb 500` 调整大小。导出期间暂停源码编辑，发送前检查内容。范围包含 engine、shaders、tests、examples、editor、cmake 下的源码/构建描述及根构建清单，实际文件以导出清单为准。脚本入口为 [源码导出](../scripts/export_sources.py)。

- `openspec/changes/`：在途变更；proposal 是行为与验收编辑源，specs 由工具派生。实际 SDD 模板只维护于 `openspec/schemas/ar-engine/`；长期模块设计单独使用 [模块模板](modules/模块设计模板.md)。
- `openspec/specs/`：已验收归档的能力，不预填引擎愿景。
- [AI 技能约束](standards/AI技能约束.md) / [来源清单](workflow/技能采用清单.json)：七项 ar-* 技能；OpenSpec 生成技能由框架维护。
- [Flower Shader 调研](research/Flower-Shader编译与宏机制调研.md)、[公开 Shader 方案](research/Shader编译与变体公开方案对照.md)。
- [公开工程实践](research/公开工程实践对照与缺口.md)、[技能候选评估](research/本地agent-skills评估.md)、[OCR 适用性评估](research/OpenCodeReview适用性评估.md)。调研不是执行指令或已部署证明。

根目录只保留 README、AGENTS 和需求。旧构想、长讨论、旧自动化方案、他人参考和普通模板统一归档；需要追溯时查看归档目录，不在日常入口重复维护。
