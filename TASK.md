# 项目总任务

唯一的进度页。Agent 从“任务队列”取第一项未勾选的任务，做完勾选并在同一行后面补一句结果。规则见 [AGENTS.md](AGENTS.md)，阶段路线见 [实施路线](docs/实施路线与阶段计划.md)。

格式约定（`scripts/autorun.py` 按此解析）：`- [ ] T编号 标题`，下面缩进写目标和验收；标题带 `[人工]` 的任务需要用户处理，自动循环到此停止。

## 当前阶段

P0–P7 毕业交付基线与第二阶段 F0（基础建设）、E2（离屏视口与停靠式编辑器工作台）、E1a（HDR 环境、确定性 CPU IBL、Reverse-Z 天空盒、完整 PBR 材质与按效果 Pass 拆分）均已收口通过双配置门禁与 DSH 独立评审（122/122 零警告），作为后续重构的回归安全网。

**路线调整（2026-11-28 已确认）**：E1b（透明与多光源）、E1c（后处理）、E3（拾取/Gizmo/Undo）、E4 与 E5 **暂挂顺延**，当前优先执行[全引擎架构重塑总方案](docs/架构重塑/全引擎架构重塑总方案.md)的 Phase 1–5（`core` → 6 层 `rhi` → Shader/PSO → 动态 `RenderGraph` 与自治 Pass → `RenderWorld` / 新 `scene`/`assets`/`runtime` 解耦），完成后于 Phase 6 在洁净底座上恢复上述特性开发。**R1（Phase 1，`ar_core` 基础原语，T61–T63）**与 **R2（Phase 2，`ar_rhi` 六层 Vulkan 1.3/1.4 硬件底座，T64–T68）**均已收口通过双配置零警告全量门禁与 DSH 独立评审 `PASS`（R2 门禁 141/141，冻结树 `2389d1ab` / `f8940199`）；R3/R4 及 RuntimeRenderer 组件拆分已完成；R5a/R5b 已完成工程、独立评审与人工里程碑验收；当前推进 **R5c：资产异步请求与不可变版本**，T89–T91 工程与独立评审已完成，T92 已获用户功能正常确认，T93 已评审提交；T94–T96 Runtime 工程与统一 DSH 已完成，当前停在 T97 人工验收。

## 任务队列

- [x] T01 platform 模块与 GLFW 窗口：GLFW 3.4 已接入，隐藏窗口和 Vulkan 扩展查询通过，双配置各 51/51、零编译警告；`0de8052` 已补独立评审，无阻断项。
  - 目标：vcpkg 加入 glfw3；新增 `engine/platform` 静态库（`ar_platform`），提供 Window：创建/销毁、事件轮询、关闭请求、帧缓冲尺寸、是否最小化、所需 instance 扩展列表。不含输入映射。
  - 验收：CTest `platform-window-create`（创建隐藏窗口、轮询若干次、读取尺寸、销毁）；公开头检查通过；门禁全绿。
- [x] T02 rhi 逻辑设备与 Validation：真实设备创建与释放、缺特性拒绝、选卡及 Validation 转发通过；双配置各 54/54、零编译警告，Debug 零 Validation 错误，独立评审无阻断项。
  - 目标：在现有 instance 之上创建 surface 无关的逻辑 device：按 1.3 特性（dynamicRendering、synchronization2）选择物理设备，graphics 队列；Debug 配置启用 Validation 层和 debug messenger，消息转入 core 诊断。缺能力时返回明确错误，不强行运行。
  - 验收：CTest `rhi-device-create`、`rhi-device-missing-feature`（fixture）；真实 GPU 用例加 CTest 标签 `gpu`；Validation 零错误；门禁全绿。
- [x] T08 Vulkan 1.4 与 Descriptor Heap 设备验收：真机实际启用 Heap，限制和设备入口可用；保留 1.3 路径，双配置各 56/56、零编译告警，Debug 零 Validation 错误，独立复核通过。
  - 目标：保留 Vulkan 1.3 路径。支持显式创建 Vulkan 1.4 设备，记录 Maintenance 5/6、Dynamic Rendering Local Read、Host Image Copy 的支持状态；显式启用 Descriptor Heap，核对对齐、大小、保留区和关键设备入口。
  - 验收：`rhi-device-vulkan14-heap` 真机创建设备、启用扩展、读限制、关闭，Debug 零 Validation 错误；`rhi-device-enhanced-unavailable` fixture 验证缺 API 或扩展时明确拒绝。完整门禁与独立评审通过。Heap 写入、绑定与 Shader 读回在 P2 VMA 资源就绪后另验。
- [x] T03 swapchain、帧循环与清屏示例：Vulkan 1.3 窗口路径以呈现 fence 回收两套帧上下文，真机清屏 60 帧；双配置各 57/57、零编译告警，Debug 同步检查零 Validation 错误，独立复审通过。
  - 目标：surface、present 队列、swapchain；帧上下文（2 帧在途，fence/semaphore，不每帧 waitIdle）；新增可执行 `examples/triangle`（先只清屏），支持 `--frames N` 跑完退出。runtime 负责组合 platform + rhi。
  - 验收：CTest `sample-clear-frames`（标签 `gpu`，跑 60 帧 exit 0，诊断里 Validation 错误数为 0）；门禁全绿。
- [x] T04 Shader 构建与三角形：Vulkan 1.3 SPIR-V 编译验证通过，真机三角形呈现 60 帧，双配置各 59/59、零编译警告，Debug 零 Validation 错误，独立评审通过。
  - 目标：CMake 用 glslc 把 `shaders/*.vert|frag` 编成 SPIR-V 并跑 spirv-val，产物进 `build/`；graphics pipeline（Dynamic Rendering）画一个顶点色三角形。
  - 验收：CTest `shader-build`（产物存在且通过 spirv-val）、`sample-triangle-frames`（标签 `gpu`）；门禁全绿。
- [x] T05 截图与像素验证：真机末帧 PNG 1280×720，中心和四角像素通过；双配置各 60/60、零编译警告，Debug 零 Validation 错误，独立评审通过。
  - 目标：`--screenshot <path>` 在最后一帧回读 swapchain 图像写 PNG（stb_image_write）。
  - 验收：CTest `sample-triangle-screenshot`（标签 `gpu`）：中心像素落在三角形内且非清屏色，四角为清屏色；门禁全绿。
- [x] T06 resize、最小化与关闭：真机验证缩放重建、暂停恢复、截图尺寸及有序关闭，双配置各 61/61、零编译警告，Debug 零 Validation 错误，独立评审通过。
  - 目标：swapchain 过期/尺寸变化时重建；最小化时暂停渲染不忙等；关闭时等待在途帧后按序释放。
  - 验收：CTest `sample-resize`（标签 `gpu`，程序内改变窗口尺寸、最小化再恢复、继续出帧，Validation 零错误）；门禁全绿。
- [x] T07 [人工] P1 里程碑验收：用户实跑示例，报告 `presented_frames=1141`，运行无异常。
  - 用户运行 `examples/triangle` 看画面、拖动窗口；确认后在本页写出 P2a（Buffer/Image/VMA/上传）的任务。

- [x] T09 VMA 与 Buffer：VMA 3.3.0 真机创建两种 Buffer，主机读写、范围与失效句柄、关闭回收通过；双配置各 62/62、零编译警告，Debug 零 Validation 错误，独立评审通过。
  - 目标：按现有 vcpkg baseline 接入 VMA，由 RHI 持有设备级 allocator，提供类型化 Buffer 句柄及受控创建、释放。覆盖 host-visible 与 device-local 用途。
  - 验收：`rhi-vma-buffer` 真机创建两种 Buffer，验证 host-visible 写读一致、过期句柄拒绝和按序关闭。GPU 标签，Debug 零 Validation 错误，完整门禁与独立评审通过。
- [x] T10 Image 与 ImageView：真机验证 2D 图像、多个视图、错误销毁顺序及关闭回收；双配置各 63/63、零编译警告，Debug 零 Validation 错误，独立评审通过。
  - 目标：用同一 allocator 创建最小 2D Image，按类型化句柄建立 view，并约束 Image 与 view 的释放顺序。
  - 验收：`rhi-vma-image-view` 真机创建和释放，验证非法描述及存在 view 时禁止销毁 Image。GPU 标签，Debug 零 Validation 错误，完整门禁与独立评审通过。
- [x] T11 Buffer 与 Image 上传：真机逐字节验证 Buffer、Image 和 Host-visible 直读；双配置各 64/64、零编译警告，Debug 同步 Validation 零错误，独立复审通过。
  - 目标：使用图形队列上的 staging 传输，返回可轮询或等待的完成令牌。为最小调用方提供 Buffer 字节与 Image 像素的数值读回。
  - 验收：`rhi-upload-readback` 在真机上传确定数据，经 GPU 复制后读回并逐字节比较，同时检查同步 Validation。GPU 标签，完整门禁与独立评审通过。
- [x] T12 在途资源退役：真机验证在途释放、完成后槽位复用与会话关闭；双配置各 66/66、零编译警告，Debug 同步 Validation 零错误，独立评审通过。
  - 目标：释放请求立即使 CPU 句柄失效。资源、staging 与槽位按最后一次相关提交完成回收。
  - 验收：`rhi-resource-retirement` 受控测试验证完成前不回收，完成后旧句柄仍无效。GPU 用例 `rhi-upload-retirement` 验证在途上传释放及会话关闭。完整门禁与独立评审通过。
- [x] T13 [人工] P2a 里程碑验收：用户实跑三角形样例，报告累计呈现 574 帧；核对 P2a 读回、退役和 P1 回归后，同意继续 P2b。
  - 用户确认 P2a 的数值读回、资源退役和 P1 回归结果后，决定是否进入 P2b。


- [x] T14 P2b 绑定设备与固定容量描述符表：8 个纹理槽、4 个 sampler 槽及默认资源真机验证通过，双配置各 68/68、零编译警告，DSH 独立评审通过。
  - 目标：显式启用绑定能力，创建纹理和 sampler 表，初始化默认槽，拒绝超限。
  - 验收：`rhi-set-binding-limits` 和 `rhi-set-binding-device`，完整门禁与独立评审通过。
- [x] T15 材质索引采样与像素验证：真机四区像素和双 view 传输保护通过，双配置各 69/69、编译零警告，DSH 独立评审通过。
  - 目标：在样例中用不同材质索引访问纹理和 sampler。
  - 验收：`sample-set-binding-pixels` 真机读回，完整门禁与独立评审通过。
- [x] T16 在途绑定与槽位退役：真机验证旧帧像素、槽位复用和传输恢复，诊断时序通过；双配置各 71/71、编译零警告，DSH 独立复审通过。
  - 目标：立即拒绝旧句柄，最后使用完成后恢复默认映射并复用槽位。
  - 验收：`rhi-set-binding-retirement` 和 `sample-set-binding-retirement`，完整门禁与独立评审通过。
- [x] T17 [人工] P2b 里程碑验收：用户确认继续；绑定像素、退役及 P1/P2a 回归有本地双配置 71/71 和独立复审证据。
  - 用户确认绑定样例的画面、数值读回、在途安全与 P1/P2a 回归结果。

- [x] T18 固定测试场景与 CPU 视锥剔除参考：六平面与容量边界通过，32 字节对象布局经编译期验证，双配置各 72/72、零编译警告，DSH 独立复审通过。
  - 目标：定义测试几何、包围球、固定视锥和 CPU 可见集合。
  - 验收：`render-culling-reference` 覆盖内外、相交和容量边界。
- [x] T19 Compute 剔除与有界命令生成：真机对照 CPU 可见集合、命令、计数与容量边界，双配置各 73/73、零编译警告，DSH 独立评审通过。
  - 验收：`rhi-gpu-culling-reference` 真机对照 CPU 集合、计数与溢出。
- [x] T20 间接绘制与像素验收：真机可见及零可见场景连续帧通过，双配置各 74/74、零编译警告，DSH 独立评审通过。
  - 验收：`sample-gpu-driven-pixels` 覆盖可见几何、空集合和连续帧。
- [x] T21 [人工] P3a 里程碑验收：展示真机画面及双配置结果后，用户同意继续开发。
  - 用户确认 GPU 与 CPU 对照、实际画面及回归结果。

### P3b 静态场景与资产

技术方案见 [P3b](openspec/changes/p3b-static-scene-assets/design.md)。

- [x] T22 静态 glTF 和 PNG 资产加载：子目录外部 BIN/PNG、共享缓存和失败重试已验证；双配置各 75/75、零编译警告，DSH 委托评审 19/19 通过。
  - 目标：用已选依赖生成可共享 CPU 数据，校验引用和数据范围。
  - 验收：`assets-static-gltf` 核对几何、索引、像素、共享与坏输入恢复。
- [x] T23 场景保存、重开与同步提取：双实例共享、保存重开、失败回滚及提取存活通过；双配置各 76/76、零编译警告，DSH 委托评审 14/14 通过。
  - 目标：保存稳定对象标识、实例变换、相机及资产引用，通过 runtime 提取值数据。
  - 验收：`scene-static-roundtrip` 核对实例独立、共享资产、提取有效期及失败回滚。
- [x] T24 静态场景真机呈现：双实例纹理、保存重开和部分上传失败回滚重试通过；双配置各 77/77、零编译警告，DSH 委托评审 27/27 通过。
  - 验收：`sample-static-scene-pixels` 验证双实例像素、保存重开一致性及 Debug Validation。
- [x] T25 [人工] P3b 里程碑验收：用户查看真机画面及保存重开、回滚证据后确认继续。
  - 用户确认实际画面、重开结果与回归证据。

### P3c 材质与基础画面

参见 [P3c 技术方案](openspec/changes/p3c-materials-lighting/design.md)。

- [x] T26 不透明 glTF 材质输入：默认值、显式因子、sRGB/线性通道与 P3b 兼容通过；双配置各 78/78，零编译警告，DSH 委托评审覆盖 17/17。
  - 验收：`assets-opaque-material` 核对默认值、显式因子、贴图解释及 P3b 兼容。
- [x] T27 GBuffer 与深度读回。真机验证 Reverse-Z 遮挡、材质与法线附件和视空间位置重建，双配置各 79/79、零编译警告，DSH 独立评审通过。
  - 验收：`sample-gbuffer-probes` 核对基础颜色、法线、材质通道和近片遮挡。
- [x] T28 延迟直接光与 HDR 转 SDR。真机验证 HDR 大于 1 且两档曝光读回相同，SDR 符合单次 sRGB 编码参考；双配置各 80/80、编译零警告，DSH 独立评审通过。
  - 验收：`sample-hdr-lighting-probes` 对照光照、曝光和颜色编码参考。
- [x] T29 环境光与子资源状态。真机验证常量能量、方向、粗糙度 mip 和失败回滚；双配置各 82/82、零编译警告，DSH 独立评审通过。
  - 验收：`sample-ibl-probes` 核对立方体方向、Mip/layer 与环境取样。
- [x] T30 [人工] P3c 里程碑验收。用户在收到同场景的直接光和环境光截图、材质探针与回归证据后回复“可以的继续”。双配置各 82/82，T29 独立评审通过。
  - 用户确认展示画面、材质诊断视图及回归证据。

### P4a 轻量 Render Graph

参见 [P4a 技术方案](openspec/changes/p4a-lightweight-render-graph/design.md)。

- [x] T31 CPU 资源声明与计划。逐子资源同步、连续读取、丢弃覆盖和导入导出通过，双配置各 83/83，DSH 审查 14/14 通过。
  - 验收：`render-graph-plan` 核对逐子资源状态、连续读取、丢弃覆盖、外部导入导出及无效声明。
- [x] T32 Vulkan 单队列执行与 P3c 迁移。可选 Copy、提交后状态发布及帧槽隔离通过，原探针和 resize 双配置各 83/83，DSH 独立评审 15/15 通过。
  - 验收：复跑 GBuffer、HDR/SDR、IBL 探针和 Graph resize，维持原容差并通过同步验证。
- [x] T33 [人工] P4a 里程碑验收。用户确认展示结果。直接光和方向环境光截图与 P3c 的 SHA-256 分别一致，双配置各 83/83。
  - 用户确认迁移前后展示结果与同步诊断证据。

### 静态场景、Bindless 与 GPU 剔除整合

参见 [整合设计](openspec/changes/p4a-static-scene-gpu-driven/design.md)。

- [x] T34 共享几何与实例、材质数据。双配置各 84/84，DSH 独立评审 17/17 通过。
  - 验收：`render-static-scene-draw-data` 核对多网格范围、共享实例、材质引用与无效输入。
- [x] T35 静态场景 Descriptor Set Bindless。双配置各 85/85，验证两材质、回滚和在途保护，DSH 独立评审 18/18 通过。
  - 验收：核对材质槽位、颜色与数据贴图解释、脏槽位更新及在途保护。
- [x] T36 GPU 剔除、Graph Buffer 同步与索引间接绘制。CPU/GPU 可见集合、GBuffer 与 PNG 一致，双配置各 86/86 零警告，DSH 独立评审 27/27 通过。
  - 验收：`sample-static-scene-gpu-driven` 同场景对照 CPU 可见集合与像素，覆盖零可见和容量边界。

### P5 Vulkan 1.4 Descriptor Heap 独立原型

参见 [P5 第一批方案](openspec/changes/p5-descriptor-heap/design.md)。保留 Vulkan 1.3 Descriptor Set 路径；先验证独立原型，通过后再进入第二批同场景 Set/Heap 对照。

- [x] T37 Descriptor Heap 能力扩展、纯 CPU 布局规划与槽位生命周期。真机 RTX 4060（API 1.4.357）实际启用 Heap 并通过全字段规划，`rhi-descriptor-heap-layout` 与双配置 87/87 零告警通过，DSH 独立评审 15/15 PASS。
  - 验收：`rhi-descriptor-heap-layout` 核对步长/对齐/保留区、溢出与超限拒绝、fixture 缺能力/缺 `vkCmdPushDataEXT` 拒绝及槽位退役复用。
- [x] T38 Descriptor Heap 分配、写入、绑定与 Shader 数值读回。真机 RTX 4060（API 1.4.357）完成 VMA 对齐 Heap 分配、写入、绑定与 5 组采样数值读回（区分非零 linear 与默认 nearest），双配置 88/88 零告警、Sync Validation 零错误，DSH 独立评审 16/16 PASS。
  - 验收：`rhi-descriptor-heap-readback`（标签 `gpu`）在真机验证对齐地址、默认槽、多纹理槽与 nearest/linear sampler 读回及 Debug Validation 零错误。
- [x] T39 Descriptor Heap 在途槽位退役与底层图像保护。CPU 受控状态机与真机 RTX 4060（API 1.4.357）三阶段在途退役/底层图像保护/默认槽覆写/递增代数复用及有序关闭全过（106 assertions），双配置 89/89 零告警、Sync Validation 零错误，DSH 独立评审 11/11 PASS。
  - 验收：`rhi-descriptor-heap-retirement` 验证旧句柄立即失效、在途完成前保护槽位与底层 Image、完成后覆写默认描述符并安全复用及有序关闭。
- [x] T40 [人工] P5 第一批独立原型验收。用户核对 T37–T39 真机 RTX 4060（API 1.4.357）数值读回、在途退役保护与 Sync Validation 零错误证据后确认通过，双配置各 89/89。
  - 用户确认真机数值读回、在途退役保护与 Validation 证据，决定进入 P5 第二批（同场景 Set/Heap 对照）。

### 架构适度收口（每帧视图解耦与 render/rhi 边界归位）

参见 [架构收口方案](openspec/changes/render-rhi-boundary-cleanup/design.md)。在 P5 第二批与 P4b 之前完成边界收口，保持单 Vulkan 后端与既有像素容差不变。

- [x] T41 每帧相机视图与静态场景解耦。新增 `rhi::FrameView`、`render::buildFrameView`、`RhiSession::setFrameView` 与 `RuntimeSession::setCamera`，间接路径双帧槽 128B UBO 每帧更新、不重传静态网格/贴图/SSBO（`staticSceneUploadCount == 1`）；`render-frame-view` 与 `sample-camera-view-update`（含直接/间接及 Debug Sync Validation）全过，双配置 91/91 零告警，DSH 独立评审 28/28 PASS。
  - 验收：`render-frame-view`（CPU）与 `sample-camera-view-update`（标签 `gpu`）验证移动/旋转相机不重传静态网格、贴图与 SSBO（`staticSceneUploadCount == 1`），可见集合、Reverse-Z 深度、视图位置与复位像素正确，Debug Sync Validation 零错误。
- [x] T42a 测试验证入口从 RhiSession 主头剥离。新增公开验证头 `rhi/RhiVerification.h` 承接 `verifyGpuCull`、`verifyDescriptorHeap`、`verifyDescriptorHeapRetirement` 及探针结果类型，主头仅保留私有友元转发；`header_rhi_verification` 独立编译探针与负向 concept 断言生效，双配置 91/91 零告警，DSH 独立评审 9/9 PASS。
  - 验收：`verifyGpuCull`、`verifyDescriptorHeap`、`verifyDescriptorHeapRetirement` 及探针结果类型迁至 `rhi/RhiVerification.h`，`public-headers` 与全量用例通过。
- [x] T42b 渲染管线规格与 RenderGraph Pass 编排归位 render。新增 `rhi/PresentationSpec.h` 与 `render/PresentationSpec.h/.cpp` 承接 GBuffer/HDR/Reverse-Z 格式与清屏值、Display push 打包、探针布局及半精度/深度解码，`Presentation.cpp`（1544→932 行）拆为 `Presentation.cpp`/`PresentationPasses.cpp`/`PresentationCapture.cpp`/`PresentationUtil.h` 并移除 RHI 硬编码与手工回退屏障；`render-presentation-spec`、`public-headers`（13/13）与全量真机渲染回归全过，双配置 92/92 零告警，DSH 独立评审 20/20 PASS。
  - 验收：GBuffer/延迟光照/IBL 管线配置、探针解码与 Pass 声明由 `render` 驱动，`rhi` 收窄为设备、资源、绑定与执行原语，既有全部渲染回归维持原容差、零告警零 Validation 错误。
- [x] T43 [人工] 架构收口里程碑验收。用户核对 T41–T42b 边界改动、双配置 92/92 零告警门禁与三轮 DSH 独立评审（28/28、9/9、20/20 PASS）证据后确认通过，决定进入 P5 第二批（同场景 Set/Heap 对照）。
  - 用户确认模块边界、动态相机更新与全量回归证据后，进入 P5 第二批（同场景 Set/Heap 对照）与 P4b（方向光阴影与相机漫游）。

### P5 第二批：同场景 Descriptor Set 与 Descriptor Heap 对照

参见 [P5 第二批方案](openspec/changes/p5-descriptor-heap-scene/design.md)。复用意既有 GLSL/SPIR-V 着色器，保持 1.3 Descriptor Set 基线不退化，在 1.4 `RequireProduct` 下全链路切换至 `VK_EXT_descriptor_heap` 并做同场景像素/探针/剔除等价对照。

- [x] T44 HeapTable 扩展与直接 Bindless GBuffer Heap 路径：场景 Heap 扩至 269 图像/8 缓冲/4 采样器槽并接入直绘 Bindless GBuffer 与 `RequireProduct` 窗口失败映射，双配置各 94/94 零警告、RTX 4060 Set/Heap 探针与像素一致、Debug Sync Validation 零错误，DSH 独立评审 22/22 PASS。
  - 验收：`rhi-descriptor-heap-scene-layout`（CPU，含布局、版本不足 vs. 1.4 缺 Heap 能力失败映射与窗口资源清理）与 `sample-static-scene-heap-gbuffer`（标签 `gpu`）验证 UBO/内部附件槽/多固定 Sampler 布局、`RequireProduct` 窗口呈现、同场景 Set vs. Heap GBuffer 探针与 PNG 一致、`setCamera` 零重传（`staticSceneUploadCount == 1`）及 Debug Sync Validation 零错误。
- [x] T45 GPU-Driven 间接绘制与延迟光照/IBL/Display 全链路接入 Heap：无 DescriptorPool/Set/PipelineLayout 的 GPU-Driven 间接绘制与延迟光照/IBL/Display 全链路及外部槽安全更新协议已接入，双配置各 95/95 零警告、RTX 4060 非溢出对照/环境替换/Resize/溢出合法子集全部通过、Debug Sync Validation 零错误，DSH 独立评审 10/10 PASS。
  - 验收：`sample-static-scene-heap-gpu-driven`（标签 `gpu`）验证同一场景下 1.3 Set 与 1.4 Heap 的非溢出可见集合/HDR/IBL 探针/SDR 输出一致、容量截断溢出各自满足合法子集与无越界、交换链 Resize 与运行期环境替换（`Constant`→回滚→`Directional`）无过期描述符、Debug Sync Validation 零错误。
- [x] T46 `ar_triangle --descriptor-heap` 入口与端到端 Set/Heap 对照脚本：`ar_triangle` 接入 `--descriptor-heap` 与冲突参数拒绝，`sample-descriptor-heap-scene-parity` 端到端验证 Set/Heap 剔除、探针与整帧 PNG 完全一致及回滚不变、Debug Sync Validation 零错误，双配置各 96/96 零警告，DSH 独立评审 4/4 PASS。
  - 验收：`sample-descriptor-heap-scene-parity`（标签 `gpu`）通过 `ar_triangle` 端到端对照 Set 与 `--descriptor-heap`（含 `--static-gpu-driven --hdr-lighting --ibl directional`）的可见性、探针与 PNG，且冲突/不支持组合显式拒绝、不静默回退。
- [x] T47 [人工] P5 第二批（同场景 Set vs. Heap 对照）里程碑验收。受用户委托复跑三项真机用例，Set/Heap 及 Heap 环境回滚的 PNG 逐字节一致，可见 ID、探针和资源释放检查通过，Debug Sync Validation 零错误。T46 双配置各 96/96，零编译警告。
  - 用户核对同场景 Set/Heap 画面、探针、剔除与 Resize/Validation 证据后，决定进入 P4b（方向光阴影与相机漫游）。

### 前置加固：诊断截断与静态场景装载优化

- [x] T48 错误摘要 UTF-8 码点截断、静态场景前置拓扑校验与 GPU-Driven 单次打包及资产去重：按 UTF-8 码点边界截断并计入省略号预算，抽离共享 `StaticMeshGeometry.h` 前置校验与几何级数扩容、间接路径复用 `packStaticSceneDrawData` 单次打包并传空逐 mesh 缓冲、单次 `open()` 去重资产引用；Debug 与 RelWithDebInfo 各 96/96 零警告通过，DSH 独立评审 9/9 PASS。
  - 验收：`core-summary-truncated`（覆盖 511 ASCII + 中文与 508 ASCII + 中文边界零 U+FFFD）、`render-static-scene-draw-data`（覆盖不完整三角形/越界索引/短法线/非有限材质/退化网格拒绝与 64 小网格几何扩容）、`scene-static-roundtrip`（覆盖 128 实例资产去重与失败保留活动场景）及全量 96/96 双配置门禁通过。

### 默认展示场景与启动（P4b 前置）

参见 [默认展示场景方案](openspec/changes/p4b-showroom-launch/design.md)。先落地自制材质展示室、EXE 相邻路径解析 `AppPaths` 与 VS F5 `--showroom` 入口，为后续 P4b 阴影/漫游与 P6–P7 面板/运行包提供统一验收场景。

- [x] T49 应用路径解析 `AppPaths`、自制材质展示室资产与 CMake 增量部署：实现 `AppPaths` 与 `--showroom` 参数/冲突解析、纯文本自制展示室场景与 `generate_assets.py`（CMake 增量复制文本并生成 `.bin`/`.png` 与同步 `.spv` 到运行目录，配置 VS `--showroom`）；Debug 与 RelWithDebInfo 各 97/97 零警告通过，DSH 独立评审 29/29 PASS（注：`main.cpp` 接线与 F5 真实启动在 T50 兑现，当前 `ar_triangle --showroom` 仍返回退出码 2）。
  - 验收：`app-paths-and-showroom-cli`（CPU）核对 EXE 相对路径、工作目录无关性、`--showroom` 参数冲突拒绝，以及 `StaticSceneSession` 加载展示室 `scene.json` 的实例 ID、共享网格与粗糙度/金属度递增序；`examples/triangle/CMakeLists.txt` 增量同步 `shaders/` 与 `content/showroom/` 并配置 `VS_DEBUGGER_COMMAND_ARGUMENTS "--showroom"`。
- [x] T50 `ar_triangle --showroom` 启动接入与双路径出图验收：`main.cpp` 接入 `AppPaths` 与 `--showroom`、移除硬编码 `AR_TRIANGLE_SHADER_DIR`、补齐启动前资源路径校验与失败收尾，并新增真机 GPU 用例 `sample-showroom-launch`（独立工作目录 1.3 Set 与 1.4 `--descriptor-heap` 双路 PNG/探针等价、多材质校验、显式场景覆盖及冲突/缺失失败路径）；Debug 与 RelWithDebInfo 各 98/98 零警告通过，DSH 独立评审 6/6 PASS。
  - 验收：`sample-showroom-launch`（标签 `gpu`）从独立工作目录运行 `ar_triangle --showroom`（1.3 Set 与 1.4 `--descriptor-heap`），核对两路 PNG/探针一致、多材质差异、显式场景覆盖与缺失资产/冲突开关失败，Debug Sync Validation 零错误。

### P4b：方向光阴影与相机漫游

参见 [P4b 技术方案](openspec/changes/p4b-shadow-free-camera/design.md)。在展示室与小场景上建立单张场景包围盒正交 Shadow Map（独立于主相机可见性列表、Set/Heap 双路径等价）与自由相机漫游。

- [x] T51 P4b 纯 CPU 契约与数学：`scene` 可选 `directional_light`（v1 兼容往返与校验）、`FrameView::viewToWorld` 4×4、`render::DirectionalShadow` 完整光相机与 `orthoRH_ZO` 公式及四象限优先级、`PresentationGraph` 阴影 Pass/Sync2 屏障、`platform::WindowInputTracker` 纯 CPU 状态机与 GLFW 窗口接线、`render::FreeCameraController` 零滚转收敛与往返；Debug 与 RelWithDebInfo 各 102/102 零警告通过，DSH 独立评审 33/33 PASS（注：RHI 阴影执行与相机接线分别在 T52/T53 落地，当前仅建立纯 CPU 契约且不改变既有基线行为）。
  - 验收：`render-directional-shadow`、`render-free-camera`、`platform-input-state`（均为纯 CPU）与 `platform-window-input`（桌面窗口环境组）全过。
- [x] T52 RHI 方向光阴影深度 Pass（Direct + 按 `maxDrawIndirectCount` 分批的独立全场景 Indirect）、`LightingFrame` 240B 双帧槽 UBO 延迟光照与 PCF 比较采样，同步打通 1.3 Set 与 1.4 Descriptor Heap（271 图像/10 缓冲/4 采样器槽）与 `setDirectionalLight`：实现独立全场景分批间接阴影命令、240B 双帧槽 UBO 与 3×3 PCF 比较采样、跨 Resize 持久阴影/UBO 资源、Set/Heap 零分叉映射、运行期 `setDirectionalLight`（零重传且未开阴影管线拒 `castShadows==true`）及球体掠射法线黑点回归修复；Debug 与 RelWithDebInfo 各 103/103 零警告通过，DSH 独立评审 `6fe7ddc6` PASS。
  - 验收：更新 `rhi-descriptor-heap-scene-layout`（含分批逻辑），新增 `sample-directional-shadow-parity`（标签 `gpu`）核对 Direct/Indirect、Set/Heap、离屏投影、运行期换光、Resize 与 Debug Sync Validation 零错误。
- [x] T53 `RuntimeSession` 输入/相机桥接、`ar_triangle` `--shadows` / `--shadow-resolution` / `--free-camera` 与展示室确定性漫游对照：`RuntimeSession` 暴露输入采样、隐藏窗口保护的 `setCursorMode` 与 `activeCamera`，`ar_triangle` 接通 `--shadows`/`--shadow-resolution`/`--free-camera` 并更新 VS F5 展示室启动参数，新增 `sample-free-camera-shadows`（展示室多步漫游、立柱移出主视锥落影保留、固定世界点受光、复位逐字节一致、Set/Heap 等价与 CLI 冲突检查）；Debug 与 RelWithDebInfo 各 104/104 零警告通过，DSH 独立评审 `40cbf446` PASS。
  - 验收：`sample-free-camera-shadows`（标签 `gpu`）在展示室/确定性场景核对多步漫游位姿、固定世界点受光、离屏投影持续可见、`staticSceneUploadCount == 1`、Set/Heap 逐帧一致与非法开关拒绝，Debug Sync Validation 零错误。
- [x] T54 [人工] P4b（展示室 + 方向光阴影 + 自由相机）里程碑验收：用户在本机 RTX 4060 可见窗口实跑展示室方向光阴影与自由漫游并确认“可以的”，配合 T51–T53 双配置 104/104 零警告及 DSH 独立评审全过，P4b 里程碑收口完成；后续按用户确认改为“开发期增量快测，里程碑统一双配置门禁 + DSH”。
  - 用户在本地 RTX 4060 可见窗口下按 F5 进入展示室并分别以 1.3 Set 与 1.4 `--descriptor-heap` 实测实时方向光阴影与自由漫游，核对门禁与 DSH 评审证据后进入 P6–P7（ImGui 调试面板、四配置性能基准与独立运行包）。

### P6：零参 `ar_engine`、6 通道调试视图、ImGui 面板与四配置性能基准

参见 [P6 技术方案](openspec/changes/p6-debug-ui-and-benchmark/design.md)。将主程序收口为零参数启动的 `ar_engine`（历史 P1–P5 模式开关拆至 `ar_sample_harness`），同步落地 6 通道调试视图、纯 ImGui Set/Heap 双路径 `OverlayDraw`、观察预设与 Set/Heap × CPU/GPU 剔除四配置基准体系。

- [x] T55 P6 零参 `ar_engine`、6 通道调试视图、ImGui 面板、观察预设与四配置性能基准：主程序更名 `ar_engine` 零参启动并拆离 `ar_sample_harness`，接入 6 通道调试视图与 Set/Heap 双路径 `OverlayDraw`（Heap 外部槽 271、零传统描述符对象）、单一事件泵 UI 捕获隔离、`ObservationSettings` 原子预设往返、`vkCmdWriteTimestamp2` 非阻塞 GPU 计时、CPU AABB 剔除统一 `vkCmdDrawIndexedIndirectCount`、`PresentMode`（`Fifo/Mailbox/Immediate`）与 `--benchmark` JSON/CSV 导出；Debug 与 RelWithDebInfo 各 110/110（含 36 项 GPU + Sync Validation）零警告通过，RTX 4060 RelWithDebInfo 三档四配置实测 256/4096/16384 跨配置可见数完全一致（16,384 实例 CPU cull 0.421–0.542 ms vs GPU cull 0.202–0.205 ms，Set/Heap 总 GPU 耗时 4.73–4.99 ms 差异 <1%），DSH 独立评审 `2a6e2a2d` 77/77 PASS。
  - 验收：`app-paths-and-showroom-cli`、`app-benchmark-run`、`platform-input-state`、`runtime-observation-settings`、`render-presentation-spec`、`render-graph-plan`、`render-static-scene-visibility`、`rhi-descriptor-heap-scene-layout` 及真机 `sample-showroom-launch`、`sample-free-camera-shadows`、`sample-debug-views-and-overlay`、`sample-four-config-benchmark-parity`、`sample-four-config-benchmark-export` 全绿，双配置 110/110 零警告、DSH 独立评审通过。
- [x] T56 [人工] P6 里程碑验收：用户确认 P6 零参展示室、ImGui 调试面板与三档四配置基准实测表，批准推送 `7607dc9` 至远端（三项 GitHub Actions CI 全绿），确认进入 P7 独立运行包收口。
  - 用户实操零参 F5 画面/面板交互并审阅 RTX 4060 三档四配置基准数据，决定进入 P7。

### P7：独立运行包与毕业交付复现

参见 [P7 技术方案](openspec/changes/p7-standalone-package/design.md)。移除构建树输出路径硬编码，补齐 CMake `install(...)` 零第三方 DLL 绿色便携目录包与中文/空格/只读安装目录端到端验收。

- [x] T57 P7 独立便携运行包与毕业交付复现：移除 `AR_ENGINE_OUTPUT_ROOT` 编译宏，`AppPaths` 落地 `--output` > `AR_ENGINE_OUTPUT_DIR` > 便携优先回退链（`<exeDir>/output` > `%LOCALAPPDATA%\AR Engine` > `%USERPROFILE%\AppData\Local\AR Engine` > `%TEMP%\AR Engine`）与写探针校验、Windows 控制台 UTF-8、预置预设只读回退及 `BenchmarkRun` `$USER_OUTPUT/` 展开与时间戳唯一 `runId`；新增 CMake `install(...)` 组装 38 文件/6.48 MB 零第三方 DLL 便携包（`ar_engine.exe` + 13 个产品 SPIR-V + 展示室/预设/基准/README）及真机 `sample-installed-package` 端到端验收；Debug 与 RelWithDebInfo 双配置各 111/111（含 37 项 `gpu`）零警告通过，DSH 独立评审 `e997caab` 24/24 PASS（含独立复跑 `check_installed_app.py` exit 0）。
  - 验收：`app-paths-and-showroom-cli`、`app-benchmark-run` 与 `sample-installed-package`（`gpu`，中文+空格只读安装前缀、PE 导入表零第三方 DLL、Set/Heap PNG 一致、可重复基准导出与三类错误诊断）全绿，双配置 111/111 零警告、DSH 独立评审通过。

### F0：第二阶段基础建设（Shader 工程、并发观测与层级场景）

参见 [F0 技术方案](openspec/changes/f0-engine-foundation/design.md)。在不破坏单 Vulkan 后端、1.3 Set / 1.4 Heap 双路径等价与独立运行包零第三方 DLL 约束的前提下，补齐 Shader 声明式构建与产物双身份、ADR-0007 依赖（Tracy / ImGui Docking / ImGuizmo）、`core::JobSystem` 与并发环形日志，以及层级 `ar_scene` 稳定 ID 与 v1→v2 迁移。

- [x] T58 F0 第二阶段基础建设（F0-1 Shader 声明式构建 + F0-2 依赖/Tracy/线程池/环形日志 + F0-3 层级 `scene` 与实例级 `castShadows`）：新增 `shaders/shaders.json`（26 变体 / 13 产品）、`shaders/common/`、`scripts/compile_shader.py`（传递 `#include`、`logical_variant_id` vs `artifact_identity`、按 `$<CONFIG>` 隔离、事务式 `spirv-val` 后发布）与 `cmake/ArShaders.cmake` 并收口 T57 遗留三项 CLI/安装断言；`vcpkg.json` 接入 `tracy`/`imgui[docking-experimental]`/`imguizmo`，落地可选 `AR_ENABLE_TRACY`（OFF/ON 双验证 0 警告）、`core::JobSystem`（固定线程池/取消/有序关停/`workerCount==0` 同步模式）与线程安全 `DiagnosticSession` 内存环形缓冲；升级 `ar_scene` 为 EnTT 层级场景（保持不链接 `ar_assets`、`kMaxHierarchyDepth = 1024` 迭代求值、v1→v2 迁移与环/无效父拒绝），并端到端打通实例级 `MeshRenderer.castShadows`（Direct/Indirect × Set/Heap 全路径消费）；Debug 与 RelWithDebInfo 双配置全量门禁各 114/114（含 37 项 `gpu`）零警告通过，B1/B2/B3 修复后受影响双配置 7/7 及 `scene-hierarchy-and-migration` 连续 20/20 全绿，DSH 独立评审 `474963d8` PASS（独立复跑 Debug 20/20 通过）。
  - 验收：`shader-build-pipeline`、`shader-build`、`core-job-system-and-log-ring`、`scene-hierarchy-and-migration`、`sample-directional-shadow-parity`、`sample-installed-package` 与全量双配置 114/114 零警告通过，DSH 独立评审 `PASS`。

### E2：离屏视口与停靠式编辑器工作台

参见 [E2 技术方案](openspec/changes/e2-dockable-editor-shell/design.md)。先落地离屏 `ViewportResources`、64 逻辑/65 物理槽多纹理 `OverlayDraw`（Set/Heap 全等价、零重复 Gamma、在途安全退役），再落地单窗口 ImGui Docking 五大固定面板、`SceneOutline` 版本缓存、中文回退字体与 `F11` / `--pure-viewport` 纯画面模式。

- [x] T59 E2 离屏视口与停靠式编辑器工作台（E2a + E2b）：拆分每代 `ViewportResources`（双帧槽深度/GBuffer/HDR/离屏 `ViewportColor` 与 Set 描述符池、`kMaxRetiredViewports = 2` 有界在途退役与 `Frame::boundViewport` 保活、场景管线动态 `Viewport`/`Scissor` 零重建），升级 `OverlayDraw` 与 `shaders/overlay.*` 至 64 逻辑 / 65 物理槽（Heap 271..335 槽、`kHeapTotalSceneImages = 336`、24B Push Constant 双位 sRGB 标志零重复 gamma、非法/过期 `OverlayTextureId` 在 acquire 前拒收不毒化会话），扩展 `PresentationGraph` 支持 `EditorViewport` 活跃与 `0×0` 折叠；在 `StaticSceneSession` / `RuntimeSession` 新增按 `(sceneGeneration, revision)` 缓存的 `sceneOutline()`、`findSceneNode()` 与无锁快照 `recentDiagnostics()`；在应用私有 `examples/triangle/editor/` 落地 `EditorShell`（单窗口 ImGui Docking、`msyh.ttc` 中文字体回退链、五大停靠面板、`EditorInputRouter` 右键漫游与首帧跳变抑制、原子写 `editor_prefs.json` / `editor_layout.ini`、`--pure-viewport` 与 `F11` 纯画面切换，移除旧 `DebugPanel`）；统一根 `build/` 双配置干净门禁 Debug 与 RelWithDebInfo 各 119/119（含 39 项 `gpu` + Sync Validation）零警告通过，DSH 独立评审 `1583633b` 一次 PASS（无阻断项，独立复跑 4 项代表用例全过）。
  - 验收：`rhi-overlay-texture-registry`、`rhi-descriptor-heap-scene-layout`、`sample-offscreen-viewport-parity`（`gpu`）、`editor-input-routing`、`editor-layout-and-selection`、`sample-editor-workbench`（`gpu`）及既有展示室/安装包全量双配置 119/119 零警告通过，DSH 独立评审 `PASS`。

### E1a：HDR 环境、确定性 IBL、Reverse-Z 天空盒、完整 PBR 材质与按效果 Pass 拆分

参见 [E1a 技术方案](openspec/changes/e1a-hdr-ibl-and-pbr-materials/design.md)。在 E2 冻结基线上收口三项架构复核改进，交付 Radiance `.hdr` 受控解码、确定性 CPU IBL 烘焙、48B 切线顶点与 128B 完整 PBR 材质、4 目标 GBuffer（`EmissiveAo` `RGBA16F`）、Reverse-Z 天空盒、异步环境加载与运行期材质编辑，并按《渲染 Pass 设计规范》完成全部既有与新增 Pass 的按效果目录拆分。

- [x] T60 E1a HDR 环境、确定性 CPU IBL、Reverse-Z 天空盒、完整 PBR 材质、按效果 Pass 拆分与异步环境/材质编辑（E1a-0~E1a-3）：收口 E2 三项复核改进（`SceneOutline` 发布期预建并按 `outlineRevision` 窄化失效粒度、`EditorShell` Hierarchy 树缓存与 `buildFontAtlas` 上限修复、`Attachment` 下沉 `DeviceResources`）；新增 `EnvironmentAsset` 受控 `.hdr` 解码（原地校验与直读 `stb` 缓冲降采样、SHA-256 身份）、`TangentSpace` MikkTSpace 确定性切线拆点与完整 glTF PBR 提取（normal/emissive/occlusion/doubleSided/共享 `KHR_texture_transform`）、48B 顶点 / 128B 材质 / 256B `LightingFrameGpu` / 40B 探针及确定性可取消 CPU IBL 烘焙；升级 4 目标 GBuffer（`EmissiveAo`）、8 通道 Debug View、Set 256 槽 / Heap 339 槽、硬件 sRGB/UNORM 按用途视图、动态 `environmentSpecularMipCount`（1–8）Render Graph 契约、预乘 Alpha Reverse-Z `skybox.frag`（14 个产品 Shader，零 `DemoteToHelperInvocation` 依赖）与 `GpuFrameTimings::skyboxMs`，并按效果拆分 `engine/render/src/passes/*` 与 `engine/rhi/src/vulkan/passes/*`（含 RenderDoc 区域标签）；在 `RuntimeSession` 与 `EditorShell` 落地 `JobSystem` 异步环境请求/取消/回滚/关停汇合、内置 `studio_sky.hdr`、共享/单实例覆写材质编辑与 Sky/Material Inspector；统一根 `build/` 双配置干净门禁 Debug 与 RelWithDebInfo 各 122/122（含 40 项 `gpu` + Sync Validation）零警告通过，三项架构复核收口修复后受影响 8/8 双配置再通，DSH 独立评审终树 `f2d99d28` PASS（首轮 + 增量复核均独立复跑 4 项用例通过）。
  - 验收：`assets-hdr-and-pbr-material`、`render-environment-bake`、`render-graph-plan`（含 3/6 层 mip 全覆盖）、`render-presentation-spec`、`rhi-descriptor-heap-scene-layout`、`runtime-observation-settings`、`editor-layout-and-selection`、`sample-skybox-and-pbr-parity`（`gpu`，Set/Heap + Sync Validation 含 6/3 层 mip、负缩放切线、双面法线、AO/Emissive/UV、天空盒、异步取消回滚与材质覆写）及既有展示室/安装包全量双配置 122/122 零警告通过，DSH 独立评审 `PASS`。

### R1：全引擎架构重塑 Phase 1（`ar_core` 基础原语、数学几何、内存模型与新一代 `JobSystem`）

参见 [R1 提案](openspec/changes/r1-core-primitives/proposal.md) 与 [01 core 与内存并发](docs/架构重塑/01-core与内存并发.md)。在 E1a 冻结基线之上零破坏补齐 `ar_core` 现代底层原语，不改动既有模块行为与 122 项回归。

- [x] T61 `ar_core` 基础工具、断言守卫、显式 `CVarRegistry` 与统一数学/几何/颜色：落地 `Assert`/`ThreadAffinity`（Release 内联零开销）/`BitFlags`/`Clock`/`Hash`/`Uuid`/`NameId`/显式无单例 `CVarRegistry` 及 `Math`/`Bounds`/`Color`（CMake `PUBLIC` 锁定 `glm::glm`、`GLM_FORCE_RADIANS`、`GLM_FORCE_DEPTH_ZERO_TO_ONE`，不反转右手系）；`core-utils-and-math` 与公开头探针全过，双配置 125/125 零警告，DSH 独立评审 `17e009da` PASS。
  - 目标：新增 `Assert.h`、`ThreadAffinity.h`、`BitFlags.h`、`Clock.h`、`Hash.h`、`Uuid.h`、`CVar.h`、`Math.h`（CMake `PUBLIC` 锁定 `GLM_FORCE_RADIANS` 与 `GLM_FORCE_DEPTH_ZERO_TO_ONE`）、`Bounds.h`、`Color.h` 及实现与公开头探针。
  - 验收：CTest `core-utils-and-math` 与 `public-headers` 通过，增量构建零警告。
- [x] T62 `ar_core` 8 字节世代句柄、双槽表与帧级/块级 CPU 内存原语：落地 8B `Handle<Tag>`（校验非零索引与世代）、`SlotPool`/`DenseSlotMap`（12-bit 池盐 + 局部 20-bit 世代耗尽停槽防 ABA）、`FrameLinearArena`（对齐/溢出防护/Debug `0xCD` 毒药/PMR 适配）、`FixedBlockPool`（构造异常归还槽位）与 `MemoryTag` 原子预算统计；`core-handle-and-memory` 与公开头探针全过，双配置 125/125 零警告，DSH 独立评审 `17e009da` PASS。
  - 目标：新增 `Handle.h`、`SlotPool.h`（`SlotPool` + `DenseSlotMap`）、`Memory.h`（`kCacheLineSize`、`FrameLinearArena` + `ArenaMemoryResource`、`FixedBlockPool`、`MemoryTag`）及公开头探针。
  - 验收：CTest `core-handle-and-memory` 与 `public-headers` 通过，增量构建零警告。
- [x] T63 `ar_core` 新一代双车道 DAG `JobSystem` 与 `MainThreadInbox`：保留既有 `JobSystem` 兼容接口，落地 `Frame`/`Background` 双车道物理隔离、`WorkStealingRange` `parallelFor`（RAII 汇合防栈悬空 + 异常统一转 `Error`）、Frame 车道 Help-While-Waiting 防嵌套死锁、`TaskOutcome<T>`/`TaskHandle<T>`、DAG `prerequisites` 失败传播（`PropagateFailure`/`RunAlways`）、对称双车道关闭及有界 `MainThreadInbox<T>` 无死锁关闭；`core-job-system-v2` 与 `core-job-system-and-log-ring` 全绿，双配置 125/125 零警告，DSH 独立评审 `17e009da` PASS。
  - 目标：保留既有 `JobSystem` 兼容接口，扩展双车道（`Frame`/`Background`）、`WorkStealingRange`、Frame 车道 `Help-While-Waiting` 防嵌套死锁、`TaskOutcome<T>`/`TaskHandle<T>`、DAG `prerequisites` 失败传播（`JobStatus::Failed` + `PropagateFailure`/`RunAlways`）及 `MainThreadInbox<T>`。
  - 验收：CTest `core-job-system-v2` 与既有 `core-job-system-and-log-ring` 全绿，增量构建零警告。

### R2：全引擎架构重塑 Phase 2（`ar_rhi` 六层 Vulkan 1.3/1.4 硬件底座）

参见 [R2 提案](openspec/changes/r2-rhi-foundation/proposal.md)、[R2 设计](openspec/changes/r2-rhi-foundation/design.md) 与 [02 rhi 六层架构](docs/架构重塑/02-rhi六层架构.md)。采用绞杀者模式并行构建彻底去业务化的 6 层硬件底座，保留既有 `RhiSession` 与 125 项回归零破坏。

- [x] T64 P2a：收口 C-21（`SlotPool::clear` 防 ABA）并落地 `Device`、不可变 `DeviceCaps`、多队列 `QueueScheduler`/`FrameClock` 与跨队列 `RetireQueue`：`SlotPool`/`DenseSlotMap::clear()` 保留每槽代际历史（5,000 次抗 ABA 回归通过），独立 `Device`/`VulkanLoader`/`VulkanDevice`/`QueueScheduler`/`RetireQueue` 通过 RTX 4060 Debug + RelWithDebInfo 双配置 141/141 零警告门禁与 DSH 独立评审 `PASS`。
  - 目标：修正 `SlotPool`/`DenseSlotMap::clear()` 推进池盐基准；落地 `Handles.h`/`Types.h`/`Capabilities.h`/`Queue.h`/`Device.h` 与私有 `VulkanLoader`/`VulkanDevice`/`QueueScheduler`/`RetireQueue`，支持逻辑三队列与单队列透明回退、`SyncPointSet` 退役及录制借用保活/弃录释放。
  - 验收：CTest `core-handle-and-memory`、`rhi-device-caps-immutable`、`rhi-queue-timeline-sync-point`、`rhi-retire-queue-deferred-reclaim` 全绿，公开头探针零泄漏，增量构建零警告。
- [x] T65 P2b：`ResourceStore`（`BufferStore`/`ImageStore`/`ViewCache`/`TrackedResourceState`）与 `SamplerLibrary`：机械隔离遗留句柄为 `Legacy*`，落地多 mip/layer/cube/depth `BufferStore`/`ImageStore`（内部提交后发布状态 + 从属视图级联退役）与 8 预设去重 `SamplerLibrary`，双配置 141/141 零警告与 DSH 评审 `PASS`。
  - 目标：机械隔离既有 `RhiSession` 遗留句柄命名，落地规范 `Buffer.h`/`Image.h`/`Sampler.h` 与实现；支持多 mip/layer/cube/depth/HDR 资源、`ViewCache` 父销毁级联退役、持久图像按 `(aspect, mip, layer)` 跟踪状态且仅在 `submit()` 成功后发布，以及 8 个 `SamplerPreset` 哈希去重。
  - 验收：CTest `rhi-resource-multimip-and-view-cache`、`rhi-sampler-presets-dedup`、`rhi-image-destroy-cascade-views` 全绿，Debug Validation + Sync Validation 零错误。
- [x] T66 P2c：`TransientPool`、`SpanAllocator`、双轨上传（`FrameStagingRing` + `AsyncUploader`）与 `ReadbackChannel`：落地 8 帧 TTL 瞬态池、区间合并分配器、确定性回绕 `FrameStagingRing`、带不可变 QFOT 移交记录与局部图保留及半提交零泄漏回滚的 `AsyncUploader` 与有界异步 `ReadbackChannel`，双配置 141/141 零警告与 DSH 评审 `PASS`。
  - 目标：落地瞬态缓冲/图像池（Hash64 分桶复用 + 8 帧 TTL 淘汰）、合并区间 `SpanAllocator`、32 MiB `FrameStagingRing`、多线程双轨 `AsyncUploader`（16 MiB `StaticRing` + `DynamicStaging` + 跨队列 `SyncPoint`）与非阻塞 `ReadbackChannel`。
  - 验收：CTest `rhi-transient-pool-reuse-and-ttl`、`rhi-staging-ring-wrap`、`rhi-async-uploader-cross-queue-sync`、`rhi-span-allocator-coalesce`、`rhi-readback-async-poll` 全绿，Debug Validation + Sync Validation 零错误。
- [x] T67 P2d：统一 `BindingSystem`（动态 Bindless 槽池 + 1.3 Set / 1.4 Heap 共享 SPIR-V 同构）：落地零硬编码业务偏移 5 类动态 Bindless 槽池、槽 0 默认占位与录制/跨队列安全退役，1.3 Set 与 1.4 Heap 共用同一 `rhi_bindless_parity.comp` SPIR-V 逐字节一致，双配置 141/141 零警告与 DSH 评审 `PASS`。
  - 目标：落地无硬编码业务偏移的动态 Bindless 槽池（`SampledImage`/`StorageImage`/`UniformBuffer`/`StorageBuffer`/`Sampler`）与槽 `0` 默认兜底，遵循 P5 契约在 1.3 Set 与 1.4 Heap 路径复用同一份 SPIR-V（含逐帧 UBO）并接入 `RetireQueue` 安全退役。
  - 验收：CTest `rhi-binding-set-and-heap-parity`、`rhi-binding-slot-retire-no-hazard` 全绿，双路径逐字节等价，Debug Validation + Sync Validation 零错误。
- [x] T68 P2e：薄 `CommandContext`（+ RAII 守卫）、纯 WSI `Swapchain`、动态命名 `GpuTimings` 与离屏冒烟：落地薄录制器与三守卫、`generateMipmaps`、纯 WSI `Swapchain`（含 Present Fence 与 10 轮缩放零泄漏）及动态命名 `GpuTimestampPool`，31/31 公开头探针与双配置 141/141 零警告全过，DSH 独立评审 `PASS`。
  - 目标：落地薄命令录制器与 `ScopedRendering`/`ScopedGpuPass`/`ScopedDebugLabel`、`dispatchThreads`、`generateMipmaps`、纯 WSI `Swapchain`（含 Present Fence）、动态命名 `GpuPassTiming`/`GpuTimingFrame` 及最小前向兼容 `Shader`/`Pipeline` 入口。
  - 验收：CTest `rhi-cmd-offscreen-compute-and-graphics`、`rhi-gpu-timings-dynamic-passes`、`rhi-swapchain-resize-no-leak`、公开头探针与全量双配置门禁（141/141 零警告）+ DSH 独立评审 `PASS`。
- [x] T69 P3a：RHI 边界收口 + `shaders/shared/` 单一真源 DTO + 离线 `ar_shader_reflect`（Khronos SPIRV-Reflect）：落地 `FormatFeatures`/`queryImageFormatSupport`（前置 Vulkan 确定性规则）、15 个公开头 `impl()` 收口至 `detail::RhiAccess`、`DeviceChildRegistry` 子对象安全关闭、`StagedBufferSlice<T>`/`FrameDataSlice<T>` 权威分离、双编译 `shaders/shared/*.h` 与离线 `ar_shader_reflect`（含 `-O` 下 `--dto-spv` 伴生校验）；双配置 152/152 零警告 + 阻断修复后双配置增量 3/3 复核通过，DSH 独立评审 `653b1c02` PASS。
  - 目标：补齐 `Device::formatFeatures()`/`queryImageFormatSupport()`、收回公开 `impl()` 至 `detail::RhiAccess`、`Device` 统一关闭顺序守卫与 `FrameDataSlice<T>`；落地 `shaders/shared/*.h` 双编译 DTO 与离线 `ar_shader_reflect` 接入 `compile_shader.py`/`ArShaders.cmake` 产出 `.armeta`。
  - 验收：CTest `shader-shared-dto-layout-parity`、`shader-reflect-rejects-offset-drift`、`shader-reflect-rejects-push-overflow`、`rhi-format-features-and-access` 全绿，增量构建零警告。
- [x] T70 P3b：完整 `rhi::ShaderLibrary`（清单 + `.armeta`）+ `ShaderValidator` + Display 与 Shadow/Cube 双后端验证：实现清单/反射加载与 `content_hash64` 核验、`ShaderValidator`（set/binding/类型、固定数组容量、Push 预算、附件数、顶点输入 location/数值类型/位宽/分量校验）、`CommandContext::bindPipeline()` 自动幂等全局绑定，Display 与 Shadow（白边 `ClampToBorder`+`LessOrEqual`）+Cube 同 `.spv` 在 Set 1.3/Heap 1.4 208 项断言全过，DSH 独立评审 `653b1c02` PASS。
  - 目标：扩展 `ShaderLibrary` 支持 `loadManifest`/`getOrLoad` 与完整反射签名；新增 `ShaderValidator` 前置拦截不兼容布局/Push/颜色输出；以同份 SPIR-V 实测 Display 参数与分离 `texture2D`/`textureCube` + `samplerShadow`（白边 `ClampToBorder` + `LessOrEqual`）在 1.3 Set 与 1.4 Heap 等价。
  - 验收：CTest `rhi-shader-library-load-and-route`、`rhi-shader-validator-mismatch-reject` 全绿，Debug Validation + Sync Validation 零错误。
- [x] T71 P3c：拆分 `PipelineKey` + 完整 `PipelineCache`（`prewarm`、防碰撞与动态状态零重建）：拆出 `PipelineKey.h/.cpp` 实施逐字段规范化哈希（排序特化/顶点布局、`-0.0f`、动态深度偏置隔离）与严格等价比较，新增 `PipelineCache::prewarm()` 与命中统计，多帧动态 viewport/scissor/clear 零重建通过，DSH 独立评审 `653b1c02` PASS。
  - 目标：拆分 `PipelineKey.h/.cpp` 实施逐字段规范化哈希与严格等价比较；补齐 `PipelineCache::prewarm()` 与动态 viewport/scissor/depthBias 零重建验证。
  - 验收：CTest `rhi-pipeline-key-dedup-and-collision`、`rhi-pipeline-dynamic-viewport-no-rebuild` 全绿。
- [x] T72 P3d：持久化磁盘 `DriverPipelineCache`：落地 56B 头部（`ARPC`/schema/后端/硬件 UUID/驱动/`payloadSize`/`payloadHash64`）校验、4 种损坏/错配安全降级空缓存并记 `rhi.pipeline_cache.fallback` 及仅正常 `Device::close()` 时同目录 `MoveFileExW` 原子落盘，读写往返与降级用例双配置全绿，DSH 独立评审 `653b1c02` PASS。
  - 目标：落地 56B 头部（`ARPC`/版本/后端/硬件 UUID/驱动/PayloadHash64）校验与损坏错配降级，仅在正常 `Device::close()` 原子落盘。
  - 验收：CTest `rhi-driver-cache-roundtrip`、`rhi-driver-cache-corrupt-and-mismatch-fallback` 全绿。
- [x] T73 P3e：开发期事务式热重载闭环：实现 `Device::reloadShader`/`reloadShaderFromFiles` 先建候选模块与全部关联候选管线、3 类坏候选回滚保旧、两帧在途时原子切换并将旧 `VkPipeline`/`VkShaderModule` 经 `RetireQueue` 延迟安全回收，双配置 152/152（0 warnings）+ 阻断修复后增量复核全过，DSH 独立评审 `653b1c02` PASS。
  - 目标：落地候选 SPIR-V 与候选 PSO 事务构建，失败回滚保旧、成功帧边界切换并将旧对象交 `RetireQueue` 等在途两帧完成回收。
  - 验收：CTest `rhi-pipeline-hot-reload-retire-safety`、全量双配置门禁零警告与 DSH 独立评审 `PASS`。

### 基础正确性前置修复

- [x] T78 基础并发、上传及失败路径修复（T76 前置）：修复 Jobs 终态发布与捕获寿命、TaskHandle 副本一次性结果、槽表/内存池异常回滚；一并修复 U1/U2 上传预约与登记回滚、U3 UI 溢出释放、U4 Shader 文件系统错误、U5 Benchmark 原子替换，以及已复现的 G2 池跨提交复用。相关红测已复现，最终双配置各 162/162、零编译警告、14/14 门禁命令通过，DSH 独立评审树 2aadcc23（29/29）PASS；G1 随后由 T79 完成专项验证与修复。

- [x] T79 Graph 物理别名源范围专项验证（T76 前置）：以合法的多阶段连续读取及不同 mip/layer 访问构造同帧复用，核对图像和缓冲的实际别名屏障源范围，再用 GPU 同步验证确认；旧策略已由 CPU 断言及旧执行器真机 WRITE_AFTER_WRITE 复现；已改为编译器子资源前沿及跨虚拟所有者传递，图像/缓冲物理复用与 Set/Heap 回归通过；最终双配置增量构建零警告、各 162/162，14/14 验证命令通过，DSH 独立评审树 231b7eb6（10/10）PASS、独立抽样 2/2 通过。

### R4：全引擎架构重塑 Phase 4（动态 `RenderGraph`、窄上下文与自治效果 Pass 迁移）

参见 [R4 提案](openspec/changes/r4-render-graph-and-passes/proposal.md)、[R4 技术方案](openspec/changes/r4-render-graph-and-passes/design.md)、[04 render 与 RenderGraph](docs/架构重塑/04-render与RenderGraph.md) 与 [渲染 Pass 设计规范](docs/standards/渲染Pass设计规范.md)。在 R3 冻结基线（`e6f0552`）之上落地每帧动态 `RenderGraph`（两层强类型句柄/访问令牌、三类窄录制上下文、Usage 自动反推、视图 Bindless 槽缓存与 `FrameLinearArena` 稳态零堆分配），并按纵切绞杀者路线把效果 Pass 迁回 `engine/render/src/passes/`（统一消费 R3 分离 Bindless 契约，默认优先 Vulkan 1.4 `VK_EXT_descriptor_heap`，RHI 底层静默保留 `Set 1.3` 自动回退），最终彻底清退 `engine/rhi/src/vulkan/passes/` 与旧 `PresentationGraph`。

- [x] T74 P4a：动态 `RenderGraph` 内核、三类窄上下文门面、`PassPrepareContext` 与事务执行器
  - 目标：新增 `RenderGraphTypes.h`、`PassContext.h`、升级 `RenderGraph.h` 及 `engine/render/src/graph/{RgInternal.h,RgResources.cpp,RgCompiler.cpp,RgExecutor.cpp}`，落地 SSA 资源句柄 + Pass 局部访问令牌、三类窄上下文（Graph 自动代管 `ScopedRendering`/`DebugLabel`/`GpuPass`）、子资源级 Sync2 屏障与死 Pass 裁剪、`ImageUsage`/`BufferUsage` 自动反推、`TransientBindingCache`、物理瞬态同帧复用同步防护、`FrameLinearArena` 稳态零堆分配及失败/丢弃零污染回滚。
  - 验收：CTest `render-graph-dead-pass-cull`、`render-graph-subresource-sync2-barriers`、`render-graph-cycle-and-uninit-reject`、`render-graph-zero-heap-steady-state`、`render-graph-gpu-exec-and-rollback`（`gpu`）与 `public-headers` 全绿，增量构建零警告。
- [x] T75 P4b：纵切验证 `ViewDesc`/`OverlayData` + 自治 `DisplayPass` 与 `OverlayPass`（Set/Heap 双路径出图）
  - 目标：落地 `View.h`、`OverlayData.h` 及基于 R3 分离 Bindless 与新 `RenderGraph` 窄上下文的 `DisplayPass`（HDR→ACES sRGB、曝光 EV、8 通道 DebugView 自动裁剪无用分支）与 `OverlayPass`（多纹理 UI 合成，零 ImGui 头）。
  - 验收：CTest `render-display-and-overlay-set-heap-parity`（`gpu`，Heap 1.4 默认与 Set 1.3 逐字节等价，Sync Validation 零错误）全绿。
  - 修复复核：补齐 Normal、MetallicRoughness、MainDepth、Emissive、AO 的像素与裁剪断言及 Set/Heap 对照，双配置增量复核各 11 项通过，随后完整干净门禁两配置各 158/158（63 项 GPU）零警告、输入身份复核通过，DSH 独立评审树 b739e3d4 PASS（独立抽样 3/3 通过，部分大文件与 Shader 为抽样覆盖）。
- [x] T76 P4c-1：核心延迟管线 Passes 自治实现与零 RHI 修改扩展验证
  - 合并收口：多 mip 演示及真实场景上传→RenderPipeline/Renderer→Cull/Shadow/GBuffer/Lighting/Skybox/Display 组合验收已实现，覆盖奇数尺寸/启停/裁剪、主相机与光源独立可见集、Direct/Indirect、Heap/Set、曝光与天空旋转；红测修复新读阶段与 stage/access 配对可见性缺口、Graph 回调/arena 关闭崩溃和候选上传注入未启用。最终双配置干净门禁各 171/171（70 项 GPU）、零编译警告、14/14 命令及输入身份通过；DSH 独立评审树 010a2df6（31/31 登记）PASS，独立复跑多 mip 与组合管线 2/2 通过；T76 完成。T77 仅完成组合根与资源持有者前置，Runtime/视口/UI/截图真实入口迁移及旧 RHI 效果清退仍未完成。
  - Skybox 纵切：新增 Load 保留 HDR、仅覆盖 depth=0 的背景合成；定向测试已先失败后通过，覆盖混合前景/背景、六方向与上下不对称 cube、平移/旋转、强度/曝光、限幅、尺寸变化、关闭时裁剪与 Set/Heap 整图一致；双配置完整干净门禁各 168/168（68 项 GPU）、零编译警告、14/14 命令及输入身份复核通过；DSH 独立评审树 5c7f9507（15/15）PASS、独立复跑 2/2。多 mip 演示与 T77 仍待完成。
  - 光照消费者纵切：已实现五 GBuffer、FrameGpu/LightGpu、可选 Shadow/IBL 的 Graph 读集与线性 HDR 输出；直接光 CPU 参考、真实 ShadowPass 的 PCF/白边/偏置、IBL 分面分 mip、AO/自发光、相机变换及 Set/Heap 对照通过；双配置干净门禁各 166/166（67 项 GPU）零警告，补元数据空状态保护后最终双配置增量复核各 166/166、14/14 命令及输入身份通过；DSH 独立评审树 30ad7148（17/17）PASS、独立复跑 2/2。Skybox、多 mip 演示与 T77 产品入口迁移仍未完成。
  - Shadow 进展：新增标准 Z 自治深度生产者、共享 Push DTO 与分离 Bindless Shader，光源视图 Direct/Indirect、emitted 偏移、空/零容量和上下不对称深度用例已先失败后通过；完整双配置各 164/164、66 项 GPU、零编译警告、14/14 门禁命令及身份复核通过，DSH 独立评审树 fce8f23c（15/15）PASS、独立复跑 2/2。比较采样/PCF 随后续光照消费者验收，未勾本任务。
  - GBuffer 进展：新增自治 GBufferPass 与分离 Bindless Shader，固定四附件加 Reverse-Z 深度；Direct/IndirectCount 全通道对照、计数偏移 4 哨兵、零容量清屏、实例缓冲范围与过期元数据拒绝已纳入验收，完整双配置各 162/162、零警告、输入身份复核通过，DSH 独立评审树 95a5aa10 PASS（16/16 覆盖）。
  - 首段进展：新增 GpuCullPass 与 CpuCullReference，通过动态 Graph 清零计数并写入 20B 索引间接命令，覆盖正常/截断/零容量、空输入、全不可见、Set/Heap 与同步验证；完整双配置各 160/160、零警告、输入身份复核通过，首段 DSH 独立评审树 63ce32a7 PASS（15/15 覆盖）；其余几何、光照、阴影及多 mip 效果继续按本任务目标迁移。
  - 目标：在 `engine/render/src/passes/` 落地 `GpuCullPass` + `CpuCullReference`、`ShadowPass`（标准深度、清值 1.0 + 白边 `ClampToBorder`/`LessOrEqual`）、`GBufferPass`（Direct/IndirectCount 双路径 4 附件+深度）、`DeferredLightingPass`（完整 PBR+IBL+3×3 PCF）、`SkyboxPass`（`LoadOp::Load` 仅覆盖 `depth == 0`）与独立多级 Mip 后处理演示 Pass（零修改 `ar_rhi`）。
  - 验收：CTest `render-deferred-pbr-ibl-shadow-pixel-parity`、`render-gpu-vs-cpu-cull-parity`、`render-new-pass-zero-rhi-edit`（均为 `gpu`）全绿，Debug Sync Validation 零错误。
- [x] T77 P4c-2：产品入口切换至新 `render::Renderer` 与彻底清退 `engine/rhi/src/vulkan/passes/`
  - RuntimeRenderer 拆分收口：FrameCapture、ViewportTargets、OverlayResources、FrameTelemetry、ViewPreparation 已成为 render 平级组件，Renderer 保持执行核；双配置门禁各 173/173、14/14 命令通过，DSH 评审树 754e2429（21 文件）PASS、独立抽样 6/6。该批仅完成 R4 拆分。
  - 目标：组合 `render::Renderer` / `RenderPipeline` 接入运行入口，完成展示室/阴影漫游/离屏视口/安装包/四配置基准回归对照后，彻底删除 `engine/rhi/src/vulkan/passes/`、旧 `PresentationGraph` 与旧 `planRenderGraph` 兼容壳。
  - 验收：全量双配置干净门禁（Debug / RelWithDebInfo 零警告、CTest 全绿）与 DSH 独立代码审查 `PASS`。
  - 结果：已完成全产品入口（展示室/编辑器工作台/阴影漫游/四配置基准/便携安装包）切换至 `rhi::Device` + `rhi::Swapchain` + `render::Renderer`/`RenderPipeline` 与 `EnvironmentResources` 批量上传，彻底删除 26 个旧 `vulkan/passes/`、`PresentationPasses.cpp`、`PresentationGraph.*`、旧 thin-shell Pass 与 `planRenderGraph`；基线全量双配置干净门禁各 170/170（70 项 GPU）零警告通过，修复 acquire 后异常恢复（`AcquireRecoveryGuard` + `Swapchain::recreate` 信号量重建）、探针实际采样尺寸、能力报告真实 API 版本与环境回滚测试钩子后，增量双配置构建零警告、受影响 Debug 9/9 与 RelWithDebInfo 6/6 全过，DSH 独立评审暂存树 `600e039d`（独立抽样 2/2）`PASS`。

- T76 首段评审观察：后续 GBuffer 接入时校验 instanceCount 与实例缓冲范围及 CPU 参考输入一致；DrawIndexedIndirectCount 读取 counts[1]（偏移 4），最大绘制数受 capacity/设备上限约束。补充跨近平面/相机位于 AABB 内用例按消费者需求实施。

- T76 GBuffer 评审观察：T77 接线保留 materialIndex 打包侧范围校验，在 BindingSystem 关闭前释放 Pass 采样器；按需求补新 Shader 法线贴图/双面分支与设备绘制上限用例，并显式约定深度清值。零容量时剔除仍统计 visible，绘制跳过。

## 人工待办（不阻塞队列）

- 云端 “Engine CPU build and test” 使用 `--no-gpu`，已配置自动触发与 vcpkg 二进制缓存。后续通过对应提交的 GitHub Actions 日志核对 Windows runner 与缓存命中。

- 首次使用自动循环前：修正 Codex CLI 的默认模型（见 [自动运行](docs/workflow/自动运行.md) 的注意事项），设置 `CLAUDE_CODE_GIT_BASH_PATH`，然后用 `--max-tasks 1` 试跑 T01。

### R5a：RenderWorld 增量实例与资源迁移

方案见 [R5a 设计](openspec/changes/r5a-render-world-incremental/design.md)，行为见 [提案](openspec/changes/r5a-render-world-incremental/proposal.md)。先做可独立验证的 CPU/GPU 增量链路，再接场景、资产与 Runtime 后续变更。

- [x] T80 CPU InstanceTable：稳定对象 ID 与代数句柄、紧凑 SoA、每槽差分计划及成功提交确认。
  - 进展：CPU 红测已实际失败后通过，稳定句柄、SoA、三槽/慢槽差分、160B 单条快照、删除压紧及提交确认已实现；最终双配置干净门禁各 174/174、零编译警告，14/14 命令和输入身份复核通过，C++ 暂存快检 4 文件通过。DSH 独立评审树 7e811047（16/16）PASS，独立运行 4 cases / 137 assertions 全过；GPU 上传与产品接线未实施。
  - 验收：`render-world-instance-table`，双槽补传、快照后编辑、放弃/乱序确认、删除压紧、非法输入与跨表拒绝；不代表 GPU 或产品增量迁移完成。
- [x] T81 GPU 实例帧槽：局部上传、扩容、在途保护及提交失败补传。
  - 工程结果：逐槽 SSBO、160B 差分复制、倍增候选与成功提交确认已实现；与 T82 共用私有 GpuRecordSlots，Heap/Set 数值及回滚验证通过。按 2026-12-01 用户约定先集中提交，当时暂缓 DSH；现已随 T81–T83 集中评审 PASS，产品接线由 T83 完成。
  - 验收：`render-world-dirty-slot-partial-upload`、`render-world-multiframe-no-hazard`，Heap/Set 真机读回及 Sync Validation 零错误。
- [x] T82 MeshPool / MaterialPool：共享几何和逐槽材质版本。
  - 工程结果：资产 ID/版本几何租约、范围失败回滚、稳定材质索引、独立覆盖、128B 分槽差分及旧纹理保活已实现；新增两 GPU 用例红测后转绿，两配置干净重编零警告、各 178/178（74 GPU），C++ 12 文件与输入身份复核通过。RelWithDebInfo 首次 D8040 后按项目并行度 2 重编通过；最终 results.json 为 4 条成功复核命令，其余本轮命令见各日志。该轮未包含 T83；现已随 T81–T83 集中评审 PASS。
- [x] T83 RenderWorld 组合与产品接线：Light/Environment 池、局部编辑、旧 StaticScene 资源清退。
  - 工程结果：产品接入 RenderWorld，实例/材质/光源组合提交、冻结捕获和环境保旧，删除 SceneResources；材质因子编辑实测仅 128B。双配置全量基线各 179/179；随后双候选共享分配器缺陷红测复现并修复，最终两配置增量零告警、各 18/18（含安装包/基准），未重复干净重编。DSH 已对 27857af..d30e852 集中评审 PASS（最终树 7bf7dba6）；无性能量化或云端验证。
- [x] T84 [人工] R5a 里程碑验收：画面、局部上传量与资源生命周期。
  - 收口补修：按复核建议将 GpuRecordSlots 私有录制器及 MaterialPool 独立 GPU 镜像改为首次独立上传时创建；组合事务不再创建闲置录制器。extent 仅改投影、LightGpu 只依赖 view，尺寸变化不构成旧光照 Bug，已补横竖宽高比不变/旋转变化回归并更正 CPU 准备函数名及统计注释。双配置增量零告警、各 12/12；未重跑干净全量，补修 DSH 待复核。
  - 验收：用户确认“没有问题”，R5a 工程、集中独立评审与人工验收收口；最终补修双配置增量各 18/18，原全量 179/179 仅为补修前基线，未追加性能或云端结论。

### R5b：场景变更传播

方案见 [R5b 设计](openspec/changes/r5b-scene-change-propagation/design.md)。先 CPU 契约，再 Runtime/RenderWorld 接线；资产异步另批推进。

- [x] T85 CPU SceneChangeBatch：组件变化、子树传播与显式消费确认。
  - 工程验证：代表性初始变化红测后转绿，组件标记/冻结批次/延迟确认/同场景基线与父子索引已实现；保留 KeepWorld 奇异父变换拒绝。双配置增量零告警、各 5/5（含原层级、往返、产品场景/编辑器及公开头），复用既有 CTest ID，无构建链变更；未跑干净全量或测性能。DSH 对暂存树 b0b1b20e 的 11/11 文件复核 PASS，不代表 T86/T87 产品增量消费完成。
- [x] T86 Runtime 增量 Extract：失败保留变化与稳定身份映射。
  - 工程验证：初始消费/局部节点重提取、延迟确认、回调拒绝后权威回滚与重试、回调重入拒绝、无变化跳过已实现；代表性红测后转绿。14 节点父移动提取 3 节点，隐藏恢复 1 节点，双配置增量零告警、各 7/7，文档检查通过。兼容输入仍整向量复制、RenderWorld 仍接完整候选；不宣称整链 O(K) 或 T87 完成。DSH 对暂存树 b61e4f1c 的 10/10 文件复核 PASS。
- [x] T87 RenderWorld 增量入口与产品验证：局部上传、阴影与慢槽一致。
  - 工程验证：存量资源 delta、候选失败保旧、隐藏恢复、Runtime 变换/重挂载和共享材质接线已实现。代表性 GPU 红测后转绿；产品纯父组移动主实例 320B/阴影 160B，几何/纹理/材质 0，双槽及 Set/Heap 移动画面相等，恢复逐字节一致；首次未准备节点显式回退。首次 Debug 干净构建因 C4324 停止，CPU 绑定改为非 GPU 布局后 Debug 增量零告警、RelWithDebInfo 干净零告警，两配置全量各 179/179、12 条最终命令和输入身份通过。clcmd-Debug.log 为修复前记录，最终 Debug 采用 build-Debug.log；CPU 表/冻结快照仍 O(N)，无性能量化。DSH 对暂存树 0cf79183 的 21/21 文件复核 PASS，不代表 T88 人工验收。
- [x] T88 [人工] 场景增量传播里程碑验收。
  - 验收：用户确认“通过”，R5b 的 T85/T86/T87 工程及独立评审、T88 人工确认收口；代码交付 1cca4f3，最新评审树 0cf79183，两配置全量各 179/179（Debug 修复后增量、RelWithDebInfo 干净）。未追加性能量化或独立抓帧结论。

### R5c：资产异步请求

- [x] T89 共享后台请求、独立取消、CPU 发布与关闭，见 [R5c 方案](openspec/changes/r5c-asset-requests/design.md)。
  - 工程完成，DSH 对树 0b2fcd62 的 17/17 文件独立评审 PASS：活跃作业共享、单订阅取消/最后取消禁复用、代际句柄、pump 场景/目标修订过滤、提交拒绝与关闭已实现。双配置干净门禁各 179/179（75 项 GPU）、14/14 命令通过且零编译警告，assets-static-gltf 含 5 case/172 assertions；6 个暂存 C++ 文件格式/规则通过。首批仍用 StaticMesh，未接 Runtime/GPU、未做版本缓存或性能量化；实现与测试同步补齐，未保留先行功能 RED，不据此宣称完整 TDD。
- [x] T90 不可变资产拆分与版本仓库，重载失败保旧。
  - 工程完成，DSH 对树 b893221e 的 33 文件独立评审 PASS：AssetImporter 复用现有 glTF/HDR 解码；几何、材质引用、纹理像素与环境分离，AssetStore 按根/依赖闭包/expectedRevision 事务发布、内容校验共享纹理、卸载推进修订且旧版本保活。代表性拆分 RED 后转绿；增加法线贴图夹具时按既有平面展开算法将顶点/切线预期从 4 修正为 6，未改算法。双配置干净构建零警告，各 180/180、14/14 命令和输入身份通过；新 CPU 用例 3 case/124 assertions，暂存内容 23 个 C++ 文件格式/规则通过。T89 请求载荷和 Runtime 未接线，T91/T92 未完成，无性能量化。
- [x] T91 Runtime 统一异步请求与产品回归。
  - 第三段工程完成，DSH 对树 203fbfcf 的 19/19 文件评审 PASS：私有 EnvironmentLoader 将 HDR 通过 AssetRequests/Store 发布不可变版本，再经共享 JobSystem 类型化烘焙与帧边界 GPU 发布；移除后台 Runtime Impl 捕获/mailbox，失败保留旧身份/版本/画面，关闭服务和烘焙先于共享池。同路径 .HDR 改写重载、根外显式绝对路径、烘焙失败、GPU 拒绝、场景取消与同步预设版本清零均实测；源版本 RED 后转绿。先双配置干净构建零警告各 180/180，补预设断言后双配置增量再次各 180/180，最终 14/14 命令与输入身份通过；clcmd 为补断言前干净日志，最终编译采用 build-*.log。T91 三段独立评审均通过，T92 未验收；无性能/云端/RenderDoc 证据。
  - 第二段工程完成，DSH 对树 723caa46 的 16/16 文件评审 PASS（仍不代表 T91 完成）：私有 SceneAssetLoader 四请求窗口接通 requestOpen/pollOpen，原 open 复用同管线；Runtime 增加异步场景请求、帧边界准备/发布、失败保旧及共享池关闭顺序。兼容 StaticMesh 按版本适配复用，有 CPU 复制成本。代表性场景请求 RED 后转绿；双配置干净构建零警告，各 180/180、14/14 命令和输入身份通过，scene-hierarchy 为 5 case（Debug 386 assertions）；Set/Heap 真机验证资产失败/GPU拒绝保留旧像素、成功切换并恢复一致，8 个暂存 C++ 文件格式/规则通过。此次干净重编也补齐 AssetRequests.cpp 的 Debug 编译记录。环境烘焙旧解码入口仍待迁移，T92 未验收，无性能量化或 RenderDoc。
  - 首段工程完成，DSH 对树 bd65d9ba 的 9/9 文件评审 PASS（不代表 T91 完成）：单一 AssetRequests 接 Importer/Store，网格与 HDR 共用订阅、取消、版本和关闭；UsePublished 捕获缓存但 pump 才交付，Reload 接受后才淘汰旧作业，失败保旧，全过期不发布，unload 取消缓存/候选并推进修订。缓存身份 RED 已复现并转绿；双配置增量构建零警告，各 180/180、12/12 命令及输入身份通过，assets-static-gltf 为 8 case/274 assertions，3 个暂存 C++ 文件格式/规则通过。Runtime、环境烘焙及产品入口尚未迁移，T92 未验收；clcmd-* 为 T90 历史干净日志，当前编译证据为 build-*.log，无性能量化。
- [x] T92 [人工] 资产请求里程碑验收。
  - 2026-12-03 用户确认人工验收没有问题、功能正常。新发现的请求取消容量/拒绝状态问题另列 T93，不将人工通过当作反例已经修复的证据。

### R5d：请求修复与 Runtime 收口

- [x] T93 请求生命周期修复：取消容量回收与环境请求拒绝状态。
  - 工程完成，DSH 对树 8944df7c 的 14/14 文件独立评审 PASS：新作业仅回收 done 且无订阅项；拒绝环境请求只返回错误/诊断，不覆盖已接受请求状态。代表性 RED 在容量 2 的第 3 次请求、实际场景第 33 轮取消及 A 被拒 B 污染/未取消三侧复现，修复后无 pump 8 次服务取消、140 次场景取消重开、有订阅结果仍按 context 裁决、A 正常发布及场景取消均通过。双配置增量零警告，各 180/180、14/14 命令和输入身份通过；无 CMake/依赖/Shader 变更，未重跑干净门禁，历史 clcmd-* 不作本轮证据。begin 拒绝使用不存在根触发，未注入 Runtime 任务队列关闭；无云端/性能/RenderDoc，T94 尚未实施。

- [x] T94 场景协调：统一打开、编辑、Extract 与场景发布。
  - 工程完成，DSH 对范围 7523fb1..d0e2cfa / 树 a6e569d3 的 18/18 文件统一评审 PASS：场景会话/请求/错误、相机/边界/光照/实例数发布值及编辑/材质/保存/查询已归 SceneCoordinator；不再提供 session() 可变借用。准备回调同步借用 delta，SSession 接受成功后才替换发布值，既有单独 API 保留。
- [x] T95 资产协调：收口场景/环境加载器的请求、版本与关闭。
  - 工程完成，DSH 对范围 7523fb1..d0e2cfa / 树 a6e569d3 的 18/18 文件统一评审 PASS：AssetCoordinator 持有环境请求/版本/天空/状态和 EnvironmentLoader；场景服务继续由 SceneCoordinator/SSession 唯一泵送，AssetCoordinator.close 显式借用场景服务统一收敛关闭，之后组合根才停共享池。未新建调度器，T93 取消/拒绝状态隔离保持。
- [x] T96 帧协调与兼容清退：逐调用分支迁移并验证替代。
  - 工程完成，DSH 对范围 7523fb1..d0e2cfa / 树 a6e569d3 的 18/18 文件统一评审 PASS：FrameCoordinator 持有 Window/帧错误/显示设置与输入，负责暂停/重试/帧快照和探针解码；Root 保留启动/公开门面及同步后端适配。非 GBuffer 查询、RHI/Runtime 负向测试与公开类型仍消费 RhiSession，缺完整替代证据而集中保留，未宣称旧 RHI 清零。
  - Runtime 合批工程验证：27/27 受影响用例后，两配置一次干净门禁各180/180（75 GPU）、14/14命令及输入身份通过，零编译警告；8个C++文件格式/规则通过。Runtime 统一 DSH 已通过（18/18）；最终干净编译采用 clcmd-Debug/RelWithDebInfo.log，build-*.log 为 T93 历史日志不采用；T97未验收，无云端/性能/新设备丢失故障注入。此前T94首段新增断言的错误预期已按RuntimeRenderer现存映射修正为OutputFailed/Output，当前全量无失败。
- [ ] T97 [人工] Runtime 收口里程碑验收（统一评审后确认）。
  - 验收前边界修补：HDR 配置根解析失败立即返回，拒绝空根；扩展名按 UTF-8 ASCII 折叠，Unicode 非 HDR 扩展名结构化拒绝；帧协调在发布回调前拒绝双空后端。专用红测已复现；双配置受影响用例各5/5通过，增量编译零警告，4个C++文件格式/规则及项目文档检查通过；本补丁待统一复核；不包含事务接口、资产服务统一或包围盒优化，T97 未验收。
  - 完整范围及兼容保留清单见 [R5d 设计](openspec/changes/r5d-runtime-coordinators/design.md)；确认后再排延迟光照私有具名资源组试点。

### Pass 作者接口试点（用户要求连续工程，阶段统一评审）

- [x] T98 延迟光照私有具名 GBuffer 资源组。
  - 工程完成，待阶段统一评审：原实现先通过新增独立法线/粗糙度 BRDF 参考，迁移后两配置受影响用例各9/9通过，增量编译零警告、格式/规则及文档检查通过。必选五项校验/声明/槽解析共用私有成员表，可选读集不变；RHI、Shader、CMake零改动，无帧耗时量化，不代表T97人工验收。
  - 按已确认的 RHI 调用方试点方案及 [render 模块契约](docs/modules/render/README.md)，仅在 DeferredLighting 内用固定成员表统一输入、格式、aspect 与 push 槽映射；可选阴影/环境保持显式，Shader ABI 和 RHI 公共接口不变。分别改变法线及粗糙度，对照独立 CPU BRDF 和 Set/Heap；已有产品阴影、环境、调试视图和 resize 按影响回归。T97 人工状态不因提前实现试点而变更。

### 旧 RHI 调用者清退

依据 [设计](openspec/changes/rhi-legacy-entry-retirement/design.md) 与 [验收](openspec/changes/rhi-legacy-entry-retirement/test-plan.md)，继续沿用六层底座，先替代真实调用者再删除。阶段统一评审。

- [x] T99 盘点消费者并迁移基础三角形呈现：同 SPIR-V 逐字节对照，覆盖帧槽轮换、resize、暂停恢复和关闭。
  - 工程完成，待阶段统一评审：顺序四帧新旧截图逐字节一致，Runtime 路由及 resize/暂停/关闭、未启用 API 拒绝与呈现/关闭诊断回归通过；最终两配置各180/180，输入身份一致，零编译警告。Debug 为本批干净构建后最终修补增量，RWDI 最终干净构建；修正了遗漏测试 harness 重链接及 --only 未运行构建链的验证调用，旧失败不作为最终证据。RHI/Shader零改动，查询/静态预览/旧GPU演示仍保留，无性能/云端/独立1.3硬件证据，未推送。
- [ ] T100 非 GBuffer 静态预览、绑定及 GPU 绘制演示逐支迁移：保持各自颜色、采样和读回语义。
  - 静态 Unlit 首段工程完成，待阶段统一评审：复用 RenderWorld 与安全分槽相机，独立 Pass 无深度/PBR/ACES，按会话 ID 保持 painter order；仅原版 Shader 对及完整预览产物迁移。原候选回滚/重试、非端点 RGBA/忽略因子、近远 ID 交换、空场景与删除首行的紧凑行交换回归通过；自定义 Shader 保留兼容入口。双配置干净构建零警告、各180/180，14条门禁及输入身份通过，45份Shader和8个C++格式/规则通过。绑定/旧GPU演示未迁移，T100未整体完成，无性能/云端/独立1.3物理设备证据；未推送。
- [ ] T101 查询/负向验证及公开兼容类型收口：先固定报告/错误/关闭契约，再替代 query-only 入口。
- [ ] T102 [人工] 确认消费者为零后清退旧实现与业务配置，验证发布包及查询/展示链。

## 待办池（建议级，不阻塞）

- Runtime 后续候选：FrameStatus/FrameInputSnapshot 可拆为轻量 FrameTypes；显式 PreparedChange 事务需先设计 prepare/apply/commit 失败协议再替代回调边带；统一资产服务所有权须先核对根作用域和唯一 pump，当前不移动共享池。编辑边界优化可复用 MeshAsset 已有局部 bounds 并贯通旧 StaticMesh 适配，不重复添加权威字段；需保留手工构造网格的输入校验。CPU 快照、兼容资产复制及 owner HDR 扫描分别测量，不将上述候选记为已排期或已实现。

- Runtime 统一评审非阻断观察：旧 RhiSession 场景/光照分步发布及 GPU 发布后再确认变化的理论窗口保留原范围约定；缺 skybox shader 的拒绝尚未统一诊断；最近加载错误不因成功编辑而清除，环境状态关闭后保留旧值。未新增分配失败或设备丢失故障注入，不把这些观察写作已修复或已发生故障；T97 仍待人工确认。

- T91 第三段评审观察：新请求拒绝会置 Failed 但保留旧候选，后续场景切换可能只在 generation 校验丢弃其结果而不提前取消烘焙；容量 64 按活跃及退休操作总数计（文档退休数表述待澄清）。烘焙提交失败重试会重新导入；服务先销毁再等待烘焙依赖源版本强引用；未携带天空设置时沿用旧设置。以上无阻断，根/退休容量耗尽、性能与云端尚无实测。

- T91 第二段观察：四请求按波次补充，不声称滑动窗口吞吐；旧 RhiSession 的场景/光照原子性、Prepare 后确认异常和重入关闭未做注入。无请求时可渲染空世界，Paused 仅指首次请求 pending 且无活动输入；SceneAssetLoader 只用 StaticMesh 前置声明持 shared_ptr，源文件先包含本头的编译已验证自包含。

- T91 首段回执观察 1 与评审树不符：catch 已有 if(job) 防护，且不取消既有 job，故未按该描述修改；容量边界和分配失败注入仍未穷举。Debug AssetRequests.cpp 的首次增量日志未保留，后续 build-Debug.log 只重编测试，未宣称干净全编译。

- T90 观察：Store 只校验身份/闭包及基本形状，T91 必须使用 Importer 已验证候选；分配失败异常安全仍为静态证明。大小写等价路径、HDR 细分错误阶段未补测；最终文本 RED 不据早期日志推定，最终验收为 180/180。

- T89 观察：maxRequests 耗尽和未先取消的 Pending close 可随 Runtime 接线补测；共享键是规范路径而非物理文件身份，不承诺大小写/硬链接去重；pump 返回终态订阅数。

- T87 DSH（0cf79183）观察：空 delta 的计数仍表示 CPU 接受次数而非实际上传；CPU 表/快照仍 O(N)，无性能量化；旧 RhiSession 单独光照调用失败不保证跨对象回滚，非本批承诺；首次隐藏节点回退当前由行为/源码共同验证，未设实现路径计数断言。

- T86 DSH（b61e4f1c）建议：空批次确认无副作用；回滚会保守产生 pending；隐藏材质和相同参数仍可能触发准备/推进 Runtime 修订；完整输入复制及插删仍为 O(N)，后续 T87 处理；回调通过 expected 报错，抛异常不属于本次回滚协议。

- T85 DSH（b0b1b20e）建议：运行期增删节点需同步维护 children/dirtyIds，当前固定节点集保持索引不变量；准备批次仍按脏条目排序复制，无常量级性能承诺；可见性按节点本身解释，不沿子树传播。

- R5a DSH（7bf7dba6）非阻断观察：MaterialPool 独立更新与产品组合提交双路径需注明用途；追加池在丢弃候选时仍保留已上传范围，几何/纹理同步等待成本需测量；指针纹理缓存依赖不可变资产（RenderWorld 已冻结并以内容比对处理变化）；回滚注入仍按错误文案匹配；lastWorldUpdateStats 的候选/最近帧统计语义待补 API 注释。不据建议扩展本轮范围。

- T80 DSH（7e811047）非阻断观察：prepare 为 O(N) 扫描且 ranges/records 未预留容量，暂无性能量化；upsert 已有行依赖 byId/identities 不变量，后续可加内部断言。专用删除末行数量同步、耗尽及跨线程误用未单独测试；GPU 分槽安全随 T81 验证，不据 CPU 测试提前认定。

- RuntimeRenderer 拆分 DSH（754e2429）非阻断观察：FrameCapture 当前按 4B 像素和 BGRA/RGBA 解码，公开入口的格式校验仍由实际 Swapchain 格式约束兜底；注册读回 Pass 失败后须 abort/clear 再使用 Graph，不得复用已退役的导入句柄；ViewportTargets 配置限定帧间调用，API 尚未拒绝帧活跃期误用；编辑器视口单缓冲模型保留，扩展时需专项核对跨帧 WAR 同步；新单测主要覆盖 CPU 助手，GPU ticket 生命周期仍为既有样例间接覆盖。无云端 --no-gpu、RenderDoc、帧耗时或分配量化证据，暂不据此新增实现任务。

- T77 DSH 非阻断观察：`RuntimeRenderer.cpp` 中 `graph.addTransferPass` 返回值目前被 `static_cast<void>` 忽略，后续拆分 `FrameCapture`/`FrameTelemetry` 时需显式传递错误避免静默缺数据；`CapabilityReport::judgments.requiredCapabilitiesSupported` 可改为基于设备能力独立计算；`RuntimeRenderer.cpp` 职责按 `docs/架构重塑/RuntimeRenderer拆分与渲染组件协作方案.md` 分批拆分为平级组件；另修复后暂存树 `600e039d` 未重跑全量门禁与云端 `--no-gpu`/RenderDoc/帧耗时量化，留待后续里程碑或拆分收口补齐。

- T76 Shadow DSH 观察：空场景当前仍需合法几何缓冲；vertexOffset 与实际索引值由打包方验证。后续按真实消费者补容量截断测试。Prepare 阶段查 PSO，Direct 录制仍遍历调用方绘制列表，不据回执的简写推断每帧成本或零 CPU 循环。

- T79 DSH 非阻断观察：当前物理复用要求 transient 子资源首访可丢弃，非丢弃首访与保留内容的复用不在已验范围；未来扩展时重新论证布局继承。未量化帧时/带宽，不据此认定性能收益。

- T78 DSH 非阻断观察：后续评估测试二进制全局分配器替换的隔离、UI 事件消费缓冲复用；明确任务捕获析构不得阻塞等待本任务。槽表元素约束已写入 core 方案，文件替换不宣称断电持久性。评审建议的 C-22 编号与现有记录冲突，不新增同号约束；性能判断仍需实测。

- T69–T73（R3）DSH 评审观察：`Device::reloadShader` 后续可将 `commitShaderReload` 与 `commitCandidate` 合并为不可失败的一次性提交（或提交前断言目标句柄仍有效）；若后续将 `R16Float`/`Rg16Float`/`Rgba16Float` 用于 16-bit 顶点属性输入需按 Vulkan 规则复核 `ShaderValidator::describeRhiVertexFormat`；在文档/CMake 提示中固化 `VULKAN_SDK/Source/SPIRV-Reflect`（或 `AR_SPIRV_REFLECT_DIR`）路径依赖；按需量化 `-O` 下 `--dto-spv` 伴生编译构建开销及补齐微基准、云端 `--no-gpu` CI 与 RenderDoc 抓帧。

- T64–T68（R2）DSH 评审观察与后续约束（C-22）：门禁证据须在最终暂存树生成且源码 mtime 早于证据（C-22）；`Swapchain::frameSyncs` 可按 `imageCount` 收缩闲置槽；`Device::close()` 依赖逆序应在 `DeviceInternal.h` 注释固化防后续插入新 Store 破坏顺序；Phase 3 扩展 `PipelineCache` 时补齐逐字段键等价性/防碰撞单测；另云端 `--no-gpu` CI、RenderDoc 抓帧与独立 1.3 物理机实跑按后续里程碑补录。

- T61–T63（R1）评审观察与后续约束（C-20/C-21）：`JobSystem` 带 `prerequisites` 节点在 `dispatchReadyNode` 就绪入队时补齐 `maxQueuedJobs` 背压策略或明确契约（C-20），并补齐 `maxQueuedJobs` 拒绝、shutdown 队列取消与 hybrid（`workerCount=0` + `backgroundWorkerCount>0`）边界用例；`SlotPool`/`DenseSlotMap::clear()` 须推进池盐/代数使既有句柄失效并补测（C-21，Phase 2 RHI Store 接入前收口），另补 20-bit 世代耗尽边界测试；`FrameLinearArena` 明确非 2 次幂对齐策略、`decomposeTrs` 文档注明仅限非退化 TRS；Phase 2/5 集成时补 JobSystem/Arena/SlotPool 负载基准；`05`/`06` 实施前统一收紧 `AssetId` 单一身份规则并与 R1 `Handle` 退役失效语义对齐。

- T60 评审观察：后续进入 E1c（Bloom/GTAO 等带私有管线、临时资源或历史状态的效果）时，将对应效果专有管线与状态从 `Presentation` / `PipelineKind` 迁出至效果自有对象；`docs/standards/渲染Pass设计规范.md:28` 中“录制入口位于 `PresentationPasses.cpp`”可在后续文档同步时更新指向 `passes/*.cpp`；非 indirect 的 bindless 路径忽略 normal/emissive/AO 贴图边界可补充到模块文档；编辑器拖动材质/变换滑杆触发整场景重发布 + `drainFrames` 的帧停顿及 IBL 烘焙耗时基线待后续补实测采样与按需做局部 SSBO 更新；`sample-skybox-and-pbr-parity` 仅在 1.4 真机运行，云端 `--no-gpu` CI 与 RenderDoc 抓帧按里程碑安排补录。

- T59 评审观察：`EditorShell::buildFontAtlas` `TexMaxWidth/Height` 上限已于 T60 修复；多处重复的 `pathToUtf8` 小工具后续可统一收口；云端无 GPU CI（`--no-gpu`）与实机工作台帧耗时量化数据可按需补录（注：display set layout 6 个 combined sampler 对应 `display_sdr.frag` 的调试视图绑定，属实际消费）。

- T58 评审观察：`main.cpp` 中 `extractExplicitOutputArg` 遇 `--output ""` 空串时会先回退尝试默认目录再由 `parseLaunchOptions` 拒收，后续可直接把空值视为显式错误避免无谓副作用；`shaders/shaders.json` 中 `deferred_shadow.frag`（无 IBL 阴影）未标记为 `product`，后续如安装包需支持无 IBL 阴影场景可补入或显式收紧安装契约；`DiagnosticSession` 在 `memoryRingCapacity == 0` 时累加 `ringTotalRecorded` 而不累加 `ringDropped`，调用方若依赖 `droppedCount` 需注意口径；`JobSystem::parallelFor` 同步路径传播异常而异步路径捕获转取消，后续可在头注释明确说明。

- T57 评审观察（均已于 T58 收口）：`main.cpp` 改为先解析 `--output` 再按需回退默认目录、`check_installed_app.py` 补齐安装树初始无 `output/` 断言、`test_app_paths.cpp` 补齐 `%USERPROFILE%` 中间级回退直接单测断言。

- T55 评审观察：`ObservationSettings` 保存若遇非法 UTF-8 `name` 未捕获 `json::type_error`；原子写失败分支先删目标再 rename 若 rename 失败可能丢旧文件；`--benchmark` 复用同一 `output_dir` 会重用 `probe`/`bench-run` 诊断目录（已于 T57 改为时间戳唯一 runId）；`BenchmarkRun.cpp` 约 1.5 K 行后续可按需独立成工具目标；`gpu_total` 在无 UI 时不含 overlay 段可补充说明；后续可补 ImGui 捕获交互与无时间戳设备的专项覆盖及跨轮温升方差分析。

- T53 评审观察：`sample-free-camera-shadows` 内 `visible==14`/亮度阈值与展示室数值耦合且 `stepMove` 存在未用局部赋值，`setCursorMode` 以启动配置 `visible` 判可见性，GPU 用例 `TIMEOUT` 统一放宽至 90s 可改为按用例单设（注：窗口 X 关闭已由 `RuntimeSession::presentFrame` 查 `window.shouldClose()` 返回 `FrameStatus::Closed` 并退出主循环）。

- T51 评审观察：`publishStaticScene` 尚待在 T52 消费 `input.directionalLight` 前调用 `validateDirectionalLight`；`scene::DirectionalLight` 与 `render::DirectionalLight` 为双份镜像结构，后续扩字段时需同步维护；`Window::sampleInput` 内部泵事件与 `WindowInputTracker` 未按右键时的光标累计约定可补头注释。

- T50 评审观察：`RuntimeSession::start` 失败分支仅打印 `primaryError`（可复用 `reportEndErrors`）、`pathToUtf8` 在 `AppPaths.cpp` 与 `main.cpp` 重复、`wmain` 偏长可在 P4b/P6 按阶段拆分、`check_showroom_launch.py` 硬编码 20 个 `.spv` 与 14 个 ID 可改为从源数据推导；另观察到既有 GBuffer geometry pass 1 条 validation warning（fragment 写 `preview` 而 `attachment0 == VK_NULL_HANDLE`），后续收敛。

- T49 评审观察：`requireReadableFile/Directory` 当前仅做类型/存在检查（ACL 不可读会推迟到 loader）、`parseLaunchOptions` 为长 if 链且错误返回 `std::string`、部署目录假设 `${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>` 与 `$<TARGET_FILE_DIR:ar_triangle>` 一致，P7 打包/重构时按需整理；本批 `VS_DEBUGGER_COMMAND_ARGUMENTS "--showroom"` 由 T50 接入 `main.cpp` 后兑现。

- T45 评审观察：`publishEnvironment` 写 Heap 外部槽失败后回滚旧环境若再次失败、`StaticSceneDraw::publish` 纹理槽已发布后间接 buffer 槽发布失败，均属设备级低概率部分写入路径，后续加固异常恢复时可评估显式置失效或延后释放候选图像。

- T42b 评审观察：RHI 未交叉校验 `depthReverseZ`/`depthClear` 与 `spec.displayExposureEV`/`DeferredLighting.exposureEV`，探针 `sampleStrideBytes` 无独立上界（回读缓冲限 128 MiB 兜底），后续扩展多视图/阴影 Pass 时按需收紧。

- T41 评审观察：`StaticSceneDraw::publish` 先 `publishCompleted` 再替换 `m_active`（T35 遗留顺序）、`packStaticSceneDrawData` 冗余构造每实例数据（T34 遗留），以及 `publishStaticScene` 中 `replaceStaticScene` 与 `setFrameView` 的理论部分提交窗口，后续重构时按需一并整理。

- T39 评审提示：真机堆写失败部分提交、`abandon()` 异常兜底与 `open(enableDescriptorHeap, 1.3)` 显式拒绝当前无独立注入用例，后续按需补充。

- T38 评审提示：超时/设备丢失分支（`markExternalPending`/`markExternalLost`）与 query 上限 64 属异常边界，当前无注入用例；可按需补 `open(enableDescriptorHeap, API 1.3)` 显式拒绝用例。

- T37 评审提示：若后续需要 buffer-only/sampler-less Heap 布局再放开 `imageCount`/`samplerCount >= 1` 限制；`bufferCount == 0` 时调用方不得引用 `bufferBaseOffset`；启用日志文案可补充 push data 入口，T38 按需扩展 fixture 的 `vkGetDeviceProcAddr`。

- T36 评审建议：补缺少间接绘制特性时的直接绘制回退验证，以及显式容量为零的测试。

- T34 评审建议：按后续调用需要补带法线网格的容量边界及无效变换测试。T36 用网格局部包围盒和实例变换计算剔除输入。

- T26 评审建议：按材质覆盖需要补 TEXCOORD_1、MASK、内嵌图片拒绝及更大贴图的用例；评估同源纹理的 CPU 像素复用。T27 的 GPU 纹理身份按采样用途区分。

- T24 评审建议：用重叠几何补 Reverse-Z 遮挡像素验收；增加候选回滚的 GPU 资源释放计数，并核对销毁失败的诊断。

- T23 评审建议：补非单位旋转组合的矩阵断言（绕 Z 90° 的单位四元数），以及保存替换失败时保留旧文件和清理临时文件的用例。

- T16 评审提示：若需稳定覆盖实际 fence 等待，使用可控未完成提交；样例映射变更时同步更新发布诊断标签。

- T14 评审建议：T15 接入纹理复用时核对布局转换源同步范围、材质索引边界和 C++／GLSL 容量单一来源；可补 ready 事件字段断言，T16 按需复用资源计数钩子。

- clang-tidy 需要 compile_commands.json，VS 生成器不产出；P1 后评估用 Ninja 预设跑静态检查。

- CMake 目前必须先由脚本生成 build identity 才能配置；P1 有可执行程序后评估给缺省值，方便直接在 VS 打开。
- `openspec/changes/bootstrap-engine-p0/tasks.md` 是 25KB 流水日志，P0 归档时压成勾选清单。

## 已完成

- **P0 基础工程（2026-11-06 本地完成）**：core 诊断/错误、rhi 加载与能力查询、runtime 组合与回滚；49 个用例，两配置各 49/49。方案与历史记录见 [P0 change](openspec/changes/bootstrap-engine-p0/tasks.md)。未做：云端 CPU 构建首跑、真实 1.4/Heap 验收。

- T76 光照 DSH 观察：本机 D32 使用 Nearest 比较，Linear 比较设备尚未实测；特定探针避开双线性过渡区，不据回执推定必然失配。envParams.z 与实际 mip 数由上传者校验；Frame/Light SSBO 复用 R3 的 binding=2 数组别名约定。当前曝光用例是 HDR 对 EV 不敏感的回归断言，显示端曝光联动随 T77 产品接线验证，不视为空断言或完整显示验收。

- T76 合并评审非阻断观察：Renderer 等待槽完成失败会提前返回，错误路径尚无注入式覆盖；每槽 views 按历史并发视图峰值保留，单视图长会话不会逐帧增长。纹理复用依赖 StaticMesh 不可变，调用方不得原地修改同一 mesh；shadowVisible 是 optional，读取前检查是否有值，默认直接路径为空。装载逐 mip/layer settle 的成本和帧耗时未量化；这些事项随实际消费者需要处理，本次收尾不扩展实现。

- T76 Skybox DSH 观察：当前限定透视相机，位置与 invViewProj 一致性由帧上传方保证；环境旋转 0/π 已覆盖，π/2 方向回归可随组合管线补充。HDR 初始化由 Graph 的 Load 读取检测保证。无帧时或带宽量化，不据源码推断性能收益。
