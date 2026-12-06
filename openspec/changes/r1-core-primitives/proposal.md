# R1：全引擎架构重塑 Phase 1 — `ar_core` 基础原语、数学几何、内存模型与多线程任务系统

依据 [全引擎架构重塑总方案](../../../docs/archive/2026-12-05/路线规划/全引擎架构重塑总方案.md)、[00 抽象与封装规范](../../../docs/架构重塑/00-引擎抽象与封装规范.md) 与 [01 core 与内存并发](../../../docs/架构重塑/01-core与内存并发.md)，本变更作为全引擎架构重塑的第 1 阶段，在 `4daa1ce`（E1a 冻结基线）之上无破坏地补齐 `ar_core` 现代基础设施，不改动既有 P0–E1a 行为与回归基线。

## 范围与交付切片

1. **T61 · 基础工具、断言守卫与统一数学/几何/颜色（`ar_core`）**
   - 新增 `core/Assert.h`（`AR_ASSERT`、`AR_VERIFY`、`AR_UNREACHABLE`）、`core/ThreadAffinity.h`（主线程注册与零开销 Release `ThreadOwnerGuard`）、`core/BitFlags.h`、`core/Clock.h`（`steady_clock` 单调时钟与限幅平滑 `FrameTimer`）、`core/Hash.h`（64-bit 确定性 WyHash 与 `HashBuilder`）、`core/Uuid.h`（128-bit `Uuid` 与编译期/运行期 `NameId`）及显式归属的 `core/CVar.h`（`CVarRegistry`，零全局单例）。
   - 将 `glm::glm` 经 `ar_core` 公开链接并通过 CMake `PUBLIC` 宏统一锁定 `GLM_FORCE_RADIANS` 与 `GLM_FORCE_DEPTH_ZERO_TO_ONE`（保留默认右手系），新增 `core/Math.h`（对齐辅助、Reverse-Z 透视/正交投影、深度线性化、TRS 组合与分解）、`core/Bounds.h`（`Aabb`、`BoundingSphere`、`Ray`、`Frustum`）与 `core/Color.h`（强类型 `LinearColor` / `SrgbColor` 与分段 sRGB 编解码）。
2. **T62 · 8 字节世代句柄、双槽表与务实 CPU 内存模型（`ar_core`）**
   - 新增 `core/Handle.h`（8 字节 `core::Handle<Tag>`，`tag:8 | index:24 | generation:32`，明确所有者作用域，与磁盘稳定 ID 分离）、`core/SlotPool.h`（`SlotPool<T, Tag>` 与 swap-and-pop 紧凑遍历 `DenseSlotMap<T, Tag>`，含世代耗尽停槽与跨池盐防误用）。
   - 新增 `core/Memory.h`（`kCacheLineSize = 64`、`FrameLinearArena` + `ArenaMemoryResource` 适配 `std::pmr` + Debug `0xCD` 毒药填充与 `epoch` 防悬空、`FixedBlockPool<T>` 固定块对象池及 `MemoryTag` 原子预算统计）。
3. **T63 · 新一代双车道 DAG `JobSystem` 与 `MainThreadInbox`（`ar_core`）**
   - 保持对现有 `JobSystem::submit` / `parallelFor` / `workerCount == 0` 同步模式的完全兼容，升级底层与扩展公开契约：双车道隔离（`Frame` 高优先级短任务 vs `Background` 异步慢任务）、`WorkStealingRange` 动态区间认领、Frame 车道 `Help-While-Waiting` 防嵌套等待死锁、C++23 `std::move_only_function`、值语义 `TaskOutcome<T>` + `TaskHandle<T>`、原子 DAG `prerequisites` 依赖与明确失败传播（业务返回 `std::unexpected(Error)` 与异常均置 `JobStatus::Failed` 并保留原始原因，下游 `PropagateFailure` 短路跳过、`RunAlways` 清理节点仍执行），以及带 `requestGeneration` 过滤的 `MainThreadInbox<T>`。

## 明确非目标

- 不在本变更重写通用堆分配器或全局拦截 `operator new`。
- 不在本变更修改 `ar_rhi`、`ar_render`、`ar_scene`、`ar_assets`、`ar_runtime` 既有业务实现（保留全部既有 122 项 CTest 零退化）。
- 不在本变更破坏既有 `core/Error.h` 与 `core/Diagnostics.h` 的 P0 摘要与错误枚举契约。

<!-- AR:CONTRACT capability=engine-r1-core-primitives -->
## Purpose

为 AR Engine 建立全引擎共用的 `ar_core` 基础原语（断言与线程守卫、位标志、单调时钟、64-bit 确定性哈希、128-bit UUID、`NameId`、显式 `CVarRegistry`、集中配置的 GLM 数学/几何/颜色、8 字节世代句柄与双槽表、帧级线性分配器与固定块池，以及双车道 DAG `JobSystem` 与主线程收件箱），为后续 RHI、Shader/PSO、RenderGraph 与 Scene/Assets 重构提供统一底座。

## ADDED Requirements

### Requirement: 基础工具、断言守卫、CVar 与统一数学几何颜色

`ar_core` SHALL 提供独立可包含的 `Assert.h`、`ThreadAffinity.h`、`BitFlags.h`、`Clock.h`、`Hash.h`、`Uuid.h`、`CVar.h`、`Math.h`、`Bounds.h` 与 `Color.h`；`ar_core` SHALL 通过 CMake `PUBLIC` 编译宏锁定 `GLM_FORCE_RADIANS` 与 `GLM_FORCE_DEPTH_ZERO_TO_ONE`，提供显式语义的 Reverse-Z 投影、深度重建、TRS 组合分解、几何包围体/射线/视锥求交及强类型线性/sRGB 颜色转换；`CVarRegistry` SHALL 显式归属且无全局静态单例。

#### Scenario: 基础工具、CVar 与数学几何颜色确定性验收
- **WHEN** `core-utils-and-math` 对 `BitFlags`、`Hash64`/`HashBuilder`、`Uuid`/`NameId`、`FrameTimer`、`CVarRegistry` 范围裁剪与版本号、`perspectiveReverseZ`/`linearizeReverseZDepth`/`composeTrs`/`decomposeTrs`、`Aabb`/`BoundingSphere`/`Ray`/`Frustum` 及 `LinearColor`/`SrgbColor` 分段编解码执行验证
- **THEN** 全部数值与边界满足项目数学/颜色契约，跨调用哈希与 UUID 解析确定性一致，非法输入与越界值被显式拒绝或受控裁剪

### Requirement: 8 字节世代句柄、双槽表与帧级/块级 CPU 内存原语

`ar_core` SHALL 提供 8 字节平凡可复制的 `Handle<Tag>`（`tag:8 | index:24 | generation:32`，零值无效、明确单所有者作用域）、`SlotPool<T, Tag>`、`DenseSlotMap<T, Tag>`（O(1) swap-and-pop 紧凑迭代且句柄稳定）、`FrameLinearArena`（支持对齐、页扩容、帧首 O(1) 重置及 `std::pmr::memory_resource` 适配）、`FixedBlockPool<T>` 与 `MemoryTag` 原子预算追踪。

#### Scenario: 句柄防 ABA、双槽表与帧内存分配器验收
- **WHEN** `core-handle-and-memory` 验证 8B 位布局、销毁后过期句柄拒绝与槽位世代复用、`DenseSlotMap` 删中间元素后剩余句柄仍精确命中、`FrameLinearArena` 多对齐与 `std::pmr::vector` 跨帧重置、以及 `FixedBlockPool` 复用与 `MemoryTag` 计数归零
- **THEN** 所有句柄 ABA 检查、紧凑遍历与内存对齐/重置/释放后计数均严格通过且无内存泄漏

### Requirement: 双车道 DAG `JobSystem`、失败传播与 `MainThreadInbox`

`ar_core` SHALL 升级 `JobSystem` 支持 `Frame` / `Background` 双车道物理隔离、`WorkStealingRange` 动态并行区间、Frame 车道 `Help-While-Waiting` 防嵌套等待死锁、值语义 `TaskOutcome<T>` 与 `TaskHandle<T>`、原子 `prerequisites` DAG 依赖与 `PropagateFailure` / `RunAlways` 策略（业务返回 `std::unexpected(Error)` 与异常均置 `JobStatus::Failed` 且保留原始错误，绝不静默吞异常），保留 `workerCount == 0` 同步确定性模式，并提供带 `requestGeneration` 过滤及无死锁关闭协议的有界 `MainThreadInbox<T>`（`close()` 唤醒阻塞生产者且任务终态独立保存于 `TaskHandle`）。

#### Scenario: 双车道隔离、嵌套等待防死锁、DAG 失败传播与满收件箱无死锁关闭验收
- **WHEN** `core-job-system-v2` 运行慢任务占满 Background 车道时提交 Frame 任务、在 worker 内部嵌套调用 `parallelFor` 与 `wait()`、构造“解码业务失败 → `PropagateFailure` 上传跳过 → `RunAlways` 清理执行”及抛异常转 `Error` 的 DAG 链路（含多线程与同步模式），并验证容量为 1 且已有未消费消息的 `MainThreadInbox` 在第 2 个任务完成时触发 `close()`
- **THEN** Frame 任务不被后台慢任务阻塞，嵌套等待零死锁，业务失败与异常均准确传播并保留原始原因且清理节点必然执行，过期代数消息被准确丢弃，`close()` 必然返回且全部请求均有终态
<!-- /AR:CONTRACT -->
