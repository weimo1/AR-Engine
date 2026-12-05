# E2b 停靠式编辑器工作台

修订 1，2026-11-26，architect 推荐设计。依赖 [E2a](E2a离屏视口与多纹理.md) 的视口和句柄；公共诊断与关闭见[架构接口与诊断](架构接口与诊断.md)。

跨阶段的属性描述、编辑事务和交付顺序见[编辑器开发方案](编辑器开发方案.md)。

## 代码组织与设计模式

建议仍编进 ar_engine，保持 main 作为组合入口。新增 editor/，ImGui 依赖由应用 target 私有链接。已有 DebugPanel 的字体、输入和 draw-data 转换保留为可复用实现，按调用方拆文件。

| 类型/文件（新增候选） | 职责与生命周期 |
| --- | --- |
| EditorShell.h/.cpp | 应用拥有的具体对象；组合面板，持有 selectionId、布局路径、模式。启动可显式选择工作台/纯画面/隐藏基准 |
| SceneViewPanel | 更新面板内容矩形，发布目标尺寸，显示逻辑纹理，确定相机输入焦点 |
| HierarchyPanel | 从拥有值的 SceneOutline 快照画树，稳定 ID 作为 ImGui identity，重复名称仍可区分 |
| InspectorPanel / RenderSettingsPanel | 固定组件显式控件；读场景/渲染快照，写明确 setter。E2 节点属性以只读和现有灯光/曝光为主 |
| RendererInfoPanel | 展示最近完成样本、实际路径、尺寸、缺测原因与固定长度曲线 |
| ConsolePanel | 按 sequence 增量读取 recentEntries，过滤副本；显示丢弃条数，输出不反向调用日志 |
| EditorPreferences | 管理布局、面板开关、观察预设位置，坏布局可恢复出厂值 |

面板采用具体类型组合及显式函数，runtime 继续是门面。当前闭合面板集合用值状态和普通调用；后续插件真有需求再引入注册机制。场景操作按 selectionId 发起，避免把 EnTT entity、SceneNode 指针跨帧保留。选择状态同时携带场景 generation，切场景后清空失效选择。

## 接口与数据交接

```cpp
// 候选应用私有值类型
struct EditorSelection { uint64_t sceneGeneration; uint64_t objectId; };
struct EditorFrameResult {
    bool captureKeyboard;
    bool captureMouse;
    ViewportRequest viewport;
    rhi::OverlayDrawList overlay;
};
// EditorShell::draw 的输入为本帧事件、拥有值的场景概要、已完成统计；
// 输出 UI 批次以及待应用的已选参数操作，所有借用到本轮调用返回为止。
```

runtime 候选 sceneOutline() 返回 {sceneGeneration, revision, nodes[id,parentId,name,componentMask]}。首次或 revision 变化时重建拥有值的概要，普通帧复用，避免每帧全场景拷贝。UI 只提交所改参数，通过现有 setCamera/setDirectionalLight/setExposureEV 等返回实际结果。多个字段一起 apply 时先完整校验，再发布一个设置版本；失败保留旧值并显示错误。E1 在其组件接入时增加相应 setter。

## 输入与每帧顺序

使用现有 pollFrameInput → UI NewFrame → 面板布局/交互 → setUiCapture → sampleCameraInput → setCamera → presentFrame(pollEvents=false) 单泵顺序。Scene View 拥有光标命中区域，开始右键漫游后保持到释放/失焦，拖出面板不突然跳动；文本输入和 Gizmo 使用鼠标时相机暂停。关闭相机捕获、窗口失焦或隐藏时恢复光标模式，并丢弃恢复后的首次光标差。

Docking 与多原生平台窗口分别控制。推荐本批仅窗口内停靠，沿现有单窗口和单 surface 架构。DPI 使用 framebuffer/逻辑尺寸比例，UI clip 与 E2a 场景点击映射共用定义。菜单打开时吞掉对应快捷键，F11 切纯画面时保存工作台布局，回切再恢复。

官方 Docking 指南用于核对本项目固定版本的配置及生命周期，draw data 仍走当前 Overlay adapter。[ImGui Docking](https://github.com/ocornut/imgui/wiki/Docking)

## 中文、布局与日志安全

系统字体按固定候选顺序检测，缺失时保留可用字体并报告实际选择。字体字形范围和 atlas 尺寸受显存/纹理上限约束，字体重建执行 E2a 的退役协议。字体来源与许可用于随包说明，系统字体是否分发由许可决定。对象名、路径保留 UTF-8，显示前做合法性与长度处理。

布局与偏好写到用户可写目录，旧文件先校验再替换。保存失败保留当前可用布局。Console 快照读取释放锁后再过滤/绘制，长列表按可见范围绘制；snapshot 不把文件 sink 工作搬到 UI 锁中。重复 Validation 报警可汇总计数，原始日志仍可追踪。读取错误显示一次可识别事件，避免每帧重复追加同一错误。

## 验收与顺序

先给 SceneView + RendererInfo，再给 Hierarchy/Inspector，最后 Console/布局/字体。建议登记 editor-input-routing、editor-layout-and-selection、sample-editor-workbench。

- 重名对象的选择、场景切换后选择失效、Inspector 读数与 runtime 一致。
- 文本输入、拖动停靠边框、视口右键、Alt-Tab、隐藏窗口、F11 和窗口关闭。相机位移与捕获位按帧核对。
- 中文路径/名字、缺字体与 atlas 超限，坏布局和不可写偏好文件。失败后主画面可继续运行。
- Set/Heap 同布局同采样点比对，UI 关闭时跑原 P7 截图和四配置。
- Tracy 记录 Editor.BuildUi、Editor.SceneOutline、Console.Snapshot；统计常规帧 CPU 和 atlas/overlay 峰值内存，检查概要只在 revision 变化时重建。

## 取舍

推荐应用私有 EditorShell、固定面板、拥有值的概要和单窗口 Docking；复杂度集中在输入路由、视口与 GPU 退役。E2b 不承担完整对象编辑器的撤销栈，E3 通过同一 ID 与场景版本接入。具体默认启动模式沿第二阶段总纲，原纯画面 CLI 作为回归入口。
