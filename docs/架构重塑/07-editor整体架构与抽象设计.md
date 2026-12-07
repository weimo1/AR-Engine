# 07 — `editor` 整体架构与分层抽象设计

版本：v1.0（遵循 [00-引擎抽象与封装规范](00-引擎抽象与封装规范.md)） · 更新：2026-12-06 · 关联基线：[06-runtime与editor](06-runtime与editor.md) · [编辑器开发方案](../第二阶段/编辑器开发方案.md) · [项目总任务](../../TASK.md)

本文基于当前已落地的 `editor/` 实盘源码（`93a2d7d` 基线）梳理编辑器整体架构与核心抽象层，参考 **Flower / Chord / Unity Editor** 的工作台与事务实践，解决随着功能扩展出现的胶水代码膨胀与职责聚集问题，同时完整保留 AR Engine 既有工程边界。文中新增接口与拆分层级为候选设计，具体实施进度由 [TASK.md](../../TASK.md) 统一管理。

---

## 1. 现状审计与重构动机

当前 `editor/` 已打通大视口停靠工作台、场景树编辑、属性驱动材质面板、3D Gizmo、射线拾取、统一撤销保存、资产浏览器与异步缩略图等主链路，但代码组织仍沿用早期“单壳 + 主函数转发”的形态，已显露四类结构性痛点：

| 现存痛点 | 实测代码位置 | 演进阻力 |
| --- | --- | --- |
| **`EditorShell` 职责过载** | [EditorShell.cpp](../../editor/EditorShell.cpp)（2,617 行） | ImGui 上下文、字体/主题、Dockspace、6 个业务面板绘制、Gizmo 交互、快捷键与 30+ 撤销转发方法全堆在单个 `EditorShell::Impl` 中 |
| **`main.cpp` 充当巨型业务路由器** | [main.cpp](../../editor/main.cpp)（1,151 行，单个 `wmain` 近千行） | CLI 启动、25+ 个 `if (actions.requested...)` 分支、四套 Undo/Redo 分发、导入/相机/缩略图调度全写死在入口函数中 |
| **命令与帧动作胶水爆炸** | [EditorShell.h](../../editor/EditorShell.h)（`EditorFrameActions` 40+ 字段）与 基线旧 `EditorCommandHistory.cpp`（现已清退）（1,001 行） | Material / Transform / Visibility / SceneOp 四类操作维护四套平行 `beginXxxUndo / notifyXxxResult` 状态机；每新增一种可撤销操作需同时改动 4 个文件 |
| **选区与属性系统尚未泛化** | [EditorTypes.h](../../editor/EditorTypes.h)（仅支持单节点 `objectId`）与 [MaterialProperties.h](../../editor/MaterialProperties.h)（仅覆盖材质字段） | 选中资产无法路由至 Inspector 展示详情；Transform / Light / PostProcess 与材质无法复用同一套预览/提交控件框架 |

**必须保留的既有工程优势**（重构不得破坏）：

1. **`engine/` 零 ImGui 依赖**：无头测试、Benchmark 与独立播放器不链接 ImGui。
2. **`editor/` 零 Vulkan 与内部 RHI 对象泄漏**：UI 纹理继续通过逻辑代数句柄 `OverlayTextureId` 与纯值 `OverlayDrawList` 桥接。
3. **单向权威写入与稳定身份**：一切场景与资产修改经由 `runtime::RuntimeSession` 校验；命令与选区只存 `(sceneGeneration, objectId)` 或相对路径，绝不缓存裸指针或 ECS 实体句柄；写入失败不推进撤销游标。

---

## 2. 外部参考对标与取舍（Flower / Chord / Unity）

| 参考对象 | 采纳的核心设计 | 明确不照抄的部分 |
| --- | --- | --- |
| **Flower** | 薄工作台壳 + 独立 `Widget` 面板体系（Viewport / Outliner / Detail / Content / Console 独立拆文件并统一注册开关与停靠）；大视口默认布局；Gizmo 与点选互斥 | 不允许 UI 直接持有 `SceneNode*` 修改底层字段；不引入 RTTR 运行时反射 |
| **Chord** | `App / Hub` → `Dockspace` → `Widget` 分层；组件 Detail 注册表与自定义绘制回调；面板通过窄编辑上下文协作而非巨型结构体传话 | 不让 UI 绑定全局 `Application` 单例或直接接触 `VulkanContext` |
| **Unity Editor** | 统一 `Undo / Command` 事务管线（连续拖动预览合并 + 单步命令共用唯一历史栈）；多态 `Selection`（节点 / 资产）驱动 Inspector 路由；`PropertyDrawer` 属性描述驱动控件；编辑器 Service 与 UI 视图分离 | 不做脚本域重载、重型反射元数据生成、隐式全局事件总线，也不把编辑器状态反向塞入 `ar_scene` |

### 反过度设计红线

- **不引入 RTTR 或宏反射框架**：继续沿用 C++23 显式属性表，编译开销低且暴露边界可审阅。
- **不引入通用异步 Pub-Sub 事件总线**：主线程固定帧序下，显式 Service 调用 + 代际/版本号比对更易定位状态变化与时序问题。
- **不做动态插件 DLL 热加载架构**：当前单仓引擎无外部二进制插件生态需求，避免引入 ABI 维护成本。

---

## 3. 四层整体架构与模块边界

核心原则：**将 Dear ImGui 严格隔离在最薄的 UI 视图层（Layer 3），把状态机、命令栈、输入路由与资产事务全部留在纯 CPU 服务层（Layer 2），以统一命令队列替代 40+ 字段的 `EditorFrameActions` 胶水结构体。**

### 3.1 分层与依赖关系

```mermaid
flowchart TD
    subgraph L4["Layer 4：应用入口与运行壳"]
        MAIN["main.cpp\nCLI 解析与模式分流"]
        APP["EditorApp\n主循环协调与帧尾 Flush"]
        BENCH["BenchmarkRun / HeadlessRunner"]
    end

    subgraph L3["Layer 3：UI 工作台与面板层（唯一依赖 Dear ImGui）"]
        BRIDGE["ImGuiBridge\n上下文、字体、主题与 OverlayDrawList 转换"]
        WB["EditorWorkbench\nDockspace、菜单栏、快捷键与布局持久化"]
        DRAWER["PropertyDrawers\n通用控件与预览提交模板"]
        PANELS["panels/\nSceneView · Hierarchy · Inspector · RenderSettings · ContentBrowser · Console · RendererInfo"]
    end

    subgraph L2["Layer 2：Editor 核心服务层（纯 C++23，零 ImGui，可独立 CPU 单测）"]
        CTX["EditorContext（窄服务聚合上下文）"]
        CMD["CommandService & UndoStack\n统一 IEditorCommand + PreviewTransaction"]
        SEL["SelectionService\n多态选区与场景代际对齐"]
        VP["ViewportController\nInputRouter + FreeCamera + SceneGizmo + 拾取聚焦"]
        DOC["DocumentService\n场景路径、Dirty 守卫、保存打开与预设读写"]
        ASSET["AssetWorkflowService\n目录索引 + AssetImporter + ThumbnailManager"]
        DIAG["DiagnosticsViewService\nConsoleBuffer + CPU/GPU 帧采样环"]
    end

    subgraph L1["Layer 1：引擎运行时边界（既有，严格单向依赖）"]
        RT["ar::runtime::RuntimeSession\n唯一权威写入校验口 · 只读快照 · 逻辑 OverlayTextureId"]
    end

    MAIN --> APP
    MAIN --> BENCH
    APP --> BRIDGE
    APP --> WB
    APP --> CTX
    WB --> PANELS
    PANELS --> DRAWER
    PANELS --> CTX
    CTX --> CMD
    CTX --> SEL
    CTX --> VP
    CTX --> DOC
    CTX --> ASSET
    CTX --> DIAG
    CMD --> RT
    VP --> RT
    DOC --> RT
    ASSET --> RT
    DIAG --> RT
    BENCH --> RT
```

### 3.2 四层职责与依赖隔离

| 层级 | 允许依赖 | 严禁依赖 | 核心职责与测试属性 |
| --- | --- | --- | --- |
| **Layer 4：应用入口（`editor/app/`）** | `editor/core`、`editor/ui`、`ar_runtime` | 业务面板实现细节、直接操作 `ImGui` 控件 | 命令行解析、模式分流（编辑器 / Benchmark / 无头）、组装 `EditorApp` 主循环与帧尾统一提交 |
| **Layer 3：UI 工作台（`editor/ui/`）** | `editor/core`、`imgui`、`ar_runtime` 只读快照类型 | 直接修改 `RuntimeSession`、原生 `Vk*`、ECS 存储 | ImGui 上下文封装、Dockspace、菜单/快捷键、各独立面板绘制、通用属性控件渲染 |
| **Layer 2：核心服务（`editor/core/`）** | `ar_core`、`ar_platform`（输入值类型）、`ar_runtime` 公开契约 | **`imgui.h`（严格禁止）**、窗口渲染后端 | 选区、统一命令与撤销栈、输入仲裁与 Gizmo 数学、文档脏状态与保存守卫、导入与缩略图调度、诊断与性能历史环；**全部可独立运行无窗口 CPU 单元测试** |
| **Layer 1：引擎运行时（`ar_runtime`）** | `ar_core` / `platform` / `scene` / `assets` / `render` / `rhi` | 任何 `editor/` 头文件或 `imgui` | 唯一权威数据写入口与校验边界、只读快照提供者、离屏视口与逻辑纹理注册 |

> 清理目标：当前 [EditorShell.h](../../editor/EditorShell.h) 直接包含了 `rhi/FrameTimings.h`、`rhi/Overlay.h`、`rhi/PresentationSpec.h`；在重构推进中，将 `editor/` 所需的值契约逐步收口到 `runtime/` 或 `render/` 公开头，最终使 `editor/` 不再直接依赖 `rhi/` 头文件。

---

## 4. 五大核心抽象层设计

遵循 [00-引擎抽象与封装规范](00-引擎抽象与封装规范.md) 的多态约束：**仅对真实的开放扩展集（面板集合、编辑命令集合、自定义属性绘制器）使用轻量虚接口或类型化回调；固定内部服务（`SelectionService`、`ViewportController`、`DocumentService` 等）一律采用具体类型组合。**

### 4.1 抽象层 1：面板插拔层（`IEditorPanel` + `EditorWorkbench`）

将当前内联在 `EditorShell.cpp` 中的各个 `drawXxxPanel()` 拆为独立类并实现统一轻量接口（候选定义）：

```cpp
namespace ar::editor {

enum class DockSlot : std::uint8_t {
    CenterViewport,
    RightTop,
    RightBottom,
    RightSecondary,
    BottomLeft,
    BottomRight,
    Floating,
};

class IEditorPanel {
public:
    virtual ~IEditorPanel() = default;
    [[nodiscard]] virtual std::string_view id() const noexcept = 0;      // 偏好持久化与菜单键
    [[nodiscard]] virtual std::string_view title() const noexcept = 0;   // 面板标题
    [[nodiscard]] virtual DockSlot defaultDockSlot() const noexcept = 0;
    [[nodiscard]] virtual bool defaultVisible() const noexcept { return true; }
    virtual void onDraw(EditorContext& ctx, const EditorFrameSnapshots& snapshots) = 0;
};

} // namespace ar::editor
```

- **职责归属**：`EditorWorkbench` 持有 `std::vector<std::unique_ptr<IEditorPanel>>`，统一负责 Dockspace、默认 Flower 式大视口布局、`View` 菜单显隐勾选、`EditorPreferences` 读写、F11 纯视口显隐恢复以及“重置布局”。
- **扩展性**：新增面板（如未来的材质图谱、灯光清单、显存分析面板）只需新增一对 `.h/.cpp` 并在 `EditorApp` 注册，无需修改 `EditorWorkbench` 核心逻辑。

### 4.2 抽象层 2：统一命令、复合事务与预览合并层（`IEditorCommand` + `CommandService`）

用单一命令接口取代 基线旧 `EditorCommandHistory.h`（现已清退） 中 4 套平行的 `beginXxxUndo / beginXxxRedo / notifyXxxResult` 状态机（候选定义）：

```cpp
namespace ar::editor {

struct CommandEnv {
    runtime::RuntimeSession& session;
    SelectionService& selection;
    std::uint64_t activeSceneGeneration = 0u;
};

class IEditorCommand {
public:
    virtual ~IEditorCommand() = default;
    [[nodiscard]] virtual std::string_view label() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t sceneGeneration() const noexcept = 0;

    // 所有校验与写入通过 env.session 执行；失败返回 core::Error 且不改变历史游标。
    [[nodiscard]] virtual std::expected<void, core::Error> execute(CommandEnv& env) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> undo(CommandEnv& env) = 0;
};

} // namespace ar::editor
```

`CommandService` 提供三项统一能力：

1. **延迟队列与帧尾串行执行（Deferred Flush）**：
   - UI 面板在 `onDraw()` 期间调用 `ctx.commands.enqueue(std::move(cmd))`、`ctx.commands.requestUndo()` 或 `ctx.commands.requestRedo()`，**绝不在面板绘制中途直接修改权威场景**；
   - ImGui 结束本帧绘制后，由 `EditorApp` 在固定帧尾点调用 `commands.flush(env)` 串行执行，彻底避免“面板 A 删除节点导致同帧后续面板 B 访问失效快照”的问题。
2. **通用连续预览事务（`PreviewTransaction`）**：
   - 适用于滑块拖拽（材质/光照/曝光）与 3D Gizmo 拖拽：按下时记录 `(key, sceneGeneration, objectId, initialSnapshot)`；
   - 拖动期间每帧合并最新预览值并直接调用轻量预览写接口（不入历史栈）；
   - 松手且最终值相对初始值有实际变化时，构造 1 条 `IEditorCommand` 入栈并置 `dirty`；按下 `Esc` 时向 `RuntimeSession` 回写初始快照并废弃本次预览，不污染撤销栈。
3. **复合事务（`CompoundCommand`）**：
   - 批量操作（如未来多选统一平移或批量删除）可打包为单条 `CompoundCommand`；执行中途任一子项校验失败时，逆序回滚已执行子项并整体拒绝入栈。
4. **代际隔离与失败保旧**：
   - `sceneGeneration` 变化时自动取消活动预览并清空历史栈；
   - `execute()` / `undo()` 任一失败时，记录错误到 `DiagnosticsViewService` / 状态栏，绝不推进或回退历史游标。

### 4.3 抽象层 3：属性描述与控件分派层（`PropertySchema` + `PropertyDrawers`）

沿用 [MaterialProperties.h](../../editor/MaterialProperties.h) 已验证的 C++23 显式表思路，将其泛化为跨面板共享工具：

- **纯数据描述（位于 `editor/core/PropertySchema.h`，零 ImGui）**：
  - 定义属性稳定键、显示标签、控件类型（`FloatSlider / ColorRgba / ColorRgbHdr / BoolCheckbox / Vec2Drag / Vec3Drag / EnumCombo / AssetSlot`）、UI 交互范围（如粗糙度 `[0.04, 1.0]`）、域校验范围与步长；
  - 区分“UI 展示范围”与“底层域合法范围”，保留旧序列化键与版本兼容边界。
- **控件分派与自定义绘制（位于 `editor/ui/PropertyDrawers.h/.cpp`）**：
  - 通用绘制函数统一接管“编辑开始 → 拖动预览 → 松手提交 → Esc 取消”的交互协议；
  - 特殊属性（如含缩略图的纹理槽、方向光方位角/俯仰角、旋转四元数欧拉角编辑、共享材质影响实例数提示）注册专用绘制回调，仍通过同一 `CommandService` 写回。

### 4.4 抽象层 4：多态统一选区与窄上下文层（`SelectionService` + `EditorContext`）

- **`SelectionService`**：将选区从单一节点扩为类型安全的变体（候选定义）：

  ```cpp
  struct SceneNodeSelection {
      std::uint64_t sceneGeneration = 0u;
      std::uint64_t objectId = 0u;
      // 后续支持多选时自然扩展为 std::vector<std::uint64_t> 与 primaryId
  };

  struct AssetSelection {
      std::filesystem::path relativePath;
      AssetKind kind = AssetKind::Other;
  };

  using SelectionTarget = std::variant<std::monostate, SceneNodeSelection, AssetSelection>;
  ```

  - Hierarchy、SceneView 射线拾取与 ContentBrowser 写入同一 `SelectionService`；
  - 场景大纲更新时由 `reconcile(outline)` 自动剔除过期代际或已删除节点；
  - `InspectorPanel` 仅做轻量路由：命中 `SceneNodeSelection` → 绘制节点变换/可见性/材质；命中 `AssetSelection` → 绘制资产元信息与导入选项。

- **`EditorContext`**：聚合 Layer 2 六大 Service 的引用（`commands`、`selection`、`viewport`、`document`、`assets`、`diagnostics`）与状态栏反馈接口，作为面板绘制的唯一交互入口，彻底取代 40+ 字段的 `EditorFrameActions`。

### 4.5 抽象层 5：UI 渲染后端隔离层（`ImGuiBridge`）

将当前耦合在 [EditorShell.cpp](../../editor/EditorShell.cpp) 中的底层 ImGui 适配代码收拢到 `editor/ui/ImGuiBridge.h/.cpp`：

- 负责 `ImGuiContext` 创建/销毁、暗色主题、中文字体回退链与 `buildFontAtlas()`；
- 负责 `platform::WindowInput` → `ImGuiIO` 键鼠事件映射；
- 负责 `ImGui::Render()` → 纯值 `OverlayDrawList` 导出（继续遵守 C++ 严格别名规则，不跨独立结构体强转 `span`）。

---

## 5. 单帧执行时序、失败处理与线程契约

### 5.1 单帧执行时序

```mermaid
sequenceDiagram
    participant APP as EditorApp
    participant RT as RuntimeSession
    participant WB as EditorWorkbench / Panels
    participant CMD as CommandService
    participant VP as ViewportController
    participant DOC as DocumentService
    participant ASSET as AssetWorkflowService
    participant BR as ImGuiBridge

    APP->>RT: 1. pollFrameInput() 与采集只读 EditorFrameSnapshots
    APP->>DIAG: 1b. 合并新日志快照与已完成 CPU/GPU 帧统计
    APP->>BR: 2. beginFrame(windowInput, deltaSeconds)
    APP->>WB: 3. drawAll(EditorContext, EditorFrameSnapshots)
    Note over WB: 面板只读快照；交互仅向 Command / Viewport / Document 排入轻量请求
    APP->>BR: 4. endFrame() -> 导出 OverlayDrawList
    APP->>CMD: 5a. flush(session, selection) 串行执行命令与 Undo/Redo
    APP->>VP: 5b. step(session, input, decision) 更新相机、拾取与聚焦
    APP->>DOC: 5c. flush(session) 执行保存、预设与退出守卫
    APP->>RT: 6. presentFrame(screenshot, overlayDrawList)
    APP->>RT: 7. 帧后应用视口 resize（保持当帧 Overlay 引用代际一致）
    APP->>ASSET: 8. pumpThumbnails(registerTex, unregisterTex) 帧后发布/淘汰缩略图
```

### 5.2 关键边界与确定性关闭顺序

1. **视口 Resize 与缩略图卸载时机**：继续坚持在 `presentFrame()` **之后**执行 `configureViewport()` 与 `pumpThumbnails()`，保证当帧已录制的 `OverlayDrawList` 永远不会引用帧中刚被注销的 `OverlayTextureId`。
2. **保存前预览收口**：触发保存或退出确认前，先提交（或按用户选择取消）活动中的 `PreviewTransaction`，确保序列化的是已确认的权威状态；保存失败保留 `DocumentService::isDirty()` 脏标记与原文件。
3. **确定性逆序关闭**：
   1. 停止接收新编辑命令，取消未提交预览并落盘偏好/布局（`EditorPreferences`）；
   2. 调用 `AssetWorkflowService::shutdown()` 停止缩略图后台线程并注销全部已注册的 UI 缩略图纹理；
   3. 释放 `EditorWorkbench` 与 `ImGuiBridge`（销毁 `ImGuiContext`）；
   4. 恢复光标模式并调用 `RuntimeSession::close()`（按 `06` 分册既有逆序收敛后台任务、GPU 队列、Swapchain、Device、Window 与诊断）。

### 5.3 线程访问契约

| 组件 / 数据 | 写入线程 | 读取线程 | 同步与失效策略 |
| --- | --- | --- | --- |
| `EditorApp`、`EditorWorkbench`、全部 `panels/`、`ImGuiBridge` | 仅主线程 | 仅主线程 | 主线程独占，帧序严格确定 |
| `CommandService`、`SelectionService`、`ViewportController`、`DocumentService`、`DiagnosticsViewService` | 仅主线程 | 仅主线程 | 主线程独占；场景代际变化清选区/预览/历史栈 |
| `ThumbnailManager`（位于 `AssetWorkflowService` 内） | 后台单 worker 生成像素；主线程 `pump()` 发布与注销 GPU 纹理 | 主线程读取已就绪 `OverlayTextureId` | 既有互斥队列 + 内容指纹校验（T103 已验证）；旧代次/过期指纹结果丢弃并重排，关闭前先 `stopWorker` 汇合 |
| `AssetImporter`（位于 `AssetWorkflowService` 内） | 主线程同步事务（独立目录或两阶段临时暂存+回滚，T104 已验证） | 主线程 | 失败完整回滚，不留临时文件，完成后通知目录索引刷新 |

---

## 6. 目标目录组织

```text
editor/
├── CMakeLists.txt
├── main.cpp                          # 极薄入口：CLI 解析与模式分流
├── app/
│   ├── EditorApp.h/.cpp              # 主循环、组件组装与帧尾 flush
│   ├── AppPaths.h/.cpp               # 既有路径解析
│   └── BenchmarkRun.h/.cpp           # 既有离线/性能基准入口
├── core/                             # 【Layer 2：纯 C++23，零 ImGui，可独立单测】
│   ├── EditorContext.h               # EditorContext + EditorFrameSnapshots
│   ├── SelectionService.h/.cpp       # 多态选区与场景代际对齐
│   ├── CommandService.h/.cpp         # IEditorCommand + UndoStack + PreviewTransaction + 帧尾队列
│   ├── commands/
│   │   ├── MaterialCommands.h/.cpp   # 共享材质 / 实例覆盖编辑
│   │   ├── TransformCommands.h/.cpp  # Inspector 与 Gizmo 共用变换命令
│   │   └── SceneNodeCommands.h/.cpp  # 可见性 / 重命名 / 挂接 / 生成 / 复制 / 删除
│   ├── ViewportController.h/.cpp     # EditorInputRouter + FreeCamera + SceneGizmo + 拾取/聚焦
│   ├── DocumentService.h/.cpp        # 场景路径、Dirty 守卫、保存/打开、观测预设
│   ├── AssetWorkflowService.h/.cpp   # 目录索引 + AssetImporter + ThumbnailManager
│   ├── DiagnosticsViewService.h/.cpp # ConsoleBuffer + CPU/GPU 帧采样环
│   ├── PropertySchema.h              # 通用属性描述表（由 MaterialProperties.h 演进）
│   └── EditorPreferences.h/.cpp      # 既有偏好与布局版本持久化
└── ui/                               # 【Layer 3：唯一包含 imgui.h 的目录】
    ├── ImGuiBridge.h/.cpp            # ImGuiContext、字体、主题、输入映射、OverlayDrawList 导出
    ├── EditorWorkbench.h/.cpp        # Dockspace、主菜单、快捷键、退出弹窗、IEditorPanel 注册表
    ├── PropertyDrawers.h/.cpp        # 通用属性控件绘制器与自定义回调分派
    └── panels/
        ├── IEditorPanel.h
        ├── SceneViewPanel.h/.cpp     # 3D 视口、工具条、Gizmo 绘制、紧凑 Profiler 摘要
        ├── HierarchyPanel.h/.cpp     # 场景树缓存、搜索、拖拽挂接、右键操作
        ├── InspectorPanel.h/.cpp     # 选区路由 + Node / Material / Asset 详情绘制
        ├── RenderSettingsPanel.h/.cpp# 曝光、后处理、方向光、天空盒、调试视图
        ├── ContentBrowserPanel.h/.cpp# 资产浏览、缩略图网格、拖拽实例化与导入入口
        ├── ConsolePanel.h/.cpp       # 日志过滤与失败对象/资产定位
        └── RendererInfoPanel.h/.cpp  # 详细 CPU/GPU Pass 计时表与历史曲线
```

---

## 7. 渐进重构切片与验收口径

为避免打断 [TASK.md](../../TASK.md) 当前的 T106 收口及后续展示场景 / E1b / E1c / E4b 渲染主线，重构按 **4 个独立可回归的小切片**推进；每完成一个切片，既有全部编辑器与构建回归用例必须保持全绿：

| 切片 | 核心改动 | 重点清理项 | 核心验收标准 |
| --- | --- | --- | --- |
| **E-Arch-1：拆面板与 `ImGuiBridge`** | 落地 `ImGuiBridge`、`IEditorPanel`、`EditorWorkbench`，将 6 个面板从 `EditorShell.cpp` 迁至 `editor/ui/panels/` | 拆解 2,617 行单体 `EditorShell.cpp`；暂保留外部契约稳定，确保零行为变化 | 大视口布局、F11 往返、面板显隐持久化、重置布局、所有既有编辑器自动测试零回归 |
| **E-Arch-2：统一命令与预览事务层** | 落地 `IEditorCommand`、`PreviewTransaction` 与 `CommandService`（含帧尾 `flush`），合并 Material / Transform / Visibility / SceneOp 四条撤销链路 | 清退 `EditorCommandHistory` 四套平行 Undo/Redo 接口、`EditorShell` 30+ 转发方法与 `main.cpp` 中命令分发分支 | 滑块/Gizmo 拖动合并单次撤销、Esc 取消预览不入栈、写入失败不推进游标、切场景自动清栈与保存重开一致；新增 1 个命令类型无需修改 `main.cpp` 与 `EditorWorkbench` |
| **E-Arch-3：抽 `EditorApp` 与纯 CPU Services** | 落地 `EditorApp`、`EditorContext`、`ViewportController`、`DocumentService`、`AssetWorkflowService`、`DiagnosticsViewService` | 消解 `EditorFrameActions` 巨型结构体，将 `main.cpp` 收敛为纯 CLI 分流入口 | `editor/core/` 源码树零 `imgui.h` 依赖；命令、选区、输入路由、文档脏守卫与缩略图调度均具备无窗口纯 CPU 单元测试；关闭顺序零残留 |
| **E-Arch-4：按需扩展属性与多态选区** | 随 E1b/E1c/E4 需求将 `PropertySchema/Drawers` 复用到光照、后处理与可编程材质；`SelectionService` 扩展支持资产选中；清理 `editor/` 直接包含 `rhi/` 头文件 | 清理 `EditorShell.h` 残留 `rhi/*.h` 引用与重复手写 ImGui 控件代码 | 选中资产与选中节点可在同一 Inspector 正确切换展示；光照/后处理控件共享统一范围校验与撤销语义；`editor/` 与 `engine/` 依赖边界单向洁净 |

### 验收口径

- **硬性验收标准**：依赖方向严格单向（`engine/` 零 ImGui、`editor/core/` 零 ImGui）；状态所有权唯一（无双份状态镜像与跨文件传 `Impl`）；绘制期排队列、帧尾串行 `flush` 不破坏同帧快照；所有既有场景编辑、Undo/Redo、导入事务、异步缩略图、保存重开、Benchmark 与关闭回归全绿。
- **非硬性参考**：单文件代码行数目标（如收薄后的 `main.cpp`、`EditorWorkbench.cpp` 与各面板体量）仅用于提醒职责过载，不作为唯一验收门槛。


## 2026-12-06 产品链路复核与落地状态

本节核对当前工作区（含未提交的面板/命令重构），不是新的路线。执行顺序仍见 [开发路线](../开发路线.md)，问题和结果只追踪于 [TASK](../../TASK.md)。Gizmo 已由用户人工确认正常。

| 切片 | 当前事实 | 尚缺的出口 |
| --- | --- | --- |
| E-Arch-1 | ImGuiBridge、Workbench 与各面板已拆出；engine/core 服务未引入 ImGui | 阶段统一评审与发布范围固定，不能将工作区实现直接视为已提交 |
| E-Arch-2 | CommandService 与新命令驱动材质/变换等预览；节点结构操作仍经 main 写入后 recordExecuted，旧历史类与旧测试仍编译 | 失败提交/取消、材质继承、换父事务与文档 Dirty 修复；将旧测试逐项迁至产品链路后再删旧历史 |
| E-Arch-3 | 主循环、导入/相机/保存/关闭编排仍主要在 main，文档状态混在命令栈中 | 先提取确有职责的文档关闭裁决与应用组合；资产扫描/导入仍同步，先测卡顿再确定服务和后台边界 |
| E-Arch-4 | 材质有固定属性表，Inspector 仍只消费节点/材质，Content Browser 自有资产选区 | 按新增真实组件复用控件和撤销语义；资产与节点选中统一，设置的持久化范围明确 |

### 本轮确认的契约缺口

1. [窗口关闭](../../editor/main.cpp:469) 直接跳出循环，未接菜单的未保存提示。
2. [材质 Undo](../../editor/core/commands/MaterialCommands.cpp:47) 只恢复数值、未恢复首次覆盖前的共享身份；[取消预览](../../editor/ui/panels/InspectorPanel.cpp:308) 同样需要完整语义快照。
3. [预览提交/取消](../../editor/core/CommandService.cpp:199) 缺少失败后的恢复状态，保存调用方也忽略 flush 错误。
4. [栈外 Dirty](../../editor/core/CommandService.h:218) 会被 savedCursor 的后续重算覆盖，不能代表尚未保存的灯光修改。
5. [重挂命令](../../editor/core/commands/SceneNodeCommands.cpp:95) 的两个可失败调用不是整体事务；复合命令的回滚失败也不能笼统宣称 atomic。

上述属于源码可推导的问题，本轮没有新故障注入复现；现有 Debug 编辑器 6/6 回归仍通过。验证时必须增加能区分旧/新行为的序列，不能只检查绘制成功或游标不动。

### 功能完成度边界

已有浏览/导入、编辑与撤销、Gizmo、基本场景保存和菜单退出守卫。新建/打开/另存场景的完整文档流程、资产 Inspector、实例覆盖恢复入口、设置统一撤销/持久化尚未形成完整产品闭环。多选、吸附、世界/局部切换、轮廓与重导入属于后续工具能力，按展示需求排期；动画、脚本、物理和完整材质图不列入当前必做。

不要为消除纯值 `rhi/` include 再造一套同字段 DTO；当前先保证权威写入、资源寿命和文档状态，契约归属随真实消费者收窄。Gizmo 的 ImGuizmo 入口留在 UI 适配层，纯矩阵转换可被 CPU 测试，二者无需强行装进同一个零 ImGui 服务。


### 上述五项缺口的实现收口（2026-12-06）

已实现，最终双配置证据见 TASK；独立评审不在本轮自行补签。

- OS 关闭先清除原生关闭标志，经 EditorShell 与菜单相同的 Dirty/预览守卫显示保存提示；F11 返回工作台同时同步输出模式。保存检查当帧命令错误与最终 flush，失败不退出、不清 Dirty。
- PreviewTransaction 分别记录待应用与已应用状态。应用失败不入历史、不清恢复信息；取消失败保留恢复回调并阻止后续修改，允许重试。活动预览中的已写入数据也属于 Dirty。
- 栈外持久化编辑的 Dirty 与 savedCursor 分开，Undo/Redo 不得清除栈外变更，只有成功保存或文档代次切换清除。
- 材质命令与 `makeMaterialPreview` 记录初始共享/实例覆盖身份；首次覆盖的 Esc/Undo 走 RestoreShared。Inspector 提供可撤销的恢复共享入口。
- 重挂命令传递父 ID 和局部 TRS 到同一次 Runtime 场景事务，不再先重挂再独立写变换。回归校验一次发布及失败保留父关系、变换、input 和修订。

这次修复不等于 E-Arch-3/4 已完成。应用组合、文档新建/打开/另存、统一选区与属性复用仍按实际需求推进；复合命令在回滚本身失败时的更完整恢复协议也需在批量编辑消费者接入前验证。


### 当前产品接线收口（2026-12-07）

附件所述类型耦合、场景直接写入和旧历史消费者本轮统一迁移，不按旧行数推定进度。最终验证记录以 TASK T107 为准，独立评审另计。

- `editor/core/EditorFrameTypes.h` 持有帧输入、意图与字体结果；面板接口、ImGuiBridge 不包含 EditorShell。`runtime/FrameTypes.h` 独立提供窗口帧输入，避免为一个值类型包含整个公开门面。
- `main.cpp` 负责 CLI 和 Benchmark 分流；`app/EditorApp` 编排启动、采样/绘制、动作、提交与导出；`EditorWorkspace` 持有 Shell、相机并承担字体/视口初始化、呈现后的缩略图和视口维护、关闭。`EditorActions` 同步消费本帧意图，不保存 Runtime 或面板裸指针。
- 创建、复制、删除、重命名、重挂均先成为拥有式命令，在面板绘制结束后统一 flush。创建/复制的撤销快照在 Runtime 发布前构造，失败不发布；删除在移除前要求完整恢复快照；重挂仍通过单次权威事务。撤销/重做使用同一历史，子树恢复后的材质身份重新解析。
- `DocumentService` 持有活动文档路径，统一保存前 flush、失败阻止保存及成功清 Dirty；Dirty 的唯一事实仍由 CommandService 管理。新建、另存和跨文档切换没有因此自动成为已交付功能。
- 旧 EditorCommandHistory 及 CMake 源登记已移除，相关场景测试改为调用真正 CommandService 和 StaticSceneSession；不保留测试专用的旧历史实现。
- `runtime/PresentationTypes.h` 是 Runtime 客户端使用现有呈现纯值类型的公开入口，使用精确别名，底层定义和 ABI 仍共享。editor 不直接 include rhi，不意味着 rhi 类型变化后 editor 无需重编，也不意味着新增一层资源管理或 HAL。

```mermaid
flowchart LR
    CLI[main: CLI/Benchmark] --> APP[EditorApp]
    APP --> WS[EditorWorkspace: Shell/Camera]
    APP --> ACTIONS[EditorActions]
    WS --> UI[Workbench / Panels / ImGuiBridge]
    UI --> VALUES[EditorFrameTypes: snapshots/intents]
    ACTIONS --> CMD[CommandService]
    ACTIONS --> DOC[DocumentService]
    CMD --> RT[RuntimeSession: authority]
    DOC --> CMD
    DOC --> RT
```

非撤销操作（视图、聚焦、导入、预设）保留明确的帧意图，不强制包装为历史命令。统一资产/节点选区、可复用属性绘制器和更多编辑器功能仍随真实消费者推进；不为达到候选类名数量额外建立 Manager。


预览切换补充：不同控件产生新 key 时，旧事务仍持有初始状态及恢复回调；flush 按顺序完成旧事务，再应用新事务。取消 B 不能让已应用的 A 脱离历史，也不能清除 A 的 Dirty；旧事务失败时后续事务留在队列内等待，不覆盖失败恢复信息。相同 key 的连续更新只替换目标值，不替换起点。


### 统一评审关闭顺序修复（2026-12-07）

DSH 对显式逆序关闭的 BLOCK 成立，修复后 `EditorWorkspace::close` 依次取消已应用预览并丢弃待执行命令/Undo/Redo、保存偏好与布局、停止并注销缩略图、`shell.reset()` 销毁 Workbench/ImGuiContext、释放相机状态、恢复光标。只有完成这些步骤后，EditorApp 才调用 RuntimeSession::close；正常/错误退出均有 Shell 已释放断言。关闭不保存场景；若预览回滚失败则记录诊断并继续用户已确认的退出，不执行剩余队列或将未确认编辑写入场景文件。

关闭回归复用真实 Set/Heap 工作台：断言 Workspace Shell 和 ImGuiContext 已释放，而 Runtime 的窗口输入仍可查询，然后才关闭 Runtime；重复 close 安全。空预览 builder 被拒绝时保留恢复回调与 Dirty、阻止保存。

选区观察已通过真实 Shell→CommandService→StaticSceneSession 删除/撤销用例核实：`CommandEnv::selection` 是引用，原实现已同步修改 Shell 选区，不需要再写回一份镜像。
