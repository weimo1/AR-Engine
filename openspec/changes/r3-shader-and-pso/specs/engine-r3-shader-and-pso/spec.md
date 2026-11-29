<!-- Generated from proposal.md; source-sha256: 2b3d928b190e6891ea2e1efb6a11ef3feb256c70d777caaefcbba908501d9133. Do not edit. -->

## Purpose

建立 C++/GLSL 双编译单一真源 GPU DTO、离线 Khronos `SPIRV-Reflect` 反射与布局守卫、清单驱动 `ShaderLibrary` + `ShaderValidator`、逐字段防碰撞值键 `PipelineCache`、持久化 `DriverPipelineCache` 与事务式热重载，并收口 RHI 格式能力查询与私有 `impl()` 访问边界，为 Phase 4 动态 `RenderGraph` 与自治效果 Pass 提供安全高效的 Shader/PSO 基础设施。

## ADDED Requirements

### Requirement: RHI 边界收口、单一真源共享 DTO 与离线 SPIR-V 反射核验

`ar_rhi` SHALL 提供显式描述 tiling/usage/sampleCount 条件的格式能力查询（`Device::formatFeatures` 与 `Device::queryImageFormatSupport`）、将公开头 `impl()` 访问收口至私有内部友元 `detail::RhiAccess`、`Device` 统一关闭顺序守卫与类型化 `FrameDataSlice<T>`；`shaders/shared/` SHALL 提供 C++23 与 GLSL 双编译单一真源 GPU DTO（禁用裸 `vec3`/`mat3`）；构建管线 SHALL 通过离线 `ar_shader_reflect`（Khronos `SPIRV-Reflect`）对每份 `.spv` 执行绑定布局、PushConstant 上限（<=128B）、共享 DTO 成员偏移/步幅与阶段 IO 核验并事务产出 `.armeta` 与 `shader-manifest.json`。

#### Scenario: 共享 DTO 对齐一致、偏移漂移与 Push 超限拦截、RHI 格式能力与边界验收
- **WHEN** 运行 `shader-shared-dto-layout-parity`、`shader-reflect-rejects-offset-drift`、`shader-reflect-rejects-push-overflow` 与 `rhi-format-features-and-access`
- **THEN** C++ `static_assert` 与 `.spv` 反射偏移/步幅完全一致，1 字节偏移漂移或 PushConstant 超限在构建期被拒且不覆写旧产物，格式能力查询与 `FrameDataSlice<T>` 行为准确，公开头探针编译零泄漏

### Requirement: 清单驱动 ShaderLibrary、ShaderValidator 与真实 Display/Shadow 双后端验证

`ar_rhi` SHALL 支持 `ShaderLibrary::loadManifest()` 与按 `ShaderId` 加载缓存 `.spv`/`.armeta`，并在管线创建前通过 `ShaderValidator` 依据 `DeviceCaps` 与后端映射校验绑定覆盖、PushConstant 预算、颜色输出数与阶段合法性；同份 SPIR-V SHALL 在 1.3 `SetBindingBackend` 与 1.4 `DescriptorHeapBackend` 上通过真实 Display 与分离 `texture2D`/`textureCube` + `samplerShadow`（白边 `ClampToBorder` + `LessOrEqual`）采样对等验收。

#### Scenario: 清单加载路由、Display 与 Shadow/Cube 双后端等价及非法接口前置拒绝验收
- **WHEN** 运行 `rhi-shader-library-load-and-route` 与 `rhi-shader-validator-mismatch-reject`
- **THEN** 从 `shader-manifest.json` + `.armeta` 按 `ShaderId` 加载的 Display 与 Shadow/Cube 着色器在 1.3 Set 与 1.4 Heap 产出等价结果，不兼容的 Push 预算、附件数、阶段或接口哈希在调用驱动建管线前即返回结构化 `core::Error`，Debug Validation + Sync Validation 零错误

### Requirement: 规范化值键 PipelineKey、PipelineCache 预热与动态状态零重建

`ar_rhi` SHALL 通过独立 `PipelineKey` 对管线描述执行逐字段规范化哈希与完整结构等价比对（覆盖后端布局哈希、Shader 身份、排序特化常量、顶点布局、光栅与动态深度偏置、深度模板、多附件格式与混合，排除 viewport/scissor/loadOp/storeOp/clearValue），并支持 `PipelineCache::prewarm()`；改变 viewport/scissor/clear 值不得触发 PSO 重建。

#### Scenario: PipelineKey 逐字段防碰撞与动态视口不重建 PSO 验收
- **WHEN** 运行 `rhi-pipeline-key-dedup-and-collision` 与 `rhi-pipeline-dynamic-viewport-no-rebuild`
- **THEN** 任意管线静态状态变化或动态深度偏置开关变化均产出独立 PSO，乱序特化常量规范化命中同一 PSO，修改视口与裁剪区执行多帧渲染时缓存 PSO 数量不变且输出像素正确

### Requirement: 驱动级持久化 DriverPipelineCache 与安全降级

`ar_rhi` SHALL 提供带 56 字节版本/后端/硬件 UUID/驱动版本/64-bit 载荷哈希头部的 `DriverPipelineCache`，启动时对损坏、截断或跨设备/跨驱动/跨后端缓存安全丢弃并降级为空缓存而不阻断启动，仅在正常 `Device::close()` 时通过同目录临时文件原子替换落盘。

#### Scenario: 驱动缓存读写往返与损坏/错配降级验收
- **WHEN** 运行 `rhi-driver-cache-roundtrip` 与 `rhi-driver-cache-corrupt-and-mismatch-fallback`
- **THEN** 合法缓存落盘后二次启动校验命中并正常建管线，损坏、篡改或头字段错配文件被安全忽略并记诊断后正常启动，无崩溃与资源泄漏

### Requirement: 开发期事务式热重载与在途帧安全退役

`ar_rhi` SHALL 支持候选 SPIR-V 事务式重载与 PSO 候选构建：编译、反射或管线创建任一阶段失败均回滚并保持旧活 PSO 不受影响；候选成功后在帧边界原子切换并将旧 `Pipeline` 与 `ShaderModule` 经 `RetireQueue` 延迟至全部在途 GPU 帧完成后销毁。

#### Scenario: 在途两帧热重载失败保旧与成功无缝切换零告警验收
- **WHEN** 运行 `rhi-pipeline-hot-reload-retire-safety`
- **THEN** 在途两帧期间提交非法候选时旧管线继续稳定输出原像素，提交合法候选后帧边界无缝切换至新像素且旧管线与 Shader 在 GPU 完成后安全回收，Debug Validation 与 Sync Validation 零错误
