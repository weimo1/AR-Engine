# 实施顺序

工程进度以 [TASK](../../../TASK.md) 为准；工程完成与独立评审分别记录。

- [x] T99 盘点消费者并迁移基础三角形呈现。
- [x] T100 静态预览与旧绘制演示逐支迁移。
  - 工程完成，待阶段统一评审：静态 Unlit 预览（`StaticPreviewPass`）、绑定采样与退役验证（`BindingSamplePass`）、GPU-Driven 演示（`GpuDrivenDemoPass`）已全部迁入 `RenderGraph` 并通过双配置受影响用例验证。
- [x] T101 查询/验证入口与兼容类型收口。
  - 工程完成，待阶段统一评审：`CapabilityQuerySession`、共享 `ProcessState`、`--clear-only` 迁移、`rhi/FrameOutput.h` 解耦与公开头探针已完成并通过双配置受影响用例验证。
- [ ] T102 无调用者旧实现删除及人工验收。
  - 工程清退及全量双配置干净门禁通过（Debug/RelWithDebInfo 各 163/163 零警告），待阶段统一独立评审与人工验收。
