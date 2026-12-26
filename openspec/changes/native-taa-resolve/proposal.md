# 原生 TAA Resolve 与产品接入（TA-04～TA-08）

## 范围

在已完成的 TA-01～TA-03 时域基础设施之上，实现原生同分辨率 Temporal Anti-Aliasing（TA-04 基础重投影、TA-05 邻域裁剪、TA-06 方差限制、TA-07 显露拒绝与速度膨胀、TA-08 自适应权重/天空旋转重投影/透明 Reactive Mask/产品模式切换与 INI 持久化），并收口 Camera Cut 产品入口与 `ViewHistoryStore` 零分配提交。保留现有 Off/FXAA 默认产品行为；TA-09 锐化、TA-10 Temporal GTAO、TAAU 与外部 SDK 不在本批。完整技术设计见 [原生 TAA 技术方案](../../../docs/第二阶段/原生TAA技术方案.md) 与 [视图历史与效果实验](../../../docs/架构重塑/分层改进/08-视图历史与效果实验.md)，执行队列见 [TASK](../../../TASK.md)。

## Capabilities

- `native-taa-resolve`：8×8 Compute 原生分辨率 TAA Resolve、邻域/方差裁剪、显露拒绝与前景速度膨胀、自适应权重、天空旋转重投影、Sorted/OIT 透明响应遮罩、Camera Cut 产品信号与 Off/FXAA/TAA 互斥配置。

<!-- AR:CONTRACT capability=native-taa-resolve -->
## Purpose

在透明合成之后、Shader Lab 与 Bloom 之前建立原生分辨率线性 HDR TAA Resolve 阶段，直接输出未锐化的下一帧历史 HDR 与固定输出网格参考深度，在 Vulkan 1.4 Descriptor Heap（主路径）与 Vulkan 1.3 Descriptor Set（对照）下保持一致，并保留 Off/FXAA 对照与旧配置兼容。

## ADDED Requirements

### Requirement: TA-04 基础重投影与固定网格历史输出

系统 SHALL 提供 `TaaPass`（8×8 Compute Shader，校验 `Rgba16Float`/`R32Float` StorageImage 与 `MotionVectorSupport` 能力），在透明合成后、Shader Lab/Bloom 前消费当前抖动 HDR、深度、运动矢量、上帧已解析 HDR 与参考深度，直接写出未锐化线性 HDR 候选历史与固定输出网格参考深度；首帧、切镜、无效运动或越界时绝不先采样历史再乘零；支持 Bilinear 与 5-tap Catmull-Rom 历史重建及 5 类基础调试视图且不污染正常历史。

#### Scenario: 静态细线收敛、切镜重置与零历史污染
- **WHEN** 在 Heap 1.4 与 Set 1.3 下以 TAA 渲染静态亚像素细线、相机平移、动态物体及经 Runtime 触发的 Camera Cut（重置相机/聚焦/预设机位）
- **THEN** 静态细线沿 8 相位 Halton 抖动稳定收敛；切镜、首帧与无效运动直接输出当前重建值且不读取未初始化历史；开启调试视图不污染下一帧历史；`ViewHistoryStore::commitPendingFrame` 无堆分配提交。以 `render-taa-resolve` 与 `sample-runtime-taa-parity` 验证

### Requirement: TA-05 邻域裁剪与 TA-06 方差限制

系统 SHALL 在 3×3 当前邻域上提供可对照的无裁剪、RGB Clamp、YCoCg Clamp、YCoCg AABB Clip 与 FP32 方差限制（$\mu \pm \gamma\sigma$ 与邻域范围交集），并对 HDR 高亮、饱和边缘、负色度、近黑亮度、零范围 AABB、屏幕边缘与 1×1/17×9 极小奇数尺寸提供数值保护；提供裁剪前、裁剪后与裁剪幅度诊断视图。

#### Scenario: 彩色边缘、零方差平色与高亮脉冲稳定性
- **WHEN** 在平色零方差图、高亮单像素脉冲、饱和彩色斜边与红色前景穿越灰墙夹具上分别对比无裁剪、RGB/YCoCg Clamp、AABB Clip 与不同 $\gamma$ 方差限制
- **THEN** 全图零 NaN/Inf/除零异常；平色图保持精确常值；AABB Clip 与方差限制显著抑制前景穿越后的拖影残影且保持彩色边缘不偏色；裁剪幅度可视化反映真实裁剪量。以 `render-taa-resolve` 验证

### Requirement: TA-07 显露拒绝与速度膨胀

系统 SHALL 支持中心速度、十字 5-tap 与 3×3 Reverse-Z 最近前景速度膨胀（保证速度、预期旧深度与有效标志来自同一前景候选），执行预期旧正视深与存储旧正视深的绝对/相对阈值一致性检验拒绝显露区域，提供 Disocclusion Mask、Dilated Velocity、Depth Difference 与 Reject Reason 可视化。

#### Scenario: 前景遮挡显露拒绝与边缘速度一致
- **WHEN** 前景物体在静态背景前横移显露新背景像素，对比中心速度与十字/3×3 最近前景速度膨胀
- **THEN** 显露区域因深度不一致被拒绝复用旧前景颜色，Reject Reason 与 Disocclusion Mask 准确标出显露像素，前景外轮廓速度膨胀抑制边缘拖尾。以 `render-taa-resolve` 验证

### Requirement: TA-08 自适应权重、天空重投影、透明响应与产品接入

系统 SHALL 实现综合速度、亮度差、裁剪幅度、深度一致性、历史年龄与透明响应的自适应历史权重 `mix(current, clippedHistory, historyWeight)`；实现远天纯旋转重投影（纯平移零速度）；为 Sorted 透明输出 `R8Unorm` 覆盖响应遮罩并为 OIT 消费 `1 - revealage` 而不误用 HDR alpha；提供 `AntiAliasingMode { Off, Fxaa, Taa }` 互斥模式、旧 `r.fxaa.enabled` 兼容 INI 迁移、`taaMs` GPU 分项计时与编辑器控件。

#### Scenario: 产品模式互斥、天空纯平移零速、透明响应与 INI 迁移
- **WHEN** 在 `Off`/`Fxaa`/`Taa` 间切换、纯平移/旋转观察天空、渲染 Sorted/OIT 透明物体并读写新旧 INI 配置
- **THEN** TAA 模式下不执行 FXAA，切换模式触发历史重置；纯平移天空速度为零，旋转天空平滑重投影；透明区域正确降低历史权重抑制拖影；旧 INI 缺省 `r.aa.mode` 时沿用 `r.fxaa.enabled`，显式 `r.aa.mode` 优先且非法值原子拒绝；Heap 1.4 与 Set 1.3 结果一致。以 `render-taa-resolve`、`sample-runtime-taa-parity` 与 `editor-render-config` 验证
<!-- /AR:CONTRACT -->

## 验收

TA-04～TA-08 均已通过双配置全量 `scripts/build_checks.py`（`16/16`，Debug/RelWithDebInfo 各 `170/170`，零警告；`input_hash = a20c0b90328581a4a9dfcc09691b6b1c3bff29ed301b32b6c2e15beb163c6061`；RelWithDebInfo `build_id = 7d9c2b2aa032758ed880363924a4bb16ec9b75a895bd23bb57e8b0a6020ffa75`）与最终构建 25 项多场景基准验证（`build/benchmarks/ta04-08-taa/taa_report.json`），待随 T132 + TA-01～TA-08 统一进入 DSH 独立评审。
