# R1 技术设计：`ar_core` 基础原语、数学几何、内存模型与新一代 `JobSystem`

本设计直接承接 [01-core与内存并发.md](../../../docs/架构重塑/01-core与内存并发.md) 与 [00-引擎抽象与封装规范.md](../../../docs/架构重塑/00-引擎抽象与封装规范.md)，固定 Phase 1 三个实施切片（T61–T63）的接口落点、CMake 依赖与兼容边界。

## 1. 模块依赖与编译宏契约

- `engine/core/CMakeLists.txt` 新增 `find_package(glm CONFIG REQUIRED)`，并将 `glm::glm` 设为 `PUBLIC` 依赖，同时附加 `PUBLIC` 编译定义：
  - `GLM_FORCE_RADIANS`
  - `GLM_FORCE_DEPTH_ZERO_TO_ONE`
  - 不定义 `GLM_FORCE_LEFT_HANDED`（GLM 默认右手系，杜绝 `=0` 触发 `#ifdef` 反转手性的陷阱）。
- 公开头严禁引入 `spdlog`、`nlohmann/json`、Vulkan、EnTT、GLFW 或 ImGui。

## 2. 切片落地明细

### T61：基础工具、断言守卫与统一数学/几何/颜色
- 头文件：`Assert.h`、`ThreadAffinity.h`、`BitFlags.h`、`Clock.h`、`Hash.h`、`Uuid.h`、`CVar.h`、`Math.h`、`Bounds.h`、`Color.h`。
- 源文件：`Assert.cpp`、`ThreadAffinity.cpp`、`Uuid.cpp`、`CVar.cpp`、`Math.cpp`、`Bounds.cpp`。
- 验证：`core-utils-and-math` 与 `public-headers` 新增独立编译探针。

### T62：8 字节世代句柄、双槽表与 CPU 内存原语
- 头文件：`Handle.h`、`SlotPool.h`、`Memory.h`。
- 源文件：`Memory.cpp`。
- 细节：对不同 `SlotPool`/`DenseSlotMap` 实例在高 12 位混入进程内单调盐值提高跨池误用检出率，单槽局部 20 位世代耗尽时停用该槽防止回绕或跨池 ABA 冲突；`FrameLinearArena` 采用 256 KiB 默认页链，`reset()` 保留常驻页、释放超大独立页并在 Debug 填充 `0xCD`；`FixedBlockPool` 构造抛异常时自动归还空闲槽位。
- 验证：`core-handle-and-memory` 与公开头自包含探针。

### T63：新一代双车道 DAG `JobSystem` 与 `MainThreadInbox`
- 头文件：扩展 `JobSystem.h`（保留既有 `CancelSource`/`CancelToken`/`JobHandle`/`JobSystemConfig`/`submit`/`parallelFor`/`stopAccepting`/`shutdown` 完整兼容），新增 `JobLane`、`JobStatus`、`DependencyFailurePolicy`、`TaskOutcome<T>`、`JobToken`、`JobSubmitDesc`、`TaskHandle<T>`、`MainThreadInbox<T>`。
- 源文件：重构 `JobSystem.cpp`（双车道独立工作线程组、`WorkStealingRange` 动态批次认领、Frame 车道 Help-While-Waiting、原子依赖计数与短临界区挂接防漏唤醒、双车道对称关停、任务与 `parallelFor` 异常捕获转 `Error` 绝不静默丢弃且 RAII 守卫确保全部辅助任务汇合）。
- 验证：`core-job-system-v2` 叠加既有 `core-job-system-and-log-ring` 全绿。
