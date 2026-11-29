# R3 技术设计：Shader 工程、单一真源 DTO 与值键 PSO 管线缓存

本设计承接 [03-shader与PSO管理.md](../../../docs/架构重塑/03-shader与PSO管理.md)、[渲染 Pass 设计规范](../../../docs/standards/渲染Pass设计规范.md) 及 R2 评审/架构复核结论，定义 Phase 3 五个增量切片（T69–T73 / P3a–P3e）的模块边界、文件拆分、反射契约与生命周期规则。

---

## 1. 模块依赖与构建拓扑

```mermaid
flowchart TD
    SH["shaders/shared/*.h\n(C++23 & GLSL 双编译)"] --> GLSL["GLSL 源码 + shaders.json"]
    SH --> CPP["ar_rhi / ar_render / tests\n(static_assert 布局锁死)"]
    GLSL --> COMP["scripts/compile_shader.py\n(glslc -> spirv-val)"]
    COMP --> REF["tools/shader_reflect\n(ar_shader_reflect + SDK SPIRV-Reflect)"]
    REF --> META["<id>.spv + <id>.armeta\n+ shader-manifest.json"]
    META --> LIB["rhi::ShaderLibrary + ShaderValidator"]
    LIB --> PSO["rhi::PipelineKey + PipelineCache"]
    PSO --> DC["rhi::DriverPipelineCache\n(<cacheDir>/ar_pso_cache_v1.bin)"]
```

- **离线工具隔离**：`tools/shader_reflect`（可执行 `ar_shader_reflect`）仅在构建期静态编入本机 `$ENV{VULKAN_SDK}/Source/SPIRV-Reflect/spirv_reflect.c`，不进入任何引擎运行时静态库（零运行时依赖、零 vcpkg 改动）。
- **RHI 私有访问硬隔离**：新增内部友元 `engine/rhi/src/vulkan/core/RhiAccess.h`（`struct detail::RhiAccess`），将 R2 公开头中的所有 `impl()` 移入 `private`，保证 `ar_render` / `ar_runtime` / `examples` 在编译期即无法越界获取后端 `Impl`。

---

## 2. 关键接口设计

### 2.1 RHI 公开边界收口（P3a）
1. **格式能力查询（`Capabilities.h` & `Device.h`）**：
   - `FormatFeatures` 位掩码：`Sampled`、`SampledLinearFilter`、`StorageImage`、`ColorAttachment`、`ColorAttachmentBlend`、`DepthStencilAttachment`、`BlitSrc`、`BlitDst`、`TransferSrc`、`TransferDst`。
   - `Device::formatFeatures(Format) const noexcept`：启动期对全部枚举 `Format` 查询 `optimalTilingFeatures` 缓存于定长数组，$O(1)$ 零驱动调用。
   - `ImageFormatQuery{ ImageType, Format, ImageUsage, SampleCount, linearTiling }` → `Device::queryImageFormatSupport(const ImageFormatQuery&) const`：直调 `vkGetPhysicalDeviceImageFormatProperties`，精确返回 `supported`、`maxExtent`、`maxMipLevels`、`maxArrayLayers`、`supportedSampleCounts`，满足“具体图像描述仍需按 tiling/usage/samples 核验”约束。
2. **类型化逐帧数据切片（`rhi/FrameData.h`）**：
   - `template <typename T> struct FrameDataSlice`：持有 `BufferHandle buffer`、`std::uint64_t offset`、`std::uint64_t size`、`std::uint64_t frameIndex`、`std::uint64_t deviceAddress`（若有）及可选 `std::uint32_t uniformSlot`，由 `FrameStagingRing` 或 UBO 缓冲填充，调用方零裸字节偏移，底层可平滑演进 UBO/BDA。
3. **`Device` 子对象关闭顺序契约**：
   - 在 `DeviceInternal.h` 显式固化 `Device::close()` 的销毁顺序注释，并通过 `Device` 内部弱追踪表在 `Device::close()` 时主动先关闭/释放尚未销毁的子 `CommandContext` / `Swapchain`，彻底避免 Release 下的析构顺序悬空指针。

### 2.2 `shaders/shared/` 与 `.armeta` 反射契约（P3a）
- 所有共享头位于 `shaders/shared/`，通过 `AR_SHADER_SHARED_INCLUDE_DIR` 对 C++ 与 `glslc -I shaders` 同源暴露：
  - `SharedPrelude.h`：C++ 使用 `glm::vec2/vec4/uvec4/mat4` 与 `alignas(16)`，`AR_GPU_STATIC_ASSERT` 在 C++ 编译期锁死 `sizeof` 和 `offsetof`；GLSL 映射至原生类型且零裸 `vec3`/`mat3`。
  - `BindlessSlots.h`、`FrameGpu.h`（256B）、`InstanceGpu.h`（160B）、`MaterialGpu.h`（128B）、`LightGpu.h`（128B）、`PushConstants.h`（含 `DisplayPushParams` 32B、`ShadowCubePushParams` 48B，均 `<= 128B`）。
- `.armeta` JSON（伴生每份 `.spv`）：
  ```json
  {
    "schema_version": 1,
    "id": "rhi_display_parity.frag",
    "stage": "fragment",
    "entry": "main",
    "content_hash64": "0x...",
    "interface_hash64": "0x...",
    "push_constant_bytes": 32,
    "color_output_count": 1,
    "local_size": [0, 0, 0],
    "spec_constant_ids": [],
    "bindings": [
      {"set": 0, "binding": 0, "type": "sampled_image", "count": 0, "runtime_array": true}
    ],
    "vertex_inputs": [],
    "dto_checks": []
  }
  ```
- 原子发布：`compile_shader.py` 先将全部脏 Shader 依次跑完 `glslc` → `spirv-val` → `ar_shader_reflect` 写入临时文件，全部通过后再原子替换 `.spv`、`.armeta` 与 `shader-manifest.json`；任一失败返回非零且绝不破坏已发布产物。

### 2.3 `ShaderLibrary` + `ShaderValidator` + 双调用方实测（P3b）
- `ShaderMeta` 扩展完整反射签名字段（`bindings`、`specConstantIds`、`vertexInputLocations`、`colorOutputCount`、`localSize`、`pushConstantBytes`、`interfaceHash64`、`contentHash64`）。
- `ShaderLibrary::loadManifest(const std::filesystem::path& shaderDir)` 解析 `shader-manifest.json` 建立 `ShaderId -> ManifestRecord` 索引；`getOrLoad(ShaderId)` 懒加载 `.spv` + `.armeta`、校验 `spirv_sha256`/魔数、缓存并返回 `ShaderHandle`。
- `ShaderValidator::validateCompute / validateGraphics` 在调 `vkCreate*Pipelines` 之前核对：
  1. 阶段匹配与入口非空；
  2. `pushConstantBytes <= binding.limits().maxPushDataBytes`；
  3. Fragment `colorOutputCount <= desc.colorFormatCount`；
  4. 所有反射 `bindings` 均落在当前 `BindingSystem`（Set 0 binding 0..4）支持的种类与范围，或显式拒绝并标出 `shaderId / stage / set / binding`。
- 真实双调用方验证：
  - `rhi_display_parity.frag`（消费 `DisplayPushParams` + `texture2D` + `sampler`）
  - `rhi_shadow_and_cube_parity.frag`（消费 `ShadowCubePushParams` + 同 binding 0 别名 `texture2D`/`textureCube` + 同 binding 4 别名 `sampler`/`samplerShadow`，使用 `ClampToBorder` + `FloatOpaqueWhite` + `LessOrEqual` 比较采样器）
  两者各自以**同一份 `.spv`** 在 RTX 4060 1.3 Set 与 1.4 Heap 跑通像素/数值对等。

### 2.4 `PipelineKey`、`DriverPipelineCache` 与事务式热重载（P3c–P3e）
- `PipelineKey.h/.cpp`：从 `PipelineCache.cpp` 拆出独立模块，提供公开测试可调的纯 CPU 规范化键构造与等价比较接口，消除填充字节风险。
- `DriverPipelineCache.h/.cpp`：56B 头部校验（`ARPC`、`kSchemaVersion=1`、`BindingBackend`、`vendorId`、`deviceId`、`driverVersion`、`pipelineCacheUuid[16]`、`payloadSize`、`payloadHash64`）；启动期读取失败/不匹配静默回退空 `VkPipelineCache` 并写一条诊断；`Device::close()`（非 `deviceLost`）用同目录唯一临时文件写入并 `MoveFileExW(MOVEFILE_REPLACE_EXISTING)` / `std::filesystem::rename` 原子替换。
- 事务式热重载：`ShaderLibrary::reloadFromSpirv(ShaderHandle target, spirv, meta)` / `PipelineCache::rebuildPipelineWithShader(...)` 先创建候选 `VkShaderModule` + 候选 `VkPipeline`，失败立即销毁候选并返回错误保持原句柄活跃；成功时原地更新映射句柄或返回新句柄并将旧 `VkPipeline`/`VkShaderModule` 推入 `RetireQueue` 等待在途提交完成回收。

---

## 3. 切片验收映射

| 切片 | 任务 | 验收用例 | 环境标签 |
| --- | --- | --- | --- |
| P3a | T69 | `shader-shared-dto-layout-parity`、`shader-reflect-rejects-offset-drift`、`shader-reflect-rejects-push-overflow`、`rhi-format-features-and-access` | 前 3 项纯 CPU/构建工具，第 4 项 `gpu` + Sync Validation |
| P3b | T70 | `rhi-shader-library-load-and-route`、`rhi-shader-validator-mismatch-reject` | `rhi-shader-library-load-and-route` 为 `gpu` + Sync Validation；`mismatch-reject` 为 `gpu` |
| P3c | T71 | `rhi-pipeline-key-dedup-and-collision`、`rhi-pipeline-dynamic-viewport-no-rebuild` | 前者纯 CPU，后者 `gpu` + Sync Validation |
| P3d | T72 | `rhi-driver-cache-roundtrip`、`rhi-driver-cache-corrupt-and-mismatch-fallback` | 全部 `gpu` + Sync Validation |
| P3e | T73 | `rhi-pipeline-hot-reload-retire-safety` | `gpu` + Sync Validation |
