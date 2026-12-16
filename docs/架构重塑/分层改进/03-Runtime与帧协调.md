# C · Runtime 管帧，Render 管视图工作

[总索引](README.md) · P1 · 候选。承接 [已有拆分](../RuntimeRenderer拆分与渲染组件协作方案.md)。不把 RuntimeRenderer 整体搬到 Renderer::Impl，也不重做窗口与设备启动。

## 当前入口与迁移目标

[FrameCoordinator](../../../engine/runtime/src/FrameCoordinator.cpp#L110) 已组装 FrameParams。[RuntimeRenderer](../../../engine/runtime/src/RuntimeRenderer.cpp#L275) 又决定剔除、透明排序、局部光、天空盒与 Graph 导入。建议按下表切开。

| 现有入口 | 目标归属 | 必须保留 |
|---|---|---|
| validateSurface、acquire、present、resize、窗口关闭 | runtime 的 RuntimeRenderer | 零尺寸、Retry、失效恢复、窗口与 UI 策略 |
| prepareCpuCull、透明分支 | render/src/frame/ViewPreparation.cpp 旁的 ViewDrawLists.cpp | Direct、GPU Cull 与阴影列表差异，OIT 跳过排序 |
| prepareViewAndWorld 内的灯打包、环境和阴影选择 | render/src/frame/ViewWorkBuilder.cpp | 复用 buildCameraData、packLightGpu，避免重复算矩阵 |
| makeScenePipelineInputs | 上述组件的导入步骤 | WorldFrame::ready、图令牌与 slot 一致 |
| 输出目标与叠加、截图与观测 | runtime 决定请求，render 的既有组件执行 | 无场景也可只绘 Overlay，捕获使用当次元数据 |
| endFrame、Graph 编译与提交 | 现有 Renderer | 保留唯一提交责任，呈现由外层裁决 |

## 类型、入口与依赖

先用两个普通函数和一个工作集。跨模块调用时薄入口放 render/include/render/ViewPreparation.h 或独立 ViewWork.h，背后实现放 render/src/frame。不能让 render 包含 runtime 私有 FrameParams，也不能把 RuntimeRenderer::Impl 暴露给各组件。

```cpp
struct ViewWorkInput {
    ViewDesc view;
    DirectionalLightingState lighting;
    SkyInput sky;
};
struct ViewWork {
    ViewDrawLists draws;
    WorldFrame world;
    ViewCpuStats cpu;
};
Result<void> prepareViewWork(RenderWorld&, rhi::Device&, uint32_t slot,
                             const ViewWorkInput&, ViewWork& out);
Result<RenderPipelineOutputs> appendSceneView(
    Renderer&, const ViewDesc&, const ViewWork&);
```

上述为候选签名。ViewDesc 沿用 [View.h](../../../engine/render/include/render/View.h#L127)，SkyInput 只投影渲染需要的选项。ViewDrawLists 拥有临时数组。构造完工作集再创建借用它的 RenderPipelineInputs，立即调 renderView，禁止把内部 span 与其 owner 组成可随意复制的自引用对象。A 完成后回调只用冻结数据。ViewWork 无权 close 设备或提交。prepare 失败不发布半成品，资源守卫在调用前就位。

[Renderer](../../../engine/render/include/render/Renderer.h) 仍支持只用 Graph 的测试。WorldFrame 由 RenderWorld 准备，借用本槽 GPU 资源。首版只支持原有活动 WorldFrame 数量，多视图共享见 H，禁止每视图单独打开同一 world 帧。

## 帧时序与失败边界

```mermaid
sequenceDiagram
    participant R as RuntimeRenderer
    participant V as Render 视图准备
    participant W as RenderWorld
    participant G as Renderer 和 Graph
    participant S as Swapchain
    R->>G: prepareFrame 获得可写槽
    R->>V: 视图和场景请求
    V->>W: waitForSlot 和 prepareFrame
    W-->>V: WorldFrame 与上传完成点
    V->>G: 按目标类型登记场景工作
    R->>S: acquire
    R->>G: 完成依赖交换链的合成及捕获
    R->>G: endFrame
    G-->>R: 提交成功和 SyncPoint
    R->>W: onSubmitted
    R->>S: present
```

示意为有场景的成功路径。离屏可先入图，直接画交换链时必须先取得图像才能声明输出。沿用 [现有帧保护](../../../engine/runtime/src/RuntimeRenderer.cpp#L957) 和 [提交节点](../../../engine/runtime/src/RuntimeRenderer.cpp#L1061)。

| 失败时点 | 唯一应做的处理 |
|---|---|
| prepareFrame 前暂停 | 不创建工作集。保留现有事件与维护路径 |
| World 已上传，尚未获取图像 | 取消未提交图与本次 world 准备。已发出的上传仍由 waitForSlot 跟踪 |
| acquire 后录制或提交失败 | 终止捕获票据、取消图、恢复交换链。恢复失败标记不可继续，保留首因 |
| endFrame 成功后 present 失败 | 先登记 world 和捕获最后使用点，撤销提交前恢复守卫。禁止重复提交、提前退役或假报 Presented |
| shutdown | 停新工作、合并后台任务、弃未提交图、等待相关完成点、释放依赖对象，再销毁设备、窗口、诊断 |

保留 [Renderer::endFrame](../../../engine/render/src/Renderer.cpp#L414) 内失败取消。外层守卫即使再次触发也不能二次释放。记录 slot、viewId、提交号、acquire 结果、首因和恢复结果。不能把上传提交与主图提交混成一次。

## 分步替换

1. 从透明列表开始。用相同 world 和相机对照旧新排序的 objectId、firstInstance、管线与统计。CPU 对照只在测试跑，不重复提交。先切 OIT 和 Sorted 的生产调用，再删除 runtime 里的模式分支。
2. 移出阴影及几何准备。对照 [管线输入](../../../engine/render/include/render/RenderPipeline.h#L14) 的数量、资源范围与完成点。对比 Direct/GPU Cull、无局部光、无天空、透明全不可见和空场景。
3. 将窗口请求到 ViewDesc 的转换保留在 runtime。验证直接输出、离屏、折叠、resize、截图、acquire 后注入失败及 present 重试。检查同一槽只准备一次，主图至多提交一次。回退时只换回输入构建器，不回退生命周期保护。
