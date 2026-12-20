# 渲染 Pass 设计规范

**效果 Pass 在 `ar_render` 中声明资源并通过公开 RHI 录制。** Vulkan 结构、命令和描述符写入由 `ar_rhi` 的 Vulkan 后端实现。GLSL 描述 GPU 上执行的算法及其输入输出。此边界适用于新 Pass 和逐个迁移的旧 Pass。2026-11-29 核对时，现有展示路径仍保留 E1a 的分拆，R2 工作区已有公开 RHI 原语；各效果切换的进度以 [TASK.md](../../TASK.md) 为准。

## 作者可读性

新增或迁移效果遵循[效果开发接口技术方案 §8](../架构重塑/效果开发接口技术方案.md#85-分批执行与退出条件)。C++ 的绘制或派发位置直接展示程序、参数来源、纹理和 Buffer 绑定、输出版本。Shader 顶部直接包含所用参数与缓冲结构，标明条件读取、输入空间和输出。系统从同一声明生成校验与图依赖。评审时从任意一个 Shader 输入反查 C++ 来源，再从任意一次写入追到消费者。下文旧迁移步骤仅供历史对照。

## 一次绘制的调用方向

```mermaid
flowchart TD
    P["render 效果 Pass"] -->|声明读写范围与附件操作| G["render RenderGraph"]
    G -->|下发屏障并调用录制回调| E["同一效果的 record"]
    E -->|绑定 PSO、设置参数、draw 或 dispatch| C["rhi CommandContext"]
    P -->|准备 Shader 与管线描述| L["rhi ShaderLibrary / PipelineCache"]
    S["GLSL → SPIR-V（构建期）"] --> L
    L --> V["rhi 私有 Vulkan 后端"]
    C --> V
    V --> GPU["GPU 执行 Shader"]
```

| 位置 | 拥有的决定 | 调用边界 |
| --- | --- | --- |
| `engine/render/src/passes/<效果>Pass.cpp` | 是否启用、输入输出、格式、清除值、采样语义、Shader 变体、绘制对象与次数 | 同一效果组织声明及录制。使用 Graph 解析的视图及公开 RHI 句柄。简单效果可用函数，持有管线或历史状态时才引入对象。 |
| `ar_render` 的 Graph | 资源版本、子资源范围、读写依赖、屏障计划、录制回调顺序 | 编译阶段依据声明生成 RHI 屏障；执行阶段解析本帧资源。通过绑定表读取的图像和缓冲也进入声明。 |
| `shaders/` 与变体清单 | 顶点变换、深度比较采样、PCF、光照等 GPU 算法，逻辑绑定、常量与 DTO 布局 | C++ 选择变体和提供数据；GLSL 声明并消费接口。场景 Set/Heap 沿用同一 SPIR-V 的既有契约。[Shader 与 PSO 设计](../架构重塑/03-shader与PSO管理.md) |
| `engine/rhi/include/rhi/` | 通用图像/视图、采样器、绑定、Shader/PSO 和命令录制契约 | 对调用方暴露值描述与类型化句柄。Render 选择 PSO 的状态，设备管理实际对象及其退役。 |
| `engine/rhi/src/vulkan/` | 原生对象创建、Set 更新、Heap 偏移/编码、Dynamic Rendering、队列与销毁 | 可出现 `VkImageViewCreateInfo`、`VkSamplerCreateInfo`、`vkCmd*`。后端按资源、绑定、管线和命令组织；新增通用原语时与效果名称解耦。 |

构建依赖保持 `ar_render → ar_rhi`。效果代码仅包含 RHI 公开头，禁止包含 Vulkan/VMA、RHI 私有头或调用 `impl()` 取得后端对象。上层出现 `recordShadowVulkan()` 转发或 RHI 新增 `Device::drawShadow()`，都表明效果职责仍跨越了边界。

## 从现有阴影代码迁移

这里涉及两个 Pass。**ShadowPass 写深度，DeferredLightingPass 读取深度并计算受光程度。** 早期迁移前，`engine/render/src/passes/lighting/ShadowPass.cpp` 只登记写入，`engine/rhi/src/vulkan/passes/ShadowPass.cpp` 写固定 Heap 槽并录制深度绘制，`engine/rhi/src/vulkan/passes/DeferredLightingPass.cpp` 在创建光照布局时创建采样器（现均已随 P4c-2 清退并由 [ShadowPass.cpp](../../engine/render/src/passes/lighting/ShadowPass.cpp) 与 [DeferredLightingPass.cpp](../../engine/render/src/passes/lighting/DeferredLightingPass.cpp) 接管）。迁移按下列顺序分责。

1. **准备资源。** render 的阴影资源持有者按实际在途帧槽保留深度图的逻辑版本；创建或尺寸变化时通过 `ImageStore` 申请 `D32Sfloat` 深度附件兼采样图，按 depth aspect、mip 0、layer 0 取 2D 视图。身份由 `ImageViewHandle` 表达，identity swizzle 由后端填写。光照端复用同一深度版本。物理槽 `kHeapShadowImageBase + frame` 只用于读懂旧实现。[图像接口](../../engine/rhi/include/rhi/Image.h)
2. **选择两种采样语义。** 旧光照代码中的 NEAREST + CLAMP_TO_EDGE 对应普通 GBuffer 读取，可取 `SamplerLibrary::preset(SamplerPreset::PointClamp)`。阴影比较沿用 D32 的过滤能力选择 linear 或 nearest、白色边界、ClampToBorder、LOD 0 和 LessOrEqual。当前 `ShadowCompareLinearClamp` 使用 ClampToEdge，迁移应按实际参数走 `SamplerDesc/getOrCreate`。若调用方缺格式过滤能力查询，补通用格式能力入口；每帧只借用准备好的 sampler。原 `PresentationUtil.h`（已于 T102 清退） · [RHI 采样器](../../engine/rhi/include/rhi/Sampler.h)
3. **声明与录制。** ShadowPass 声明几何输入、Direct 或 Indirect 路径实际读取的缓冲，以及深度写入、清值 1.0、Store。深度 PSO 使用 LessOrEqual 和现有偏置。DeferredLightingPass 声明同一版本的深度采样读；Graph 安排附件写到片元读的屏障。光照 Shader 保留 3×3 PCF。关闭阴影时选择对应光照变体，移除阴影读写依赖。[阴影验收契约](../../openspec/changes/p4b-shadow-free-camera/proposal.md)
4. **区分 Shader 逻辑绑定与后端地址。** 现有光照 Shader 的 `set=0,binding=7` 是 `sampler2DShadow`；R2 全局表公开的 sampled image 和 sampler 是两个独立类别。分别注册 view 与 sampler 并不能直接满足原来的组合绑定。迁移建议由 RHI 管线创建消费经校验的逻辑绑定布局，将同一对 view/sampler 映射到 Set 的组合描述符或 Heap 的资源与采样器；具体布局适配接口随 Phase 3 定稿。映射不兼容时在准备阶段报出 Shader、stage、set/binding，保留上一版可用绑定。以原光照 SPIR-V 实测两条路径后切换。[光照 GLSL](../../shaders/tests/deferred_direct.frag) · [当前绑定接口](../../engine/rhi/include/rhi/Binding.h) · [P5 兼容契约](../../openspec/changes/p5-descriptor-heap-scene/proposal.md)

**Pass 作者看到的录制代码**如下。示例截取 Direct 分支单个 draw；参数由 Graph 回调和 Prepare 提供。所用命令来自当前 [CommandContext.h](../../engine/rhi/include/rhi/CommandContext.h)，效果迁移仍待实施。

```cpp
// render/src/passes/ShadowPass.cpp，Direct 分支录制片段
rhi::ScopedRendering rendering(cmd, depthOnlyRenderingInfo);
cmd.setViewport(viewport);
cmd.setScissor(scissor);
cmd.bindPipeline(shadowDirectPso);
cmd.bindVertexBuffer(0, vertices);
cmd.bindIndexBuffer(indices);
cmd.pushConstants(lightClipFromModel);
cmd.drawIndexed(indexCount, 1, firstIndex, vertexOffset);
```

Direct 的常量匹配 [shadow_direct.vert](../../shaders/tests/shadow_direct.vert)。Indirect 变体读取实例 SSBO 并使用 `lightViewProj`，保留现有全场景投影体筛选和设备绘制数量分批规则。每个 Pass 的 PSO 和绑定在 Prepare 阶段就绪；录制只使用已解析的本帧资源。Graph 执行器统一提交，提交前的借用以及提交后的完成点覆盖图像、视图、管线和间接引用的绑定版本。候选资源准备失败延用原版本，丢弃录制不发布图像终态。

## 实施顺序与验收

- **Display 先走通真实帧。** 先用现有 HDR 输入验证全屏绘制、动态附件、Shader/PSO 及 Set/Heap 绑定，再迁 GBuffer 的多附件与深度。保留 Skybox 的深度及环境读、已有 HDR 的 Load；Overlay 继续在最终输出合成。[04 分册实施顺序](../架构重塑/04-render与RenderGraph.md)
- **阴影按生产者与消费者成对验收。** 固定场景和机位，以 Direct/Indirect、Set/Heap 对照受光区、遮挡区、阴影边界、视锥外投影体及关闭阴影的像素；resize 和两帧在途时核对旧绑定保活。沿用 `sample-directional-shadow-parity` 与 `sample-free-camera-shadows`，记录具体 Validation 消息与 RenderDoc 事件名。
- **清退以真实入口为准。** 从应用帧入口追到 render 的声明和回调，再到通用 RHI 命令与 Shader。检查效果文件的 include、原生类型、固定槽算术、后端分支及构建依赖。旧路径仍有调用者时保留基线，切换并完成对照后清退对应的 `rhi/src/vulkan/passes/` 业务实现。验收应覆盖新增一个由现有原语表达的效果，改动限于 render、Shader、变体清单及相应测试。
- **多节点效果沿用同一边界。** 例如 Bloom 由 render 声明每级 mip 的读写与累加，RHI 复用现有采样、屏障、绘制或 dispatch。以启停、尺寸变化和最后一级 mip 的结果验证声明与执行一致。
