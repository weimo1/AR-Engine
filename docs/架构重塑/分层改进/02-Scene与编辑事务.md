# B · 场景编辑、观察预设与失败一致性

[总索引](README.md) · P0 · 候选。首批只处理方向光。保持文件结构、单位、场景格式和既有无场景操作能力。

## 从一个可复查的问题开始

[RuntimeSession::setDirectionalLight](../../../engine/runtime/src/RuntimeSession.cpp#L642) 已先做大量校验。[SceneCoordinator::acceptLighting](../../../engine/runtime/src/SceneCoordinator.cpp#L410) 先写 m_published 再丢弃场景写回结果。acceptObservation 也走这里。[StaticSceneSession::setDirectionalLight](../../../engine/runtime/src/scene/StaticSceneSession.cpp#L1873) 拒绝无场景，未使用普通节点编辑的 publishing 守卫或 revision 递增。[StaticScene::setDirectionalLight](../../../engine/scene/src/StaticScene.cpp#L904) 验证后写入源数据。

可确认的是错误返回被丢弃。有效输入是否能让两层校验产生分歧尚需测试。无活动场景时只调预览可能合法，不能简单把所有忽略返回改为向上传错。

## 候选职责与接口

- scene 层只存可保存的灯数据，校验有限值、方向及强度。保持文件格式兼容，禁止写入阴影矩阵、PSO 或 GPU 句柄。
- runtime/src/SceneCoordinator 管发布。把来源区分为已有设置入口、场景属性编辑、观察预设。编辑器传意图，不自行更新第二份权威光照。
- 在现有 StaticSceneSession 私有实现中加入统一变更检查。区分场景代次、持久内容修订、大纲修订。先查 revision() 所有读者；若它仅表示几何快照，新设内容修订，不能暗改已有计数语义。

```cpp
enum class LightingIntent { EditScene, Preview };
struct PreparedLighting {
    uint64_t expectedGeneration;
    uint64_t expectedContentRevision;
    scene::DirectionalLight source;
    render::EffectiveDirectionalLight effective;
    LightingState state; // 迁移前复用 rhi::DirectionalLightingState
};
Result<void> SceneCoordinator::publishLighting(
    const PreparedLighting& candidate, LightingIntent intent);
```

持久编辑先从源输入构造候选并验证能力。源值与设备实际可用值分开，避免设备临时设置悄悄覆盖保存参数。现有规范若要求写规范化方向，沿用现状并单测。预览保存在 runtime 的视图覆盖值，切场景丢弃，显式应用才转成持久编辑。**这是待确认的产品选择**。未确认前给原入口加特征测试并保持已存在的保存行为，不偷偷改变 applyObservationSettings。没有活动场景的预览不可宣称已保存。

## 主线程发布协议

```mermaid
sequenceDiagram
    participant UI as 编辑命令
    participant R as Runtime
    participant C as SceneCoordinator
    participant S as StaticSceneSession
    UI->>R: 灯参数和来源
    R->>R: 验证能力并准备派生状态
    R->>C: 候选和预期代次
    C->>C: 检查代次、修订与重入
    opt 持久编辑
        C->>S: 校验并尝试写源值
        S-->>C: 变更、无变化或失败
    end
    alt 失败
        C-->>UI: 错误，旧发布值仍可读
    else 成功
        C->>C: 无失败替换发布值和修订
        C-->>UI: 新快照
    end
```

1. 所有可失败的派生计算、内存准备、相机与曝光验证放在写前。持久编辑检查真正的 active scene，区分 session 对象存在但未开场景。写入期间拒绝重入，禁止在提交区触发外部回调。
2. 写源值失败返回带 stage、场景代次的原错误，不发布候选，不记成功日志。成功后仅执行无失败交换和计数。去掉会吞错的 void/noexcept 调用链，保留无失败内部提交。场景、观察相机、曝光、调试视图按同批成功发布。
3. 相同持久值重复写不增加内容修订。预览成功也可改变画面，不能误标文档已修改。关闭阴影时调试视图回到 Final 仅在成功后执行。GPU 资源实际更新仍在下一安全帧，提交失败保留可重试变化。
4. 后续复用同样的顺序检查变换、材质、删除与撤销。针对各操作保留专门的候选数据，不为所有命令实现通用事务框架。

## 实施次序与验证

先扩展 [运行时测试](../../../tests/runtime/test_runtime_session.cpp#L2700) 与 [预设往返](../../../tests/runtime/test_runtime_session.cpp#L3509)。以成功写后保存重开、旧版预设加载、无场景设置作为基线。第二步用内部可控写入失败或重入测试，断言 activeDirectionalLight、保存文件语义、修订、调试视图和成功日志一致。第三步才切调用路径。验证场景切换后旧编辑拒绝、重复设置、禁用阴影、失败后重试和一次撤销。

回退时保留明确的错误传播，撤回未获确认的预览分支。不得捕获错误后仍让 UI 认为保存成功。
