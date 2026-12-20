# RHI 封装与 Pass 开发接口

EffectPass 与 FrameBlackboard 接入后的代码问题、迁移顺序及 Shader Lab 实验见[渲染架构改进与效果实验指南](渲染架构改进与效果实验指南.md)。下文早期候选以各节标注的基线为准。

本设计对应工作区基线 `d77a120`，作为 [RHI 六层分册](02-rhi六层架构.md) 的调用方视角。六层分册描述后端实现，本篇规定开发者在哪一层表达意图、由谁承担生命周期和失败恢复。下表中的入口已在公开头核对。具名资源组和迁移步骤是本次建议，尚待确认。

## 当前建议 · 2026-12-05

按工作区 HEAD `6398a9f` 及当前源码复核，§3、§7 的延迟光照具名映射已经出现在实现中，同时用于格式校验、Graph 声明和 Shader 槽解析。§6 的第一项保留为原试点设计。下一步优先处理多个 Pass 重复的**全屏管线准备**和**采样器所有权**，详见 §8。

## 1. 从调用方选择入口

| 使用者 | 表达什么 | 可以依赖什么 |
|---|---|---|
| Runtime 帧协调器 | 开始帧、取得可呈现图像、驱动 Graph、提交结果与呈现状态 | Device、Swapchain、RenderPipeline；平台窗口停留在组合边界 |
| RenderWorld / 资产上传方 | 长寿命 GPU 镜像、更新范围、候选版本何时可发布 | 资源管理器、Uploader、BindingSystem、完成点 |
| 效果 Pass 作者 | 用哪个 Shader、读哪个子资源、写哪个附件、画多少或 dispatch 多大范围 | PrepareContext、Graph builder、Raster/Compute/TransferContext 和效果私有参数 |
| Graph 编译器与执行器 | 存活的 Pass、资源版本、屏障、瞬态分配、录制作用域 | 通用 RHI 资源描述、状态和 CommandContext |
| Vulkan 后端维护者 | 特性启用、内存分配、命令翻译、描述符布局、提交和物理退役 | 私有 Vulkan/VMA/volk 实现 |

```mermaid
flowchart TD
    Runtime --> World[RenderWorld]
    Runtime --> Graph
    World --> Resources[RHI 资源 / 上传 / 绑定]
    Pass[效果 Pass] -->|声明访问和输出版本| Graph
    Pass -->|类型化录制| Ctx[PassContext]
    Graph -->|屏障与录制边界| Cmd[RHI CommandContext]
    Ctx --> Cmd
    Cmd --> Device[Vulkan 设备与队列]
    Resources --> Device
```

保留值类型 Desc。创建图像或 PSO 时，格式、用途、附件兼容性和采样数决定资源能力或缓存身份，显式填写有价值。已经取得资源后，Pass 通过用途令牌表达“在这个 mip 采样深度”。底层从同一声明准备 view、绑定与同步。普通效果无需知道 heap 字节偏移、set 编号、队列族或 Vulkan layout。Shader 参数结构及效果算法归 render；底层只理解布局和操作，新增效果无需新增同名 RHI 方法。

## 2. 六组服务与所有权

| 服务与接口入口 | 所有者和有效期 | 对上层承诺 |
|---|---|---|
| [Device](../../engine/rhi/include/rhi/Device.h) 与能力 | 组合根独占 Device，访问器返回设备属下服务的借用 | 创建失败带原因；设备级 caps 与具体图像 format/usage/sample 支持分别查询。Set 开发路径与 Heap 产品路径在创建时显式选择，产品资格不足明确失败 |
| [Queue、FrameClock、RetireQueue](../../engine/rhi/include/rhi/Queue.h) | 每个物理队列独立完成进度，Device 驱动回收 | 提交返回 SyncPoint；跨物理队列的使用保留完成点集合。两个逻辑角色共用一条物理队列时共用完成进度 |
| [Image](../../engine/rhi/include/rhi/Image.h)、[Buffer](../../engine/rhi/include/rhi/Buffer.h)、采样器、上传与读回 | 长寿命资源由创建者持句柄；Graph 管瞬态租期，导入者保持外部资源有效。逐帧 staging、异步上传与读回分别有自己的复用时刻 | Image 描述存储，view 限定格式和子资源，sampler 描述采样行为。帧内局部数据按脏范围上传，大资产分候选版本，读回完成后才访问结果 |
| [BindingSystem](../../engine/rhi/include/rhi/Binding.h) | 注册方拥有注销责任；BindingHandle 表达 CPU 身份，shaderIndex 只在相应映射有效期内使用 | 统一 sampled/storage image、buffer、sampler 的逻辑注册。Set 和 Heap 分别落实同一 Shader 槽位语义；旧帧仍引用的物理映射保留到完成 |
| [Shader](../../engine/rhi/include/rhi/Shader.h) 与 [Pipeline](../../engine/rhi/include/rhi/Pipeline.h) | 库和设备缓存持有后端对象，Pass 保存准备好的管线身份 | 构建期 SPIR-V、参数 ABI 校验、兼容状态入 PSO 键。热重载先验证候选并建管线，成功后发布，旧在途版本经退役队列释放 |
| [CommandContext](../../engine/rhi/include/rhi/CommandContext.h)、[Swapchain](../../engine/rhi/include/rhi/Swapchain.h) 与计时 | 录制者独占当前上下文；帧协调器持有获取/提交/呈现协议；GPU 查询结果晚于录制 | Graph 执行器组织 barrier、rendering scope 和标签；绑定管线落实相应全局资源。效果仅获得限定命令集。帧槽按 GPU 完成复用，交换链图像按 acquire 返回的索引使用 |

构建边界沿用 ar_render → ar_rhi → ar_core。Vulkan/VMA 类型留在后端；Scene、资产、ImGui 和具体效果的类型留在上层。现存 RhiSession/Presentation 兼容调用按产品调用方迁移，新增效果从 Graph 入口进入。详细 Shader ABI 与管线缓存见 [Shader 与 PSO 分册](03-shader与PSO管理.md)。

## 3. 一次绑定从哪里来，到哪里失效

以延迟光照读取法线为例。上一 Pass 的写操作产生图版本 RgTexture。光照 Pass 在 setup 对这个版本声明 sampled read，取得 RgSampledTexture；执行器将其解析到具体 view 和映射；录制回调调用 sampledSlot(token)，把得到的整数写入当前 Shader 的 normalSlot。令牌只随本次图的对应 Pass 使用。长期材质可以存由 RenderWorld 管理的已发布映射，前提是帧槽发布与旧版本退役共同维护其有效期。把图令牌或临时 shaderIndex 存进跨帧材质会绕过该协议。

**最先改善的实际调用点是延迟光照。** [GBufferOutputs](../../engine/render/src/passes/common/FrameBlackboard.h) 已定义五个具名字段。[DeferredLightingPass](../../engine/render/src/passes/lighting/DeferredLightingPass.cpp) 将它们转成数组，在 setup 用 i == 4 识别深度，在 record 又按 0 到 4 填回具名字段。五个采样令牌类型相同，调换法线和材质后仍能编译。建议在此文件内保留语义直到最后一次转换。

```cpp
// 候选，属于延迟光照实现文件。两个函数都按字段名映射。
struct LightingGBufferReads {
    RgSampledTexture baseColor, normal, material, emissiveAo, depth;

    static LightingGBufferReads declare(RasterPassBuilder&, const GBufferOutputs&);
    void resolveInto(RasterContext&, gpu::RenderLightingPushParams&) const;
};
```

declare 分别声明四个颜色读取和一个 Depth 读取，resolveInto 填入 baseSlot、normalSlot、materialSlot、emissiveSlot、depthSlot。阴影和环境图根据本次输入单独声明。只查看深度的展示 Pass 只声明深度，避免整组读取拉活本应裁剪的 Pass。仅在另一个效果也使用完全相同的访问集合时考虑共享。代价是一次具名映射和一处对应的像素验证，收益是 setup、屏障输入与 Shader 参数可以逐字段核对。

## 4. 花多少代码写一个新效果

Flower 示例中，把一组资源写在一起、按效果命名 GPU 事件，都有助于阅读。AR Engine 的同类便利性可以用现有 Graph API 达到。以读取深度并写一张 AO 图为例，下面展示两个回调的核心片段；params、工作组常量及管线属于效果，申请输出、错误传播与 prepare 按现有 Pass 范式组织。

```cpp
// setup，假定输出为单 mip、单 layer。
d.depth = builder.readTexture(inputs.depth, rhi::ImageAspect::Depth);
auto written = builder.writeStorageTexture(aoTarget);
d.output = written.token;
outputAo = written.texture;  // 下游读取写后的版本

// record，ctx 为 ComputeContext。图的 Data 只带本次访问令牌。
params.depthSlot = ctx.sampledSlot(d.depth);
params.aoSlot = ctx.storageSlot(d.output);
ctx.bindPipeline(pipeline);
ctx.pushConstants(params);
ctx.dispatchThreads(width, height, 1, groupSizeX, groupSizeY, 1);
```

groupSize 与 Shader 的实际 local size 对齐，Shader 对向上取整覆盖的边缘线程做界限检查。Grid 等光栅效果同理，在 setup 声明颜色写入和真实的深度访问，record 绑定已准备的 PSO、填写效果参数并 draw。若目标颜色保留上一 Pass 的画面，明确选择 Load。全屏三角形顶点数、Grid 几何和深度策略由效果决定。Graph 的标签与计时作用域覆盖整个 Pass。[PassContext 接口](../../engine/render/include/render/graph/PassContext.h)

这里保留三种粒度。简单操作直接调用已有接口。效果内重复且容易接错的资源用具名值对象。涉及注册、注销、失败回滚的公用便利层需要至少核对两个真实调用方的所有权，例如多个 Pass 共同使用同一 sampler 时，应先确定谁拥有注册、谁仅借用、谁在设备关闭前归还。通用的按次序 addSRV/addUAV 构造器会引入第二份资源访问清单，并使未声明访问更难发现，当前建议采用具名令牌方案。

## 5. 提交、发布与异常路径

```mermaid
sequenceDiagram
    participant F as 帧协调器
    participant G as Graph 执行器
    participant C as CommandContext
    participant Q as 物理队列与退役队列
    F->>G: 提供可写帧槽、导入状态与候选版本
    G->>C: 按计划录制并固定正在使用的资源
    alt 成功提交
        C->>Q: 录制借用转为 GPU 完成点
        Q-->>F: 返回完成点
        F->>F: 登记该槽使用与已提交状态
        Q->>Q: 各相关队列完成后回收旧版本
    else 提交前取消
        G->>C: discard 释放录制借用
        F->>F: 保留上次已发布版本及待更新数据
    end
```

- **线程与录制。** 后台资产线程可进入 AsyncUploader 的并发入队入口；由所属线程 flush 和处理图形队列 acquire。单个命令上下文在一次录制期间只有一个录制者。将来并行录制时按 worker 分配上下文，由 Graph 统一提交，沿用同一资源访问声明。
- **完成与发布。** GPU 上传完成、队列间依赖成立、帧槽可写是三个条件。更换纹理时先上传候选，按帧槽发布可访问的绑定；旧映射、view、image 按最后使用点退役。丢弃录制释放该次借用；成功提交后的呈现失败仍须登记 GPU 使用，禁止按未提交工作回滚。
- **调整尺寸与设备丢失。** 零尺寸暂停提交视口工作；重建时按新尺寸创建候选附件和兼容管线，隔离旧交换链代际。可恢复的呈现错误交帧协调器；设备丢失则停止接收新工作，保留首因并进入设备关闭路径，禁止把未知进度当作已完成。关闭时先汇合生产者，处理未提交上下文，再关闭设备属下对象与诊断。
- **错误与诊断。** 外部输入、特性不足、资源耗尽、创建/提交失败经结构化结果返回；断言用于内部不变量。定位 bindless 错采样时，按 Pass 名、逻辑资源与子资源、绑定类型和索引、帧槽及提交完成点追踪。建议仅在启用捕获或诊断时收集逐绑定明细；常规路径保留错误与汇总。CPU 区域计时和 GPU timestamp 分开展示，GPU 结果就绪后读取。Tracy 接入及 RenderDoc 抓帧沿现有诊断入口，不在每次 draw 拼字符串或阻塞读取计时结果。

## 6. 实施与验收建议

**排期（2026-12-03）**：先完成 T94–T96 Runtime 工程并统一评审、T97 人工确认，再实施第 1 项延迟光照私有具名组。第 4 项的实际调用者盘点与入口收口正随 Runtime 推进，但仍被查询/测试消费的旧 RHI 分支不能据此直接删除。第 2 项随 AO/Bloom 等真实计算效果接入；第 3 项在第二个真实调用方出现相同所有权与准备/释放需求后再提共享 helper。当前不新增通用绑定 DSL、参数生成器或多后端 HAL；RHI 公共原语只有在实际资源/view/命令/生命周期能力不足时才另行扩展。

| 顺序 | 改动落点 | 能区分成功与回归的证据 |
|---|---|---|
| 1 | 仅将延迟光照数组改为效果私有具名组，沿用现有 Shader ABI 和管线 | 同场景 Set/Heap 输出与基线对照；分别改变法线和材质，观察对应光照响应；阴影和环境关闭时图中没有多余读取 |
| 2 | 下一个实际计算效果直接用既有 setup/record 与 dispatchThreads | 奇数宽高覆盖最后一行/列，读回数值与参考一致；消费者读取写后的版本；Graph 计划可见正确的 mip/layer 依赖 |
| 3 | 仅在重复准备或释放逻辑有实际调用方时提取共享 helper | 准备中途失败能撤回新注册；多个帧槽在途时旧 sampler/view/槽位有效；重复释放与设备关闭无重复注销 |
| 4 | 随 Runtime 迁移清退旧业务入口 | 从实际可启动应用检查调用链，迁移分支的效果录制落在 render；resize、取消录制、呈现失败保有正确退役记录；同场景像素与现有路径对照 |

先实施第 1 项即可独立验收。第 2 项随实际效果排期，第 3 项按复用证据决定，第 4 项随 Runtime 既定工作推进。衡量便利性的指标是新增效果需要修改的模块数、同一资源用途需要填写的次数以及错误定位所需信息。性能比较采用相同场景、配置和诊断设置，分别观察 CPU 录制时间、描述符更新次数与 GPU 时间。本文未设未经测量的性能门槛，也不改变当前人工里程碑状态。

## 7. 四种开发入口如何取舍

以下比较针对开发者公开能写的代码。Unity 取 URP 扩展入口，UE 取 RDG，OSG 取场景状态与离屏相机，NVRHI 取设备和命令列表；四者承担的职责不同。

| 参考 | 作者实际写什么 | 对 AR Engine 的取舍 |
|---|---|---|
| Unity 6 URP | 复制相机颜色的示例将源纹理存进 PassData，用 UseTexture 和 SetRenderAttachment 告知图读写关系，SetRenderFunc 登记录制回调，回调调用 Blitter。图可裁掉无人消费的输出。[官方示例](https://docs.unity3d.com/6000.0/Documentation/Manual/urp/render-graph-write-render-pass.html) | 保留 setup/record 分离。简单效果直接写这两个短回调；用于显示的输出要接到实际消费者。展示某个附件时按模式声明所需输入。 |
| Unreal Engine RDG | 作者给 FParameters 的具名成员赋值。RDG 遍历其中的图资源字段建立依赖，Shader 绑定也使用这份参数；标量只供 Shader 消费。简单计算 Pass 可以交给 FComputeShaderUtils::AddPass。[RDG 参数与示例](https://dev.epicgames.com/documentation/en-us/unreal-engine/render-dependency-graph-in-unreal-engine) | 最值得借鉴的是一个输入同时服务依赖和绑定。在当前 GLSL bindless ABI 下，slot 本身是整数，无法据此反推出图版本、深度 aspect 或读写权限。先在效果 C++ 侧建立显式映射。 |
| OpenSceneGraph | Node 和 Drawable 可以引用同一个 StateSet，其中可设置纹理和采样单元。离屏示例通过 Camera 的 PRE_RENDER 安排预渲染。[StateSet 接口](https://github.com/openscenegraph/OpenSceneGraph/blob/master/include/osg/StateSet) · [离屏相机示例](https://github.com/openscenegraph/OpenSceneGraph/blob/master/examples/osgprerender/osgprerender.cpp) | 共享材质或固定采样策略适合放在准备阶段，由池或缓存管理。跨 Pass 的读写顺序仍由 Graph 从显式用途推导；从父场景节点继承状态会让同一个 Pass 的依赖随挂载位置变化。 |
| NVIDIA NVRHI | 作者先用 BindingLayout 和具体资源建 BindingSet，再把管线、framebuffer、绑定等组成 GraphicsState，提交给 command list 后 draw。常规 binding set 不可变，其资源保活有明确规则，子资源 view 可由库代建。[教程](https://github.com/NVIDIA-RTX/NVRHI/blob/main/doc/Tutorial.md) · [编程指南](https://github.com/NVIDIA-RTX/NVRHI/blob/main/doc/ProgrammingGuide.md) | 复用“准备稳定状态、录制只填变化量”的做法。AR 已有全局 Set/Heap 和录制借用/完成点协议；为每个 draw 新建一套 binding set 会重复描述资源，也会多出一个保活主体。 |

### 7.1 延迟光照试点如何写

第 3 节的具名组解决位置下标；单独维护 declare 和 resolveInto 两张映射仍有抄错的可能。建议在其内部把五个固定输入写成一张**效果私有的编译期表**。每行由输入成员、aspect 和目标 push 成员组成。下面是候选映射的两行，其余三行同形。列类型分别指向 GBufferOutputs 的纹理成员、RHI aspect 和 gpu::RenderLightingPushParams 的槽成员；表本身不持有任何帧数据。

```cpp
{ &GBufferOutputs::normal, rhi::ImageAspect::Color, &Push::normalSlot },
{ &GBufferOutputs::depth,  rhi::ImageAspect::Depth, &Push::depthSlot  },
```

setup 按同一张表遍历，用输入成员和 aspect 调 readTexture，按行保存本 Pass 的令牌。record 遍历原表，将 sampledSlot 的结果写到该行指定的 push 成员。内部仍可用固定长度数组存令牌，调用方只见具名输入。不能从表推导出的条件保持显式，尤其是可选阴影、IBL、附件 Load/Store 和输出版本。深度 Bias 等标量直接赋值；动态材质纹理继续走既有 bindless 资源组声明。

```cpp
// 候选，展示作者改完后的两处调用；沿用既有 Graph 和 Shader ABI。
d.gbuffer = LightingGBufferReads::declare(builder, inputs.gbuffer); // setup

gpu::RenderLightingPushParams push{};                              // record
d.gbuffer.resolveInto(ctx, push);
// 在这里填光照的 frame、light、sampler 和启用的可选参数。
ctx.bindPipeline(pipeline);
ctx.pushConstants(push);
ctx.draw(3);
```

若成员表让该效果更难单步调试，也可先用五行具名赋值，沿用同一外部调用。成员表的实际收益是修改一个映射只改一行；它仍允许作者把 normal 明确错配给 materialSlot，因此验收必须看有区分度的图像输入。两种实现都只需要 render 私有代码。暂不引入 Shader 参数宏、代码生成、按名字查找资源或公共 Pass 基类。

### 7.2 怎样判断优化值得保留

1. **以 DeferredLighting 做正例。** 必选五项逐项可追溯到图版本、aspect 和 Shader 槽。对固定光源分别改变法线方向和材质粗糙度，使用原路径或已知像素作为参照，配合 Set/Heap 对照，防止两个后端一起接错。关闭 shadow 或 environment 时，相应输入从 Graph 访问清单消失。
2. **以 Display 做反例。** 只显示阴影深度时继续只声明该模式实际读取的纹理。为了共用参数组而声明整套 GBuffer，会影响图裁剪和资源生命周期。Display 与 DeferredLighting 虽然都 draw(3)，也各自保留附件用途和 Shader 参数。[Display 实现](../../engine/render/src/passes/output/DisplayPass.cpp)
3. **控制录制成本。** 映射编译期固定，令牌随 PassData 生存，录制沿用现有上下文。以同一帧的 Pass 数、图访问数、PSO 创建数与描述符更新次数作前后比较；如声称改善 CPU 录制性能，再给同场景采样。简单效果继续使用直接写法，后续第二个真实调用方确有重复时才提取共享工具。

此试点是第 6 节第一项的候选实现。验收通过后再决定是否推广到其他效果；保持现有 Runtime 迁移与人工里程碑顺序。

## 8. 从真实调用方提取全屏效果工具

[Display](../../engine/render/src/passes/output/DisplayPass.cpp) 的 prepare 从第 13 行开始，约 80 行才准备好一条管线和一个 sampler；最终录制只有 bind、push、draw 三个操作。中间的八种展示模式有真实差异，包括阴影深度从 source 读、主深度从 depth 读、某些模式同时需要颜色和深度。把三行录制合并成一行并不能改善新增一个效果的主要成本。[MipChain](../../engine/render/src/passes/common/MipChainPass.cpp)、[Skybox](../../engine/render/src/passes/atmosphere/SkyboxPass.cpp) 和 [DeferredLighting](../../engine/render/src/passes/lighting/DeferredLightingPass.cpp) 都重复加载同一个 fullscreen.vert、加载片元 Shader、构建 GraphicsPipelineDesc 并处理错误。Skybox 有自己的混合状态，MipChain 每级有自己的资源范围。

### 同类代码省在哪里

| 观察对象 | 完整调用链与取舍 |
|---|---|
| Flower 本地源树，editor_grid_pass.cpp | GridPass::onInit 已经准备了混合、描述符布局、管线和采样器布局。renderGrid 在作用域前转换两张图的 layout，并指定颜色附件 Load，作用域内才是较短的绑定与绘制。可借鉴准备一次与作用域名称；Grid 的混合和保留已有颜色都是效果语义。 |
| Chord，4089006 | addFullScreenPass 将全屏顶点 Shader 与片元 Shader、附件格式组合成管线；addComputePass2 将 push 和 dispatch 的固定流程收进 renderer。Bloom 调用点仍明确每轮输入、输出及分派尺寸。AR 可在 Graph 之上提供同样短的入口，保留先声明、后解析槽的时机。[全屏工具](https://github.com/qiutang98/chord/blob/4089006/source/renderer/fullscreen.h) · [计算工具](https://github.com/qiutang98/chord/blob/4089006/source/renderer/compute_pass.h) · [Bloom 调用方](https://github.com/qiutang98/chord/blob/4089006/source/renderer/postprocessing/bloom.cpp) |
| Filament | PostProcessManager 管理内建后处理材质、按需准备程序并提供共享绑定。可借鉴稳定状态集中准备；AR 已有 RenderPipeline 和设备 PSO 缓存，沿用已有所有者即可。[Filament 实现](https://github.com/google/filament/blob/main/filament/src/PostProcessManager.cpp) |

### 建议实现顺序

1. **先统一全屏管线准备。** 在 ar_render 内部引入候选自由函数 prepareFullscreenPipeline，输入现有 PassPrepareContext、片元 Shader ID、颜色格式、调试名及显式混合策略，输出 expected<PipelineHandle, Error>。首批限定现有单颜色附件、单采样、无深度测试的全屏三角形，固定顶点 Shader 和光栅状态，调用同一设备 PSO 缓存。先迁 Display 和 MipChain；Skybox 仅在其预乘混合能原样表达时接入。准备失败保留首因，调用者只在成功后替换已有管线。缓存身份继续覆盖格式、Shader 及混合状态。
2. **统一采样器来源。** [RenderPipeline](../../engine/render/src/RenderPipeline.cpp) 已集中准备并回滚四种共享采样器，独立 Pass 又要处理借用/自行注册两条路径。建议先迁产品调用方和独立用例的组合根，用具名只读视图传入所需槽；独立运行也由小型所有者负责注册和关闭。影子比较采样器的格式能力降级集中保留。迁完调用方再清理 Pass 的自注册分支。失败回滚只注销本次成功注册的项，借用方不能注销；先结束录制并归还借用，再由拥有者注销，物理复用仍受在途完成点约束。
3. **再决定是否简化录制。** 新增简单全屏效果时，准备阶段用一次管线查询，setup 明确源纹理、目标 Load/Store，record 生成类型化 push 常量。若多个效果的录制收尾确实一致，可在 render 内提供 drawFullscreen(ctx, pipeline, params)。这个工具只执行 bind/push/draw，参数按当前 Pass 的令牌解析，不另开 rendering scope。计算效果继续用现有 dispatchThreads；需要统一 prepare/bind/push/dispatch 时按实际调用方提取。GBuffer、间接绘制、影子批次继续使用窄上下文。
4. **Display 的模式分支单独简化。** 如需缩短 setup，可在 Display 文件内把 mode 映射到“源、源 aspect、是否读取主深度”，再统一声明存在的纹理。保留缺输入时的默认槽、主深度与阴影深度的不同目标字段。曝光、色彩编码、相机参数仍由效果提供。

**验收以迁移真实效果为准。** Display 与 MipChain 的调用方应能删除相同的 Shader 加载、错误转发及 PSO 组装代码，而无需改 RHI。对照最终画面、主深度和阴影调试图，以及奇数尺寸逐 mip 输出；若迁 Skybox，专门覆盖混合后的背景。复用同一格式不得引入额外 PSO 创建；改格式或热重载仍走原缓存和退役路径。覆盖独立运行、组合根共享及中途创建失败三种生命周期，再删除旧分支。此处仅为设计，尚无本轮 GPU 或耗时实测。

## 9. RHI → Graph → Pass 的封装盘点

范围覆盖效果准备、图声明、命令录制、GPU 生命周期和可观测性。以下是架构候选清单，排期仍以项目任务队列为准。以 HEAD `6398a9f` 的场景 Pass、展示 Pass、MipChain、Overlay 和公开接口为依据；后续能力列的是引入条件。

| 序 | 能力与归属 | 现状、建议和边界 | 验收或启动条件 |
|---|---|---|---|
| 1 | 全屏 PSO 准备 · render | Display、MipChain、Lighting 和 Skybox 都加载 fullscreen.vert。先合并 Display/MipChain 的准备流程；格式、混合和附件兼容性仍参与真实 PSO 键。 | 改片元 Shader 或目标格式会取得正确管线，相同键复用；创建失败保留原可用管线。 |
| 2 | 具名采样器借用 · render | RenderPipeline 已持有共享采样器，Display、Lighting、Skybox、Overlay 还处理自行注册路径。先明确独立用例的拥有者，再迁移借用接口。 | 独立运行与组合运行均通过；部分注册失败可撤回，关闭时恰好注销一次。 |
| 3 | 间接绘制计划 · render | Shadow 与 GBuffer 都检查同一组设备能力、设备上限，并区分已知条数分批和 GPU count。建议共享一个纯计算函数，输入能力、容量、条数来源与范围，输出合法路径和分批参数。各 Pass 保留自己的资源声明和着色。 | 同一输入在两个 Pass 产生相同批次；覆盖零条、上限边界、非零偏移和 GPU count，保留既有拒绝条件。 |
| 4 | 网格输入范围核验 · render | 两个几何 Pass 都消费顶点、索引和实例缓冲。候选为共享有效字节前缀检查；各 Pass 单独校验它使用的材质、帧或阴影数据。 | 先逐项核对空输入、偏移、stride 和乘法溢出语义；仅合并一致部分。 |
| 5 | 调试展示输入选择 · Display 私有 | 将模式到源图、aspect、是否读主深度的重复分支整理成具名选择结果，保留缺输入的默认槽。 | Final、主深度、阴影深度、颜色加深度模式各自只声明实际读取。 |
| 6 | 全屏录制收尾 · render | 多个 Pass 的 bind/push/draw(3) 一致。可用小函数，但优先级低于准备路径；Overlay 的索引绘制、逐命令 scissor 仍单独录制。 | 两个真实调用方共用且无额外命令、分配或嵌套 rendering scope。 |
| 7 | 子资源和 mip 输出 · Graph / render | 已有范围、读令牌和写后版本。MipChain 已显式读前一级、写下一级。新效果复用此模式；Bloom 等第二个调用方出现时再决定是否提取遍历工具。 | 奇数尺寸、最后一级、resize 及下游消费写后版本正确。 |
| 8 | 附件策略与视口方向 · render | 保留显式 Load/Store、clear、混合与深度比较。多个几何 Pass 的 viewport 换算可按已有投影约定提为具名辅助函数。 | 非零偏移和不对称像素验证方向；Overlay 保留已有颜色，阴影与主深度各自遵守其深度约定。 |
| 9 | 具名 Shader 资源组 · 效果私有 | Lighting 已用同一映射做格式验证、图读取和槽解析。保留成功做法；Display 的单纹理读取仍可直接表达。 | 另一效果确有固定成组访问时才推广；可选资源关闭后不产生额外图依赖。 |
| 10 | 计算命令与参数 · render | 已有类型化 push 和 dispatchThreads。仅当两个计算效果重复整段准备和录制时考虑 Chord 式工具，工作组大小与 Shader 声明仍须一致。 | 边缘线程与间接 dispatch 分别验证，不统一猜测线程组。 |
| 11 | 绑定错误追踪 · Graph / RHI 诊断 | 利用已有图令牌、绑定句柄、Pass 标签和完成点。若错采样难定位，优先补一条按需查询链，把逻辑资源、mip/layer、绑定类型、索引和帧槽连起来。 | 用一个可复现的错绑案例验证能定位；关闭后热路径无逐 draw 字符串拼装。 |
| 12 | 性能统计与读回 · render / RHI | 已有 FrameTelemetry、GpuTimings、ReadbackChannel。效果复用执行器的 Pass 计时，编辑器消费已完成结果。 | 只有现有计数不足以判断瓶颈时才加指标；读取旧帧结果不等待当前帧。 |
| 13 | 逐帧上传与资源替换 · RenderWorld / RHI | 已有 FrameDataSlice、staging、异步上传、绑定系统、退役队列。业务侧负责候选何时发布，底层负责录制借用和 GPU 完成后回收。 | 如出现重复替换代码，先核对提交失败、取消及两帧在途语义，再抽取发布流程。 |
| 14 | 跨帧历史纹理 · render | 为 TAA、时域 AO 等未来效果保留设计点。需要跨帧版本、按视图持有、历史有效性和重建原因；图内瞬态纹理已有独立生命周期。 | 首个时域效果立项时设计，覆盖相机切换、跳帧、resize、未提交帧。 |
| 15 | Shader / PSO / 热重载 · RHI | 设备缓存、Shader 库和参数 ABI 继续作为底层唯一来源；第 1 项只负责组装标准请求。 | 热重载失败保旧，成功后旧对象按在途完成点退役。 |
| 16 | 设备、队列、交换链与 Graph 执行 · RHI / Graph | 已有能力查询、命令上下文、同步与呈现、瞬态池和窄录制接口。它们是上述工具依赖的基础。多队列或多线程优化按负载测量决定。 | 新效果能通过 render 入口接入；当调用方确实需要新硬件操作时，才扩充 RHI 公共接口。 |

**建议执行顺序。** 第一批做 1、2，分别用两个真实调用方验证；第二批优先评估 3、4，可同时减少几何 Pass 重复和能力判定漂移；5 可作为 Display 私有小改。6–11 按实际重复或定位需求推进。12–16 以复用现有能力或出现明确效果需求为主。不要以增加类的数量验收；检查新增一个效果需要触及哪些模块、重复描述几次用途，以及发生失败后资源归谁。

本轮核对入口还包括 [GBuffer](../../engine/render/src/passes/geometry/GBufferPass.cpp)、[Shadow](../../engine/render/src/passes/lighting/ShadowPass.cpp)、[Overlay](../../engine/render/src/passes/output/OverlayPass.cpp)、[PassContext](../../engine/render/include/render/graph/PassContext.h) 和 [FrameTelemetry](../../engine/render/include/render/frame/FrameTelemetry.h)。

## 10. 以 TAA 区分效果调用和底层参数

参考截图中，作者取得当前颜色、深度和历史颜色，逐个转换 D3D12 状态、建 SRV，通过名字逐项设置纹理、历史权重与矩阵，最后创建目标 RTV 并调用 DrawFullScreenTriangle。最后一步确实易读；整个效果仍需作者负责前面的状态和映射。截图不足以判断其后端缓存或性能。

建议提供两种粒度的函数。管线编排者调用具名效果；新效果的作者在 render 内复用全屏或计算工具，显式声明资源与算法参数。以未来 TAA 为例，下面是候选调用外观，现有仓库尚未提供该函数：

```cpp
auto resolved = taa.addToGraph(graph, view, {
    .color = hdr, .depth = depth, .motion = velocity
}, history, settings);
```

- view 提供本视图的矩阵与抖动，settings 提供可调反馈权重；调用者不再逐次填写资源格式、slot、输出尺寸或上一帧矩阵。motion 是 AR 为运动物体提出的输入。
- TAA 内部通过 Graph 声明 sampled color/depth/motion、有效时才读取 previous，并写 next。输入子资源的 aspect 仍在效果中明确；Graph/RHI 落实 view、屏障与绑定。prepare 取得全屏 PSO；record 从本 Pass 令牌填充已校验的 GPU 参数并绘制。
- 每视图历史由跨帧拥有者维护。首帧、切镜、resize 时禁用历史权重；当前写入与历史读取使用独立版本。成功提交才推进历史，丢弃录制保持原版本，旧代按完成点退役。验收覆盖两个视图互不串用和未提交帧重试。
- 先在现有 Display/MipChain 验证共用全屏准备工具，再随 E5 TAA 实现上述效果入口。测试能观察实际读集、效果参数和输出版本；不会因为上层只调用一次函数而失去 GPU 调试证据。


## 11. 效果开发系统与 Shader 组织

**实施入口**　[S1–S4 效果开发接口技术方案](效果开发接口技术方案.md) 定义目标写法、系统边界和逐组验收。下文 FilterChain 为现有过渡实现。

本节是 §8–10 的实施入口。第一批样例是 [BloomPass](../../engine/render/src/passes/postprocess/BloomPass.cpp) 和 [bloom.glsl](../../shaders/postprocess/bloom.glsl)。阅读顺序为效果步骤、Shader 数学、系统实现。后续改造以能独立写出下一个效果为验收目标。

### 11.1 作者与系统的边界

作者能从一处看出本次处理的输入、参数来源、输出和执行顺序。影响画面的选择由作者声明一次，例如哪些资源可选、何时复用前一层、叠加还是覆盖、在哪个空间运算、哪些通道写入历史。系统根据声明检查并执行，禁止猜测缺失输入或自动切换算法。

| 层次 | 作者给出 | 系统承担 |
|---|---|---|
| RenderPipeline | 效果顺序、开关、可选分支及逻辑输出 | 传递每个视图的资源版本，关闭效果绕开无用工作，统一传递失败 |
| 效果 | Shader 变体、具名输入、范围、目标策略、算法参数和步骤 | 组合可复用的全屏、计算或几何操作，处理参数快照与首个错误 |
| 操作实现 | 单源滤波、表面读取、几何批次等具体用途 | 根据同一用途检查形状与格式、声明 Graph 访问、录制时从对应令牌填槽，推导目标尺寸 |
| RenderGraph | 依赖、附件保留策略、导出与副作用 | 校验句柄及版本，推导屏障和资源寿命，裁剪、录制与回滚 |
| RHI | 管线、采样器、队列和设备能力需求 | 缓存、Heap / Set、提交及按真实完成点退役 |
| Shader 构建 | 源文件、阶段、变体和共享参数类型 | 展开编译单元、追踪 include、校验反射、发布和打包 |

校验分时执行。构建期检查参数布局和变体，prepare 检查能力并准备整组管线，构图前检查本帧设置与资源，录制时解析令牌。不得把这些检查挪进每个像素、每个 draw 或只在 Debug 生效。错误应能定位效果、输入名、预期值和实值。生成诊断字符串限定在失败路径。

### 11.2 已有实现与扩展限制

- [FullscreenPipeline](../../engine/render/src/passes/common/FullscreenPipeline.h) 与 [ComputePipeline](../../engine/render/src/passes/common/ComputePipeline.h) 统一准备多条全屏/计算管线。候选句柄全部成功后才一起写回，资源仍属于设备缓存。
- [RenderResources](../../engine/render/src/passes/common/RenderResources.h)、[RenderContext](../../engine/render/src/passes/common/RenderContext.h) 与 [FullscreenPass](../../engine/render/src/passes/common/FullscreenPass.h) 已取代早期过渡的 `FullscreenFilter`/`FullscreenInputs`/`EffectPass`/`FullscreenProgramTraits`/`RasterBindingScope`，提供只读资源视图、唯一可写游标、一次性写入意图、显式局部成员指针绑定（`FullscreenDraw<Push>` / `ComputeDispatch<Push>`）与事务采样器准备（详见 [效果开发接口技术方案](效果开发接口技术方案.md)）。
- Bloom 只给出阈值、软过渡、半径和层间关系，系统填写源视图槽、采样器与目标尺寸，强度在 Display 应用一次（具体数值见 [三层示例](../第二阶段/E1c后处理与展示.md)）。GTAO 与延迟光照通过 `SurfaceInput` 与 `ctx.fullscreen(program)` 的 `bindDepth`/`bindTexture`/`bindBuffer` 显式关联共享 Push 字段。不要为了接口一致把多输入、只读深度、MRT 或计算操作塞入单源滤波。
- 管线准备不能持有某帧的纹理、槽位代次以外的帧状态或借用回调。每帧申请逻辑输出，持久历史由视图所有，按提交成功切换。相机切换、分辨率变化和历史无效时由效果明确指定初始化策略。

### 11.3 Shader 按效果组织

本地 Flower 对照位置为 source/engine/renderer/pass/bloom_pass.cpp、source/engine/graphics/shader.cpp 和 install/shader/。其 Bloom 以同一个 bloom.glsl 和两个宏产生下采样与上采样计算程序。terrain_gbuffer.glsl 借助 VERTEX_SHADER 和 PIXEL_SHADER 分段。GTAO 有独立的 prefilter、evaluate、temporal 入口和 common 文件。借鉴的是浏览方式和明确的编译变体。AR 保持现有离线编译、反射、热重载及打包链路。

1. 默认一个内聚的效果入口使用一个具名 .glsl 文件。紧密配对的顶点与片元可以共文件。共用全屏顶点继续用 fullscreen.vert。多个算法可独立阅读、资源接口差异大、调试与复用边界不同的，按子效果分文件。仅被一个效果使用的函数留在本文件。
2. 源文件名与程序 ID 分离。现有 [清单](../../shaders/shaders.json) 把 bloom.glsl 展开为三个 fragment 程序。编译阶段由清单指定，互斥宏选择入口，零选或多选在编译期失败。每个产物独立反射、缓存、打包，切勿按源文件去重。采样数量、阈值等连续可调参数走运行时数据。
3. 新的变体组语法属于待实施项。先把共用 source、target_env、product、entry 放到组上，组内只列 id、stage 和 defines。展开为现有编译单元后再进入统一校验。保留普通条目。禁止另写一套加载器或在 C++ 再拼一份宏表。编译缓存必须区分阶段、入口、宏、编译选项、目标环境、工具版本及传递依赖。
4. 参数按用途命名，保留 C++ / GLSL 共享布局和反射。开发者应能沿着 settings.threshold → params.threshold → bloom.threshold 到达算法。系统填充字段在共享头标出来源。Shader 文件顶部标明输入输出空间、变体与参数头。F5 重载同源程序时按受影响的整组准备，失败继续使用旧组并报告具体变体。

### 11.4 后续切片与退出条件

| 切片 | 改动与验收 |
|---|---|
| S1 Shader 变体组 | 先走读 scripts/compile_shader.py、清单消费者、反射、安装检查和 F5。用 Bloom 试点，验证展开前后 ID 与参数一致，重复 ID、宏冲突拒绝，改公共 include 只重编依赖者，坏变体保留旧组，安装包可启动。 |
| S2 操作与输入契约 | 对照 FXAA、GTAO 与已有 EffectPass，合并真正等价的准备和绑定代码。用具名 Surface 输入派生声明与绑定，禁止依赖数组顺序。覆盖失效代次、格式尺寸错误、禁用、空步骤、错误发生后无后续登记、重准备失败保旧。迁完消费者再删重复入口。 |
| S3 计算与几何 | 选一个真实计算效果及 GBuffer / Shadow。复用已有 dispatchThreads，保留组尺寸、读写范围和越界保护。几何侧集中校验 Direct / Indirect、容量、能力与字节前缀。保留 Reverse-Z、标准阴影深度、Mask 和透明排序等不同语义。 |
| S4 产品回归 | 核对开启和关闭时的依赖、屏障、热重载、计时标签、Heap 主路径与 Set 对照、安装包及编辑器。比较固定场景像素和相同条件下 GPU 时间。记录新增一个效果的实际修改文件、重复字段及调用路径。 |

每次只迁一个有回归证据的调用链。公共工具保持在 render 私有目录。禁止新增全局效果注册中心、万能基类、隐式资源扫描或第二套 RenderGraph。没有两个相同用途时优先保留效果私有实现。阶段末再统一评审，T131 的运动画质与性能验收仍独立进行。

### 11.5 读一帧时怎样区分新纹理、已有内容和历史

先看 [RenderPipeline](../../engine/render/src/RenderPipeline.cpp) 的生产者和消费者，再看效果调用点。下表描述常规 Final 路径。开关关闭时跳过相应步骤，调试模式只以实际存活的读写为准。

| 步骤 | 主要读取 | 输出从哪里来 | 旧内容怎么处理 |
|---|---|---|---|
| Shadow | 投影体、光源变换，Mask 时还读材质 | 新建 ShadowDepth | 清为 1，标准 Z |
| GBuffer | 可见几何、材质、相机 | 新建四张颜色图和主深度 | 清颜色，主深度清 0，Reverse-Z |
| GTAO Depth | 主深度、相机 | 可选的新建视空间深度链 | 分级写入，不改主深度 |
| GTAO Main → Blur | 深度、法线、相机，可选深度链 | 新建 GtaoRaw，随后读它并写另一张 GtaoFiltered | 两个目标都覆盖，保留主视图输入 |
| DeferredLighting | GBuffer、灯光、可选阴影、IBL 和 AO | 新建 LightingHDR，发布为当前场景 HDR | 首次写入 |
| Skybox | 主深度和天空环境 | 沿用当前 HDR 附件，写出下一版本 | Load 保留前景，合成背景 |
| Sorted Alpha | 透明几何、光照、只读主深度 | 沿用当前 HDR 附件 | Load 后按远到近混合 |
| OIT Accum → Composite | 透明几何与只读主深度，随后采样累积与透射率 | 先新建两张临时图，再合成到当前 HDR | 临时图清空，合成时 Load 原 HDR。与 Sorted Alpha 二选一 |
| Shader Lab | 当前 HDR | 新建 ShaderLabHdr，替换当前 HDR 引用 | 原 HDR 只读 |
| Bloom | 当前 HDR | 新建独立 BloomChain，供 Display 读取 Mip 0 | 降采样覆盖，升采样叠加，原 HDR 保持不变 |
| Display | 当前 HDR 和可选 Bloom | 开 FXAA 时新建 DisplayLdr，否则写调用方目标 | 清目标再输出 |
| FXAA | DisplayLdr | 写调用方目标 | 覆盖 |
| Overlay | UI 顶点、索引与纹理 | 常规路径沿用最终颜色附件 | Load 保留场景，单独 UI 路径可以清屏 |

读 [RgTexture](../../engine/render/include/render/graph/RenderGraphTypes.h) 时分清四件事。

- 同一图代次内，id 表示逻辑纹理。createTexture 创建逻辑资源，物理显存可被池复用。导入的视口、交换链和持久图由外部所有者提供。
- version 表示该图内的写入次序。writeColor 返回同一 id 的新版本。旧句柄不保证保存旧像素。需要同时采样旧图并写新图时，使用独立目标或明确互不重叠的子资源。
- mip 表示同一纹理的分辨率层级。读 Mip 2、写 Mip 1 不涉及上一帧。Load 决定保留目标旧内容，管线混合状态决定怎样合成。两者都不等于把目标作为采样纹理读取。
- previousFrame 仅指经历史所有者保存、下一帧重新导入且通过有效性检查的资源。FrameBlackboard 预留的 history 字段不代表已实现 TAA。graphGen 用来拒绝过期图句柄，不能当成帧号。

三层 Bloom 的同一逻辑纹理依次产生五个版本。v1 写亮点到 Mip 0，v2 读 0 写 1，v3 读 1 写 2，v4 读 2 叠加到已有 1，v5 读更新后的 1 叠加到已有 0。Display 同时读取原 HDR 和 v5 的 0 层。

### 11.6 字段与调用点的可读性验收

这一条适用于整个引擎。评审时先只看调用点，指出输入的含义、来源、读写动作和结果去向，再打开实现确认。若必须进入私有实现才能判断单位、身份、生命周期或覆盖行为，先修正接口。

| 场景 | 约定 |
|---|---|
| 同类型参数紧邻 | 用具名初始化或领域类型，特别是 normal / material、宽高、两个 bool、几个相同类型的 ID。短小的标准数学运算保留常规写法。 |
| 名称依赖上下文 | 在局部循环中可用 mip 和 i，跨阶段字段应写清语义。当前场景颜色、前一帧颜色、上一层降采样结果分别表达。不要给所有字段机械追加相同前缀。 |
| 写入行为 | 在调用点显式表达创建、导入、覆盖、保留混合和发布。单源滤波用 buildNewChain、readMip、overwriteMip、addToMip，写入策略与混合管线类型匹配。 |
| 数值与坐标 | 明确 radiusMeters、rotationRadians、viewNormal、worldPosition、byteOffset、commandCapacity。区分元素数、字节数、可见数和实际发出数。GPU 打包向量的通道含义在共享头定义一次，算法侧使用具名访问。 |
| 资源身份 | 分清对象 ID、紧凑索引、资源句柄、Shader 槽位、帧槽和修订号。若相互传错仍能通过类型检查且后果严重，用现有强类型或窄接口隔离。 |
| 权限与时点 | 明确借用、拥有、待提交、已提交、已呈现和已完成。场景候选与活动状态分开，失败不发布。命令发起方无需知道后台如何回收。 |

迁移时先从真实调用点选取一个错误反例。优先使用类型防止误接，其次用构图校验或有区分度的数值测试。不要为改名破坏已存 JSON、INI、Shader 产物 ID、反射布局或外部脚本。对外契约变更单独安排迁移。
