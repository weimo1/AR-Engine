<!-- Generated from proposal.md; source-sha256: 5a57f08478ee29f0428cd54a6128967a69dad1048948129d0a1056cb5d9751da. Do not edit. -->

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

### Requirement: RenderWorld 接线与资源保旧

RenderWorld SHALL 组合 MeshPool、MaterialPool、InstanceTable、LightPool 和 EnvironmentPool，以明确的发布点替代当前静态快照入口；候选失败保留旧资源及画面。旧路径 SHALL 在实际调用与全部回归迁移后清退。

#### Scenario: 产品局部编辑与环境事务发布
- **WHEN** 运行 render-world-env-transactional-swap 及产品像素、视口、安装包、四配置基准回归
- **THEN** 小范围编辑不重复上传未变化几何和贴图，环境失败保旧，双配置零编译警告且既有画面/数值容差保持
