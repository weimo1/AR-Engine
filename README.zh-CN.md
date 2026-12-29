# AR Engine

[![Engine CI](https://github.com/weimo1/AR-Engine/actions/workflows/engine-ci.yml/badge.svg?branch=main)](https://github.com/weimo1/AR-Engine/actions/workflows/engine-ci.yml)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)
![Vulkan](https://img.shields.io/badge/Vulkan-1.4%20%2F%201.3-AC162C?logo=vulkan&logoColor=white)
![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6?logo=windows&logoColor=white)

[English](README.md) | **简体中文**

**AR Engine** 是一个基于 **C++23** 与 **Vulkan 1.4** 的独立实时三维渲染引擎，用于现代图形技术学习、画面验证与本科毕业设计。

项目聚焦清晰、可阅读、可验证的现代渲染架构——显式资源生命周期、动态 Render Graph、自治效果 Pass、双 Bindless 后端（Vulkan 1.4 Descriptor Heap + Vulkan 1.3 Descriptor Indexing）以及面向实时观察与编辑的轻量编辑器。

> 游戏玩法框架、物理、网络与脚本系统目前不在项目范围内。

---

## 核心特性

### 渲染与双 Bindless 后端
- **双 Bindless 架构**：以 **Vulkan 1.4 Descriptor Heap**（`VK_EXT_descriptor_heap`，通过 `--descriptor-heap` 启用）为主要发展路径，同时保留 **Vulkan 1.3 Descriptor Indexing**（`DescriptorSet13`）用于同输入像素等价对照与回归验证。
- **GPU-Driven 几何管线**：Compute 视锥剔除 + `MultiDrawIndirect`、Mega-Buffer 网格与材质池，以及按流按需复制的逐槽增量 `RenderWorld` GPU 场景镜像。
- **动态 Render Graph**：声明式 Pass 资源读写、自动子资源布局与屏障推导、多读者 WAR 依赖追踪、瞬态资源池复用与 RAII 执行回执（`RgExecutionReceipt`）。
- **PBR 材质、光照与透明**：
  - Reverse-Z（`[near=1, far=0]`）延迟 GBuffer，支持 Metallic-Roughness PBR、法线贴图、自发光，以及 Alpha Mask 与镂空阴影。
  - 方向光 PCF 阴影、HDR 环境光照（Irradiance / 预滤波高光 / BRDF LUT）、天空盒，以及最多 64 盏动态局部光（点光源与聚光灯）。
  - 双透明路径：按视图从远到近排序的前向 Alpha 混合与可选 **Weighted Blended OIT**。
- **屏幕空间与后处理**：
  - 空间 **GTAO**（Ground Truth Ambient Occlusion）+ 深度/法线保边双边滤波，仅调制间接 IBL 光照，关闭时在 Render Graph 中零 Pass、零瞬态资源裁剪。
  - **Bloom**、**FXAA**、**ACES / AgX / Reinhard / Neutral** 色调映射、曝光控制及隔离的调试可视化视图。
- **声明式 Shader 管线**：构建期 GLSL → SPIR-V 编译与传递 include 追踪、`spirv-val` 校验、`ar_shader_reflect` 自动化 C++/GLSL PushConstant 与 ABI 布局核验，以及失败自动保旧的实时热重载。

### 编辑器、配置与性能分析
- **停靠式工作台**：基于 ImGui + ImGuizmo 的层级面板、属性检查器、变换 Gizmo、内容浏览器、控制台与纯视口模式（`F11`）。
- **事务化编辑**：统一命令队列与连续预览合并、撤销/重做、非阻塞异步 glTF 网格预取，以及脏状态与未保存退出保护。
- **分层 INI + CVar 配置**：显式拥有的 `CVarRegistry` 与 `rendering.ini` / 用户 `user.ini` 分层覆盖、来源追踪、原子落盘与渲染热路径零字符串查询。
- **诊断与性能剖析**：逐 Pass GPU Timestamp 计时、CPU 帧阶段统计、可选 Tracy 集成（`AR_ENABLE_TRACY`）、RenderDoc 调试标记与结构化 JSON 诊断输出。

---

## 架构概览

引擎通过静态检查严格约束单向模块依赖：

```text
core ◄── platform / assets / scene ◄── rhi ◄── render ◄── runtime ◄── editor
```

- **`engine/rhi`** 仅暴露纯硬件抽象（设备、队列、缓冲、图像、管线、Bindless 后端、同步、退役队列与硬件计时），零反向依赖 `render` 或 `runtime`。
- **`engine/render`** 以 **4 个根目录核心入口头**（[Renderer.h](engine/render/include/render/Renderer.h)、[RenderPipeline.h](engine/render/include/render/RenderPipeline.h)、[RenderWorld.h](engine/render/include/render/RenderWorld.h)、[View.h](engine/render/include/render/View.h)）和 5 个领域子目录（`graph/`、`scene/`、`lighting/`、`frame/`、`presentation/`）组织公开接口；具体效果 Pass 位于 `engine/render/src/passes/<类别>/`，私有头与实现相邻。
- **`shaders/`** 按效果分类存放产品 Shader（`geometry/`、`lighting/`、`atmosphere/`、`transparency/`、`postprocess/`、`output/`），共享 C++/GLSL 参数契约按效果拆分于 `shaders/shared/params/`。

### 目录结构

| 路径 | 职责 |
| --- | --- |
| `engine/core` | 数学库（GLM、Reverse-Z）、代数句柄、槽池、线性内存、JobSystem、CVar 与诊断 |
| `engine/platform` | GLFW 窗口与输入抽象 |
| `engine/assets` | glTF 2.0 / HDR / 图像导入、不可变资产版本与异步请求队列 |
| `engine/scene` | 权威场景层级、变换、光源与 JSON 序列化（EnTT） |
| `engine/rhi` | 六层 Vulkan 1.4/1.3 RHI（volk、VMA、Descriptor Heap/Set Bindless、RetireQueue） |
| `engine/render` | `Renderer`、`RenderWorld`、`RenderGraph`、`RenderPipeline` 与自治效果 Pass |
| `engine/runtime` | 会话组合根、场景/资产/帧协调器与窗口呈现循环 |
| `editor` | 独立 ImGui/ImGuizmo 编辑器应用、命令服务、分层配置与示例场景 |
| `shaders` | 按效果分类的产品 GLSL、共享 ABI 参数头（`shared/params/`）与测试 Shader（`tests/`） |
| `tools/shader_reflect` | 构建期 SPIR-V 反射与 C++/GLSL 结构体偏移/大小校验工具 |
| `tests` | 166 项 CPU 与 GPU 测试（含 95/95 公开头独立编译探针与 Heap/Set 等价回归） |
| `docs`, `openspec` | 项目需求、ADR、开发路线、模块长期设计与 OpenSpec 契约 |

---

## 构建与运行

### 环境要求
- **系统**：Windows 10/11 x64
- **编译器**：Visual Studio 2026（MSVC，支持 C++23）
- **图形环境**：Vulkan SDK 1.4+（含 `glslc` 与 `spirv-val`）及支持 Vulkan 1.3/1.4 的显卡驱动
- **工具**：CMake 4.2+、vcpkg（`x64-windows-static-md`）、Python 3.12+

### 配置与编译

```powershell
# 配置（使用 CMake Presets 与 vcpkg）
cmake --preset win-vs2026-debug
cmake --preset win-vs2026-relwithdebinfo

# 编译全部目标（引擎静态库、Shader、编辑器与测试）
cmake --build --preset win-vs2026-debug
cmake --build --preset win-vs2026-relwithdebinfo
```

### 运行编辑器

```powershell
# 默认展示场景启动（默认 Vulkan 1.3 Descriptor Set）
.\build\RelWithDebInfo\editor\RelWithDebInfo\ar_engine.exe

# 启用 Vulkan 1.4 Descriptor Heap 后端启动
.\build\RelWithDebInfo\editor\RelWithDebInfo\ar_engine.exe --descriptor-heap
```

### 运行测试与质量检查

统一从仓库根目录运行 `python scripts/build_checks.py`。**无参数现在是双配置增量验证。干净重编请显式加 `--full`。** 所有档位共用现有的 `build/Debug` 和 `build/RelWithDebInfo`，无需提前编译。

| 用途 | 在命令后追加 | 构建和测试范围 |
|---|---|---|
| 日常修改 | `--dev` | 根据 Git 工作区选择 Debug 目标和对应测试，无法安全归类时跑完整 Debug |
| 编辑器 | `--dev editor` | 桌面应用、编辑器测试和工作台 GPU 回归 |
| 渲染算法 | `--render` | Debug 渲染测试、Shader 构建及反射测试，等同 `--dev render` |
| 只改 GLSL | `--dev shaders` | 只构建 Shader 及反射工具，验证构建管线，不覆盖渲染画面 |
| 其他模块 | `--dev core` 等 | 可选 `assets`（含场景）、`platform`、`rhi`、`runtime` |
| Debug 全部 | `--fast` | 增量构建并跑全部 Debug CTest |
| 提交前 | 无 | 两配置增量构建、完整测试、构建身份复核 |
| 里程碑、工具链、依赖、CMake 或编译参数变更 | `--full` | 两配置各干净构建一次、编译命令审计、完整测试及身份复核 |
| 只重跑已有配置的测试 | `--resume Debug` 或 `--resume RelWithDebInfo` | 上一次完整构建成功且输入未变时使用，不编译 |

```powershell
# 先查看计划，不构建、不测试、不覆盖结果
python scripts/build_checks.py --dev --plan
python scripts/build_checks.py --render --plan

# 里程碑使用平衡模式。机器空闲时可额外加 --performance
python scripts/build_checks.py --full

# 只启动应用开发构建，不需要 CTest 时
python scripts/dev.py build

# 独立静态检查
python scripts/check_cpp_quality.py --worktree
python scripts/workflow.py check
```

- 自动选择检查已暂存、未暂存和未跟踪路径。公开头、共享 Shader 头、构建文件、无法归类或没有可识别改动时回退到完整 Debug。显式模块只做局部回归，跨模块交付前运行双配置。局部检查仍校验完整用例清单和 GPU 标签，按实际选择核对 JUnit。
- 默认根据可用内存选择编译并发。平衡档最高 4 个编译进程，`--performance` 最高 8 个，低内存时均会降档。`--jobs 2` 限制编译并发，`--test-jobs 1` 单独限制测试并发。`--no-gpu` 只用于没有 Vulkan 环境的机器，结果不代表 GPU 通过。
- `--dev`、`--render`、`--fast` 与 `--resume` 在 `build/logs/validation/` 下各用独立子目录。双配置结果看 `build/logs/validation/results.json` 的 `scope`、`status` 和输入哈希。只有 `full` 是含 GPU 的干净门禁。跑验证期间不要修改源码或同时启动另一轮构建。
- 桌面程序与测试共享 `ar_editor_workbench` 的编译产物，带开发脚本宏的 `EditorActions.cpp` 分开编译。预编译头只在工作台目标私有使用；公开头探针保持独立且不使用 PCH。Debug 和优化版 Shader 分开缓存，同一次清单解析内复用公共 include 扫描。

---

## 开发路线

完整阶段顺序与长期技术研究见 [开发路线](docs/开发路线.md)，当前执行队列与实测记录维护在 [TASK.md](TASK.md)。

- **已完成**：六层 Vulkan 1.4/1.3 RHI、GPU-Driven 延迟 PBR、Alpha Mask 与 64 局部光、排序透明与 Weighted OIT、空间 GTAO 与双边滤波、分层 INI/CVar 配置体系，以及全引擎架构与头文件边界重构（`T123–T129`）。
- **近期计划**：
  - **E1c**：GTAO 综合画质与性能验收、Bloom/FXAA/色调映射边界与设置持久化、FeatureTest 场景与 CPU/GPU/显存基线。
  - **E4b**：稳定四级 CSM（逐级剔除、纹素对齐与级联混合）。
- **长期方向**：HZB 遮挡剔除、运动向量与相机抖动、TAA / 时域 GTAO / 超分、SDSM 与 PCSS、物理大气散射、体积雾与体积云、地形、SSR / SSGI、DDGI、虚拟纹理、虚拟阴影图（VSM）与 Meshlet 虚拟几何。

---

## 文档与协作

- **文档索引**：[docs/README.md](docs/README.md)
- **架构决策记录（ADR）**：[docs/adr/](docs/adr/)
- **模块长期方案**：[render](docs/modules/render/README.md) · [rhi](docs/modules/rhi/README.md) · [runtime](docs/modules/runtime/README.md)
- **工程与 Pass 规范**：[软件架构与代码设计准则](docs/standards/软件架构与代码设计准则.md) · [渲染 Pass 设计规范](docs/standards/渲染Pass设计规范.md)
- **AI 开发入口**：[AGENTS.md](AGENTS.md) · [SDD 与 CodeReview 接入指南](docs/workflow/SDD与CodeReview接入指南.md) · [历史归档](docs/archive/README.md)

仓库：[github.com/weimo1/AR-Engine](https://github.com/weimo1/AR-Engine)
