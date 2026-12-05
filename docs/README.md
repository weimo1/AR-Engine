# AR Engine 文档索引

更新：2026-11-10。当前文档、调研和历史资料分开维护；归档不改变已确认决定，也不把草案升级为规范。

## 开始阅读

| 想了解什么 | 入口 |
| --- | --- |
| Agent 怎么干活 | 根目录 [AGENTS.md](../AGENTS.md)：一页规则；无人值守见 [自动运行](workflow/自动运行.md) |
| 现在做到哪、下一步做什么 | [项目总任务](../TASK.md)：唯一的进度页和任务队列 |
| 当前整体目标、先修什么及毕业展示顺序 | [统一路线](架构重塑/R5之后的架构路线与方案规划.md)：请求修复 → Runtime 收口 → Pass 小试点 → 展示 → 效果扩展 |
| 项目做什么 | [渲染引擎需求](../渲染引擎需求.txt) |
| 模块与技术路线 | [总体架构](总体架构与技术路线.md)、[第一阶段实施路线](实施路线与阶段计划.md)（P0—P7，已冻结） |
| **全引擎架构重塑（新）** | [全引擎架构重塑总方案](架构重塑/全引擎架构重塑总方案.md)（8 模块重构总纲与 6 阶段迁移路线）· [抽象与封装架构总规](架构重塑/00-引擎抽象与封装规范.md)（全引擎八大工程律令） |
| 第二阶段架构与计划（P7 冻结后） | [第二阶段架构总览与开发计划](第二阶段架构与开发计划.md)（历史技术范围；当前执行顺序见[统一路线](架构重塑/R5之后的架构路线与方案规划.md)） |
| F0、E2、E1 怎样写代码和定位性能问题 | [详细方案与公共架构](第二阶段/架构接口与诊断.md)（代码目录、候选接口、生命周期、Tracy、GPU 诊断及验收） |
| 初版之后做什么 | [长期发展路线图](长期发展路线图.md)（前沿渲染长期演进参考） |
| 毕业交付还要做什么 | [五项技术方案与实施顺序](实施路线与阶段计划.md#毕业交付的五项技术方案) |
| 打开解决方案后如何启动和调试 | [Visual Studio 启动与应用入口](workflow/VisualStudio启动与应用入口.md) |
| 代码如何分层和拆分 | [代码架构规范](standards/代码架构规范.md)，各模块的具体实现边界见模块方案 |
| 全引擎怎样抽象，哪些接口仍需定稿 | [模块抽象、所有权与设计覆盖](第二阶段/架构接口与诊断.md#全引擎抽象阅读入口) |
| 如何新增或修改渲染 Pass | [渲染 Pass 设计规范](standards/渲染Pass设计规范.md) |
| 当前架构评价哪些成立、怎样改进 | [架构改进问题与迁移验收](架构重塑/架构改进问题与迁移验收.md)（旧路径清退、资源所有权、Graph 职责与 core 核查） |
| 怎样带 AI 设计接口、实现和复核重构 | [AI 协作中的架构、抽象与代码验证](架构重塑/AI协作中的架构抽象与代码验证.md) |
| Flower、RHI 与 Shader 共享定义怎样借鉴 | [Flower 参考与代码抽象演进建议](Flower参考与代码抽象演进.md)（含 GitHub/CppCon 资料、共享布局、生成接口与 Shader 工程对照） |
| Shader 路线和 PSO 怎样管理 | [Shader 与 PSO 管理](第二阶段/Shader与PSO管理.md)（确认范围、缓存键、预热、驱动缓存、热更新与退役） |
| 已确定的技术选择 | [ADR 目录](adr/) |
| 某个模块的长期设计 | [模块文档](modules/README.md)，模块到 change 的对应见 [模块与变更索引](workflow/模块与变更索引.md) |
| 某个里程碑的范围与验收 | `openspec/changes/<id>/proposal.md`，如 [P0](../openspec/changes/bootstrap-engine-p0/proposal.md) |
| OpenSpec 与检查命令 | [SDD 指南](workflow/SDD与CodeReview接入指南.md)、[文档体系](workflow/文档体系与确认机制.md) |
| DSH 独立代码评审 | [输入、OCR 执行和回执](workflow/DSH独立代码评审规程.md) |
| 独立评审怎么判 | [评判标准与递增约束](workflow/独立评审评判标准.md) |
| 过去的讨论、旧的手工多对话模式 | [历史归档](archive/README.md) |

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
