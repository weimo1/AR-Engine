# R3 任务清单

- [x] T69 P3a：RHI 边界收口（格式能力查询、私有 `RhiAccess` 友元、`Device` 子对象安全关闭、`FrameDataSlice<T>`）+ `shaders/shared/` 单一真源 DTO + 离线 `ar_shader_reflect`（Khronos SPIRV-Reflect）接入（`shader-shared-dto-layout-parity`、`shader-reflect-rejects-offset-drift`、`shader-reflect-rejects-push-overflow`、`rhi-format-features-and-access`）
- [x] T70 P3b：完整 `rhi::ShaderLibrary`（清单 + `.armeta` 反射）+ `ShaderValidator` + 真实 Display 与 Shadow/Cube 双后端同 SPIR-V 对等验证（`rhi-shader-library-load-and-route`、`rhi-shader-validator-mismatch-reject`）
- [x] T71 P3c：拆分 `PipelineKey` + 完整 `PipelineCache`（`prewarm`、逐字段等价防碰撞、动态视口/裁剪/深度偏置零重建）（`rhi-pipeline-key-dedup-and-collision`、`rhi-pipeline-dynamic-viewport-no-rebuild`）
- [x] T72 P3d：持久化磁盘 `DriverPipelineCache`（56B 头部 UUID/驱动/哈希校验 + 损坏错配降级 + 关闭期原子落盘）（`rhi-driver-cache-roundtrip`、`rhi-driver-cache-corrupt-and-mismatch-fallback`）
- [x] T73 P3e：开发期事务式热重载闭环（失败回滚保旧、帧边界切换与 `RetireQueue` 两帧在途安全退役）（`rhi-pipeline-hot-reload-retire-safety`）
