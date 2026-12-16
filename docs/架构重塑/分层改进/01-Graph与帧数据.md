# A · 延迟录制时数据归谁

[总索引](README.md) · P0 · 候选。Core 提供现有 FrameLinearArena，图负责本次登记数据。首批不改 Vulkan、Shader 或绘制顺序。

## 代码证据与故障模型

[RenderGraph::addPassImpl](../../../engine/render/include/render/graph/RenderGraph.h#L274) 把 PassData 和录制函数存入 arena，同步执行 setup。回调对象按值复制不延长它内部 span 指向的数组寿命。[GBuffer Direct](../../../engine/render/src/passes/geometry/GBufferPass.cpp#L221)、[Sorted Alpha](../../../engine/render/src/passes/transparency/TransparentForwardPass.cpp#L290)、[OIT](../../../engine/render/src/passes/transparency/OitPasses.cpp#L363) 延迟遍历数据。当前 [FrameWorkState](../../../engine/runtime/src/RuntimeRenderer.cpp#L941) 在 endFrame 前存活，未证明当前主循环发生悬空。危险场景是调用者在局部函数内建表，返回后改写或销毁 vector，再执行 Graph。

具体划分如下。

| 内容 | 存储和截止点 |
|---|---|
| 设置、矩阵、小型计数、PSO 句柄值 | 按次复制到 PassData，底层 PSO 按 RHI 规则保活 |
| Draw 命令序列 | 在登记时冻结，图持有只读快照，录制完成并 clear 后可释放 |
| Buffer、Texture、访问令牌 | Graph 版本和本 Pass 范围内有效，不能跨图缓存 |
| 实际 GPU 对象和上传区 | 由 RHI 或 RenderWorld 持有，按提交完成点回收，CPU arena 不能替代 GPU 保活 |

## 建议最小接口

放在 render/include/render/RenderGraph.h，分配细节沿用 allocateArenaRaw。首版只做复制，禁止把任意含借用指针的类型视为深复制安全。

```cpp
// 候选，构造私有。只给列入白名单的自包含命令类型使用。
template<class T> class FrameArray {
    friend class RenderGraph;
    std::span<const T> values_;
    GraphIdentity owner_;
public:
    FrameArray() = default;
    [[nodiscard]] size_t size() const noexcept;
};

template<class T>
Result<FrameArray<T>> RenderGraph::copyToFrame(std::span<const T> source);

template<class T>
std::span<const T> RasterContext::readArray(const FrameArray<T>& data);
```

GraphIdentity 由图实例身份与 generation 组成。复用现有身份机制时先验证两张图同代能否区分。禁止仅凭代数相等通过。readArray 在访问前检查归属，错图或过期沿用上下文错误通道，返回空范围且整次执行失败。空输入不分配，合法空列表也绑定本图。对象可默认构造以适配 PassData，未初始化值不可读取。

- 只允许 trivially copyable 且经审核不含间接借用的 SceneDrawCommand、TransparentDraw 等。检查 count × sizeof(T) 溢出、对齐、arena 空间和图可登记状态。拷贝前验证索引范围。分配失败返回现有资源错误，带 Pass 名与申请字节，不能降成空绘制。
- 优先在 addRasterPass 前完成复制，失败时不推进输出版本。setup 内失败沿用 graph.setupError，整图取消，禁止继续执行部分登记。输出先放候选变量，确认登记成功后再写黑板。
- record 只捕获 PSO 等稳定值，循环读取 `ctx.readArray(data.draws)`。清除原 inputs 整包捕获，逐一检查嵌套 span、string_view、指针与 this。单纯把 span 搬入 PassData 无效。
- 复用 graph.clear() 的析构流程，再由帧槽所有者 reset arena。取消帧也走同一路。普通 CPU 命令数组录制后不会作为 GPU 地址使用。

## 迁移与验证

1. 在 [Graph 测试](../../../tests/render/test_render_graph_v2.cpp) 验证同帧两次登记 A、B，登记后改写源数组，录制分别读到原值。旧代码先用有效内存上的改写证明别名问题，避免用悬空读取充当必现红测。
2. 更换 GBuffer Direct。保留现有 span 调用入口供同步传参，函数内部立即冻结。Indirect 保留 GPU 命令 Buffer，不复制整个命令流。通过 [场景 Pass 测试](../../../tests/render/test_render_scene_passes.cpp) 比较五附件、上下方向和零绘制。
3. 迁 Sorted 与 OIT。验证相同深度的稳定次序、零可见、两视图、PSO 切换、源容器在登记后析构。测试错图、reset 后重用、极小 arena 和取消再开。禁止为失败图提交命令。
4. 计量每帧复制字节和 arena 峰值。仅当大列表复制有实测成本，考虑让排序生产者直接填入图内可写区，完成后冻结为 FrameArray。禁止双重复制。若首版侵入过大，回退为私有 PassData 内的专用数组复制，保留寿命测试，不恢复无约束借用。

Core 不需要新增全局帧分配器。未来并行录制前必须确保写入结束、数组冻结、所有 worker 退出后才 clear；本轮不引入多线程。
