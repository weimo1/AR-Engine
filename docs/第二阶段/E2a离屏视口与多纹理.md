# E2a 离屏视口与多纹理 Overlay

修订 1，2026-11-26，architect 推荐接口草案。公共契约见[架构接口与诊断](架构接口与诊断.md)。目标是同一 Scene View 可以在 Docking 面板内缩放，直出基准继续复用原路径。

## 当前代码与拆分

当前 [Presentation](../../engine/rhi/src/vulkan/Presentation.h) 的 SwapchainResources 持有按帧槽的 GBuffer/HDR，OverlayDraw 采样字体且 OverlayDrawCommand 没有纹理字段。建议调整为下列私有对象，按实际所有权拆文件。

| 代码位置 | 内容 |
| --- | --- |
| engine/rhi/src/vulkan/ViewportResources.h/.cpp（候选） | 持有视口一代的尺寸、每帧槽 GBuffer/Depth/Hdr/ViewportColor、状态与已发布纹理引用。创建候选及失败清理 |
| Presentation.h/.cpp | 持有 SwapchainResources、activeViewport、退役视口及现有帧槽，处理直出/工作台模式和帧完成 |
| OverlayDraw.h/.cpp 与公开 rhi/Overlay.h | 公开值式 OverlayTextureId 和 command.textureId；私有逻辑 ID → 当前槽 image view/绑定引用映射，按 draw 切换采样 |
| render/PresentationGraph.cpp 与 rhi/PresentationGraph.h | 声明 ViewportColor 的 ColorWrite → FragmentSample，Output 的背景/Overlay/Present 顺序；保持 RHI 通过已有回调取得计划 |
| runtime 的候选视口配置方法 | 受理尺寸与输出模式，返回已应用的视口代数、尺寸和逻辑纹理标识 |

```mermaid
classDiagram
    class Presentation
    class SwapchainResources
    class ViewportResources
    class Frame
    class OverlayRegistry
    Presentation *-- SwapchainResources
    Presentation *-- ViewportResources : active 与 retired
    Presentation *-- Frame : 在途帧槽
    Presentation *-- OverlayRegistry
    Frame --> ViewportResources : 本次提交保活
    OverlayRegistry --> ViewportResources : 绑定引用
```

图中 ViewportResources/OverlayRegistry 是候选对象；无需为它们添加公开虚接口。Frame 的引用记录确保录制后到提交完成期间对象存活。

## 推荐接口

以下是语义签名草案，已有 presentFrame、pollFrameInput、setUiCapture 继续作为入口。新句柄作为公开值类型，Vulkan 对象留私有。

```cpp
enum class SceneOutputMode { Direct, EditorViewport };
struct OverlayTextureId { uint32_t index; uint32_t generation; };
struct ViewportRequest { uint32_t width; uint32_t height; };
struct ViewportSnapshot {
    OverlayTextureId texture;
    uint64_t generation;
    uint32_t width;
    uint32_t height;
    bool available;
};
// RuntimeSession，主线程调用
expected<ViewportSnapshot, core::Error> configureViewport(ViewportRequest request);
expected<void, core::Error> setSceneOutputMode(SceneOutputMode mode);
```

类型放 rhi 的通用句柄/图像输出契约和 runtime 的请求边界；render 只读尺寸生成投影与 Pass 规格。textureId 由 RHI 发放，UI 不自行猜物理槽号。默认逻辑字体 ID 固定，代数变化使过期引用可识别。编码到 ImTextureID 的 adapter 处理实际位宽，保持解码对称，禁止把原生指针误当物理槽。

## 尺寸、颜色与 GPU 时序

窗口逻辑尺寸用于 ImGui；swapchain 像素尺寸用于整窗 UI；Scene View 的 renderExtent 用面板内容区×像素缩放得到。输入从屏幕位置扣除面板内容原点，按实际显示矩形映射到渲染像素。折叠或零尺寸时 available=false，不分配零宽图，暂停该视图绘制。该状态不会关闭窗口。

推荐颜色输出使用可采样的 SDR 格式，查询格式支持后固定。若使用 sRGB attachment/view，显示写入与 UI 采样的硬件转换配对；UI shader 最终输出遵守原 Overlay 色彩约定。灰阶、彩条和全屏同尺寸结果与 Direct 比较，防重复 gamma 或 tone map。非线性最终颜色使用一次色调映射，UI 合成保持其既有规则。

同一提交先写本帧 ViewportColor，再用它作 Overlay 的 fragment sampled 输入。每帧的逻辑 ID 解析成本帧附件，不能让两个在途帧竞争一张可写输出图。背景写和 Overlay color read/write 按 Dynamic Rendering 的加载操作和 Graph 依赖执行，最后 Present。

```mermaid
sequenceDiagram
    participant APP as 编辑器
    participant P as Presentation
    participant V as 新视口资源
    participant GPU as GPU
    APP->>P: 尺寸或模式变化
    P->>V: 先创建候选整代资源及描述符
    V-->>P: 全部可用
    P->>P: 边界发布新 generation
    P->>GPU: 本帧先渲染视口，再 Overlay 采样
    P->>P: 旧代等最后引用提交完成
    P->>P: 重置旧绑定后释放旧 view/image
```

## Bindless 安全与失败

推荐固定容量 UI 区间，首批候选 64 个逻辑注册项；字体、视口和以后缩略图均计入容量。物理 Heap 布局按帧槽绑定需要计算，不能把 64 逻辑纹理直接等同于 64 个描述符。Heap 布局改动统一更新 DescriptorHeapLayout、GLSL 映射、容量测试和输入身份；Set 表使用相同句柄语义。普通路径记录实际读取的 UI 纹理集合及其退役引用。

字体或视口替换需保护所有引用表的帧。首先可复用现有只等相关帧的发布协议；以后按测量选更细粒度版本化。发布部分失败时回滚旧表，回滚失败则禁用该候选输出并保活未知引用，不能释放后继续显示。Resize 高频时合并同一 CPU 帧的最后尺寸请求，限制退役代数/字节预算；预算满时等待必要旧提交或延后应用，记录实际等待。

## 开发与性能验收

1. CPU 用例验证纹理代数、容量、失效 ID、三尺寸坐标映射和 Graph 用途。索引/顶点偏移/clipRect 校验沿 Overlay 边界。
2. Set/Heap 同尺寸离屏与直出比较；显示两个颜色不同的纹理验证 ID 选择，拒绝过期 ID/超容量。
3. GPU 保持上一帧在途时连续 Resize、折叠、恢复、F11、窗口 Resize 和关闭。核对旧资源退役、无 stale descriptor、Debug Sync Validation。
4. Tracy 埋点 Viewport.Prepare/Publish/Retire 与 Overlay.Record；GPU 记录场景与 UI。输出新增显存、峰值双代资源、Resize 等待时间和关闭 UI 的基准差值。
5. E2a 先给一块可缩放 Image 验收，再进入 E2b Docking。新测试候选 rhi-overlay-multi-texture、sample-offscreen-viewport-parity 在 proposal 登记。

## 取舍

推荐一视口、逐帧槽附件和有限容量 ID 表。每帧槽多一张颜色图且 Resize 有两代峰值内存，换来与现有帧同步吻合。多原生窗口、多并发 Scene View、动态无限表容量留给实际需求。最终容量与 sRGB/UNORM 格式在创建/采样最小实验后确认。
