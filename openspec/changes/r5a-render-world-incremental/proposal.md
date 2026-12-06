# R5a：RenderWorld 的增量实例与资源迁移

## 问题与范围

按 [总方案](../../../docs/archive/2026-12-05/路线规划/全引擎架构重塑总方案.md) Phase 5 和 [render 方案](../../../docs/架构重塑/04-render与RenderGraph.md) P5a，当前不可变 SceneResources 每次编辑重新发布整套实例。R5a 先建立稳定实例身份、CPU SoA 数据、分帧槽增量同步和真实产品接线，保留 R4 的效果、Graph、绑定及像素基线。

实施按 T80 CPU 实例契约、T81 GPU 帧槽实例缓冲、T82 网格与材质池、T83 RenderWorld 组合及产品接线、T84 人工验收依次推进。T80 只验证 CPU 状态，不宣称 GPU 上传或产品增量更新完成。

非目标：本变更不实现统一 AssetRequest、完整 scene DirtySet 或三个 Runtime 协调器；它们沿 Phase 5 后续变更接入。不迁编辑器、不增加 Mesh Shader/光追、不修改已有 160B InstanceGpu ABI，不提前删除仍有调用者的旧 RhiSession。旧实现只有在调用者与验收全部迁移后清退。

<!-- AR:CONTRACT capability=engine-r5a-render-world-incremental -->
## Purpose

以稳定的运行期实例句柄和持久对象 ID 映射建立 RenderWorld 的增量更新基础，分别追踪各在途帧槽尚未接收的 CPU 版本，使一次实例编辑只生成实际脏区间，并确保删除压紧、提交失败、延迟帧槽和资源扩容不会丢失变更或提前覆盖在途 GPU 数据。

## ADDED Requirements

### Requirement: 稳定身份、紧凑实例与分槽上传计划

ar_render SHALL 使用 core 类型化代数句柄表达运行期实例，使用非零 uint64 对象 ID 衔接 Extract；CPU 数据按变换、法线、包围盒和绘制字段分列保存，上传时打包既有 InstanceGpu。删除 SHALL 压紧并标记移动位置，旧句柄失效。每槽上传计划 SHALL 自带不可变数据快照，只有成功提交后确认其版本；放弃计划、编辑发生在计划之后、不同槽延迟确认均不得丢失更新。上传计划只可用于所属表和对应基线版本。

#### Scenario: CPU 差分、删除压紧与提交确认
- **WHEN** 运行 render-world-instance-table
- **THEN** 两槽初次全量同步后编辑单条只产生 160 字节记录，相邻记录合并区间；放弃计划后仍需补传，确认旧快照后新编辑仍为脏；删除中间实例正确移动 ID/句柄映射；非法输入与异表、过期计划被拒绝

### Requirement: GPU 实例帧槽安全与局部上传

实例 GPU 缓冲 SHALL 按实际帧槽持有；写入前确认该槽旧读者完成。成功提交后才确认 CPU 计划，失败保留脏版本；扩容全量补传并按 RHI 完成条件退役旧缓冲。CPU/GPU 剔除消费一致的有效实例前缀。

#### Scenario: 真机分槽部分更新与在途保护
- **WHEN** 运行 render-world-dirty-slot-partial-upload 与 render-world-multiframe-no-hazard
- **THEN** 连续编辑、慢槽补传、删除压紧、扩容和提交失败恢复在 Heap 默认路径与 Set 对照路径均产出正确数值，Debug Sync Validation 零错误，上传字节数与脏范围一致

### Requirement: 网格与材质的稳定资源版本

MeshPool SHALL 按资产身份和不可变版本复用几何租约，已发布范围在仍可被引用时不得复用。MaterialPool SHALL 区分共享材质更新与独立覆盖，以稳定索引及分槽版本同步 128B 记录。纹理候选失败不得更改已发布材质，慢槽 SHALL 保留它所引用的旧纹理及参数，直至该槽旧消费者完成并成功补传。

#### Scenario: 几何共享、范围回滚和材质分槽版本
- **WHEN** 运行 render-world-mesh-pool-reuse 与 render-world-material-slot-versions
- **THEN** 同资产版本不重传，失败后范围可重试，独立覆盖不改变共享记录；单材质编辑只复制 128B，旧帧槽继续读到旧参数及纹理；Heap/Set 读回正确且同步验证零错误

### Requirement: RenderWorld 接线与资源保旧

RenderWorld SHALL 组合 MeshPool、MaterialPool、InstanceTable、LightPool 和 EnvironmentPool，以明确的发布点替代当前静态快照入口；候选失败保留旧资源及画面。旧路径 SHALL 在实际调用与全部回归迁移后清退。

#### Scenario: 产品局部编辑与环境事务发布
- **WHEN** 运行 render-world-env-transactional-swap 及产品像素、视口、安装包、四配置基准回归
- **THEN** 小范围编辑不重复上传未变化几何和贴图，环境失败保旧，双配置零编译警告且既有画面/数值容差保持
<!-- /AR:CONTRACT -->
