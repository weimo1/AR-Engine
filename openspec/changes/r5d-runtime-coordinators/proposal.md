# R5d Runtime 职责收口

接续 [R5c](../r5c-asset-requests/design.md) 与 [06 分册](../../../docs/架构重塑/06-runtime与editor.md)。T92 已获用户功能正常的人工确认。此批先修 Assets 已完成无订阅作业的容量回收及 Runtime 被拒请求的状态归属，再迁移 Runtime 的组合、发布与关闭，以及具备等价替代的兼容调用。T93–T97 对应 TASK；T93 已评审提交 7523fb1，当前 T94–T96 Runtime 工程已完成并通过合批门禁，待统一独立评审及 T97 人工确认；旧接口按实际消费者清单保留，不声明全部清退。

<!-- AR:CONTRACT capability=engine-r5d-runtime-coordinators -->
## Purpose

让场景、异步资产和帧生命周期各有一个发布者，保留应用、探测和编辑器使用的 RuntimeSession 公开语义。

## ADDED Requirements

### Requirement: 场景与资产候选在所属线程发布

Runtime SHALL 仅在候选准备成功后推进活动场景代次或环境身份。未被接受的请求 SHALL 保留此前已接受请求的状态。取消后已结束且无人订阅的作业 SHALL 能回收容量。

#### Scenario: 请求被拒绝或取消后重新打开
- **WHEN** 在 assets-static-gltf / scene-hierarchy-and-migration 中以小作业容量连续取消超过上限并等待后台终态后再打开，或在 sample-skybox-and-pbr-parity 中 A 环境请求加载时 B 校验/提交被拒
- **THEN** 已终止无订阅项可回收而有效订阅不被提前消费；有效场景可重新接受，B 返回错误但 A 的 ID/Loading/最终发布仍一致，失败不替换旧画面

### Requirement: 帧与关闭保留提交事实

Runtime SHALL 保留 Heap 产品呈现和显式 Set 对照。成功提交后的呈现重试 SHALL 保留完成点。关闭 SHALL 先收敛借用任务池的工作，再释放设备依赖和窗口，最后结束诊断。

#### Scenario: 提交后重试及在途关闭
- **WHEN** 已提交帧遇到呈现重试，或加载期间关闭并再次 close
- **THEN** 已提交资源按实际完成点退役，重复关闭返回原结束结果，旧入口迁移后仍能得到原有查询报告和失败分类
<!-- /AR:CONTRACT -->
