<!-- Generated from proposal.md; source-sha256: 996edbae6cd35f654bd76046426425b1c283afec8d3aad2a07d9cf62bec73e14. Do not edit. -->

## Purpose

将业务呈现从旧 RhiSession 迁至 render Pass 与通用 RHI，保持既有画面和错误语义。

## ADDED Requirements

### Requirement: 基础三角形由自治 Pass 呈现

Runtime SHALL 将系统加载器下合法、无资产/绑定演示/间接剔除/自定义呈现规格的基础三角形配置交给 RuntimeRenderer。TrianglePass SHALL 使用调用者提供的 SPIR-V，通过 Graph 声明颜色写入，由既有 Renderer/Swapchain 提交和呈现。

#### Scenario: 新旧呈现等价
- **WHEN** sample-resize 使用相同 SPIR-V、窗口尺寸和清屏值，顺序运行旧入口和现代入口并轮换帧槽
- **THEN** 截图逐字节一致，暂停/恢复/resize/关闭及 Sync Validation 通过；负向、查询与其他兼容配置仍按原分支验证

### Requirement: 删除依赖替代证据

项目 SHALL 在删除旧入口前列明调用者和替代验收。尚无替代的查询、负向夹具和演示 SHALL 保留，不将首批迁移宣称为全部清退。

#### Scenario: 兼容消费者仍运行
- **WHEN** 执行既有 runtime/rhi 查询与失败夹具、静态预览或绑定演示
- **THEN** 未迁移配置不进入新三角形路径，错误分类及关闭事实不因新分支而改变
