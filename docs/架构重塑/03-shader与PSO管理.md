# 03 — Shader 工程、单一真源 DTO 与 PSO 管线缓存架构

版本：v1.0（模块设计草案） · 更新：2026-11-28 · 上位总纲：[全引擎架构重塑总方案](全引擎架构重塑总方案.md) · 依赖基础：[01-core与内存并发](01-core与内存并发.md)、[02-rhi六层架构](02-rhi六层架构.md)

本文是全引擎架构重塑的第 3 份分模块详细设计，面向 Shader 编译管线（[shaders/](../../shaders/shaders.json)、[ArShaders.cmake](../../cmake/ArShaders.cmake)）与 RHI Layer 5（`ShaderLibrary`、`PipelineCache`、`DriverPipelineCache`）进行工程级收口。核心目标是：**消除 CPU/GLSL 双份结构漂移、彻底废除 `PipelineKind` 硬编码枚举与手工加载 `.spv` 字节、建立规范化值键 PSO 缓存与驱动级磁盘缓存，并为 1.3 Set / 1.4 Heap 双绑定及开发期无闪退热重载打通全链路。**

---

## 1. 现状审计与重塑目标

| 现存痛点 | 实测代码位置 | 重构目标 |
| --- | --- | --- |
| **CPU / GLSL 布局双份维护** | [static_scene_types.glsl](../../shaders/common/static_scene_types.glsl) 与 C++ 侧手工镜像结构体 | 建立 `shaders/shared/` C++/GLSL 双编译单一真源 GPU DTO + 构建期 `SPIRV-Reflect` 偏移/步幅/绑定自动校验 |
| **应用层手读 `.spv` 塞进 RHI** | `QueryConfig` 里的 `deferredLighting`、`staticIndirect`、`overlayShaders` 直接传 `std::vector<uint32_t>` | 全部收口至 `rhi::ShaderLibrary`，Pass 仅凭逻辑 `ShaderId`（`core::NameId`）获取 `ShaderHandle` |
| **硬编码 `PipelineKind` 与零缓存** | [PresentationPasses.cpp](../../engine/rhi/src/vulkan/PresentationPasses.cpp)、[ShadowPass.cpp](../../engine/rhi/src/vulkan/passes/ShadowPass.cpp)、[OverlayDraw.cpp](../../engine/rhi/src/vulkan/OverlayDraw.cpp) 各自调 `vkCreateGraphicsPipelines(..., VK_NULL_HANDLE, ...)` | 废除 `PipelineKind`；统一由 `PipelineCache` 基于规范化值结构体 `GraphicsPipelineDesc` / `ComputePipelineDesc` 查表复用，并接入持久化 `DriverPipelineCache` |
| **无构建期接口守卫** | [ArShaders.cmake](../../cmake/ArShaders.cmake) 当前仅跑 `glslc` → `spirv-val`，未校验绑定槽与 PushConstant 契约 | 扩展构建管线增加 `SPIRV-Reflect` 阶段，产出伴生接口元数据 `.armeta` 与内容哈希 `contentHash64`，违规在编译期即拦截 |

### 继承约束

- 严格遵守 [ADR-0002 GLSL → SPIR-V](../adr/0002-Shader采用GLSL与SPIR-V.md) 与 [ADR-0007](../adr/0007-基础构建与第三方依赖选型.md)：保持 GLSL 为源码语言、`glslc` + `spirv-val` 为工具链，不私自切换 HLSL/Slang。
- 严格遵守全局**“一概念一封装、一职责一文件”**纪律：共享 DTO、反射器、ShaderLibrary、PipelineKey、PipelineCache、DriverPipelineCache 各自独立成小文件。

---

## 2. 目录结构与文件细粒度拆分

```text
shaders/
├── shared/                              # 【新增】C++23 & GLSL 双编译单一真源（零外部依赖）
│   ├── SharedPrelude.h                  # 跨语言类型/对齐/打包宏桥接（杜绝裸 vec3 陷阱）
│   ├── BindlessSlots.h                  # Shader 逻辑绑定常量及默认槽
│   ├── FrameGpu.h                       # 相机矩阵、Reverse-Z 参数、时间、视口尺寸 DTO
│   ├── InstanceGpu.h                    # GPU-Driven 实例变换、法线矩阵、包围盒、绘制参数 DTO
│   ├── MaterialGpu.h                    # 128B PBR 材质参数与 Bindless 纹理索引 DTO
│   ├── LightGpu.h                       # 方向光/点光/聚光/IBL 环境索引 DTO
│   └── PushConstants.h                  # ≤128B 通用 PushConstant 结构体与最大尺寸约束
├── common/                              # 纯 GLSL 公共算法头
│   ├── bindless_access.glsl             # 复用现有逻辑绑定的采样辅助
│   ├── reverse_z.glsl                   # 保留
│   └── environment_math.glsl            # 保留
├── passes/                              # 按渲染效果组织的 GLSL 源码（shadow/gbuffer/lighting/post/...）
└── shaders.json                         # 显式受控变体清单（禁止无界宏笛卡尔积）

engine/rhi/include/rhi/
├── Shader.h                             # ShaderId、ShaderStage、ShaderMeta、ShaderLibrary 接口
└── Pipeline.h                           # GraphicsPipelineDesc、ComputePipelineDesc、PipelineCache 接口

engine/rhi/src/vulkan/pipeline/          # 单职责私有实现（每文件目标 <350 行）
├── ShaderLibrary.cpp                    # 清单读取、.spv/.armeta 加载、VkShaderModule 缓存与退役
├── ShaderValidator.h/.cpp               # 加载期元数据核验（绑定后端、PushConstant、格式兼容）
├── PipelineKey.h/.cpp                   # 规范化字段哈希与逐字段严格等价比较（杜绝 padding 脏字节）
├── DriverPipelineCache.h/.cpp           # VkPipelineCache 磁盘封装（UUID/驱动校验 + 原子临时文件替换）
└── PipelineCache.cpp                    # 内存 PSO 查表、创建、预热、热重建与 RetireQueue 联动
```

---

## 3. 子系统 1：`shaders/shared/` C++/GLSL 双编译单一真源

### 3.1 `SharedPrelude.h` 跨语言契约

为了让 C++23 与 GLSL 共享同一份 GPU 数据结构且**编译期锁死 std430 / scalar 内存布局**，所有 `shaders/shared/*.h` 必须严格遵守以下规则：

1. **禁止出现裸 `vec3` / `mat3` 字段**：统一以 `vec4` / `uvec4` 或显式标量 + 显式 `pad` 填满 16 字节边界，彻底规避 std140/std430 在不同驱动上的三元向量对齐陷阱。
2. **双编译宏桥接**：
   ```cpp
   // shaders/shared/SharedPrelude.h
   #if defined(__cplusplus)
     #pragma once
     #include <cstdint>
     #include "core/Math.h"
     #define AR_SHARED_NAMESPACE_BEGIN namespace ar::gpu {
     #define AR_SHARED_NAMESPACE_END   }
     using ar_uint  = std::uint32_t;
     using ar_int   = std::int32_t;
     using ar_vec2  = glm::vec2;
     using ar_vec4  = glm::vec4;
     using ar_uvec4 = glm::uvec4;
     using ar_mat4  = glm::mat4;
     #define AR_GPU_STRUCT(Name) struct alignas(16) Name
     #define AR_GPU_STATIC_ASSERT(expr, msg) static_assert(expr, msg)
   #else
     #define AR_SHARED_NAMESPACE_BEGIN
     #define AR_SHARED_NAMESPACE_END
     #define ar_uint  uint
     #define ar_int   int
     #define ar_vec2  vec2
     #define ar_vec4  vec4
     #define ar_uvec4 uvec4
     #define ar_mat4  mat4
     #define AR_GPU_STRUCT(Name) struct Name
     #define AR_GPU_STATIC_ASSERT(expr, msg)
   #endif
   ```
3. **双保险校验机制**：
   - **C++ 编译期**：紧跟结构体的 `AR_GPU_STATIC_ASSERT(sizeof(MaterialGpu) == 128 && offsetof(MaterialGpu, textureSlots0) == 64, ...)` 立即校验 C++ ABI 布局。
   - **Shader 构建期**：`SPIRV-Reflect` 从最终 `.spv` 反射出每个 Block/PushConstant 的精确字节偏移与数组步幅，与 DTO 期望布局逐字段比对；只要任一成员漂移 1 字节，**构建当场报错失败**。

### 3.2 Set 与 Heap 共用同一份场景 SPIR-V

保留 [P5 场景绑定契约](../../openspec/changes/p5-descriptor-heap-scene/proposal.md)。效果 Shader 声明逻辑 set/binding，包含逐帧视图 UBO、实例/材质 SSBO 与纹理、采样器。Set 后端按声明绑定；Heap 创建管线时用 `VkShaderDescriptorSetAndBindingMappingInfoEXT` 映射同一接口，逐帧数据显式选取槽位。`bindless_access.glsl` 可复用采样表达式，后端选择不触发场景 Shader 重编。

验收固定相机与输入，先跑 Display，再跑带视图 UBO 的间接绘制。两条路径记录同一阶段的 SPIR-V 内容身份，并对照像素、剔除结果和连续两帧不同视图参数。

---

## 4. 子系统 2：离线编译、反射核验与内容身份管线

```mermaid
flowchart LR
    SRC["GLSL + shaders/shared/*.h\n+ shaders.json"] --> GLSLC["glslc\n(-I shaders/ + 宏定义 + target-env)"]
    GLSLC --> VAL["spirv-val\n(合法性校验)"]
    VAL --> REF["ar_shader_reflect\n(SPIRV-Reflect 反射与规则核验)"]
    REF --> HASH["计算 contentHash64\n(源码/传递include/宏/工具版本/字节)"]
    HASH --> OUT["产出 <id>.spv + <id>.armeta\n+ shader_manifest.json"]
    OUT --> LIB["运行时 rhi::ShaderLibrary"]
```

### 4.1 构建期强制核验规则（`ar_shader_reflect`）

接入轻量单文件开源库 **Khronos SPIRV-Reflect**（仅构建期命令行工具 `ar_shader_reflect.exe` 链接，不增加引擎运行时体积），对每份通过 `spirv-val` 的 `.spv` 执行 5 项硬核验：

1. **绑定布局合规性**：
   - 构建期记录并核对描述符的 set、binding、种类、数量、使用阶段和 push 范围。加载/建管线时依据真实 `DeviceCaps` 核验 Set 布局或 Heap 映射的完整覆盖、偏移及上限。
2. **Push 数据守卫**：构建期检查项目约定的 128B 预算。运行期还须校验实际后端限制和映射占用的范围。
3. **共享 DTO 成员偏移核验**：若 Shader 引用 `shaders/shared/` 中的受检 Block/PushConstant，逐成员比对 `offset`、`size`、`arrayStride`、`matrixStride`。
4. **阶段 IO 提取**：提取 Vertex Input（`location` / `format`）、Fragment Output（颜色附件个数与类型：float/int/uint）、Compute `local_size_x/y/z` 与 Specialization Constant IDs，写入伴生元数据 `.armeta`。
5. **内容身份防陈旧（`contentHash64`）**：采用 `core::Hash64` 对「主源码 + 全部传递 `#include` 字节 + 编译宏 + `target_env` + `glslc` 版本 + 最终 SPIR-V 字节」生成 64-bit 内容身份；编译失败返回非零且**不覆写旧产物目录**，防止把过时 `.spv` 当成新版本混过验收。

### 4.2 变体治理原则（防组合爆炸）

- `shaders/shaders.json` 仍为显式受控变体清单（例如 `deferred_ibl`、`deferred_ibl_shadow`），拒绝无约束宏开关笛卡尔积。
- **静态变体 vs 特化常量（Specialization Constants）分工**：
  - 改变资源接口或算法的大分支按显式清单编译；既有场景 Shader 的 Set/Heap 选择在运行时映射。
  - 数值/轻量布尔开关（如 PCF 核半径、DebugView 分支、AlphaTest 阈值模式、Compute Group 尺寸）→ 优先使用 **Vulkan Specialization Constants**，复用同一份 SPIR-V 产物。

---

## 5. 子系统 3：`rhi::ShaderLibrary`

`ShaderLibrary` 归属 `rhi::Device`（通过 `device.shaders()` 访问），彻底接管 Shader 资产索引与 `VkShaderModule` 生命周期：

```cpp
namespace ar::rhi {

using ShaderId = core::NameId; // 编译期/运行期 64-bit 名称 ID，如 "gbuffer.vert"

struct ShaderMeta {
    ShaderId id{};
    ShaderStage stage = ShaderStage::Vertex;
    std::uint64_t contentHash64 = 0;
    std::uint32_t pushConstantBytes = 0;
    std::uint32_t colorOutputCount = 0;       // Fragment 阶段有效
    std::array<std::uint32_t, 3> localSize{}; // Compute 阶段有效
    std::uint64_t interfaceHash64 = 0; // 反射签名的查表键，命中后比较完整签名
};

class ShaderLibrary {
public:
    // 启动时加载部署目录的 shader_manifest.json（建立 ShaderId -> 路径/元数据索引）
    [[nodiscard]] std::expected<void, core::Error>
    loadManifest(const std::filesystem::path& shaderDir);

    // 按逻辑 ID 取得共享产物，后端映射在建管线时解析
    [[nodiscard]] std::expected<ShaderHandle, core::Error>
    getOrLoad(ShaderId id);

    // 显式从内存字节注册（单元测试与热重载候选路径专用）
    [[nodiscard]] std::expected<ShaderHandle, core::Error>
    createFromSpirv(std::span<const std::uint32_t> spirv, const ShaderMeta& meta);

    [[nodiscard]] const ShaderMeta* findMeta(ShaderHandle handle) const noexcept;
    void destroy(ShaderHandle handle); // 走统一 RetireQueue 延迟释放 VkShaderModule
};

} // namespace ar::rhi
```

- **产物身份**：同一逻辑阶段及算法变体解析到固定 SPIR-V 字节与反射元数据。设备后端决定如何建管线与绑定资源。
- **元数据前置拦截**：若 Pass 声明的颜色附件个数小于 Fragment Shader 反射出的 `colorOutputCount`，或 PushConstant 超限，`PipelineCache` 在调用 `vkCreateGraphicsPipelines` 前直接返回清晰结构化 `core::Error`，不等驱动黑盒报错。

---

## 6. 子系统 4：值键 `PipelineCache` 与持久化 `DriverPipelineCache`

### 6.1 纯值语义管线描述（`Pipeline.h`，彻底废除 `PipelineKind`）

```cpp
namespace ar::rhi {

struct SpecializationEntry {
    std::uint32_t constantId = 0;
    std::uint32_t valueBits = 0; // bit_cast<uint32_t>(int/uint/float/bool)
};

struct GraphicsPipelineDesc {
    ShaderHandle vertexShader{};
    ShaderHandle fragmentShader{};            // 深度-only Pass（如 ShadowPass）可为空
    std::vector<SpecializationEntry> vertexSpecs;
    std::vector<SpecializationEntry> fragmentSpecs;

    VertexInputLayout vertexInput{};          // 空表示全屏三角形或 SSBO Vertex Pulling
    PrimitiveTopology topology = PrimitiveTopology::TriangleList;
    RasterState raster{};                     // cullMode, frontFace, depthBias, polygonMode
    DepthStencilState depthStencil{};         // Reverse-Z 默认 depthCompare = GreaterOrEqual
    std::array<BlendState, 8> colorBlends{};  // 按 colorFormatCount 有效
    std::array<Format, 8> colorFormats{};     // Dynamic Rendering 颜色附件格式列表
    std::uint32_t colorFormatCount = 0;
    Format depthFormat = Format::Undefined;
    Format stencilFormat = Format::Undefined;
    SampleCount samples = SampleCount::Count1;
    std::uint32_t viewMask = 0;               // 0 表示普通单视图，预留 Multiview
    const char* debugName = nullptr;
};

struct ComputePipelineDesc {
    ShaderHandle computeShader{};
    std::vector<SpecializationEntry> specs;
    const char* debugName = nullptr;
};

} // namespace ar::rhi
```

- **默认动态状态**：所有 Graphics PSO 统一启用 `VK_DYNAMIC_STATE_VIEWPORT` 与 `VK_DYNAMIC_STATE_SCISSOR`（以及按需 `DEPTH_BIAS`）。因此**拖拽编辑器视口或缩放窗口永不触发 PSO 重建！**
- **不进入 PSO 键的状态**：`LoadOp`/`StoreOp`、`ClearValue`、图像当前 `ImageLayout` 全部属于 `CommandContext::beginRendering` / `RenderGraph`，绝不污染 PSO 键空间。

### 6.2 规范化键与防碰撞（`PipelineKey.h/.cpp`）

- 严禁直接对 C++ `struct` 做原始内存字节哈希（防填充字节随机垃圾）。
- `PipelineKey::fromGraphics(desc, shaderLibrary, deviceCaps)` 将以下规范化序列逐字段喂入 `core::HashBuilder`：
  1. `kPipelineKeySchemaVersion`（字段演进时递增）
  2. 设备内的绑定后端、完整规范化布局/Heap 映射（含阶段、范围、索引及步长）、有效动态状态集合与影响创建的旗标；设备常量限制在本设备缓存作用域。
  3. 各阶段的 Shader 产物身份、入口名与排序后的特化常量。
  4. `vertexInput` 有效槽与属性列表、`topology`、`raster`、`depthStencil`、`samples`、`viewMask`
  5. `colorFormatCount` 范围内的 `colorFormats[0..N)` 与 `colorBlends[0..N)`、`depthFormat`、`stencilFormat`
- 哈希命中后必须再次执行完整规范化结构体的 `operator==` 比对，保证零哈希碰撞误绑。
- 回归：同一设备和 Shader，仅改变 Heap 映射或启用动态 depth bias 时分别得到不同 PSO；改变 viewport 尺寸、clear 值时复用已有 PSO。

### 6.3 驱动级磁盘缓存（`DriverPipelineCache.h/.cpp`）

包装单一设备级 `VkPipelineCache`，显著压缩冷启动之后的管线编译耗时：

```text
磁盘文件格式：<cacheDir>/ar_pso_cache_v1.bin
+-------------------------------------------------------------------+
| Magic ("ARPC", 4B) | SchemaVersion (4B) | BindingBackend (4B)     |
| VendorID (4B) | DeviceID (4B) | DriverVersion (4B)                |
| PipelineCacheUUID (16B) | PayloadSize (8B) | PayloadHash64 (8B)   |
+-------------------------------------------------------------------+
| Raw vkGetPipelineCacheData() Payload (PayloadSize bytes)          |
+-------------------------------------------------------------------+
```

- **读取安全纪律**：校验文件头全部字段与 `PayloadHash64`；任何不匹配（换显卡、升驱动、文件截断、跨后端）均丢弃文件、记录一次 `INFO`/`WARN` 并以空 `VkPipelineCache` 正常启动，绝不报错阻断。
- **保存安全纪律**：绝不在渲染主循环帧中落盘；仅在 `Device::close()`（所有管线创建已汇合后）写入同目录唯一临时文件并原子替换目标路径；目录不可写时仅记录一次诊断事件。

### 6.4 预热（Prewarm）与开发期事务式热重载

1. **受控预热**：`RenderGraph` 初始化或场景加载期，各效果 Pass 将本场景所需的 `GraphicsPipelineDesc` / `ComputePipelineDesc` 清单提交给 `PipelineCache::prewarm(descs)`，把首帧编译抖动前置消化。
2. **开发期事务式热重载（绝不黑屏、绝不毁坏在途帧）**：

```mermaid
sequenceDiagram
    participant DEV as 开发者 / Editor 按钮
    participant BG as Background Worker (glslc + reflect)
    participant LIB as rhi::ShaderLibrary
    participant PSO as rhi::PipelineCache
    participant PASS as render Pass (主线程帧边界)
    participant RET as rhi::RetireQueue

    DEV->>BG: 请求重载 "deferred_ibl_shadow.frag"
    BG->>BG: glslc -> spirv-val -> ar_shader_reflect
    alt 编译或反射校验失败
        BG-->>DEV: 返回精确源码行号 Error；旧管线纹丝不动
    else 候选产物合法
        BG-->>PASS: MainThreadInbox 投递候选 SPIR-V + ShaderMeta
        PASS->>LIB: createFromSpirv() -> candidateShaderHandle
        PASS->>PSO: getOrCreateGraphicsPipeline(descWithCandidate) -> candidatePso
        alt 管线创建成功
            PASS->>PASS: 帧边界原子切换 activePso = candidatePso
            PASS->>RET: retire(oldPso) + retire(oldShader) 等 GPU 完成后回收
        else 管线创建失败
            PASS->>RET: 立即销毁 candidateShader；保留 activePso
        end
    end
```

---

## 7. Phase 3 切片实施顺序与验收清单

对应总纲 **Phase 3**，拆为 5 个全绿增量切片：

| 切片 | 内容 | 核心新增验收用例 |
| --- | --- | --- |
| **P3a：`shaders/shared/` + 反射校验** | 落地 `SharedPrelude.h`、`BindlessSlots.h`、`MaterialGpu.h`、`InstanceGpu.h`、`FrameGpu.h`；接入 `ar_shader_reflect`（SPIRV-Reflect）到 `compile_shader.py` 与 `ArShaders.cmake` | `shader-shared-dto-layout-parity`、`shader-reflect-rejects-offset-drift`、`shader-reflect-rejects-push-overflow` |
| **P3b：`rhi::ShaderLibrary`** | 落地 `Shader.h`、`ShaderLibrary.cpp`、`ShaderValidator.cpp`；支持 `shader_manifest.json`、逻辑 `ShaderId` 与 共享产物及后端映射校验 | `rhi-shader-library-load-and-route`、`rhi-shader-validator-mismatch-reject` |
| **P3c：`PipelineKey` + `PipelineCache`** | 落地 `Pipeline.h`、`PipelineKey.cpp`、`PipelineCache.cpp`；废除 `PipelineKind`，支持 Graphics + Compute 值键复用与动态 Viewport/Scissor | `rhi-pipeline-key-dedup-and-collision`、`rhi-pipeline-dynamic-viewport-no-rebuild` |
| **P3d：`DriverPipelineCache` 磁盘持久化** | 落地 `DriverPipelineCache.cpp`（头部 UUID/驱动校验 + 哈希校验 + 原子临时文件保存） | `rhi-driver-cache-roundtrip`、`rhi-driver-cache-corrupt-and-mismatch-fallback` |
| **P3e：事务式热重载闭环** | 演练在途两帧时替换 Shader/PSO：验证失败回滚保旧、成功无缝切换、旧 PSO 在 `RetireQueue` 安全释放无 Validation 警告 | `rhi-pipeline-hot-reload-retire-safety` |

---

## 8. 需确认的局部设计点

1. **SPIRV-Reflect 接入方式**：仅作为离线构建工具 `ar_shader_reflect` 静态编入（零运行时二进制体积增长），在 `ArShaders.cmake` 构建阶段产出 `.armeta` 与 `shader_manifest.json`。
2. **默认动态状态集合**：所有 Graphics PSO 默认开启 `Viewport` + `Scissor` 动态状态，彻底避免视口拖拽与窗口缩放重建管线。
3. **绑定兼容性**：复用 P5 已确认的场景 SPIR-V。仅当具体新特性无法由现有映射表达时，另提有能力条件、兼容基线与对照验收的变体。
