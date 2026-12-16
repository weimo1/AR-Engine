# F · 让新增效果自动进入 Profiler

[总索引](README.md) · P1 · 候选。目标是能回答某帧执行了哪些 Pass、CPU 在哪里等、GPU 哪个阶段变慢。默认视口不被诊断窗口挤占。

## 当前链路与具体改动

[RHI 已经有动态 GpuPassTiming 和 GpuTimingFrame](../../../engine/rhi/include/rhi/GpuTimings.h)。[FrameTelemetry](../../../engine/render/src/frame/FrameTelemetry.cpp#L38) 按 debugName 将特定项映射到固定字段。改名或新增效果可能只剩总时间。保留底层动态报告，向上层增加通用明细和可选分类。与 [D](04-RHI与资源所有权.md) 同一次迁移业务汇总类型。

```cpp
// 候选。所有展示数据都由完成帧快照拥有。
struct PassSample {
    core::NameId name;
    uint32_t viewId, occurrence;
    std::string label;
    std::optional<double> gpuMs;
};
struct FrameProfile {
    uint64_t submittedFrame;
    std::optional<uint64_t> presentedFrame;
    CpuBreakdown cpu;
    std::vector<PassSample> passes;
    std::optional<double> gpuTotalMs;
    std::string unavailableReason;
};
```

1. Graph 编译后只给存活且实际计时的节点登记本帧序号。保留有序的 viewId、稳定效果类别、发生次序与可变显示名。RHI 只回传不透明标记与时间；已有 nameId 若来自显示名，不当作稳定效果类别。多次 Bloom 和两个视图的同名 Pass 均保留独立行。
2. 沿用 [FrameTelemetry](../../../engine/render/include/render/frame/FrameTelemetry.h#L39) 的 submittedFrame 关联，计时顺序必须同已登记范围核对。乱序、范围溢出、缺测、迟到超过有界缓存时显示缺失原因。禁止用当前 slot、最近一次呈现号或名字强行拼接。父级计时与子项重叠时不重复求和。
3. 旧固定字段作为兼容视图，从同一明细产生。未知效果保留原始行。现有 [面板](../../../editor/ui/panels/RendererInfoPanel.cpp#L86) 的可选项缺失显示 N/A，避免 value_or(0) 误导。无 GPU 时间不影响 CPU 采样。
4. 热路径只写预留区，名称在注册或采集完成时复制，避免跨帧 string_view。缓存有上限，显示丢弃数。编辑器只读已完成快照，冻结查看不阻塞下一帧。不能为画曲线 waitIdle 或同步读回。

## CPU 边界与兼容性

[RuntimeRenderer](../../../engine/runtime/src/RuntimeRenderer.cpp#L1060) 的 recordSubmitMs 覆盖 endFrame 到 present 返回。[BenchmarkRun](../../../editor/BenchmarkRun.cpp#L402) 消费该值。旧字段保持原区间，在面板明确标成含呈现。新增明细使用同一单调时钟并注明 schema 版本。

| 指标 | 采样位置 | 注意 |
|---|---|---|
| editorUi、applyEdits | EditorApp::tickFrame 两段 | 不计入 Renderer 原有总时长 |
| sceneExtract、viewPrepare | Scene 提取、视图准备 | 区分工作和帧槽等待 |
| compile | Renderer::endFrame 内 graph.compile | 使用 CPU 时间 |
| record、submit | Graph 执行与 cmd.submit 各自边界 | 不将 queue 调用耗时当 GPU 执行时间 |
| acquire、present | 交换链各自调用前后 | 包含可能的等待，不能直接称作纯等待 |
| GPU 总时长 | 原始 GPU 时间戳区间 | 保留独立帧号，禁止与 CPU 总时长相加 |

沿用 [core/Profile.h](../../../engine/core/include/core/Profile.h) 标记 Tracy 区域。常态只显示摘要。详细采样按需启用，日志级别、Validation、计时、捕获彼此独立。关闭面板不隐式关闭基准所需数据。记录普通模式与详细模式 CPU 开销、时间戳数量、读取延迟和内存上界。

## 编辑器与 Graph Viewer

- [EditorApp](../../../editor/app/EditorApp.cpp#L234) 保持显式步骤。[EditorWorkspace](../../../editor/app/EditorWorkspace.cpp#L58) 保留暂停维护。新增面板沿用面板登记，不能直接持有 Renderer 或 Device。采集、冻结、导出通过明确命令，先不引入全局委托。
- 视口左上为可关闭的帧号、CPU/GPU 摘要。完整面板按视图分组，能搜索 Pass、显示最近帧曲线与采集设置。选中一行可查看所属效果、输入输出、尺寸和资源名。
- P2 再做 Viewer。由 render 在 compile 后按需复制存活顺序、声明访问、mip/layer、生命周期、屏障和裁剪原因到只读值快照。禁止保存 Graph 的 arena span。若要看中间纹理，在下一帧显式登记复制或转换 Pass，单独标注诊断改变了裁剪、复用和耗时。图快照本身不延长纹理寿命。

先扩展 [现有测试](../../../tests/render/test_frame_telemetry_and_view_prep.cpp)，输入未知 Pass、同名两次、部分缺测、先收到 N+1、未呈现和缓存淘汰。再接 UI 和旧基准回读，核对实际 Bloom/FXAA 行与原始报告一致。回退只关闭新增明细消费，保留原统计口径。

## 附录与调试范围补充

T118 精简调试范围与 Bindless / Heap 排查步骤见同目录附录：[07-Bindless与Heap调试排查附录](07-Bindless与Heap调试排查附录.md)。
