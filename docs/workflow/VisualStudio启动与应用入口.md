# Visual Studio 启动与应用入口

主程序与验收入口统一为 **`ar_engine.exe`**（默认启动目标由 [根 CMakeLists.txt](../../CMakeLists.txt) 设置，资产与 Shader 部署由 [应用 CMakeLists.txt](../../editor/CMakeLists.txt) 维护，入口在 [main.cpp](../../editor/main.cpp)）。

## 打开与零参数启动（F5 直接运行）

1. 当前本机仓库为 `F:\AR Engine`。Debug 打开 `build/Debug/ArEngine.slnx`（选 `Debug | x64`）；优化版另开 `build/RelWithDebInfo/ArEngine.slnx`（选 `RelWithDebInfo | x64`）。不要在同一个构建目录切换配置。
2. 解决方案按 `App`、`Engine`、`Tests`、`TestSupport` 分组。`App / ar_engine` 是默认启动项目（`DefaultStartup="true"`）；若 VS 缓存了旧选项，右键 `ar_engine` 设为启动项目。
3. **命令参数留空（零参数）直接按 F5**，或直接双击生成的 `ar_engine.exe`：
   - 自动从 EXE 同目录加载 `shaders/` 与 `content/showroom/`；
   - 默认完整启用：展示室场景 + GBuffer + Bindless 材质 + GPU-Driven 间接绘制 + HDR 延迟光照 + 定向 IBL + 2048 方向光阴影 + 自由相机漫游 + `[F1]` ImGui 调试视图/观察预设面板；
   - 交互操作：`F1` 切换调试面板、右键拖动旋转视角、`WASD / QE` 移动、`Shift` 加速、滚轮调速、`Esc` 或点窗口关闭按钮退出。

## 仅用于自动化/对比的极简参数

日常调试与展示不需要任何命令行参数。自动化验收与 A/B 对比时仅支持以下最小覆盖参数：

- `--descriptor-heap`：切换到 Vulkan 1.4 Descriptor Heap 路径（默认 Vulkan 1.3 Descriptor Set）。
- `--scene <JSON> --asset-root <DIR>`：覆盖默认展示室，加载指定场景（须成对传入）。
- `--hidden --frames <N>`：隐藏窗口运行固定帧数后退出（隐藏模式须配 `--frames`）。
- `--screenshot <PNG>` / `--gbuffer-probes <JSON>`：在末帧保存截图或探针（须配 `--frames`）。
- `--output <DIR>`：指定诊断日志输出目录。
- `--benchmark <SPEC_JSON>`：按 JSON 规格运行无 UI/无读回性能基准并导出 `frames.csv` 与 `summary.json`（不能与其他参数混用）。

历史 P1–P5 回归脚本（清屏、旧三角形、单功能测试开关）已独立拆到 `TestSupport / ar_sample_harness`（[sample_harness.cpp](../../tests/triangle/sample_harness.cpp)），不进入产品主程序。

## 独立便携运行包（P7）

优化版构建完成后，可通过 CMake 安装规则导出脱离源码树与构建树的绿色便携目录：

```powershell
cmake --install build/RelWithDebInfo --config RelWithDebInfo --prefix build/package/AR-Engine
```

安装目录包含 `ar_engine.exe`、`shaders/`、`content/showroom/`、`presets/`、`benchmark/` 与 `README.txt`，可整体复制到任意路径（含中文/空格或只读程序目录）直接双击运行；默认输出优先写入包内 `output/`，若安装目录只读或受系统策略限制则自动回退 `%LOCALAPPDATA%\AR Engine` / `%TEMP%\AR Engine`（可通过环境变量 `AR_ENGINE_OUTPUT_DIR` 或 `--output` 显式指定）。

## 单独调试测试 EXE

在 `Tests` 下选择 `ar_core_tests` / `ar_rhi_tests` / `ar_runtime_tests` / `ar_platform_tests` / `ar_render_tests` / `ar_assets_tests` / `ar_app_tests`，设为启动项目即可运行。只跑某个 Catch2 用例时，命令参数填标签如 `"[app-paths-and-showroom-cli]"`。各测试目标的 `AR_TEST_OUTPUT_ROOT` 已由 CMake 自动写入 `VS_DEBUGGER_ENVIRONMENT`。

## 增量构建与恢复

只改已有 C++ 或 GLSL 时在 VS 直接生成 / 按 F5 走增量编译。重新生成解决方案或清理重编时在仓库根执行：

```powershell
python scripts/dev.py fresh -c all
```

只增量更新有变化的 Shader（保留各配置的缓存）。分级测试见[统一命令](../../README.zh-CN.md#运行测试与质量检查)。

```powershell
python scripts/dev.py shaders -c all
```

不带 `-c all` 时默认仅处理 Debug；只处理优化版用 `-c release`。

## 候选重构：一个引擎库与一个桌面应用

2026-12-05 架构建议，以 e5b53e6 核对。现有启动和打包流程见上文。此选项涉及 P0 的静态模块产物约定，采纳后应由新变更记录替代范围，保留历史验收事实。

### 选择与成本

本地 Flower 源树将 editor 和 engine 源文件直接编入 dark EXE，第三方库仍单独链接。Chord 将引擎编为 chord，flower 应用和 unit_test 各自链接 Chord::Chord。AR 有七个引擎 STATIC 目标、一个默认桌面入口，以及独立 Shader 工具、测试程序和测试 DLL。推荐采用 Chord 式结构：ar_engine_lib（STATIC）供 ar_engine.exe 和测试复用；七个逻辑模块继续按目录、命名空间与包含方向维护。产品运行已经只有一个默认 EXE，本次收益在构建图、IDE 导航与新增模块的维护成本。静态归档合并本身没有可预计的帧率增益；失去部分 target 级依赖隔离，需验证重新链接的开发成本。

### 落地边界

1. 根定义 ar_engine_lib；各模块 CMake 文件通过 target_sources 继续显式维护自己的源清单。应用与编辑器 UI 源留在 ar_engine 中；构建与测试共用的 UI 实现沿既有测试接线。VS 用 source_group 按模块浏览。避免把整个源码树 glob 进产品，或为每个目录再生成 OBJECT 工程。
2. 七个 include 根继续支持既有包含路径。仅传播消费者实际需要的头和编译选项；私有 src 路径按源或目录限制，核对同名头解析。特别保留 RHI 的 Vulkan 配置、core 的测试宏、GLM/Tracy 的一致配置、BuildInfo 生成一次，以及应用独占的 ImGui 依赖。逐项盘点宏的适用翻译单元，避免将原模块私有宏提升为全库默认。公开头探针保留；合并后检查依赖方向与私有头引用，因为链接器已无法发现目录间的倒置。
3. 将应用、测试和 harness 链到新库；保留 CTest 用例名、测试夹具 DLL 和构建期工具。Shader 反射工具当前链接 ar_core，其 main.cpp 对 core 的实际使用是头内实现的 Hash.h。优先显式给工具提供这个头的包含路径，沿用同一哈希实现，不让构建 Shader 的工具依赖整个渲染器。Shader/content 的生成、部署、安装仍挂到需要的目标。
4. 先把 Shader 工具独立并验证产物，再在一个可回退的构建切片内切换所有七个模块及消费者。核对产物名、生成表达式、target-file 路径、构建身份输入和测试注册。目录重命名、编辑器升格、Pass 重写另行实施，便于定位回归。

### 验收

Debug、RelWithDebInfo 各干净配置、编译并跑既有门禁；检查编译参数和测试宏覆盖，公开头探针仍独立编译。验证 Shader 元数据语义、改 Shader 后的依赖重建，以及无改动时的增量行为。各配置从 VS F5 进入展示室并能断到 RHI，再用安装目录启动检查 Shader 与资源部署。产品引擎产物只解析到一个自有静态库；第三方库、测试夹具和工具按职责继续存在。记录一次仅改 render 私有 cpp 后的实际编译单元和重链接目标，与迁移前比较。某一目录后续有独立交付或被外部应用单独消费的真实需求时，再评估拆库。

参考 [Flower 构建入口](<F:/cpp project/flower/CMakeLists.txt>)、[Chord 构建入口](<F:/cpp project/chord/CMakeLists.txt>)、[当前应用](../../editor/CMakeLists.txt)、[测试消费者](../../tests/CMakeLists.txt) 与 [Shader 反射工具](../../tools/shader_reflect/CMakeLists.txt)。
