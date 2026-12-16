# 06 — `ar_runtime`（三大协调器）与独立 `editor`（工作台、命令与交互架构）

版本：v1.0（严格遵循 [00-引擎抽象与封装规范](00-引擎抽象与封装规范.md)） · 更新：2026-11-28 · 上位总纲：[全引擎架构重塑总方案](../archive/2026-12-05/路线规划/全引擎架构重塑总方案.md) · 依赖基础：[01-core](01-core与内存并发.md)、[02-rhi](02-rhi六层架构.md)、[04-render](04-render与RenderGraph.md)、[05-scene与assets](05-scene与assets.md)

本文是全引擎架构重塑的第 6 份（收官）分模块详细设计，覆盖跨模块组合层 [engine/runtime](../../engine/runtime/CMakeLists.txt)、窗口输入边界 [engine/platform](../../engine/platform/CMakeLists.txt) 与升格后的独立顶层编辑器模块 `editor/`。核心目标是：**拆解 1,440 行的 `RuntimeSession` 上帝类为薄门面 + 三大内聚协调器，建立单向命令流、基于稳定 ID 的 Undo/Redo 体系、无 ImGui 泄漏的 `OverlayPass` 桥接，以及完全确定性的帧边界发布与关闭收敛协议。**

---

## 1. 现状审计与重构目标

| 现存痛点 | 实测代码位置 | 重构目标 |
| --- | --- | --- |
| **`RuntimeSession` 退化为上帝类** | [RuntimeSession.h](../../engine/runtime/include/runtime/RuntimeSession.h) 平铺 40+ 业务方法；`RuntimeSession.cpp` 达 ~1,440 行，把场景编辑、环境异步加载、输入分流、视口管理、帧提交与 UI 桥接全揉在一起 | 收缩 `RuntimeSession` 为极薄生命周期组合根，按状态归属拆分为三个独立协调器：**`SceneCoordinator`、`AssetCoordinator`、`FrameCoordinator`** |
| **编辑器寄居示例目录且缺命令栈** | `editor/` 混编在演示程序内；UI 直接调用零散 setter，尚未定型可撤销/可合并的编辑命令协议与 E3 拾取/E4 资产浏览器落点 | 升格为独立顶层 `editor/` 模块；建立基于稳定 `scene::NodeId` 的显式命令流、`UndoStack`（支持拖拽合并与事务分组）与只读版本快照订阅 |
| **跨模块边界残留旧 RHI 依赖** | `RuntimeSession.h` 直接包含 `rhi/Overlay.h`、`rhi/PresentationSpec.h`、`rhi/FrameTimings.h` 与旧 `rhi/RhiSession.h` | 清理一切旧 RHI 业务头依赖；UI 绘制值结构与多视图配置全部归口 `render`，`runtime` 只通过 `render` + `rhi::Device` 洁净接口编排 |

### 依赖边界与隔离契约（遵守 `00` 规范）

- **`ar_platform`**：维持极薄定位，只管 OS 窗口、单泵 `pollEvents()` 产出本帧唯一不可变 `FrameInputSnapshot`、像素/逻辑尺寸、光标模式与不透明 `NativeWindowHandle`（绝不泄漏 `GLFWwindow*` / Win32 头到下游，绝不理解相机或场景）。
- **`ar_runtime`**：组合 `core`、`platform`、`scene`、`assets`、`render`、`rhi`，**严禁包含任何 ImGui / ImGuizmo / 面板布局逻辑**，保证无头测试（headless）与独立播放器可零 UI 依赖复用同一套 `ar_runtime`。
- **`editor/`**：顶层应用模块，**独自封装 ImGui / ImGuizmo 上下文与全部工作台面板**；禁止绕过 `runtime` 直接访问 `entt::registry` 或底层 `rhi` 句柄。

---

## 2. 目录结构与职责拆分（按状态归属分治）

```text
engine/runtime/
├── include/runtime/
│   ├── RuntimeConfig.h             # 启动配置（窗口、设备模式 1.3 Set / 1.4 Heap、资产根、诊断配额）
│   ├── SessionSnapshots.h          # 只读值快照（SceneOutline、NodeSnapshot、MaterialSnapshot、EnvStatus、FrameStats）
│   ├── EditCommands.h              # 显式可校验编辑请求（Transform / Reparent / Material / Texture / Visibility / CRUD）
│   ├── Coordinators.h              # SceneCoordinator / AssetCoordinator / FrameCoordinator 对外精简接口
│   └── RuntimeSession.h            # 薄组合根（<250 行）：start / close / report 与子协调器访问器
└── src/
    ├── SceneCoordinator.h/.cpp     # 独占 scene::Scene 写入口、校验、NodeId<->RenderInstance 映射与 Extract
    ├── AssetCoordinator.h/.cpp     # 衔接 assets::AssetManager <-> rhi::AsyncUploader <-> render 资源发布与保旧
    ├── FrameCoordinator.h/.cpp     # 编排单帧 7 步主循环、离屏视口事务缩放、Swapchain 呈现与确定性关闭
    ├── CapabilityJson.h/.cpp       # P0/运行时能力报告 JSON 编码（保留兼容）
    ├── ObservationSettings.cpp     # 观测/机位/曝光预设读写（保留兼容）
    └── RuntimeSession.cpp          # 组合根：有序启动、失败回滚与逆序关闭

editor/                             # 【Phase 6 迁离 editor/ 升格顶层】
├── CMakeLists.txt
├── app/
│   ├── EditorApp.h/.cpp            # 应用主循环、ImGui 后端适配与 ImDrawData -> render::OverlayDrawList 翻译
│   └── EditorPreferences.h/.cpp    # 面板停靠布局、主题与最近打开场景持久化
├── commands/
│   ├── UndoCommand.h               # 轻量 IUndoCommand 接口（只存稳定 NodeId / AssetId 与前后值快照）
│   └── UndoStack.h/.cpp            # 命令栈、连续拖拽合并（mergeWith）与 ScopedUndoTransaction 事务分组
├── state/
│   ├── EditorSelection.h/.cpp      # 仅维护稳定 scene::NodeId 选中集合与焦点版本
│   └── ViewportController.h/.cpp   # 视口防抖缩放、输入捕获分流、FreeCamera、ImGuizmo 与拾取调度
└── panels/                         # 一面板一文件，只读快照 + 发显式命令
    ├── ViewportPanel.h/.cpp        # 离屏视口显示（OverlayTextureId）、Gizmo 叠层与像素/射线拾取
    ├── SceneHierarchyPanel.h/.cpp  # 场景大纲（仅在 sceneVersion 变化时刷新）、拖拽 Reparent、显隐开关
    ├── InspectorPanel.h/.cpp       # 节点变换/材质因子/贴图槽替换/灯光属性编辑
    ├── ContentBrowserPanel.h/.cpp  # [E4] 显式资产根目录浏览、缩略图预览（复用 render::ViewDesc）与拖拽导入
    ├── EnvironmentPanel.h/.cpp     # HDR 环境异步切换、曝光 EV、天空盒与阴影参数
    ├── ConsolePanel.h/.cpp         # 对接 core::DiagnosticSession 有界内存环（过滤/清空/复制）
    └── ProfilerPanel.h/.cpp        # 展示动态 GpuFrameTimings（任意 Pass 列表）、RenderGraph 拓扑与 MemoryTag 统计
```

---

## 3. `ar_runtime` 三大协调器深度设计

### 3.1 `SceneCoordinator`：权威写入与 Extract 桥梁

- **唯一写入口**：持有 `scene::Scene` 与 `uint64_t sceneGeneration`。所有场景变更（来自编辑器、命令回放或测试）必须经 `SceneCoordinator::apply(EditCommand)`，先做有限性、防环、合法引用校验；失败返回 `core::Error` 且权威场景纹丝不动。
- **按需增量快照**：维护带 `sceneVersion` 缓存的只读 `SceneOutline`（结构未变时零重建，彻底消除每帧遍历全树开销）。
- **Extract 产出 `render::SceneDelta`**：每帧固定边界调用 `scene.flushDirtyTransformsAndTakeChanges()`，结合 `NodeId <-> render::RenderInstanceHandle` 映射表与已发布资产句柄，产出最小 `SceneDelta` 交付 `render::RenderWorld`。
- **两阶段事务式场景切换/打开协议（严格遵守 P3b 失败保旧契约）**：
  - **阶段 1（准备候选，零破坏当前状态）**：解析候选场景文件、经 `AssetCoordinator` 校验并准备首帧必需资产与候选 GPU 资源——**此阶段严禁递增当前 `sceneGeneration`、严禁取消当前场景活跃状态、严禁清空当前 `RenderWorld`、`EditorSelection` 或 `UndoStack`**！若文件损坏、校验失败或候选上传失败，直接丢弃候选并返回 `core::Error`，**旧场景、画面、选中项与撤销栈 100% 完好保留**。
  - **阶段 2（帧边界原子提交）**：仅当候选场景与首帧 GPU 资源全部就绪后，在同一帧边界原子执行：`sceneGeneration++` → 切换活跃 `Scene` 与 `RenderWorld` 镜像 → 通知 `EditorSelection`/`UndoStack` 随新 `sceneGeneration` 重置 → 取消旧场景未完成请求并将旧场景 GPU 对象统一移交 `rhi::RetireQueue`。

### 3.2 `AssetCoordinator`：资产发布与“替换材质纹理”全链路闭环（含权威持久化与撤销）

直接承接总纲 [跨模块发布边界](../archive/2026-12-05/路线规划/全引擎架构重塑总方案.md#跨模块发布边界)，明确**编辑范围（`SharedMaterial` vs `InstanceOverride`）、权威持久化提交点与 `UndoStack` 入栈时机**：

```mermaid
sequenceDiagram
    participant ED as editor (Inspector / UndoStack)
    participant SC as runtime::SceneCoordinator
    participant AC as runtime::AssetCoordinator
    participant AM as assets::AssetManager
    participant RW as render::MaterialPool
    participant RHI as rhi (Uploader / Binding / RetireQueue)

    ED->>AC: replaceMaterialTexture(targetScope[Shared|InstanceOverride], nodeId, slot, newAssetRef)
    Note over AC: 为该材质槽分配单调 slotEditSeq++，记入待提交编辑表（此时尚未改写权威场景，也不入 UndoStack）
    AC->>AM: requestTexture(newAssetRef, sceneGen, slotEditSeq) -> reqHandle
    Note over AM: 后台 Bg Lane 解码并做尺寸/格式/色空间校验
    AM-->>AC: 帧边界 pumpPublished(sceneGen) -> 核验 sceneGen 与 slotEditSeq

    alt 解码成功且仍为该槽最新编辑
        AC->>RHI: AsyncUploader 提交新纹理像素 DMA 上传 -> SyncPoint(Transfer, T)
        Note over AC: 上传进行中画面继续显示旧纹理；若此时用户取消/撤销编辑，标记本次 slotEditSeq 失效（上传照常安全收尾并退役）
        AC->>RHI: 后续帧边界检测 SyncPoint(Transfer, T) 完成且 slotEditSeq 仍最新
        AC->>RW: 准备候选 ImageView + BindlessHandle 与材质分帧槽候选版本
        alt 候选就绪
            AC->>SC: 帧边界原子提交新 AssetRef 到权威材质/实例覆盖（保证保存重开持久化新引用！）
            AC->>RW: 原子切换活跃材质分帧槽版本；旧纹理与旧 BindlessHandle 入 RetireQueue
            AC-->>ED: 返回 MaterialTextureCommitted(oldRef, newRef, targetScope) -> 此时记入 1 条 UndoCommand！
        else GPU 创建或上传失败
            AC-->>ED: 返回 core::Error；权威状态与画面完整保留上一版，不入 UndoStack
        end
    else 解码失败 或 已被取消/更新的 slotEditSeq 覆盖
        AC-->>ED: 失败则上报 Error；过期/撤销则安全退役临时资源并静默跳过，画面保持旧版/最新版
    end
```

- **单点收口**：环境贴图（HDR → IBL 烘焙）、网格导入、材质纹理热替换全部共用这一套“**准备候选（CPU + GPU）→ 帧边界核验 `sceneGen` + `slotEditSeq` → 同步提交权威持久化引用与 `render` 句柄 → 旧资源入 `RetireQueue` → 通知记入撤销**”协议；未发布前撤销仅取消本次待提交编辑，已发出的上传任务照常安全完成后退役，迟到完成绝不把已撤销的新图发布回来。

### 3.3 `FrameCoordinator`：单帧 8 步主循环（拆分 `submit` 与 `present`）、离屏视口与确定性关闭

#### A. 单帧严格执行顺序（`submit` 与 `present` 独立裁决）

```mermaid
sequenceDiagram
    participant APP as editor / 播放器主循环
    participant FC as runtime::FrameCoordinator
    participant PL as platform::Window
    participant AC as AssetCoordinator
    participant SC as SceneCoordinator
    participant RD as render::Renderer
    participant RHI as rhi::Device & Swapchain

    APP->>FC: stepFrame(editorTickCallback)
    FC->>RHI: 1. beginFrame() 刷新全队列 Timeline、清空到期 RetireQueue、回卷 StagingRing、收获 GpuTimings
    FC->>FC: 1b. frameArena.reset() & frameTimer.tick()
    FC->>PL: 2. pollEvents() -> 单泵产出本帧不可变 FrameInputSnapshot
    alt 窗口已请求关闭或最小化/零尺寸
        FC-->>APP: 返回 FrameStatus::Closed 或 FrameStatus::Paused（不计呈现帧）
    end
    FC->>APP: 3. editorTickCallback(inputSnapshot, readOnlySnapshots) -> 收集 EditCommands & OverlayDrawList(持 OverlayTextureId)
    FC->>AC: 4. pumpFrameBoundary(sceneGen) 发布就绪 CPU 资产与已完成上传的候选 GPU/权威资源
    FC->>SC: 5. applyCommands() & extractToRenderWorld() 消费 DirtySet 产出增量 SceneDelta
    FC->>RD: 6. renderFrame(views[], overlayDrawList, frameArena)
    Note over RD: Prepare 分帧槽局部上传 -> Execute 动态 RenderGraph 编译/录制（OverlayPass 在录制期解析 OverlayTextureId）
    FC->>RHI: 7. submit() 提交命令队列（独立裁决点 1）
    alt submit() 成功
        RHI->>RD: 立即登记 SyncPoint、发布本次 RenderGraph 子资源终态差量、清零本帧槽实际消费的脏位
        FC->>RHI: 8. Swapchain::present()（独立裁决点 2）
        alt present() 返回 OutOfDate / Suboptimal
            FC->>RHI: 仅触发交换链重建/重试标记（绝不回滚第 7 步已提交的 GPU 终态与在途借用！）
        else present() 返回 DeviceLost
            FC->>RHI: 冻结后续提交并转入设备丢失安全收敛路径
        end
    else 放弃录制或 submit() 失败
        RHI->>RD: 丢弃本次未提交终态差量，保留该槽脏位以便补传，立即解除未提交资源借用
    end
```

#### B. 离屏视口事务式重建（逻辑 `OverlayTextureId` 隔离）

- 编辑器 `ViewportPanel` 报告目标尺寸变化后，`ViewportController` 做轻度防抖，向 `FrameCoordinator` 提交 `ViewportRequest{ width, height, format }`。
- `FrameCoordinator` 按事务协议创建新尺寸离屏 Color+Depth 图像，由 `render` 分配带世代的逻辑 **`render::OverlayTextureId`**（延续现有 [OverlayTypes.h](../../engine/render/include/render/presentation/OverlayTypes.h#L15) 的逻辑纹理 ID 思想并归口 `render`/`runtime` 边界），**绝不把 `rhi::BindlessHandle` 暴露给 `editor/`**；旧离屏图像与旧映射在帧边界原子切换后进入 `rhi::RetireQueue`，若某帧残余 UI 列表携带过期的 `OverlayTextureId`，`OverlayPass` 录制解析时安全拦截并跳过/回退，绝不毒化会话。

#### C. 确定性关闭顺序（严防满收件箱死锁，严格对齐总纲第 4 节）

`RuntimeSession::close()` 幂等且仅真实执行一次（重复调用返回缓存的 `core::EndResult`），严格遵守逆向依赖收敛：

1. **停止接收、关闭收件箱并汇合异步工作**：`AssetCoordinator` 拒绝新请求 → 广播取消全部 `CancelSource` → **`MainThreadInbox::close()`（立即唤醒任何阻塞中的生产者，避免主线程等 worker、worker 等满收件箱的死锁）** → `core::JobSystem::stopAccepting()` + `shutdown()` 汇合全部 Frame/Background 线程 → 清空 `MainThreadInbox` 并从独立终态收敛未完成请求；
2. **清理未提交录制**：放弃任何尚未提交的 `CommandContext` 并解除其资源借用引用；
3. **归还上层 GPU 引用**：`render::Renderer` / `RenderWorld` 与离屏视口释放其持有的所有 GPU 句柄（全部转入 `RetireQueue`）；
4. **GPU 队列收敛与清空退役**：`rhi::Device::waitIdle()` 等待所有活跃队列完成 → 清空全部 `RetireQueue` → 销毁 `Swapchain`、`PipelineCache`（落盘 `DriverPipelineCache`）、`BindingSystem`、各资源池与 `VkDevice`/`VkInstance`；
5. **销毁窗口**：在 `VkSurfaceKHR` 彻底销毁之后释放 `platform::Window`；
6. **最后关闭诊断**：`core::DiagnosticSession::finish(...)` 刷盘并写出 `summary.json`（若前面任一步存在无法安全释放的残留，如实填入 `residualResources` 与 `cleanupErrors`，绝不掩盖主错误）。

---

## 4. 独立 `editor/` 核心交互与命令架构

### 4.1 单向命令流与只读快照（绝不直连底层存储）

- **数据流严格单向**：`Panel UI 交互` → `构造 EditCommand` → `UndoStack::execute(cmd, runtime)` → `runtime::SceneCoordinator` 校验并写入权威 `scene::Scene` → 下一帧 `Panel` 从只读 `SessionSnapshots` 读回已生效状态刷新显示。
- **拒绝“先改 UI 再同步写 ECS”的双真源冲突**：面板拖动滑块期间只持临时预览值或走可合并命令，一旦底层校验拒绝（例如非法路径或退化缩放），界面立即回显真实生效值并在 `ConsolePanel` 展示结构化 `core::Error`。

### 4.2 基于稳定 ID 的 `UndoStack`（为 E3 奠基）

```cpp
namespace ar::editor {

struct UndoContext {
    runtime::SceneCoordinator& scene;
    runtime::AssetCoordinator& assets;
    EditorSelection& selection;
};

// 遵循 00 规范第 4 条：编辑器命令栈属于真实开放扩展集，采用轻量虚接口
class IUndoCommand {
public:
    virtual ~IUndoCommand() = default;
    [[nodiscard]] virtual std::string_view label() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t mergeKey() const noexcept { return 0; }

    [[nodiscard]] virtual std::expected<void, core::Error> execute(UndoContext& ctx) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> undo(UndoContext& ctx) = 0;
    // 连续同类拖动（如 ImGuizmo 平移 60 帧）合并为单条撤销记录，返回 true 表示已吸收
    virtual bool tryMerge(const IUndoCommand& next) noexcept { return false; }
};

} // namespace ar::editor
```

- **只存持久稳定身份**：命令内部只保存 `scene::NodeId`、`assets::AssetId` 与修改前/后的纯值快照（`Transform`、材质因子等），绝不捕获 `entt::entity`、裸指针或运行期 `Handle<Tag>`。
- **复合事务守卫**：批量操作（如框选 10 个物体一起移动或整体删除子树）通过 `ScopedUndoTransaction` 打包为一条原子 `CompoundCommand`，中途任一子项校验失败自动回滚已执行子项。
- **场景切换自动清栈**：当 `sceneGeneration` 变化时，清空 `UndoStack` 与 `EditorSelection`，防止把旧场景的撤销指令误放回新场景。

### 4.3 输入分流、ImGuizmo 与双通道视口拾取

1. **单泵输入捕获规则（延续 E2b 验证契约）**：每帧只调用一次 `platform::Window::pollEvents()`；当 `ImGui::GetIO().WantCaptureKeyboard / WantCaptureMouse` 为真且鼠标不在 3D 视口激活漫游态时，输入归 UI 面板；当鼠标在 3D 视口内按下右键漫游或操作 Gizmo 时，相机/Gizmo 独占本次拖拽输入，避免视角旋转与 UI 滚动条互相抢焦点。
2. **E3 视口拾取双通道设计（防槽位复用错选）**：
   - **通道 A（轻量射线拾取）**：点击视口像素 `(px, py)` → 用当前 `ViewDesc` 反投影构造 `core::Ray` → 复用 `core::Bounds` 对场景世界包围盒及精细三角面求交，零 GPU 等待（延迟以实测为准，目标 <1ms）。
   - **通道 B（GPU 像素 ID 异步精确拾取）**：按点击触发单帧渲染轻量 `R32Uint` 拾取索引附件，经 `rhi::ReadbackChannel` 异步回读目标像素 4 字节（目标延迟 1–2 帧，不阻塞主渲染循环）。**身份安全契约**：发起拾取时快照固定该帧的 `pickSlot -> scene::NodeId` 映射表，并附带 **`(sceneGeneration, viewportGeneration, pickRequestSeq)`**；回读完成时核验三者均仍有效，且通过快照还原 64-bit `NodeId` 后再核验该 `NodeId` 仍在权威场景中存活——确保“点 A 后删 A、B 占用 A 原槽位”时旧回读绝不会错选 B！

### 4.4 ImGui 零泄漏桥接（纯值 `OverlayDrawList` + 逻辑 `OverlayTextureId`）

- `EditorApp` 拥有 ImGui 上下文与字体图集生命周期；字体纹理、主 3D 离屏视口与调试预览图均通过 `runtime` / `render` 颁发带代数的逻辑 **`render::OverlayTextureId`**（`editor/` 永不接触 `rhi::BindlessHandle`）。
- 每帧 `ImGui::Render()` 后，`EditorApp` 将 `ImDrawData` 转换为纯值 `render::OverlayDrawList`（平坦顶点数组、索引数组、裁剪矩形与逻辑 `OverlayTextureId`）提交给 `FrameCoordinator`，由 `render::OverlayPass` 在录制期统一解析物理绑定并拦截过期 ID。
- 由此实现：**整个 `engine/` 源码树零 ImGui 头文件依赖**，且 `editor/` 零 RHI 句柄穿透。

---

## 5. 线程访问契约表（响应 `CONCURRENCY-01`）

| 对象/数据 | 修改责任方 | 允许读取方 | 提交/发布时点 | 同步或隔离机制 | 失效条件 |
| --- | --- | --- | --- | --- | --- |
| `RuntimeSession` 及三大协调器 | 仅主线程 | 仅主线程 | 帧边界顺序推进 | `AR_ASSERT_MAIN_THREAD()` | `close()` 后拒绝新帧与新命令 |
| `platform::Window` / `FrameInputSnapshot` | 主线程单泵更新 | 主线程只读快照 | 每帧步骤 2 产出 | 主线程独占 | 窗口关闭后 `FrameStatus::Closed` |
| `EditorSelection` / `UndoStack` / 全部 `panels/` | 仅主线程 | 仅主线程 | 每帧步骤 3 执行 | 主线程独占，命令只存稳定 `NodeId`/`AssetRef` | `sceneGeneration` 变化时自动清空 |
| `ViewportSnapshot`（逻辑 `OverlayTextureId`） | 主线程 `FrameCoordinator` | 主线程 `EditorApp` / `OverlayPass` | 帧边界原子切换 | 候选就绪后切换，旧底层图像入 `rhi::RetireQueue` | 尺寸重建后 `viewportGeneration++`，旧 ID 失效 |

---

## 6. Phase 5c & Phase 6 切片实施顺序与验收用例清单

| 切片 | 内容 | 清退旧代码 | 核心验收用例 |
| --- | --- | --- | --- |
| **P5c：拆解 `RuntimeSession` 为三大协调器** | 落地 `SceneCoordinator`（两阶段场景打开保旧）、`AssetCoordinator`（材质纹理替换闭合至权威持久化与撤销）、`FrameCoordinator`（`submit`/`present` 双裁决点与无死锁关闭） | **彻底删除** 1,440 行旧单体 `RuntimeSession.cpp` 残留逻辑与全部旧 `rhi/RhiSession.h` 业务转发 | `runtime-open-scene-fail-preserves-old-scene-and-undo`、`runtime-replace-texture-save-reopen-and-undo-in-flight`、`runtime-submit-ok-present-out-of-date-and-device-lost`、`runtime-deterministic-shutdown-full-inbox-no-deadlock` |
| **P6a：独立顶层 `editor/` 与 `UndoStack`** | 将 `editor/` 升格至顶层 `editor/`，落地 `EditorSelection`、`UndoStack`（拖拽合并 + `ScopedUndoTransaction`）与纯值 `OverlayDrawList`（逻辑 `OverlayTextureId`）桥接 | 清退 `editor/` 临时目录，确保 `engine/` 零 ImGui 依赖、`editor/` 零 RHI 句柄 | `editor-undo-redo-merge-drag-and-save-reopen`、`editor-scene-switch-clears-undo-and-selection`、`editor-viewport-rapid-resize-stale-overlay-id-safe` |
| **P6b：E3 交互增强（拾取 + ImGuizmo）** | 接入双通道视口拾取（`core::Ray` + 带帧快照与三元组代数的 `rhi::ReadbackChannel` 异步 ID 拾取）与 ImGuizmo 变换控制 | — | `editor-ray-and-id-picking-parity`、`editor-pick-delete-a-reuse-slot-b-never-selects-b`、`editor-gizmo-transform-undo-redo` |
| **P6c：E4 资产工作流（ContentBrowser + 缩略图）** | 落地 `ContentBrowserPanel`、多 `ViewDesc` 资产缩略图生成与拖拽实例化到场景 | — | `editor-content-browser-drag-instantiate-and-cancel` |

---

## 7. 需确认的局部设计点

1. **`ar_runtime` 零 UI 依赖**：`editor/` 作为独立顶层工程消费 `ar_runtime`，确保无头测试、基准测试与未来独立播放器无需链接 ImGui。
2. **撤销栈边界**：`UndoStack` 归属 `editor/` 层而非 `ar_scene` 内部，命令只存稳定 `NodeId`/`AssetId` 与值快照，保持 `ar_scene` 精简纯粹且天然支持多步骤编辑器复合事务。
3. **E3 拾取路线**：默认同时保留零延迟 CPU 射线拾取与基于 `rhi::ReadbackChannel` 的非阻塞 GPU 像素 ID 拾取，避免主线程 `vkDeviceWaitIdle` 卡顿。
