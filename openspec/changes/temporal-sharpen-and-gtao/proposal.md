# TA-09 可选自适应锐化与 TA-10 Temporal GTAO（含 AO-05/06）

## 范围

在已通过统一独立评审并合入的 T132 与 TA-01～TA-08（基线 `3becb86`）之上，完成两项时域渲染研究任务：
1. **TA-09 Adaptive Sharpen**：独立展示分支上的可选锐化 Pass（默认关闭），提供基础 Unsharp Mask 参考对照、AMD FidelityFX CAS 与 AMD FidelityFX RCAS 对比度自适应锐化，在 Linear HDR 感知压缩域执行且严格禁止将锐化结果反馈进 TAA 历史，接入 GPU `sharpenMs` 计时、调试视图与 Benchmark 配置。
2. **TA-10 Temporal GTAO（含 AO-05 / AO-06）**：在 `ViewHistoryStore` 中引入私有 `HistoryImagePool` 区分共享 `Geometry History (R32Float)` 与独立 `Color History (RGBA16F)` / `AO History (R8Unorm)`，共享现有 Camera/Object/Motion/CameraCut/GPU 退役基础设施；实现 AO-05 固定 IGN 与 6 旋转 × 4 径向（24 相位）时空采样（含暂停/单步/固定相位）以及 AO-06 8×8 Compute Temporal GTAO Resolve（深度显露拒绝、邻域 AO 裁剪、自适应权重、独立历史失效、5 类可视化与 `gtaoTemporalMs` 计时），重点对照 Spatial/Temporal GTAO × TAA Off/On 四象限及 32/18/16 采样预算。

不修改既有默认 AA/GTAO/Sharpen 行为（均保持默认关闭或冻结基线），暂不推进 CSM、Hi-Z、GI、TAAU 或 FSR SDK。设计详见 [原生 TAA 技术方案](../../../docs/第二阶段/原生TAA技术方案.md) 与 [GTAO 技术方案](../../../docs/第二阶段/GTAO技术方案.md)，队列见 [TASK](../../../TASK.md)。

## Capabilities

- `temporal-sharpen-and-gtao`：展示分支对比度自适应锐化（Unsharp / CAS / RCAS）与基于独立 AO 历史池和 24 相位时空采样的 Temporal GTAO。

<!-- AR:CONTRACT capability=temporal-sharpen-and-gtao -->
## Purpose

在不破坏既有 320 B `FrameGpu` ABI、80 B `RenderGtaoPushParams` ABI、模块单向依赖、默认关闭态零额外开销及 TAA 未锐化历史契约的前提下，为 AR Engine 提供可定量对照的展示分支自适应锐化与独立生命周期的 Temporal GTAO，并在 Vulkan 1.4 Descriptor Heap（主路径）与 Vulkan 1.3 Descriptor Set（对照）下保持一致。

## ADDED Requirements

### Requirement: TA-09 展示分支可选对比度自适应锐化

系统 SHALL 提供位于 `TaaPass` 之后、Bloom/Display/Overlay 之前的独立 8×8 Compute `SharpenPass`（支持 `Off` / `UnsharpMask` / `Cas` / `Rcas`，默认 `Off` 且关闭时零 Pass 零纹理开销）；在可逆感知压缩域执行锐化并严格保护 Linear HDR 非负有限性，禁止将任何锐化结果写回 TAA `NextHistoryHdr`；提供锐化增量与局部对比度抑制诊断视图及 `sharpenMs` GPU 计时；支持 `Off` / `FXAA` / `TAA` / `TAA + Sharpen` 同轨迹对照。

#### Scenario: 非反馈历史隔离、振铃抑制与双后端一致性
- **WHEN** 在 Heap 1.4 与 Set 1.3 下对高对比阶跃边缘、斜线、低对比纹理、单像素噪点与 HDR > 100 nit 高光分别运行 `Off`、`UnsharpMask`、`Cas` 与 `Rcas`（含与 TAA 组合）
- **THEN** 开启锐化后 TAA 写回 `NextHistoryHdr` 与关闭锐化时逐字节完全一致；`Cas`/`Rcas` 相比 `UnsharpMask` 显著抑制高对比边缘过冲与振铃且无 NaN/负值；`1×1`/`17×9` 奇数尺寸与 Heap/Set 双后端结果一致。以 `render-sharpen-and-temporal-gtao` 验证

### Requirement: AO-05 24 相位时空采样序列与固定 IGN 对照

系统 SHALL 保留原有固定 IGN 空间采样作为默认基线（关闭时空采样时与 T131.5 冻结基线逐位一致），并在开启时空采样时提供 6 个角度旋转相位 × 4 个径向偏移的 24 相位周期序列，支持暂停推进、固定相位调试与切镜/重置同步，且保持 80 B `RenderGtaoPushParams` 布局不变。

#### Scenario: 24 相位覆盖、固定基线等价与暂停/固定相位控制
- **WHEN** 在 `GtaoPass` 中切换固定 IGN 与 24 相位时空采样（含暂停与固定相位 0..23）
- **THEN** 关闭时空采样时 Raw AO 与既有基线逐位一致；开启后 24 相位依次产生周期性角度与径向偏移，暂停与固定相位保持帧间相位不变。以 `render-sharpen-and-temporal-gtao` 验证

### Requirement: TA-10 / AO-06 独立 AO 历史池与 Temporal GTAO Resolve

系统 SHALL 在私有 `ViewHistoryStore` 中提取内部 `HistoryImagePool`，独立管理共享 `Geometry History (R32Float)`、独立 `Color History (RGBA16F)` 与独立 `AO History (R8Unorm)`；当仅开启 Temporal GTAO 且 TAA 关闭时不分配 Color History，当仅开启 TAA 且 Temporal GTAO 关闭时不分配 AO History，两者全关时恢复零历史显存与零 O(N) 对象遍历；提供 8×8 Compute `GtaoTemporalPass` 复用运动矢量与共享参考深度执行重投影、4 点深度显露拒绝、3×3 邻域 AO 裁剪与自适应历史权重，提供 Raw / Spatial / Temporal / HistoryWeight / RejectReason 诊断可视化与 `gtaoTemporalMs` 计时，并保持多视图隔离、取消保旧与按 GPU 完成点退役。

#### Scenario: 四象限组合、显露拒绝、低采样预算对照与双后端一致性
- **WHEN** 在 Heap 1.4 与 Set 1.3 下运行 `Spatial/Temporal GTAO × TAA Off/On` 四种组合、切镜/缩放/取消帧/多视图场景、前景移开遮挡显露场景及 `32 / 18 / 16` 采样预算
- **THEN** Temporal GTAO + TAA Off 不分配 HDR 历史且正确写入共享参考深度；TAA On + Temporal GTAO On 共享同一参考深度且各自历史独立失效；遮挡显露首帧拒绝旧遮蔽黑斑并准确标记 `RejectReason`；取消帧保留旧 AO 历史，切镜/尺寸变化重置；Heap 与 Set 像素一致且零同步验证错误。以 `render-sharpen-and-temporal-gtao` 与 `sample-runtime-taa-parity` 验证
<!-- /AR:CONTRACT -->

## 验收

TA-09 与 TA-10（含 AO-05/06）通过双后端 GPU 数值与同步回归、Runtime 集成测试及 Sponza / Sculptures（Buddha/Dragon）/ Showroom 多场景实测，最终随双配置全量 `scripts/build_checks.py` 与统一 DSH 独立评审收口。
