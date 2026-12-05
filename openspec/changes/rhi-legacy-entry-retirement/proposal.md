# 旧 RHI 入口按调用者清退

接续 R5d 与 [六层 RHI](../../../docs/架构重塑/02-rhi六层架构.md)，保持现有 Device/Graph/Pass 边界。先迁移运行期基础三角形，再依真实消费者迁移静态预览、演示和查询；不一次删除仍有调用者的 RhiSession。

<!-- AR:CONTRACT capability=engine-rhi-legacy-entry-retirement -->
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
### Requirement: 静态预览保留 Unlit 语义

Runtime SHALL 仅将匹配项目原版 static_scene SPIR-V 的系统加载器非 GBuffer 静态预览交给独立 StaticPreviewPass。自定义 Shader、绑定演示和旧 GPU-driven 配置 SHALL 保留兼容入口。预览 SHALL 不启用深度、PBR 因子、UV 覆盖、光照或色调映射，保持会话稳定对象 ID 顺序以及既有 sRGB/alpha、PointRepeat 采样和失败保旧协议。

#### Scenario: 重叠、删除与空预览
- **WHEN** sample-static-scene-pixels 交换近远物体 ID 顺序、删除首行触发紧凑存储交换，或打开空场景；sample-resize 检查已构建与自定义 Shader 对的选择
- **THEN** 最后一个可见 ID 的贴图覆盖前者，非端点颜色和 alpha 与按实际输出格式编码后的贴图参考相差不超过1码值，材质因子不生效；空场景全图清屏，失败保旧后可重试，不能静默替换自定义 Shader
<!-- /AR:CONTRACT -->
