# 附录 · T116–T118 调试范围与 Bindless / Heap 排查手册

[总索引](README.md) · [Profiler 与编辑器](06-Profiler与编辑器.md) · 2026-12-13 归档并入。核查基线 `906f88c`。以下排查步骤可直接使用，新增诊断数据结构仍是候选。

## T118 调试范围补充

保留现有 Debug View 及旧预设和像素验证，收口重复定义与菜单。复用 GPU Timestamp，完善 CPU 分段、Tracy 区域、资源名和 Pass Marker。Bindless / Heap 先用已有句柄信息、Set 与 Heap 对照、在途退役测试定位。完整 Graph Viewer、任意纹理检查器、全量 Bindless 浏览器、持续 GPU 读回和复杂追踪延期。可选槽位追踪另评估，不作为本轮通过条件。

## 一、如何判断先查哪一层

Bindless 表示 Shader 用索引选择资源。项目有两种承载方式，Set 用描述符数组，Heap 将描述符放在按设备计划排列的内存中。资源本体、访问视图、CPU 注册句柄、Shader 索引、描述符存放地址是五个不同概念。贴图错误时先查逻辑选择，再看实现。

| 症状 | 最省事的第一步 | 要排除的其他原因 |
|---|---|---|
| 两条路径都把木头画成金属 | 确认同一物体的 `materialIndex` 和 `MaterialGpu` 字段 | 资产打包、UV、颜色空间、LOD、着色器变体 |
| 仅 Set 错 | 检查当前绑定集合、binding 和数组下标 | 管线布局、更新时机、错误表版本 |
| 仅 Heap 错 | 比对槽位写入和管线映射的基址、步长和实际绑定范围 | 对齐、刷新、资源与采样器堆混用、push data |
| 静止正常，换贴图或隔帧闪烁 | 比较同一提交号的材质版本、槽位代次及最后 GPU 使用点 | 旧帧仍在读、取消录制未释放、跨帧延迟、图像布局 |
| 一片默认色 | 从绑定 info 和材质上传值查是否写入槽 0 | 0 是每个类别的合法默认资源，不自动等同故障 |
| Validation 没报错但画面不对 | 用不同色块与采样模式构造可判定结果 | 合法索引指向错误资源通常不会触发 API 违规 |

对照只用于缩小范围。两个后端都错或都对不代表已经定位根因。不要在产品运行中静默切换。

## 二、沿一个像素反查

例子使用假设值。GBuffer 某个物体应该读红图却变成蓝图。先固定相机、曝光、物体、材质和后端，排除光照，切到 BaseColor。取同一帧同一 draw 的证据。

1. 查 [render_scene_gbuffer.frag](../../../shaders/geometry/render_scene_gbuffer.frag#L15-L18)。`materialsSlot` 先选材质缓冲，`materialIndex` 再选记录。[material_alpha.glsl](../../../shaders/common/material_alpha.glsl#L15-L16) 中 `textureSlots0.x` 选底色，`samplerSlot` 独立选采样器。先分清这四个数字。还要考虑颜色因子、UV 与 alpha discard。
2. 查 [Binding.h](../../../engine/rhi/include/rhi/Binding.h)。设备所有者线程用 `BindingSystem::info(handle)` 查 kind、`shaderIndex` 和句柄，`resolve` 只给当前有效索引。`activeSlotCount` 和 `retiredPendingCount` 用于看压力。旧句柄注销后不能靠今天的 `info` 还原昨天的映射。不要把 handle 数值直接传 Shader。
3. 假设 `SampledImage=37`、`Sampler=3`。Set 应写 set 0、binding 0 的元素 37，以及 binding 4 的元素 3。见 [SetBindingBackend.cpp](../../../engine/rhi/src/vulkan/binding/SetBindingBackend.cpp#L306)。注意 `BindlessKind` 枚举序号与 binding 号并不完全一致，尤其 `UniformBuffer` 和 `StorageBuffer`。用命名常量。
4. Heap 在 [DescriptorHeapBackend.cpp](../../../engine/rhi/src/vulkan/binding/DescriptorHeapBackend.cpp#L455) 分别检查 resource heap 内的 `sampledImageBaseOffset + 37 * imageStride`，以及 sampler heap 内的 `3 * samplerStride`。两者是各自堆内的字节偏移。核对实际写入的 view、格式、mip/layer、布局、对应的 Shader 映射、范围及绑定。不可把描述符字节当纹理数据。
5. 对照 CPU 想写的索引、实际交给 GPU 的材质记录、Shader 实际选择和对应视图。前三者必须区分。仅有 CPU 日志不能证明 GPU 取到了哪个索引。先以确定性探针检查已知像素；必要时才在测试变体对一个目标像素输出真实索引，等完成点后读取。
6. 若换图才错，记录录制引用、受影响的提交与最后使用完成点。注销后 CPU 句柄可失效，旧 GPU 工作仍需保留原映射。确认所有相关录制解除、队列完成后才重置并复用。禁止靠每帧 `waitIdle` 掩盖问题。

## 三、抓帧与无抓帧路径

- Set 路径优先在 RenderDoc 定位 Pass Marker 与 draw，查材质缓冲、推送参数、描述符、纹理子资源和采样器。工具能否提供特定动态索引的访问细节取决于版本、驱动和 Shader。
- [RenderDoc 跟踪项 #3781](https://github.com/baldurk/renderdoc/issues/3781) 仍为开放。不能默认本机能抓取或回放 `VK_EXT_descriptor_heap`。先用最小已知样例验证工具能力，区分工具不支持、应用初始化失败与实际渲染错误。Set 抓帧只解释共享算法，不能替代 Heap 真机证据。
- 先复用 [test_rhi_binding.cpp](../../../tests/rhi/test_rhi_binding.cpp#L769) 附近的同 SPIR-V 对照与退役用例，以及 [tests/CMakeLists.txt](../../../tests/CMakeLists.txt) 中 `sample-bindless-material-probes`。核实本次实际运行后端和跳过原因。若仍缺信息，再加受控测试，覆盖相同索引不同种类、不同 mip、替换期间两帧在途、取消录制、完成后复用。用确定色块及最近/线性采样可区分的探针，不在生产 Shader 常驻写调试缓冲。

## 四、最小架构和按需扩展

```mermaid
flowchart LR
    R[Render 材质与 Pass 语义] --> B[BindingSystem 逻辑注册]
    B --> S[Set 写入]
    B --> H[Heap 写入]
    R -.选中对象和提交号.-> C[按需诊断快照]
    B -.句柄与退役事实.-> C
    S -.写入位置.-> C
    H -.写入位置.-> C
    C --> E[Editor 只读展示或测试输出]
```

RHI 只认资源类别、句柄、视图、后端写入和完成点。Render 解释哪个 Pass、对象、材质字段使用该资源。Runtime 关联请求、录制批次与提交。Editor 读取拥有数据的快照，不保留 Graph 令牌、设备指针或可变表引用。Profiler 与调试视图分开，日志级别不能隐式开启捕获、Validation 或 GPU 读回。

**本轮优先**。复用已有查询和测试，显示现有通道。统一菜单及设置面板的标签、可用条件和旧预设数值，先不删序列化枚举。当前 `AmbientOcclusion` 显示 `emissiveAo.a` 的材质 AO，未来 GTAO 单独命名。非 Final 会跳过部分后处理，性能对照必须回 Final。资源名和区域标记优先标注 Pass、逻辑资源和版本，不为每个 draw 格式化字符串。

**后续可选**。若实际遇到跨帧错绑且现有证据不足，再加一次性 `BindingTrace`。按选定对象或类别和槽位过滤，限定帧数与容量，记录丢弃数。RHI 设备线程在注册、写入、注销、退役和复用时写固定大小事件。Render 仅在目标材质打包时记录业务映射。用设备会话、类别、索引、句柄代次和录制批次关联，提交后补 `submittedFrame` 与队列完成点，取消只标取消。绑定写入可能早于多个提交，不得把最近一次写入直接认作某帧使用。开启时补目标当前状态或标注未知，禁用后不扫描表、不保活旧资源、不强制同步。导出只用值副本，原始 Vulkan 对象不进入公开接口。

## 五、暂缓工具各自解决什么

- 通用纹理检查器允许从任意可见纹理选 mip、layer、通道、深度范围与像素。若是瞬态图资源，下一帧按需声明一个调试消费者，必要时转换或复制到独立可显示目标。不能把上一帧 `RgTexture` 直接交给 ImGui。选中动作可能改变裁剪和内存复用。
- Bindless Inspector 从某个 `shaderIndex` 查它目前或过去对应的 view、来源、版本和退役状态。纹理检查器回答内容，槽位检查器回答映射。
- Graph Viewer 展示依赖、屏障、生命周期与瞬态复用。复杂诊断还包括整帧绑定变更历史、GPU 写入轨迹、自动导出全部中间图、设备丢失前的命令标记与转储。按真实故障单独立项。
- 常用动态观察保留 Debug View。未来速度、历史拒绝和 GTAO 等只在算法需要时增加。关闭时不多建 Pass、不为调试固定资源寿命、不新增同步读回。

## 六、验收建议

检查已有八种模式、菜单与预设往返、阴影不可用时的行为、CPU 分段和 GPU 帧号关联。新增一个未知 Pass 验证自动出现在 Profiler。对比 Final 模式的图节点数、读回次数、绑定注册数和开启诊断前后的 CPU/GPU 耗时，缺数据写未测。进阶工具不列入本轮验收。
