# 验收

- T99 先补 sample-resize 下的真实隐藏窗口回归：同一 Shader、尺寸、清屏，旧 RhiSession 与 RuntimeRenderer 顺序录制四帧并逐字节比较，断言非清屏内容，扫描 Validation 错误；现代未接三角形时该比较应失败。
- 同标签覆盖真实 RuntimeSession 路由、resize、最小化/恢复、关闭；保留原 GBuffer 节。使用进程自身的隐藏窗口，不操作用户窗口。
- 受影响用例含 sample-resize、public-headers、render-display-and-overlay-set-heap-parity，以及既有三角形截图/模式/错误分类用例；新增 CMake 源，收口跑一次根 build 双配置干净门禁。
- T100/T101 各自实施前补能区分原语义的用例；本批没有静态预览、查询入口替代或性能量化证据。统一评审按最终提交范围，不按小切片停等。

T100 首段复用 sample-static-scene-pixels：原场景候选失败保旧/保存重开/重试保持，新增两种近远 ID 顺序的中心像素真值（RGBA均核对、忽略PBR因子），空场景全图清屏，及全量候选删除首行后恢复稳定 painter order。sample-resize 补原版/修改 Shader 对的选择验证；正常 GBuffer 的 prepareViewFrame 提取用既有相机、阴影、PBR、Overlay、编辑器和多视图 Graph 用例回归。新增2份兼容 Shader，不增加产品 Shader 清单；本批 CMake/Shader 变更收口后一次双配置干净门禁，失败修复按影响增量，不重复无关干净重编。

## T102 清退的 17 项旧 RHI 用例替代覆盖映射

| 清退旧用例 | 替代用例（现存门禁） | 保留的核心断言与边界 |
|---|---|---|
| `rhi-device-create` | `rhi-device-caps-immutable`、`rhi-queue-timeline-sync-point` | 真实 Vulkan 逻辑设备创建、Validation 转发、队列提交与有序关闭 |
| `rhi-device-vulkan14-heap` | `rhi-binding-set-and-heap-parity`、`sample-static-scene-heap-gbuffer` | Vulkan 1.4 + `VK_EXT_descriptor_heap` 设备创建、限制读取与零 Validation 错误 |
| `rhi-vma-buffer` | `rhi-resource-multimip-and-view-cache`、`rhi-transient-pool-reuse-and-ttl` | VMA Buffer 创建、Host/Device 内存域校验、过期代数句柄拒绝与销毁 |
| `rhi-vma-image-view` | `rhi-image-destroy-cascade-views`、`rhi-resource-multimip-and-view-cache` | Image/View 创建、视图级联失效与有序释放 |
| `rhi-upload-readback` | `rhi-async-uploader-cross-queue-sync`、`rhi-readback-async-poll` | Staging 拷贝、Buffer/RGBA8 图像上传与回读字节一致性 |
| `rhi-resource-retirement` | `rhi-retire-queue-deferred-reclaim`、`rhi-binding-slot-retire-no-hazard` | 退役槽/资源在 GPU SyncPoint 完成前不得复用或释放 |
| `rhi-upload-retirement` | `rhi-staging-ring-wrap`、`rhi-async-uploader-cross-queue-sync` | 上传环缓冲与异步上传批次按 timeline SyncPoint 回收，无提早覆写 |
| `rhi-set-binding-limits` | `rhi-binding-set-and-heap-parity` | Set 1.3 绑定池上限与默认槽 0 初始化 |
| `rhi-descriptor-heap-layout` | `rhi-descriptor-heap-scene-layout`、`rhi-binding-set-and-heap-parity` | Heap 描述符对齐、保留区与资源/采样器堆规划 |
| `rhi-descriptor-heap-readback` | `rhi-binding-set-and-heap-parity` | Heap 1.4 与 Set 1.3 采样读回逐像素等价 |
| `rhi-descriptor-heap-retirement` | `rhi-binding-slot-retire-no-hazard` | Heap 槽位退役、默认槽回写、代数递增复用与在途保护 |
| `rhi-set-binding-retirement` | `sample-set-binding-retirement`、`rhi-binding-slot-retire-no-hazard` | Set 1.3 三帧在途退役、等待诊断、默认槽重置、槽位复用与像素验证 |
| `rhi-gpu-culling-reference` | `sample-gpu-driven`、`render-cull-reference` | Compute 6 平面视锥球体剔除、空/非空间接绘制与 CPU 参考一致性 |
| `rhi-set-binding-device` | `sample-set-binding`、`rhi-binding-set-and-heap-parity` | Set 1.3 默认纹理/采样器 4 条带采样与线性/最近邻过滤 |
| `rhi-device-enhanced-unavailable` | `rhi-descriptor-heap-scene-layout`（fixture 缺 API 1.4 / 缺 Heap / 缺入口点） | 缺 1.4 / 缺 `VK_EXT_descriptor_heap` / 零限制 / 缺入口点时按原错误分类拒绝 |
| `rhi-device-missing-feature` | `rhi-device-caps-immutable`、`rhi-descriptor-heap-scene-layout` | 缺必需设备能力时明确拒绝并干净回滚 |
| `rhi-device-selection` | `rhi-device-index-out-of-range`、`rhi-device-none`、`rhi-device-caps-immutable` | 物理设备枚举、越界索引拒绝与默认设备选择 |

