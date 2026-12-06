# 05 — `ar_scene`（权威 ECS 场景）与 `ar_assets`（不可变资产与异步请求状态机）

版本：v1.0（严格遵循修订后的 [00-引擎抽象与封装规范](00-引擎抽象与封装规范.md)） · 更新：2026-11-28 · 上位总纲：[全引擎架构重塑总方案](../archive/2026-12-05/路线规划/全引擎架构重塑总方案.md) · 依赖基础：[01-core](01-core与内存并发.md)、[04-render](04-render与RenderGraph.md)

本文是全引擎架构重塑的第 5 份分模块详细设计，覆盖权威 CPU 场景模块（[engine/scene](../../engine/scene/CMakeLists.txt)）与不可变 CPU 资产模块（[engine/assets](../../engine/assets/CMakeLists.txt)）。

全文围绕两条真实高频操作贯穿验证所有跨层契约：
1. **操作 A**：编辑器移动父节点 → 渲染双在途帧槽正确消费增量 → 保存并重开场景；
2. **操作 B**：两个对象同时请求同一张纹理 → 期间其中一个对象被删除 → 取消、共享加载、版本发布与失败保旧。

---

## 1. 现状审计与重构目标

### 1.1 基线 `4daa1ce` 现状痛点

| 模块与现存文件 | 实测现状 | 重构目标 |
| --- | --- | --- |
| [StaticScene.h](../../engine/scene/include/scene/StaticScene.h) | 已有 EnTT 私有封装、稳定非零 `uint64_t` 节点 ID、`ReparentMode` 与版本化 JSON 读写；但缺少**组件级 `DirtySet`**、`SceneGeneration`/`SceneVersion`、缓存世界矩阵与世界包围盒传播、增量 `SceneDelta` 提取及材质覆盖/多光源组件 | 升级为权威 `scene::Scene`：EnTT 持续私有、`NodeId` 磁盘稳定、拓扑序世界变换缓存、组件级 `DirtySet`、只吐增量变更供 `runtime` 组装 `SceneDelta` |
| [StaticAssetCache.h](../../engine/assets/include/assets/StaticAssetCache.h) & [EnvironmentAsset.h](../../engine/assets/include/assets/EnvironmentAsset.h) | `StaticMesh` 把几何顶点、索引、基础色像素和完整 `OpaqueMaterial`（含 4 张内嵌 `TexturePixels`）揉成一个大结构体；仅支持同步 `load()` 并返回 `std::shared_ptr<const StaticMesh>`；缺少独立资产类型、去重异步请求、单调用者取消与版本保活 | 拆分为 4 类独立不可变资产（`MeshAsset`、`MaterialAsset`、`TextureAsset`、`EnvironmentAsset`）；建立 `AssetId`（持久身份）vs `AssetRequestHandle`（调用者请求）vs `SharedLoadJob`（去重后台作业）vs `AssetVersion`（发布版本）四层生命周期模型 |

### 1.2 模块依赖红线（遵守 `00` 硬规则）

- `ar_scene` 仅依赖 `ar_core`（EnTT 与 `nlohmann/json` 严格私有）；**严禁依赖 `ar_rhi`、`ar_render`、`ar_assets` 或 `editor`**——`scene` 中只保存声明于 `scene/Types.h`（或下沉至 `core/AssetRef.h`）的可序列化纯值 **`AssetRef`**（规范化逻辑路径/可选 UUID），**绝不包含 `assets/` 头文件**，也不持有解码像素或 GPU 句柄；由 `runtime` 将 `AssetRef` 交予 `ar_assets` 解析为 `assets::AssetId`。
- `ar_assets` 仅依赖 `ar_core`（`fastgltf` 与 `stb` 严格私有，遵循仓库实际 [engine/assets/CMakeLists.txt](../../engine/assets/CMakeLists.txt)）；**严禁依赖 `ar_rhi`、`ar_render` 或 `ar_scene`**——`assets` 只产出不可变 CPU 数据，不创建任何 Vulkan 对象。
- 对 `core::JobSystem` 的依赖：本模块仅依赖 `01-core` 冻结的 **结果（`TaskOutcome<T>`）、取消（`CancelToken`）、失败传播与主线程收件箱（`MainThreadInbox` 无死锁关闭/独立终态）契约**，不耦合调度器内部工作窃取实现。

---

## 2. 目录与文件组织（对外小门面、对内按职责拆分）

```text
engine/scene/
├── include/scene/
│   ├── Types.h                 # NodeId（持久 64-bit）、AssetRef（可序列化纯值引用，不依赖 assets 头）、SceneVersion、Transform、MeshRenderer、MaterialOverride、Light、Camera、DirtyFlags
│   ├── SceneChange.h           # 组件级 DirtySet 快照与增量变更条目（供 runtime Extract 转为 render::SceneDelta）
│   └── Scene.h                 # 权威场景门面（EnTT 零泄漏）：节点 CRUD、层级、变换、脏集消费、加载/原子保存
└── src/
    ├── EcsStorage.h/.cpp       # 私有 entt::registry + NodeId <-> entt::entity 双向映射表
    ├── HierarchySystem.h/.cpp  # 父子校验、防环、ReparentMode::KeepWorld、按拓扑深度传播 WorldTransform
    ├── DirtyTracker.h/.cpp     # 组件粒度脏标记（Transform/Hierarchy/Visibility/Material/Light/Added/Removed）
    ├── SceneSerializer.h/.cpp  # 兼容既有 v1/v2 场景格式的 JSON 校验加载与原子临时文件保存
    └── Scene.cpp               # 门面转发与不变量校验（AR_ASSERT_MAIN_THREAD）

engine/assets/
├── include/assets/
│   ├── AssetId.h               # 持久化 AssetId（由 PathResolver 解析 AssetRef 生成）vs 运行期 AssetHandle<T>（明确作用域隔离）
│   ├── MeshAsset.h             # 不可变 CPU 网格（顶点/索引/法线/切线/子网格/局部 AABB/默认材质 AssetRef）
│   ├── MaterialAsset.h         # 不可变 CPU PBR 材质因子 + 纹理 AssetRef 引用（不再内嵌像素字节！）
│   ├── TextureAsset.h          # 不可变 CPU 图像（格式/色空间 sRGB vs Linear/尺寸/Mip 像素）
│   ├── EnvironmentAsset.h      # 保留并统一既有 DecodedEnvironment / HdrDecodeLimits 预算与有限性校验
│   ├── AssetRequest.h          # AssetRequestHandle（单订阅者，含独立 sceneGen/slotEditSeq）、AssetVersion、AssetEvent
│   └── AssetManager.h          # 薄组合根：路径安全解析、去重异步请求、取消、帧边界发布与版本缓存
└── src/
    ├── PathResolver.h/.cpp     # 显式资产根语义与路径逃逸拦截（防 "../" 越界读取）
    ├── TextureDecoder.h/.cpp   # 图片解码（stb，预算校验 + 色空间语义显式标注）
    ├── EnvironmentDecoder.cpp  # 复用既有 Radiance .hdr 校验与按需箱式降采样
    ├── GltfImporter.h/.cpp     # fastgltf 解析：拆出独立 MeshAsset + MaterialAsset + 纹理引用依赖图
    ├── TangentSpace.h/.cpp     # 确定性正交切线生成
    ├── AssetStore.h/.cpp       # 不可变已发布资产版本表（SlotPool + 版本计数与退役）
    └── RequestScheduler.h/.cpp # SharedLoadJob 去重表（无单场景绑定、取消中禁复用）+ 多订阅者计数取消 + JobSystem DAG 编排
```

---

## 3. `ar_scene`：权威 ECS、层级传播与组件级 `DirtySet`

### 3.1 为什么“私有 EnTT + 稳定 `NodeId`”最适合 AR Engine

- **内部用 EnTT Sparse-Set**：天然支持高频组件增删、紧凑遍历与缓存友好存储，不重复造轮子。
- **对外绝不暴露 `entt::entity`**：`entt::entity` 是内存运行期稀疏索引，删除重排或重启进程就会变化；场景序列化、编辑器选中状态、Undo/Redo 命令栈和跨帧增量映射需要**跨保存重开保持不变的持久身份**。
- **双身份硬分离**：
  - **`scene::NodeId`（持久非零 `uint64_t`，`0` 表示 `kNoParent` / 无效）**：随场景文件持久化保存，重开后原样恢复；新增节点在单场景内从 `nextNodeId++` 单调分配（不复用已删 ID，杜绝 Undo/Redo 错指）。
  - **`entt::entity`（私有运行期索引）**：仅存在于 `EcsStorage` 内部，经 `unordered_map<NodeId, entt::entity>`（或紧凑分页映射）双向关联，重启即重建。

### 3.2 核心组件模型（全部纯值、零 GPU 句柄）

| 组件 | 持有字段 | 所有者与更新规则 |
| --- | --- | --- |
| **`NodeMeta`** | `NodeId id`、`std::string name` | 主线程经 `Scene::setName` 修改 |
| **`Hierarchy`** | `NodeId parentId`、`NodeId firstChild`、`NodeId nextSibling`、`NodeId prevSibling`、`uint32_t depth` | `HierarchySystem` 独占维护链表不变量（防自环、防深度超限 `kMaxHierarchyDepth`） |
| **`LocalTransform`** | `glm::vec3 position`、`glm::quat rotation`（权威四元数）、`glm::vec3 scale` | 权威变换真源；编辑器 Euler 仅在 UI 层按需转换 |
| **`WorldTransform`** | `glm::mat4 worldMatrix`、`glm::mat3 normalMatrix`、`uint64_t version` | **派生缓存，禁止外部直接写入**；仅由 `HierarchySystem::propagateDirtyTransforms()` 按 `depth` 升序重算 `M_world = M_parent * M_local` |
| **`MeshRenderer`** | `AssetRef meshAsset`、`std::vector<AssetRef> materialOverrides`、`bool visible`、`bool castShadows` | 仅存可序列化 `AssetRef`，由 `runtime` 交给 `ar_assets` 解析；不接触像素或 GPU 句柄 |
| **`LightComponent`** | `LightKind`（Directional/Point/Spot）、`core::LinearColor color`、`float intensity`、`float range`、`bool castShadows` | 颜色强制使用线性 `core::LinearColor` 防 sRGB 误用 |
| **`CameraComponent`** | `float fovYRad`、`float nearMeters`、`float farMeters`、`bool isPrimary` | 弧度 + 米制，匹配 `core/Math.h` |

### 3.3 组件级 `DirtySet` 与增量消费协议

```cpp
namespace ar::scene {

enum class DirtyFlags : std::uint32_t {
    None            = 0,
    Added           = 1u << 0,
    Removed         = 1u << 1,
    LocalTransform  = 1u << 2,
    WorldTransform  = 1u << 3, // 由 HierarchySystem 沿子树级联置位
    Hierarchy       = 1u << 4,
    MeshOrMaterial  = 1u << 5,
    Visibility      = 1u << 6,
    Light           = 1u << 7,
    Camera          = 1u << 8,
};
AR_ENABLE_BITMASK_OPERATORS(DirtyFlags)

} // namespace ar::scene
```

- 每次 `Scene::setLocalTransform(id, tr)`：
  1. 校验有限性（拒绝 `NaN`/`Inf` 及零缩放退化，返回 `std::expected<void, core::Error>`，失败时保留原值不动）；
  2. 写入 `LocalTransform`，递增 `sceneVersion`；
  3. `DirtyTracker` 标记 `id` 的 `LocalTransform`，并由 `HierarchySystem` 沿子树标记 `id` 及全部后代的 `WorldTransform` 变脏。
- 每帧 Extract 边界由 `runtime::SceneCoordinator` 调用一次 `scene.flushDirtyTransformsAndTakeChanges()`：
  1. 仅对标脏的子树按拓扑深度升序批量重算 `WorldTransform`（零整树无脑遍历）；
  2. 产出不可变 `SceneChangeBatch{ sceneGeneration, sceneVersion, entries[] }` 并清空本次 `DirtyTracker`；
  3. 若连续多帧无任何编辑，`entries` 为空，后续 Prepare 阶段 **0 字节上传**。

---

## 4. 贯穿演练一：编辑器移动父节点 → 双在途帧槽消费 → 保存并重开

下表与时序图精确锁定 `editor`、`runtime`、`scene`、`render`、`rhi` 在此操作中的全部身份、所有权与双帧槽同步账本：

```mermaid
sequenceDiagram
    participant ED as editor (Gizmo/Inspector)
    participant RT as runtime::SceneCoordinator
    participant SC as scene::Scene (权威 ECS)
    participant RW as render::InstanceTable (2 帧槽)
    participant RHI as rhi::FrameStagingRing

    Note over SC: 初始父节点 P(NodeId=10) 含子节点 C1(11), C2(12)
    ED->>RT: applyTransformCommand(NodeId=10, newLocalTr)
    RT->>SC: setLocalTransform(10, newLocalTr)
    SC->>SC: 校验有限性 -> 写入 LocalTransform[10] -> sceneVersion++
    SC->>SC: HierarchySystem 级联标脏 WorldTransform: {10, 11, 12}

    Note over RT,RW: === 第 N 帧（使用图形帧槽 Slot 0）===
    RT->>SC: flushDirtyTransformsAndTakeChanges()
    SC-->>RT: SceneChangeBatch(ver=V+1, changed=[10, 11, 12], 各自新 WorldMatrix)
    RT->>RW: applySceneDelta(delta)
    RW->>RW: 更新 CPU SoA(10,11,12 的矩阵+世界 AABB)\n置 dirtyFrameMask[10,11,12] = 0b11 (覆盖 Slot 0 & Slot 1)
    RW->>RHI: prepareFrame(slot=0): 仅上传 10,11,12 到 instanceBuffers[0]\n仅当本帧提交成功后才清零 Slot 0 脏位 -> dirtyFrameMask 变为 0b10（提交失败则保留脏位以便补传）
    Note over RHI: GPU 在第 N 帧从 instanceBuffers[0] 读取新位置与新包围盒

    Note over RT,RW: === 第 N+1 帧（使用图形帧槽 Slot 1，场景无新编辑）===
    RT->>SC: flushDirtyTransformsAndTakeChanges() -> 空 batch
    RW->>RHI: prepareFrame(slot=1): 检测到 dirtyFrameMask 的 Slot 1 位仍为 1\n自动补传 10,11,12 到 instanceBuffers[1]，提交成功后清零位 -> 0b00
    Note over RHI: 第 N+1 帧绝不闪回旧位置！第 N+2 帧起 0 字节上传

    Note over ED,SC: === 保存并重开场景（严格兼容既有 v1/v2 权威字段）===
    ED->>RT: saveScene(path)
    RT->>SC: save(path): 写临时文件 -> 落盘全部权威字段(NodeId, parentId, name, LocalTransform, MeshRenderer[AssetRef/materialOverrides/visible/castShadows], Camera, DirectionalLight/Lights) -> 原子替换
    Note over SC: 仅 WorldTransform 与世界 AABB 等派生缓存不落盘；重开 load(path) 后完整恢复上述权威字段并重算派生缓存\n生成全新 sceneGeneration++ 与全新 entt::entity / RenderInstanceHandle
```

### 身份稳定性对照表（保存重开后什么不变、什么重建）

| 身份类型 | 所属层 | 保存重开后是否稳定 | 说明 |
| --- | --- | --- | --- |
| `scene::NodeId`（`10, 11, 12`） | `ar_scene` | **稳定不变** | 磁盘场景 JSON 主键，供编辑器书签、外部引用与回归测试定位 |
| `assets::AssetId`（规范化路径/UUID） | `ar_assets` | **稳定不变** | 持久化逻辑资产引用 |
| `sceneGeneration` | `ar_scene` / `ar_runtime` | **单调递增（新值）** | 防止旧场景的后台异步结果误发布到重开后的新场景 |
| `entt::entity` | `ar_scene` 私有 | **重建（不持久化）** | 仅内存运行期稀疏索引 |
| `render::RenderInstanceHandle`、`rhi::BufferHandle` | `ar_render` / `ar_rhi` | **重建（不持久化）** | 8 字节运行期 `core::Handle<Tag>`，归属各自运行期池作用域 |

---

## 5. `ar_assets`：不可变 CPU 资产与四层异步请求状态机

### 5.1 拆分不可变 CPU 资产模型（彻底解耦旧 `StaticMesh`）

将原先揉在一起的 `StaticMesh` 拆为 4 类独立、创建后只读不可变（Immutable）的 CPU 资产类型：

1. **`TextureAsset`**：`width`、`height`、`mipCount`、`PixelFormat`、`ColorSpace`（显式区分 `Srgb` BaseColor/Emissive 与 `Linear` Normal/MetallicRoughness/AO）、像素字节缓冲、`contentHash64`。
2. **`MaterialAsset`**：纯标量因子（`baseColorFactor`、`emissiveFactor`、`metallic`、`roughness`、`normalScale`、`aoStrength`、`alphaMode`、`alphaCutoff`、`uvScaleOffset`、`doubleSided`）+ **纹理逻辑引用 `AssetId`**（不再拷贝或内嵌整张纹理像素！同一张木纹贴图被 50 个材质引用时内存中只存 1 份 `TextureAsset`）。
3. **`MeshAsset`**：顶点流（Position/Normal/UV/Tangent）、索引数组、子网格列表（`firstIndex`、`indexCount`、`localAabb`、`defaultMaterialAssetId`）、整体 `localAabb`、`contentHash64`。
4. **`EnvironmentAsset`**：延续并统一已验证的 [EnvironmentAsset.h](../../engine/assets/include/assets/EnvironmentAsset.h)（`HdrDecodeLimits` 内存与尺寸预算、`validateHdrPixels` 有限非负校验、`contentIdentity`）。

### 5.2 四层独立生命周期与三类身份解耦（防跨场景漏收与同场景逆序覆盖）

| 概念 | 类型 | 所有权与生命周期规则 |
| --- | --- | --- |
| **1. 持久资产身份** | `assets::AssetId`（由 `PathResolver` 从 `AssetRef` 解析） | 基于显式资产根规范化后的逻辑路径（防 `..` 越界）+ 64-bit 哈希 |
| **2. 共享后台加载作业** | 私有 `SharedLoadJob`（按 `AssetId` 去重，**不绑定单个 `sceneGen`**） | 归属 `RequestScheduler`；状态机为 `Active` → `Cancelling` → `Finished`。**处于 `Cancelling`（最后一个订阅者取消后）或 `Finished` 的旧作业立即从活跃去重表摘除，严禁接收新订阅**（新请求直接启新作业） |
| **3. 单订阅者请求令牌** | `assets::AssetRequestHandle`（8B `core::Handle`） | 每个订阅者独立持有，携带各自 **`subscriberSceneGen`** 与可选目标槽编辑序号 **`slotEditSeq`**；单个订阅者取消仅从 `SharedLoadJob` 订阅者表移除自身，仅当订阅者表清空才把作业转入 `Cancelling` 并触发 `CancelSource::cancel()` |
| **4. 已发布资产版本** | `assets::AssetHandle<T>` + `uint64_t assetVersion` | 归属 `AssetStore`（`core::SlotPool`）；在主线程帧边界发布后供所有合法场景共享只读，**作业完成时逐订阅者核验各自的 `subscriberSceneGen == currentSceneGen` 及目标槽 `slotEditSeq == latestSlotEditSeq`** |

### 5.3 贯穿演练二：两对象同求一纹理，期间删除一个（含跨场景与逆序覆盖防护）

```mermaid
sequenceDiagram
    participant O1 as 对象 A (NodeId=21, sceneGen=3)
    participant O2 as 对象 B (NodeId=22, sceneGen=3)
    participant AM as assets::AssetManager (主线程)
    participant SCH as RequestScheduler (SharedLoadJob)
    participant BG as JobSystem (Bg Lane)
    participant INB as MainThreadInbox

    O1->>AM: requestTexture("tex/wood.png", sceneGen=3, slotEditSeq=1)
    AM->>SCH: 查活跃去重表未命中 -> 创建 Active SharedLoadJob("tex/wood.png", jobId=J1, subs=[reqA])
    SCH->>BG: submit(DecodeJob, lane=Bg, cancelToken=J1.cancel)
    AM-->>O1: 返回独立 reqA

    O2->>AM: requestTexture("tex/wood.png", sceneGen=3, slotEditSeq=1)
    AM->>SCH: 查活跃去重表命中 Active J1 -> 追加订阅者 subs=[reqA, reqB]，不重复解码！
    AM-->>O2: 返回独立 reqB

    Note over O1,SCH: === 解码进行中，用户在编辑器删除了对象 A ===
    O1->>AM: cancelRequest(reqA)
    AM->>SCH: 标记 reqA=Cancelled 并从 J1.subs 移除 -> 剩 [reqB]
    Note over SCH: J1 仍有活跃订阅者 reqB -> 绝不取消 J1！\n(若全部订阅者取消 -> J1 置 Cancelling 并立即摘除去重表，禁止后续新请求挂接)

    BG->>INB: J1 完成 -> tryPush(JobCompleted(jobId=J1))；任务终态已独立保存于 TaskHandle

    Note over AM,O2: === 主线程帧边界 pumpPublished(currentSceneGen) ===
    AM->>AM: 取出 J1 终态结果（若 Succeeded 则将不可变 TextureAsset 发布入 AssetStore）
    loop 逐一遍历 J1 剩余订阅者 sub
        alt sub.subscriberSceneGen != currentSceneGen
            AM->>AM: 过期场景订阅者 -> 静默丢弃通知，不污染新场景
        else 目标槽最新序号 latestSlotEditSeq > sub.slotEditSeq
            AM->>AM: 同场景连续修改(A->B)且 A 迟到 -> 拒绝覆盖，保留 B！
        else 校验通过且解码成功
            AM-->>O2: 投递 AssetReadyEvent(reqB, handle, version=V) -> 对象 B 正常拿图上屏
        else 校验通过且解码失败 (JobStatus::Failed)
            AM->>AM: 保留已有旧有效版本继续显示
            AM-->>O2: 投递 AssetFailedEvent(reqB, core::Error)
        end
    end
```

> **跨场景复用与逆序覆盖闭环**：
> - **跨场景复用同一纹理**：场景 3 发起 `J1` 解码 `"tex/wood.png"` 后切换至场景 4，若场景 4 也立即请求 `"tex/wood.png"` 并挂接到仍在运行的 `Active J1`（或在 `J1` 已 `Cancelling` 时另起 `J2`），`J1` 完成时逐订阅者核验 `subscriberSceneGen`——丢弃场景 3 订阅者，**场景 4 订阅者照常收到有效资产**！
> - **同场景逆序完成（A → B）**：同一材质槽先选纹理 A（`slotEditSeq = 10`）、未完成时又改选纹理 B（`slotEditSeq = 11`）；若 B 先完成而 A 迟到完成，发布前核验 `10 < 11`，A 被精准丢弃，画面与权威状态稳定停留在 B。

### 5.4 与 `01-core` 失败传播语义的精确对接

当某个复合资产需要多阶段后台流水线（如 `glTF Parse` → `TangentSpace` → `TextureDecode`）时，直接复用 `01-core` 冻结的 DAG 失败传播规则：
- 若上游 `DecodeJob` 返回 `std::unexpected(core::Error)`（按 `01-core` 统一归类为 `JobStatus::Failed` 并保留原始错误原因），标记为 `PropagateFailure` 的下游处理/上传准备节点自动短路跳过；
- 标记为 `RunAlways` 的收尾节点仍会执行，负责把最终失败原因写入 `MainThreadInbox` 并清理临时工作缓冲区，保证 `SharedLoadJob` 必定收敛、绝不挂死 `RequestScheduler`。

### 5.5 资产热替换失败保旧与卸载保活

- **热替换失败保旧**：对已加载资产（版本 `V`）发起 `reload(AssetId)` 时，候选版本在后台解码并通过全部尺寸/格式/有限性校验后才在主线程帧边界发布为 `V + 1`；若校验失败，记录结构化诊断事件并**保持版本 `V` 完整可用**，场景画面与 GPU 绑定零中断。
- **卸载与退役顺序**：释放某资产时，`AssetStore` 先停止颁发新借用并标记该版本为待卸载；渲染侧对应的 GPU 纹理/缓冲移交 `rhi::RetireQueue` 等关联队列完成点到达后再销毁；CPU 侧不可变数据在确认不再被异步上传（`AsyncUploader`）引用后立即释放，严禁提前释放仍在被 DMA 拷贝读取的 CPU 像素缓冲！

---

## 6. 线程访问契约表（响应 `CONCURRENCY-01`）

| 对象/数据 | 修改责任方 | 允许读取方 | 提交/发布时点 | 同步或隔离机制 | 失效条件 |
| --- | --- | --- | --- | --- | --- |
| `scene::Scene`（含私有 `entt::registry`、`DirtyTracker`） | 仅主线程 | 仅主线程（Extract 产出值快照 `SceneChangeBatch`） | 每帧 Extract 边界消费脏集 | `AR_ASSERT_MAIN_THREAD()` | `Scene` 销毁或重新加载时 `sceneGeneration++` |
| `assets::AssetManager` / `AssetStore` | 仅主线程（发布/取消/卸载） | 主线程经 `AssetHandle<T>` 只读借用；已发布不可变载荷可供上传阶段安全只读 | 每帧 `pumpPublished(currentSceneGen)` | 主线程独占表管理 + `MainThreadInbox` MPSC 交接 + `sceneGeneration` 过滤 | 卸载且确认无在途引用后释放，旧 `AssetHandle` 因 `generation` 失效 |
| `SharedLoadJob` 后台解码输入/输出 | Background Worker 独占值所有权 | 仅该 Worker，完成后 move 进 `MainThreadInbox` | 任务结束入箱 | 值所有权隔离（不共享可变对象）+ 原子 `CancelToken` | 产出可共享发布，投递时逐订阅者核验 `subscriberSceneGen` 与 `slotEditSeq`，全部订阅者取消时触发取消 |

---

## 7. Phase 5b 切片实施顺序与验收用例清单

本模块对应总方案 **Phase 5** 的场景与资产解耦阶段，验收直接以两条贯穿场景为核心构建确定性自动化用例：

| 切片 | 内容 | 核心验收用例（全部纯 CPU 确定性运行，无需 GPU 也能高频回归） |
| --- | --- | --- |
| **P5b-1：`scene` 层级传播与 `DirtySet`** | 落地 `EcsStorage`、`HierarchySystem`（拓扑深度传播）、`DirtyTracker`、`SceneChangeBatch`、`SceneSerializer` 原子保存 | `scene-reparent-and-dirty-subtree`、`scene-move-parent-save-reopen-id-stable`、`scene-reject-nan-transform-keeps-old` |
| **P5b-2：演练一端到端双帧槽闭环** | 串联 `scene` 移动父节点 → `runtime` 提取 `SceneDelta` → `render::InstanceTable` 双帧槽（Slot 0/1）增量消费 → 保存重开验证 | `e2e-move-parent-two-frame-slots-no-stale-frame` |
| **P5b-3：`assets` 独立不可变资产拆分** | 拆分 `TextureAsset`、`MaterialAsset`、`MeshAsset`、`EnvironmentAsset` + `PathResolver` 越界防护 + `GltfImporter` 拆解引用 | `assets-split-immutable-dedup-texture`、`assets-path-traversal-rejected` |
| **P5b-4：`AssetRequest` 四层状态机与演练二** | 落地 `RequestScheduler`（`SharedLoadJob` 去重与取消中禁复用、逐订阅者 `sceneGen` + 目标槽 `slotEditSeq` 核验、热替换失败保旧）与 `JobSystem` 失败传播联调 | `assets-shared-request-cancel-one-other-succeeds`、`assets-cross-scene-shared-texture-delivers-to-new-scene`、`assets-slot-edit-a-then-b-out-of-order-keeps-b`、`assets-reload-failure-keeps-active-version`、`assets-decode-fail-skips-upload-runs-cleanup` |

---

## 8. 需确认的局部设计点

1. **`NodeId` 分配策略**：单场景内采用持久化 64-bit 非零整数（`nextNodeId` 随场景文件保存并单调递增，删除不复用），兼顾 JSON 可读性、低内存占用与 Undo/Redo 唯一性；跨场景资产引用采用规范化逻辑路径 + `Uuid`（可选）构成的 `AssetId`。
2. **`SharedLoadJob` 取消策略**：单个调用者取消仅递减 `activeWaiterCount` 并立即停止向该调用者派发事件；仅当 `activeWaiterCount == 0` 时才取消底层后台任务，避免“对象 A 被删导致对象 B 卡死或被迫重读磁盘”。
3. **CPU 资产卸载与异步上传保活**：若已发布 `TextureAsset`/`MeshAsset` 正被 `rhi::AsyncUploader` 读取拷贝，上传阶段必须通过独立上传引用计数或拷贝进暂存环后再允许 `AssetStore` 回收 CPU 字节，防止 DMA/拷贝期悬空读。
