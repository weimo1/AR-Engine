# E · 让效果作者只写算法和资源关系

[总索引](README.md) · P1 · 已收口（最新定稿见 [效果开发接口技术方案](../效果开发接口技术方案.md)）。以 [RenderContext.h](../../../engine/render/src/passes/common/RenderContext.h)、[FrameBlackboard](../../../engine/render/src/passes/common/FrameBlackboard.h) 和 [RenderPipeline](../../../engine/render/src/RenderPipeline.cpp) 为当前入口。保留 GLSL 构建、布局检查、PSO 缓存，不引入新反射框架。

## 选择哪一个入口

| 目标 | 入口 | 作者负责 |
|---|---|---|
| 一个全屏变换 | FullscreenEffectPass::addPass<Data> | 输入、目标、Shader 和参数 |
| 一次计算 | ComputeEffectPass::addPass<Data> | 访问、工作区域、线程组与越界保护 |
| 多附件、间接绘制、特殊深度 | addRasterPass / addComputePass | 各资源范围和特有的 draw/dispatch |
| 多次工作形成一个效果 | 普通组合类调用上面接口 | 条件、顺序、临时资源和最终输出 |
| 新硬件功能 | 先确认已有 CommandContext 无法表达 | 在 RHI 增加最窄的通用能力，再由 Graph 接入 |

## 第一步，共享透明绘制参数

并排读 [Sorted Alpha](../../../engine/render/src/passes/transparency/TransparentForwardPass.cpp#L190) 与 [OIT](../../../engine/render/src/passes/transparency/OitPasses.cpp#L239)。两处重复校验几何容量、灯、阴影与 IBL，录制阶段又分别组装 RenderTransparentPushParams。先把两者完全一致的部分放进 render/src/passes/TransparentBindings.h 和对应 cpp，避免把材质语义塞进 Graph。

```cpp
// 私有接口示意，沿用现有纹理与缓冲访问令牌。
struct TransparentBindings {
    BufferInput instances, materials, frame, light;
    std::optional<BufferInput> localLights;
    std::optional<TextureInput> shadow;
    std::optional<EnvironmentTokens> ibl;
    TransparentConstants constants;
};
Result<void> validateTransparent(const RenderGraph&, const TransparentSource&);
TransparentBindings declareTransparent(RasterPassBuilder&, const TransparentSource&);
gpu::RenderTransparentPushParams resolveTransparent(
    RasterContext&, const TransparentBindings&, const TransparentSamplers&);
```

- validate 在登记前同步运行，检查数量乘法、可用字节、索引范围、灯数量、阴影格式、环境类型和有限参数。只读逻辑描述，不读取 GPU 内容。零绘制沿用原有跳过语义。
- declare 在 setup 调用一次。把现有 vertex/index、顶点读、片元读、深度采样等访问逐项搬入配套几何与光照声明。保留原阶段和子资源范围。可选输入缺席时不登记虚假读取。实例、材质、帧、灯、IBL、阴影均有明确来源。
- resolve 仅接收本次令牌与冻结参数，缺席项清旗标，存在项用 context 解析。禁止按名称查表、手填槽号或传跨帧 RgTexture。绘制列表采用 [A](01-Graph与帧数据.md) 的快照。
- Sorted 保留 HDR Load、混合和远到近顺序。OIT 保留 Accum 清零、Reveal 清一、独立混合以及 Composite。不要抽成一个充满 if 的基类。先迁 Sorted 做图访问与像素对照，再迁 OIT。两种算法分别对照各自基线，不能要求两者画面逐字节相等。

## 第二步，给全屏实验一个可抄的最小范例

[FXAA](../../../engine/render/src/passes/postprocess/FxaaPass.cpp#L80) 已将设置按次保存。下面是候选增益实验，省略资源准备与错误构造。用现有成员 addPass，record 函数无捕获。候选 GainPush 在共享头定义并做偏移验证。

```cpp
struct GainData { TextureInput color; float gain; };

static void recordGain(FullscreenPassExec& exec, const GainData& d) {
    gpu::GainPush p{};
    p.sourceSlot = exec.id(d.color);
    p.samplerSlot = exec.linearSampler();
    p.gain = d.gain;
    exec.drawFullscreen(p);
}

// 在已 prepare 的效果内，output 是独立且匹配的候选目标。
auto next = output;
auto id = addPass<GainData>(graph, bb.samplers,
    [&] (FullscreenPassSetup& s, GainData& d) {
        d.color = s.read(bb.post.hdrSceneColor);
        d.gain = gain;
        s.writeColor(next);
    }, recordGain);
if (!id) return std::unexpected(id.error());
bb.post.hdrSceneColor = next;
return next;
```

实际实验优先使用 [ShaderLabPass](../../../engine/render/src/passes/postprocess/ShaderLabPass.cpp#L81) 已有入口。先写恒等变换核对输入，之后才加算法。禁用时返回输入，零新增目标。不能把同一个子资源作为同次普通采样与颜色输出。多级 Bloom 每次只声明读写 mip，检查读取与写回版本，奇数尺寸至少为 1。

计算效果使用 [RenderContext::compute](../../../engine/render/src/passes/common/RenderContext.h) 与 `ComputeContext::dispatchThreads` 时传线程尺寸，组数仅换算一次。直接 dispatch 已经收组数。测试 1、7、8、9 与非方形尺寸，Shader 对越界线程做保护。有组内 barrier 时保证相关线程都能到达同步点。

## 第三步，Shader 绑定的长期接口

按职责分三份。业务设置是 CPU 值，PassData 是图的访问令牌，GPU DTO 是共享布局的最终字节。不要将反射得到的字段名当图依赖；同一个 texture 类型无法表明读哪个 mip、什么时候写。先用显式参数组和小型 resolve 函数。等两个以上效果都重复同种映射，再考虑从单一布局表生成 CPU 写入和 Shader 定义。

冷路径按 Shader 身份、变体、目标格式、采样数、深度混合状态和布局申请 PSO；运行时曝光、半径、分辨率等动态值不触发重建。重载先验证 SPIR-V、成员偏移、数组步长、push 大小与绑定兼容性，失败保留上一可用版本。Graph 令牌不进入 PSO 缓存键。

## 验收及回退

1. [场景 Pass 用例](../../../tests/render/test_render_scene_passes.cpp) 加灯数 0/上限/超限、阴影与环境各自缺席、错误视图、混合双面材质、空列表。核对原图读写和 Set/Heap 输出。
2. 同一实例同一帧登记两次，输入 A/B、设置和目标不同。确认结果互不覆盖、登记失败黑板不变、共享采样器无二次注销。对照旧版 FXAA 与 Bloom。
3. 试写新效果时统计修改文件类别、重复绑定代码、每帧分配以及命令数。合格的 Shader Lab 实验不要求改 runtime、rhi 或编辑器主循环。若抽象引入热路径分配或隐藏必要屏障，保留显式 setup 和已验证的底层入口。
