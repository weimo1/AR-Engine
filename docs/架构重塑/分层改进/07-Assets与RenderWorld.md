# G · 让单个物体编辑真正局部化

[总索引](README.md) · P2 · 候选。保留 [AssetRequests](../../../engine/assets/include/assets/AssetRequests.h)、[RenderWorld](../../../engine/render/include/render/RenderWorld.h) 和现有增量上传。第一步只做测量，后续改动由结果决定。

## 证据和假设

[extractChanges](../../../engine/runtime/src/scene/StaticSceneSession.cpp#L367) 提取变更后复制整个 [StaticRenderInput](../../../engine/render/include/render/scene/StaticRenderInput.h#L88)，包括 draws 和 localLights。共享网格不会深复制，但会复制每条绘制记录与共享引用。材质变更还扫描 materialIdByNodeId。[RuntimeRenderer::applyStaticSceneDelta](../../../engine/runtime/src/RuntimeRenderer.cpp#L1142) 已有 supportsDelta 分支，然而传进来的 fallback 已经建好。只改形参不能消除上游复制。尚无性能数据证明它在当前场景里是瓶颈。

## G1 先测量

固定场景和相机，用小场景、1 万、10 万实例分别测空编辑、单节点拖动、父节点含大量子节点、共享材质更新、跨透明分类变化、删除及重新加载。分开记录 prepareChanges、候选复制、查找、提取、RenderWorld 应用、上传和等待，统计访问记录数、分配量、旧版本保留量及每槽上传字节。诊断运行验证正确性，性能运行预热后对比同机中位数和 P95。显存或设备容量不足时报告实际规模，不静默截断。

## G2 先缩小变换路径

候选代码位置为 runtime/src/SceneExtraction.cpp 与 render/src/world/RenderWorld.cpp。Scene 拥有层级、变换、材料引用；runtime 拥有场景到渲染输入的映射；RenderWorld 拥有已接受的 GPU 镜像版本。避免跨模块传 ECS 引用或借用会被压紧的 dense index。

```cpp
struct ScenePatch {
    uint64_t generation, baseRevision, nextRevision;
    render::StaticSceneDelta changes; // 拥有本次变更内容
};
enum class UpdateRoute { Delta, Rebuild };
Result<UpdateRoute> classifyUpdate(const ScenePatch&, const render::RenderWorld&);
Result<void> publishPatch(ScenePatch&&);
```

1. 从 dirty batch 生成拥有数据的 patch。先仅允许资源身份不变的已有实例变换。父变换沿受影响子树展开，主实例、阴影和透明桶按同一逻辑身份同步。先计算依赖的包围盒、方向光阴影范围与拾取更新，避免只移动画面而保留旧选区。
2. 统一检查 sceneGeneration、基线修订、对象是否仍存在、世界是否已处在活动帧。过期拒绝，活动帧延期。明确不支持增量时才构造完整候选，不能将任意内存或校验失败吞掉并重建。
3. 先让旧的 input()、截图、拾取、完整重建各消费者能读到同版本。一种低风险方案是保留最新完整基线与有界的变更记录，按需合成不可变快照并按版本缓存。需旧版本的调用方持有原快照；若每帧仍请求全量，先迁这些读者，避免把复制转到读取端。记录达到内存预算时合并，不能无限增长。只有测得合并尖峰才考虑分页写时复制。
4. 预留发布所需内存，候选校验通过后应用 delta，再用无失败交换发布上层版本。核查 [applyDelta](../../../engine/render/src/world/RenderWorld.cpp#L506) 的失败路径能否保持旧版；若不能，先做 staging 与无失败提交。失败保留旧画面与可重试 dirty，禁止部分更新后只回滚 revision。
5. 每个帧槽记录自身已同步版本。写槽前确认 [waitForSlot](../../../engine/render/src/world/RenderWorld.cpp#L869) 覆盖旧上传和绘制。上传提交、图提交、呈现三个事实独立。慢槽补齐跨越的所有变化，不能因为快槽成功就清空慢槽的变化。变化日志已压缩时从最新基线补齐。

## G3 资产发布与关闭

```mermaid
sequenceDiagram
    participant U as 编辑器
    participant R as Runtime
    participant A as AssetRequests
    participant W as Worker
    participant G as RenderWorld
    U->>R: 替换资产
    R->>A: generation、target、editSequence
    A->>W: 去重导入
    W-->>A: 不可变 CPU 候选
    R->>A: pump 当前目标版本
    A-->>R: 就绪或过期
    R->>G: 准备候选和上传
    G-->>R: 资源版本及 ready
    R->>R: 帧边界复查并发布
```

[订阅字段](../../../engine/assets/include/assets/AssetRequests.h#L27) 中 0 可跳过检查，绑定场景的替换请求不能误用。worker 不接触场景和 UI。最后一个订阅撤销才允许取消共享任务。CPU 就绪不等于 GPU 可读，候选可在生产完成后发布或由消费提交显式等待 ready。切场景、目标删除或连续 A→B→A 时仍核对 editSequence。过期 GPU 候选按真实最后使用点退役，不能直接释放。

关闭先拒绝新请求，再取消与汇合，排除晚到回调后释放候选。保留 [AssetRequests::close](../../../engine/assets/src/AssetRequests.cpp#L439) 不依赖下一次 pump 的能力。失败报告资产身份、请求代次、阶段与是否保留旧版。

## 验收与回退

用旧全量路径当测试参考，比较同一编辑序列后的对象、材质、灯、边界、保存重开和最终像素。变换快路径应无完整 draws 复制。增加慢槽跳帧、准备失败重试、并发订阅取消其一、已卸载资产晚到、GPU 上传后立即切场景。若数据证明新结构更慢或内存增长失控，只保留计量和旧全量候选，记录真实结果。
