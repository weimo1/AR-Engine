# D · RHI 的边界、对象所有权与兼容迁移

[总索引](README.md) · P1 · 候选。实现只针对当前 Vulkan 后端；Set 与 Heap 是绑定策略。保留设备、队列、内存、命令、资源视图、PSO、绑定、完成点和时间戳的现有接口。

## 先拆数据模型，避免反向依赖

[PresentationTypes.h](../../../engine/runtime/include/runtime/PresentationTypes.h#L13) 大量转出 rhi 类型。仅增加 runtime 别名没有改变类型定义的所有者。迁移时逐个追踪字段、序列化值、根头文件探针和消费者。

| 旧位置 | 目标归属 | 边界 |
|---|---|---|
| [FrameTimings.h](../../../engine/render/include/render/frame/FrameTimings.h) | render/FrameTelemetryTypes.h | CPU 业务阶段、OIT 等汇总上移；[GpuTimings.h](../../../engine/rhi/include/rhi/GpuTimings.h) 原始时间保留 |
| [FrameOutput.h](../../../engine/render/include/render/frame/FrameOutput.h) | render 的捕获输出 | 保留底层读回字节、行距、格式，GBuffer 解码和探针语义上移 |
| [StaticSceneDraw.h](../../../engine/render/include/render/scene/StaticSceneDraw.h) | render 的几何、材质、光照类型 | 通用间接命令 ABI 留底层。CPU/GPU 共享布局以 shaders/shared 为准，不复制一份偏移 |
| [PresentationSpec.h](../../../engine/render/include/render/presentation/PresentationSpec.h) 与 [Query.h](../../../engine/rhi/include/rhi/Query.h) | render::ViewDesc / runtime 启动参数 | 表面、交换链、设备能力留底层。效果开关、天空和调试通道上移 |
| [OverlayTypes.h](../../../engine/render/include/render/presentation/OverlayTypes.h) | render 叠层描述与 runtime 转出 | 绘制顶点和 UI 纹理逻辑 ID 上移，底层只接普通缓冲与绑定，禁止引入 ImGui |

1. 先查实际依赖。用 `rg 'rhi::(GpuFrameTimings|DirectionalLightingState|DebugViewMode)' engine editor tests` 建消费者表。已有 render 对应类型时合并，禁止同名第三份 DTO。逐项判断哪些源码还被底层使用。
2. 先让底层方法改收窄化的资源描述，在上层做旧数据转换。再切 render、runtime、editor、测试，最后删除无消费者旧定义。兼容转换放在依赖双方的上层，禁止 rhi 头 include render。仍有外部消费者时保留旧值类型到明确的兼容截止点。
3. 例如 [RuntimeRenderer 的枚举转换](../../../engine/runtime/src/RuntimeRenderer.cpp#L76) 先改为穷举映射并拒绝未知值，持久格式的名字、序号和旧配置回读都不改变。最终只保留一个效果枚举。每次移一组，跑独立公开头编译及旧数据往返。
4. 构建仍一个 ar_engine_lib。补源码依赖检查，覆盖引号与尖括号 include 以及间接引入的业务头。禁止 engine/rhi 依赖 render、scene、runtime 或 editor；允许底层公开基础能力。按能力判断，避免仅靠关键词误判。

## 共享采样器的最小改法

已有 [SharedSamplers](../../../engine/render/include/render/graph/PassContext.h#L36) 和 [prepare 回滚](../../../engine/render/src/passes/common/SharedSamplers.cpp#L35)。[FXAA](../../../engine/render/src/passes/postprocess/FxaaPass.cpp#L34) 与 [Bloom](../../../engine/render/src/passes/postprocess/BloomPass.cpp#L35) 仍支持自行注册。目标是同一管线实例只有一处标准注册，Pass 只选择语义。

```cpp
// render 内部候选。复用已有 SharedSamplers，不在 RHI 新建全局表。
struct PreparedPassResources {
    SharedSamplerSlots samplers;
    uint64_t bindingEpoch;
};
Result<void> prepareEffects(PassPrepareContext&, const PreparedPassResources&);
```

管线在冷启动或设备重建时先准备共享表，再依次准备效果。Pass 不保存可变父对象引用。槽号只在所属表的有效期内解析；epoch 在表重建时变化，旧 epoch 拒绝入图。若现有句柄代际已等价，直接复用。Standalone 测试由 fixture 拥有表，禁止先删掉独立调用入口再补测试。

| 资源 | 谁拥有 | 何时结束 |
|---|---|---|
| Sampler 对象 | 设备缓存 | 最后一次 GPU 使用结束后由缓存清理 |
| 注册句柄 | SharedSamplers | 停止新录制，释放引用它的 Pass，仍在 BindingSystem 存活期间注销 |
| 录制所见槽位 | 单次登记快照 | 取消释放未提交引用；已提交版本到完成点前不能改写或复用 |
| PSO | PipelineCache | Pass 借用句柄，重载保留旧版到最后一次使用完成 |

先沿用显式 release 和局部 rollback guard。仅当非标准注册也有多处相同所有权时引入 move-only Registration。移动后源空，reset 幂等，析构不得访问已经关闭的 BindingSystem。若无法静态保证寿命，采用拥有者显式先 shutdown 的方案。析构不能直接销毁在途 GPU 对象。

## 实施证据

先记录每设备、每管线的注册计数。连续 prepare、尺寸变化、设备重建、第三项注册失败、两帧在途更换表、重复关闭后对照活跃数与待退役数。FXAA 输入与 Bloom 各 mip 像素对照不变。分别检查 Set 和 Heap，不要求二者有相同的底层写入命令。失败记录表代次、逻辑句柄、最后使用点，禁止逐 draw 打日志。

若迁移碰到跨层 ABI 绑定，保留旧入口并写明阻塞消费者。不得为完成文件搬迁把 render 反向链接进 RHI。外部超分所需的 Vulkan 互操作仅在 [时域分册](09-TAA与超分.md) 独立评估。
