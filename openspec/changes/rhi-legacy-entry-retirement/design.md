# 调用者清退设计

## 当前调用者与顺序

| 批次 | 调用者/配置 | 替代与验证 | 保留边界 |
|---|---|---|---|
| T99 | RuntimeSession 的非 GBuffer 基础三角形；sample-resize triangle 节 | RuntimeRenderer → TrianglePass → Graph → Device/Swapchain；同一输入与旧 RhiSession 顺序截图对照 | 系统 loader、合法 SPIR-V、无 staticAssetRoot/staticScene、Set/Heap 显式开关、绑定演示、间接绘制、光照、Overlay 配置或自定义 PresentationSpec |
| T100 | 非 GBuffer 静态贴图预览，SetBindingSample、旧 GPU-driven 演示 | 分别迁至 render 自治 Pass；锁定预览颜色/采样及剔除读回，再移除对应业务资源类 | 不将 unlit 预览直接替换成 PBR/ToneMap；不把演示的功能静默忽略 |
| T101 | RhiSession 查询/初始化失败夹具、RhiVerification、公开 QueryConfig 消费者 | 先固定报告字段、错误 stage/category、quarantine/关闭语义，再设计 query-only 窄入口和负向夹具迁移 | 目前 Device::create 不等同于无逻辑设备查询；不以包一层旧 Session 冒充清退 |
| T102 | 旧 Presentation/StaticScene/GpuCull/Overlay 及 QueryConfig 业务开关 | 消费者为零且替代证据通过后删实现/CMake/旧头；人工核对发布包和查询/展示 | 各批保留既有 Set 对照与 Heap 产品语义；T102 未实现 |

## T99 所有权和边界

RuntimeSession 仅选择已有现代组合根或兼容入口；不新增通用 HAL。RuntimeRenderer 持有 render::TrianglePass，准备时同步借用 QueryConfig 的 SPIR-V，ShaderLibrary/PipelineCache 属于 Device。Pass 保存设备属下 Shader/Pipeline 句柄，不持窗口、Vulkan 对象或全局会话。Graph 管颜色写入、可选截图复制、Present 转换及提交成功后的状态发布。设备关闭时收敛在途工作并释放库/缓存。

TrianglePass 独立头/实现。正高度 viewport 与旧 triangle.vert 的方向配对，清屏值沿用原 PresentationSpec 默认值；不经过 ACES 或增加一次 Gamma。按交换链格式准备 PSO，resize 继续走 RuntimeRenderer 现有恢复机制。RHI 公共接口与 Shader 不改。

新分支只接受已列明的配置，其余仍走旧入口。空/坏 SPIR-V、冲突配置与显式测试 loader 不在迁移选择条件中，避免绕过原先的验证及故障夹具。选择逻辑必须显式核对全部 QueryConfig 业务字段；它是短期迁移条件，不是能力回退。

## 失败和验收

创建或录制失败返回原 expected 错误；获取图像后的失败沿用现有 cancel/rebuild 守卫；提交后的资源按实际完成点退役。首段不修复旧场景/光照的分步发布问题，不宣布查询 API 或旧实现已删除。

## T99 边界补充

普通三角形只使用传入 SPIR-V，不依赖磁盘上的 PBR/Overlay Shader 清单。Renderer 的空 Shader 目录明确表示自备 Shader 的自定义图入口；内置 renderView/renderOverlay 仍须显式 prepareOutput 和相应清单。Triangle 路径不准备无关 PBR 管线。原呈现 ready、triangle-pipeline 与 close.complete 事件在实际成功准备或关闭时发出，重复 close 不重复发事件。

迁移后仍拒绝曝光、调试视图、天空、环境替换、Overlay 注册/字体及编辑器视口等未启用能力，保持 InvalidState/Capability。当前真机验证运行在本机支持 R2 Device 能力的设备上，不据同机 Set 模式推定所有独立 1.3 物理设备都已验证。
