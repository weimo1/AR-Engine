# 01 — `ar_core` 模块重构：基础原语、数学几何、内存模型与多线程任务系统

版本：v1.1（模块设计草案，补充数学/几何/时钟/CVar/工作窃取与外部引擎对照） · 更新：2026-11-28 · 上位总纲：[全引擎架构重塑总方案](../archive/2026-12-05/路线规划/全引擎架构重塑总方案.md)

本文是全引擎架构重塑的第 1 份分模块详细设计，覆盖最底层 `ar_core`（[engine/core](../../engine/core/CMakeLists.txt)）的全面重构，包含**错误与断言、诊断与性能埋点、统一数学/几何/颜色、时钟与配置变量、统一世代句柄与槽表、务实 CPU 内存模型**，以及**双车道工作窃取 DAG 多线程任务系统（`JobSystem`）**。

---

## 1. 现状审计与横向参考取舍

### 1.1 基线 `4daa1ce` 现状痛点

| 现存模块/文件 | 实测现状与痛点 | 重构目标 |
| --- | --- | --- |
| [Error.h](../../engine/core/include/core/Error.h) | `ErrorCategory` 与 `ErrorStage` 写死了大量 P0 启动探针词汇（`LoaderUnavailable`、`ApiVariantUnsupported` 等），缺少通用引擎语义（`Cancelled`、`CapacityExceeded`、`AssetLoadFailed`、`DeviceLost` 等） | 收口为领域无关的现代引擎错误分类，通过过渡映射兼容存量测试 |
| [Diagnostics.h](../../engine/core/include/core/Diagnostics.h) | `enum class ResourceKind` 直接硬编码 `Presentation`、`DeviceResources` 等 RHI 概念，反向污染 `core` | 剥离 RHI 专属枚举，改为通用资源标签文本；保留文本+JSONL 双流、有界内存环、UTF-8 净化与配额保护 |
| 数学与几何原语 | 已确认 [ADR-0005 GLM](../adr/0005-数学库采用GLM.md) 与 [数学颜色规范](../standards/数学坐标与颜色规范.md)，但 `ar_core` **没有统一数学入口**；`Aabb`/`Frustum`/Reverse-Z 投影散落在 `render`/`scene` 各处，且存在 GLM 宏漂移风险 | 在 `ar_core` 建立唯一真源 `Math.h`、`Bounds.h`、`Color.h`，并通过 CMake `PUBLIC` 编译宏强制全局一致 |
| 断言与基础工具 | 缺少 `Assert.h`、`ThreadAffinity.h`、`BitFlags.h`、`Clock.h`、`Uuid.h`、`NameId.h`、`CVar.h` | 补齐精简、零样板、无全局单例的现代基础设施 |
| 句柄与槽表 | [Buffer.h](../../engine/rhi/include/rhi/Buffer.h) 与 [Image.h](../../engine/rhi/include/rhi/Image.h) 各自重复定义 16 字节带空洞结构体 `{uint32_t slot; uint64_t generation;}` | 统一为 8 字节强类型 `core::Handle<Tag>` + `core::SlotPool<T, Tag>` / `DenseSlotMap<T, Tag>` |
| 瞬态内存 | 每帧 `RenderGraph` 编译、可见性列表、绘制临时集合全部依赖 `std::vector` 反复堆分配 | 新增零碎片 `core::FrameLinearArena`（帧首 O(1) 重置）与 `core::FixedBlockPool<T>` |
| [JobSystem.cpp](../../engine/core/src/JobSystem.cpp) | ① 单全局锁队列；② 每任务堆分配 `shared_ptr<State>` + 独立 `mutex`/`cv`；③ `catch (...) {}` **静默吞异常**；④ worker 内部 `wait()` / 嵌套 `parallelFor` **存在死锁风险**；⑤ 无 `TaskOutcome<T>`、无 DAG 依赖、无帧内/后台优先级隔离 | 重构为**双车道（Frame / Background）+ 池化节点 + Help-While-Waiting 防死锁 + 缓存行隔离工作窃取队列 + 原子 DAG 依赖 + 值语义 `TaskOutcome<T>` + MPSC 主线程收件箱** |

### 1.2 横向参考对比（吸收什么 vs 坚决拒绝什么）

结合 Unity/Tuanjie（`Runtime/Core`、`Jobs/ujobs`、`Allocator`、`Threads`）、Flower（`engine/utils`）与 Chord（`source/utils`）的工程实践，确立明确的取舍边界：

| 机制领域 | 借鉴并吸收的精华 | 坚决拒绝的反模式与理由 |
| --- | --- | --- |
| **数学与颜色** | 吸收 Flower 集中 GLM 配置（`RADIANS` + `DEPTH_ZERO_TO_ONE`）与项目规范的 Reverse-Z / 线性色域分离 | 不照搬 Flower 默认 `#include` 全套 `gtx` 实验头、也不沿用其 Euler 存储风格；旋转权威存储坚持四元数 |
| **时钟与计时** | 吸收引擎级平滑 `smoothDt` / `smoothFps` 统计思想 | 拒绝 Flower 使用 `std::chrono::system_clock`（受系统校时跳变会产生负 `dt`），一律采用 `std::chrono::steady_clock` |
| **配置与调试变量（CVar）** | 吸收 Flower/Chord 用统一 `CVar` 驱动渲染开关、阴影偏移、调试视图与编辑器面板的便利性 | 拒绝静态全局变量隐式注册表（破坏测试隔离与多会话并发）；改为 `RuntimeSession` 显式持有的 `core::CVarRegistry` |
| **基础库与内存** | 吸收 Unity `MemLabel` 分类记账、池化节点复用与 `CacheLine` 对齐防伪共享 | 拒绝重造 `core::vector`/`core::string` 替代 STL、拒绝 `AllocPtr` 手动 `Delete`、拒绝全局劫持 `operator new` 或自写通用 TLSF 堆；用 C++23 STL + `std::pmr` + `FrameLinearArena` + `SlotPool` 获得 95%+ 收益 |
| **多线程与工作窃取** | 吸收 Unity `ujobs::handle_ring` 的核心思想：**缓存行隔离的 `head`/`tail`**、**Chase-Lev 形态（主人 LIFO / 小偷 FIFO）**、以及**槽位与 `parallelFor` 工作区间解耦（`WorkStealingRange`）** | 不引入 Fiber 协程，不在初期强上复杂无锁组合依赖；以“清晰正确的原子状态机 + Help-While-Waiting + 可演进 WorkStealingDeque”分步落地 |
| **模块纯粹性** | `core` 保持完全底层基础库属性 | 拒绝把 GLFW 封装、压缩库（`miniz`）、相机控制器、全局 `Engine` 单例或通用事件广播总线（`Delegate`）塞进 `core`；GPU `SpanAllocator` 归属 `rhi` 而非 `core` |

### 1.3 编译依赖红线

- **公开头唯一允许的第三方**：`GLM`（纯头文件数学库，依据 [ADR-0005](../adr/0005-数学库采用GLM.md)，仅由 `core/Math.h` 与 `core/Bounds.h` 引入，并通过 CMake `target_compile_definitions(ar_core PUBLIC ...)` 锁定宏配置）。
- **私有链接第三方**：`spdlog`、`fmt`、`nlohmann/json` 与可选 `Tracy`（受 `AR_ENABLE_TRACY` 控制）。
- **严禁依赖**：Vulkan、VMA、EnTT、GLFW、ImGui 或任何平台窗口/文件系统业务。

---

## 2. 目标目录与模块内部依赖

```text
engine/core/include/core/
├── BuildInfo.h          # 编译期构建身份（保留）
├── Error.h              # 通用值语义 Error 与 std::expected 辅助（重构）
├── Assert.h             # 内部不变量断言与契约宏（新增）
├── Diagnostics.h        # 结构化日志/JSONL/有界内存环/摘要（去 RHI 枚举耦合）
├── Profile.h            # Tracy CPU / 内存 / Plot 埋点宏（扩展）
├── BitFlags.h           # 强类型 enum class 位标志运算与查询（新增）
├── Math.h               # GLM 集中配置、对齐/标量辅助、Reverse-Z 投影、TRS 组合与分解（新增）
├── Bounds.h             # Aabb、BoundingSphere、Ray、Frustum 全引擎共享几何原语（新增）
├── Color.h              # LinearColor / SrgbColor 强类型封装与分段 sRGB 编解码（新增）
├── Clock.h              # MonotonicClock（steady_clock）与 FrameTimer（新增）
├── Hash.h               # 64-bit 确定性零分配哈希（WyHash）与 HashBuilder（新增）
├── Uuid.h               # 128-bit 稳定资产/对象标识与 NameId 字符串哈希标识（新增）
├── CVar.h               # 显式归属的 CVarRegistry 运行时配置与调试变量（新增）
├── Handle.h             # 64-bit 强类型世代句柄 core::Handle<Tag>（新增）
├── SlotPool.h           # SlotPool<T, Tag> 与 DenseSlotMap<T, Tag>（新增）
├── Memory.h             # kCacheLineSize、FrameLinearArena、FixedBlockPool<T>、MemoryTag（新增）
├── ThreadAffinity.h     # 主线程/所有者线程调试期归属守卫（新增）
└── JobSystem.h          # 双车道任务池、WorkStealingRange、TaskOutcome<T>、DAG、MainThreadInbox（重构）
```

```mermaid
flowchart TD
    JOB["JobSystem (双车道 / WorkStealing / DAG / Inbox)"] --> MEM["Memory (FixedBlockPool / Arena / CacheLine)"]
    JOB --> ERR["Error & Assert"]
    JOB --> THR["ThreadAffinity"]
    JOB --> PRO["Profile (Tracy)"]

    DIAG["Diagnostics (spdlog / JSONL / Ring)"] --> ERR
    DIAG --> BLD["BuildInfo"]

    CVAR["CVarRegistry"] --> HSH["Hash & NameId / Uuid"]
    CVAR --> ERR
    CVAR --> FLG["BitFlags"]

    POOL["SlotPool / DenseSlotMap"] --> HDL["Handle<Tag>"]
    POOL --> ASS["Assert"]

    BND["Bounds (Aabb/Sphere/Ray/Frustum)"] --> MTH["Math (GLM / Reverse-Z / TRS)"]
    CLR["Color (Linear/sRGB)"] --> MTH

    MEM --> ASS
    MEM --> PRO
    CLK["Clock (steady_clock / FrameTimer)"]
```

---

## 3. 错误、断言与诊断重构

### 3.1 `Error.h`：领域无关的值语义错误

保持 [错误规范](../standards/错误异常断言与日志规范.md) 的默认约定：可预期失败一律返回 `std::expected<T, core::Error>`，`ErrorOrigin{ domain, code }` 保留原始 `VkResult` / Win32 / `errno` 有符号整数。

| 维度 | 重构后核心枚举值 | 语义说明 |
| --- | --- | --- |
| `ErrorCategory` | `InvalidArguments`、`InvalidState`、`NotFound`、`Unsupported`、`CapacityExceeded`、`Cancelled`、`OutOfMemory`、`IoFailed`、`DecodeFailed`、`CompileFailed`、`DeviceLost`、`InitializationFailed`、`CleanupFailed`、`InternalError` | 调用方按枚举做控制流分支，严禁解析 `message` 文本；Phase 1 保留旧 P0 枚举值的过渡映射以零破坏兼容存量 CTest |
| `ErrorStage` | `Validation`、`Platform`、`Io`、`Asset`、`Scene`、`Shader`、`Rhi`、`RenderGraph`、`Execution`、`Job`、`Cleanup`、`Diagnostics` | 标明失败发生的工程阶段，不绑定特定模块名 |

### 3.2 `Assert.h`：内部不变量与外部输入的硬分界

| 宏 / 机制 | 生效构建 | 适用场景 | 行为 |
| --- | --- | --- | --- |
| `AR_ASSERT(cond, msg)` | Debug & Checked | 开发者内部不变量（越界槽索引、空指针契约、状态机非法迁移） | 向 `stderr` 输出文件/行号/条件并触发调试器断点（`__debugbreak()`），随后 `std::abort()` |
| `AR_VERIFY(cond, msg)` | 所有构建求值；Debug/Checked 断言 | 表达式本身含必要副作用，但结果必须成立 | Release 中仍保留表达式求值，不因关闭断言丢失副作用 |
| `AR_UNREACHABLE()` | 所有构建 | 穷举 `switch` 的不可达分支 | Debug 触发断言，Release 走 C++23 `std::unreachable()` |
| `std::expected<T, Error>` | 所有构建 | 外部资产损坏、磁盘失败、GPU 能力不足、队列满、用户非法参数 | 显式返回错误值，绝不触发 `AR_ASSERT` 杀进程 |

### 3.3 `Diagnostics.h` 与 `Profile.h` 清理

- **剥离 RHI 泄露**：`ResidualResource::kind` 由硬编码的 `enum class ResourceKind { Presentation, DeviceResources, ... }` 改为值语义 `std::string kind`（如 `"rhi.device"`、`"rhi.swapchain"`），`core` 不再知晓任何 RHI 对象名。
- **扩展 `Profile.h`**：在保持 `AR_ENABLE_TRACY=OFF` 零开销的前提下，补充 `AR_PROFILE_PLOT(name, value)`（上报 `FrameLinearArena` 峰值、任务队列深度与显存占用）及 `AR_PROFILE_ALLOC` / `AR_PROFILE_FREE`。

---

## 4. 统一数学、几何原语与颜色契约（落地 ADR-0005 & MATH-COLOR-001）

### 4.1 `Math.h`：唯一 GLM 入口与项目语义运算

通过 `engine/core/CMakeLists.txt` 强制向所有下游目标传播编译定义：
```cmake
target_compile_definitions(ar_core PUBLIC
    GLM_FORCE_RADIANS
    GLM_FORCE_DEPTH_ZERO_TO_ONE
)
# 注：GLM 默认右手系且以 #ifdef GLM_FORCE_LEFT_HANDED 判断，因此严禁定义 GLM_FORCE_LEFT_HANDED=0
```
杜绝任何编译单元因头文件包含顺序不同导致手性或深度范围不一致。`core/Math.h` 提供：
- **标量与对齐工具**：`alignUp(val, align)`、`alignDown(val, align)`、`isPowerOfTwo(val)`、`saturate(x)`、`remap(...)`、`nearlyEqual(a, b, eps)`、`isFinite(vec/mat)`（外部资产/相机防 NaN 校验专用）。
- **显式项目语义矩阵构造**（彻底告别业务代码里到处“手写交换 near/far 技巧”）：
  - `perspectiveReverseZ(float fovYRad, float aspect, float nearMeters, float farMeters)`：右手系、ZO 0–1 深度、近处 1.0 / 远处 0.0，输入为真实物理距离 `0 < near < far`。
  - `orthoReverseZ(float left, float right, float bottom, float top, float nearMeters, float farMeters)`：供方向光阴影 / CSM 专用。
  - `linearizeReverseZDepth(float deviceDepth, float nearMeters, float farMeters)`：落实公式 `near * far / (deviceDepth * (far - near) + near)`。
  - `composeTrs(vec3 translation, quat rotation, vec3 scale)`（严格 `T * R * S`）与 `decomposeTrs(mat4, ...)`（给编辑器 ImGuizmo 与资产导入共用）。
- **注意**：`core/Math.h` 仅管 CPU 数学；跨 CPU/GPU 传输布局仍由 `shaders/shared/` GPU DTO + 构建期 `SPIRV-Reflect` 校验，不因名字与 GLSL 相似就跳过布局核验。

### 4.2 `Bounds.h`：全引擎共享几何体

统一 `assets`（网格离线包围盒）、`scene`（节点世界包围盒）、`render`（视锥剔除与阴影聚焦）与 `editor`（视口射线拾取与相机聚焦）的几何表达：

| 类型 | 关键字段与操作 | 主要消费者 |
| --- | --- | --- |
| `Aabb` | `vec3 min{ +inf }`, `vec3 max{ -inf }`；`valid()`、`expand(point/aabb)`、`center()`、`extents()`、`transform(mat4)`（Arvo 快速 3 轴投影法，避免 8 角点全乘）、`surfaceArea()` | `assets`、`scene`、`render`（剔除/阴影）、`editor` |
| `BoundingSphere` | `vec3 center`, `float radius`；`fromAabb(aabb)`、`transform(mat4)` | `render`（GPU 剔除实例球）、`editor`（相机聚焦） |
| `Ray` | `vec3 origin`, `vec3 direction`（单位化）；`at(t)`、`intersect(Aabb)`（slab 法）、`intersect(BoundingSphere)`、`intersectTriangle(...)` | `editor`（E3 视口拾取与 Gizmo 拖拽） |
| `Frustum` | 6 个归一化平面 `vec4 planes[6]`（法线朝内）；`fromViewProjectionReverseZ(mat4 vp)`（Gribb-Hartmann 提取）、`intersects(Aabb)`、`intersects(BoundingSphere)` | `render`（CPU 视锥剔除与 GPU 剔除对照参考） |

### 4.3 `Color.h`：线性与非线性强类型防误用

落实 [数学与颜色规范](../standards/数学坐标与颜色规范.md#5-颜色与输出)，用强类型消除“把 UI sRGB 颜色直接塞进线性 HDR 光照”这类高发图形 Bug：

- `LinearColor{ float r, g, b, a }`（线性 sRGB/Rec.709 空间，用于材质因子、灯光强度与 HDR 计算）。
- `SrgbColor{ float r, g, b, a }` / `Rgba8{ uint8_t r, g, b, a }`（显示/拾色器编码空间）。
- 显式转换函数 `srgbToLinear(SrgbColor)` / `linearToSrgb(LinearColor)`（精确实现带 `0.0031308` 分段的 sRGB 传递函数，拒绝隐式类型转换）。

---

## 5. 基础工具：时钟、位标志、标识与显式配置变量

### 5.1 `Clock.h`：单调时钟与帧计时器

- `MonotonicClock` 基于 `std::chrono::steady_clock`（绝对单调不倒退，规避系统校时跳变），提供 `nowSeconds()` / `nowNanoseconds()`。
- `FrameTimer` 每帧调用 `tick()`，产出：`rawDt`、`clampedDt`（防断点调试归来产生 10 秒巨型跳帧，默认上限 `0.1s`）、指数平滑 `smoothDt`、按秒刷新的 `smoothFps` 与累计单调 `frameIndex`。

### 5.2 `BitFlags.h`：类型安全位标志

提供 `AR_ENABLE_BITMASK_OPERATORS(EnumType)` 与辅助函数 `hasAny(flags, mask)` / `hasAll(flags, mask)`，服务 `rhi::ImageUsage`、`rhi::BufferUsage`、`scene::DirtyFlags` 与 `core::CVarFlags`，零运行时开销。

### 5.3 `Hash.h`、`Uuid.h` 与 `NameId.h`

- **`Hash64` & `HashBuilder`**：确定性 64-bit WyHash 原语，跨运行稳定、零堆分配；要求调用方按字段显式 `append`，杜绝结构体 padding 随机字节导致 PSO 缓存击穿。
- `Uuid` 可用于新资产的稳定标识。现有场景节点保留序列化格式里的稳定 ID；加载时由所属 World 建立 ID 到运行期槽位的映射。
- **`NameId`**：64-bit 编译期/运行期字符串哈希标识（`constexpr NameId::fromLiteral("GBufferPass")`），Debug 构建下可关联调试名表反向打印可读字符串；用于 Pass 名、Shader 入口、CVar 键查找，避免热路径 `std::string` 分配与比对。

### 5.4 `CVar.h`：无全局单例的显式运行时配置表

借鉴 Flower/Chord 用 CVar 统一驱动渲染调试参数的工程效率，但修正其“依赖全局静态初始化顺序、破坏单元测试隔离”的缺陷：

- `core::CVarRegistry` 由 `RuntimeSession` 显式持有（或测试独立构造），支持 `bool`、`int32_t`、`float`、`std::string` 四类值，带默认值、最小/最大范围裁剪、描述文本与标志（`ReadOnly` / `RequiresReload` / `EditorVisible`）。
- 每次修改递增单调 `revision` 版本号；`render` / `editor` 可低成本感知参数变化或自动枚举 `EditorVisible` 变量生成调试控制台面板。

---

## 6. 统一世代句柄、槽表与务实 CPU 内存模型

### 6.1 `core::Handle<Tag>`（64-bit 强类型世代句柄）

替代此前 `rhi::BufferHandle` / `rhi::ImageHandle` 各自手写的 16 字节带空洞结构体，全引擎统一使用单寄存器 64-bit 位打包句柄：

```text
 63        56 55                     32 31                             0
+------------+-------------------------+--------------------------------+
|  tag (8b)  |       index (24b)       |        generation (32b)        |
+------------+-------------------------+--------------------------------+
```

- `tag` 标识类型，`index` 的零值保留，`generation` 标识同池槽位的当前生命周期。代数耗尽时停用该槽，避免早期句柄重新命中。
- `static_assert(sizeof(Handle<Tag>) == 8 && std::is_trivially_copyable_v<Handle<Tag>>)`，内置 `std::hash<Handle<Tag>>` 特化。

### 6.2 `core::SlotPool<T, Tag>` 与 `core::DenseSlotMap<T, Tag>`

| 容器 | 内部布局 | 适用场景 | 性能特征 |
| --- | --- | --- | --- |
| **`SlotPool<T, Tag>`** | `slots[]` 原地存储 + `generations[]` + 单链表 `freeHead` | `rhi::ResourceStore`（Buffer/Image/Pipeline/Bindless 槽位）、`assets::AssetCache` | 单次索引无二次跳转，O(1) 增删查，适合句柄查表 |
| **`DenseSlotMap<T, Tag>`** | `sparse[index] -> denseIdx` + 紧密数组 `denseValues[]` + `denseToSparse[]`（销毁 swap-and-pop） | `render::RenderWorld` 实例表、活跃光源表 | 兼顾句柄 O(1) 稳定与 `span<T>` 连续缓存线性遍历 |

`tryGet` 在所属 Store 内核验类型、索引、存活与代数。不同 World/Device 的同类型句柄可能位值相同。跨 owner 的队列项或延迟命令必须同时携带 owner 身份或会话代数，在解析前校验；库内热路径可在已校验的 owner 上批量解析。测试用两个池生成相同位值，确认跨池请求被拒绝；存盘、重开与撤销按稳定 ID 重新解析。

### 6.3 务实的 CPU 内存模型（`Memory.h`）

遵循总纲原则：**只自建高 ROI 热路径分配器，绝不重写通用堆分配器**。

1. **`kCacheLineSize = 64`**：提供 `alignas(core::kCacheLineSize)` 常量，隔离多线程原子热点（如工作窃取队列头尾指针），防止伪共享（False Sharing）。
2. **`core::FrameLinearArena`（帧级线性分配器）**：
   - 分页块链（默认每页 `256 KiB`，超大单次请求分配独立大页并在 `reset()` 释放）。
   - `allocate(bytes, align)`、`make<T>(args...)`（要求 `std::is_trivially_destructible_v<T>`）、`allocateSpan<T>(count)` 均为 O(1) 游标前移。
   - 帧首 `reset()` 仅重置游标并递增 `epoch`，保留常驻页不归还 OS，稳态下 `RenderGraph` 编译与每帧绘制列表实现 **0 次堆分配**。
   - 提供 `ArenaMemoryResource : std::pmr::memory_resource`，无缝接入 `std::pmr::vector<T>`。
   - Debug 模式在 `reset()` 前填充 `0xCD` 毒药字节，配合 `epoch` 校验迅速定位跨帧悬空引用。
3. **`core::FixedBlockPool<T>`（固定块对象池）**：
   - 按 slab（如 64 个/块）批量申请 + 侵入式空闲链，专供 `JobNode`、`AssetRequest` 控制块等高频固定尺寸对象，彻底消除提交任务时的堆分配与碎片。
4. **`MemoryTag` 轻量预算追踪**：
   - 定义 `MemoryTag`（`CoreArena`、`JobPool`、`SceneEcs`、`AssetCpu`、`RenderWorld`、`RhiTransient`、`RhiPersistent`），仅由引擎显式分配器与 VMA 统计回调向原子计数器上报当前/峰值字节，接入 `AR_PROFILE_PLOT` 与编辑器面板。

---

## 7. 多线程与新一代 `JobSystem` 深度设计

对照 [并发与 GPU 同步规范](../standards/并发线程与GPU同步规范.md)（`THREAD-01` / `TASK-01` / `TASK-02` / `SYNC-01`），对多线程调度进行彻底重塑。

### 7.1 线程角色与双车道隔离

```mermaid
flowchart LR
    subgraph Main["主线程 (Main Thread)"]
        M1["OS 事件泵 & InputSnapshot"]
        M2["权威 Scene 写入 & DirtySet"]
        M3["MainThreadInbox.drain() 帧边界发布"]
        M4["RenderGraph 编译 & GPU 提交"]
    end

    subgraph FrameLane["Frame 车道 (高优先级 / 短耗时 / Work-Stealing)"]
        F1["Worker F0..Fn（每线程独立 Chase-Lev 队列）"]
        F2["parallelFor(WorkStealingRange): 视锥剔除 / 变换 / 排序"]
    end

    subgraph BgLane["Background 车道 (低优先级 / 长耗时)"]
        B1["Worker B0..Bm"]
        B2["文件 IO / glTF / HDR 解码 / IBL 烘焙 / Shader 校验"]
    end

    Main -- "帧内并行 / Help-While-Waiting" --> FrameLane
    Main -- "异步 DAG (带 CancelToken)" --> BgLane
    BgLane -- "TaskOutcome<T> + RequestGeneration" --> M3
```

| 车道 / 线程 | 默认线程数（可配置） | 任务画像 | 禁止行为 |
| --- | --- | --- | --- |
| **Main Thread** | 1 | 窗口事件、ImGui、权威 `scene` 修改、帧边界句柄切换、RHI 录制提交 | 禁止同步大文件解析、阻塞解码或无界等待后台 I/O |
| **Frame Lane** | `clamp(cores - 2, 1, 8)`（支持 `0` 同步模式） | 帧内短耗时 CPU 并行（裁剪、批处理排序、AABB/变换更新、未来多线程录制） | 禁止执行阻塞磁盘 I/O 或秒级计算，防止拖垮帧率 |
| **Background Lane** | `clamp(cores / 2, 1, 4)`（支持 `0` 同步模式） | 跨多帧长耗时异步工作（资产解码、切线空间、IBL 烘焙、离线校验） | 禁止直接写入 `scene` 权威数据或调用非线程安全 RHI 提交接口 |

> **双车道隔离收益**：编辑器一次性拖入多份大型 glTF 或 4K HDR 贴图时，Background 车道满载不会饿死 Frame 车道的视锥剔除与渲染准备，保证主视口帧率平稳。

### 7.2 底层调度核心：池化 `JobNode`、工作窃取队列与防死锁

针对旧版 [JobSystem.cpp](../../engine/core/src/JobSystem.cpp) 的四大隐患（每任务 `shared_ptr + mutex + cv`、单全局锁、`catch (...) {}` 静默吞异常、嵌套 `wait()` 死锁），新版采用四项核心机制：

1. **池化 `JobNode` + C++23 原语**：
   - `JobNode` 由 `FixedBlockPool<JobNode>` 分配 + 侵入式原子 `refCount`，告别每次 `submit()` 堆分配 `std::shared_ptr`。
   - 节点状态收口为单个 `std::atomic<uint32_t> state`，阻塞退避直接使用 C++20/23 `std::atomic::wait / notify_all`（Windows 底层 `WaitOnAddress`），消除每任务一把 `mutex`/`cv`。
   - 任务体使用 C++23 `std::move_only_function<void(const CancelToken&)>`，支持直接按值移动 `std::unique_ptr` 等大资产对象，摆脱 `std::function` 必须可复制的桎梏。
2. **缓存行隔离工作窃取队列 + `WorkStealingRange`（借鉴 Unity `ujobs` 精髓）**：
   - Frame 车道支持每 Worker 一条环形工作窃取双端队列 `WorkStealingDeque<JobNode*>`：`top`（小偷端 CAS 推进）与 `bottom`（主人端 LIFO 推拉）分别 `alignas(kCacheLineSize)` 独占缓存行，彻底消除伪共享；主人优先执行自己刚派生出的热数据子任务（LIFO），空闲小偷从队尾偷走最老的大块任务（FIFO）。
   - **槽位与工作区间解耦**：`parallelFor(count, grainSize, fn)` 不把 10,000 个元素拆成数百个独立 `JobNode` 塞爆队列，而是只创建 **1 个共享原子区间 `WorkStealingRange`**（维护原子游标 `nextIndex` 与 `endIndex`）配至多 `workerCount` 个参与槽；各 Worker 不断以 `fetch_add(grainSize)` 动态认领下一个批次，天然实现负载均衡且大幅降低调度开销！
3. **嵌套等待**：等待 Frame 任务时允许协助运行就绪 Frame 工作；依赖必须无环，任务不能等待自身或依赖自身完成的后继。帮助执行只缓解线程池饥饿。
   - **红线隔离**：主线程等待 Frame 任务时**绝不协助执行 Background 车道慢任务**。
4. **异常安全收敛（彻底禁止吞异常）**：
   - Worker 执行体捕获 `std::exception` 与 `...`，一律转换为 `Error{ ErrorCategory::InternalError, ErrorStage::Job, ex.what() }` 写入 `TaskOutcome<T>` 并将状态置为 `Failed`，绝不静默标成功。

### 7.3 值语义结果（`TaskOutcome<T>`）与原子 DAG 依赖图

```cpp
namespace ar::core {

enum class JobLane : std::uint8_t { Frame, Background };

enum class JobStatus : std::uint8_t {
    Pending,
    Running,
    Succeeded,   // result 有值
    Cancelled,   // 接受取消或前置取消，携带取消原因
    Failed,      // 业务返回 unexpected、异常或前置失败，保留原因
};

enum class DependencyFailurePolicy : std::uint8_t {
    PropagateFailure, // 默认：任一前置 Failed/Cancelled 时直接跳过并级联传播
    RunAlways,        // 无论前置成败均执行（用于汇合清理节点）
};

template <typename T>
struct TaskOutcome {
    JobStatus status = JobStatus::Pending;
    std::expected<T, Error> result = std::unexpected(
        Error{ErrorCategory::InvalidState, ErrorStage::Job, "task not completed", std::nullopt});
};

struct JobSubmitDesc {
    JobLane lane = JobLane::Background;
    CancelToken cancel{};
    std::span<const JobToken> prerequisites{}; // 类型擦除的前置依赖令牌
    DependencyFailurePolicy failurePolicy = DependencyFailurePolicy::PropagateFailure;
    const char* debugName = nullptr;           // 静态字符串，透传 Tracy scope
};

template <typename T>
class TaskHandle {
public:
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool done() const noexcept;
    [[nodiscard]] JobStatus status() const noexcept;
    [[nodiscard]] JobToken token() const noexcept;

    [[nodiscard]] std::expected<TaskOutcome<T>, Error> tryTake() noexcept;
    [[nodiscard]] TaskOutcome<T> waitAndTake(JobSystem& jobs);
};

} // namespace ar::core
```

`PropagateFailure` 同时识别业务 `unexpected` 和异常。所有前置进入终态后，任一失败使后继返回 `Failed` 并保留根因；仅有取消时返回 `Cancelled`。`RunAlways` 清理节点在全部前置终止后执行一次。验收用损坏纹理令解码返回业务错误，断言上传调用为零、清理一次、调用方能取得解码错误。05 的请求接口只依赖这些结果语义与取消协议；工作窃取实现可单独验证。

#### DAG 调度与取消级联短路时序

```mermaid
sequenceDiagram
    participant Caller as 调用方 (如 AssetCoordinator)
    participant JS as JobSystem (Bg Lane)
    participant J1 as Job A (磁盘解码)
    participant J2 as Job B (切线生成)
    participant J3 as Job C (入主线程收件箱)

    Caller->>JS: submit(A) -> handleA (unfinishedDeps = 0)
    Caller->>JS: submit(B, prereq=[A]) -> handleB (unfinishedDeps = 1, 挂接 A.dependents)
    Caller->>JS: submit(C, prereq=[B]) -> handleC (unfinishedDeps = 1, 挂接 B.dependents)
    Note over JS: 挂接临界区原子核验 A 是否已完成，杜绝漏唤醒竞态

    JS->>J1: 执行 A
    alt A 返回有效解码结果
        J1-->>JS: A 标记 Succeeded，原子减 B.unfinishedDeps -> 0
        JS->>J2: 自动入队执行 B
        J2-->>JS: B 完成 -> 自动触发 C
        JS->>J3: C 携 RequestGeneration 写入 MainThreadInbox
    else CancelSource::cancel() 或 A 失败
        J1-->>JS: A 标记 Cancelled/Failed
        JS-->>J2: PropagateFailure 短路跳过 B，直接置 Cancelled/Failed
        JS-->>J3: 级联短路跳过 C，所有下游 handle 立即收敛不挂起
    end
```

### 7.4 `MainThreadInbox<T>` 与 `ThreadAffinity`

- **`MainThreadInbox<T>`（无死锁关闭与独立终态协议）**：
  - 有界 MPSC 队列，每条消息携带 `uint64_t requestGeneration`（或由调用方附加订阅者身份）。主线程每帧首调用 `drain(maxItemsPerFrame, handler)` 按预算消费。
  - **严格避免关闭死锁**：`tryPush()` 默认非阻塞（满队列立即返回 `InboxPushStatus::Full`，已关闭返回 `InboxPushStatus::Closed`）；若未来提供阻塞写入重载，`inbox.close()` **必须先于 `jobSystem.shutdown()` 调用并 `notify_all()` 立即唤醒所有阻塞中的生产者**。
  - **任务终态独立于通知队列**：`TaskHandle<T>` / `JobNode` 独立保存最终 `TaskOutcome<T>`；即使 `MainThreadInbox` 因满或已关闭拒绝投递通知，任务仍完整进入终态且可由主线程按句柄表安全收尾，绝不因投递失败导致上游请求永久挂起。
- **`ThreadAffinity.h`**：提供 `core::setMainThread()`、`AR_ASSERT_MAIN_THREAD()` 以及零体积（Release `[[no_unique_address]]`）的 `core::ThreadOwnerGuard`，在 Debug 构建下立刻抓出跨线程非法读写 `SlotPool`、`FrameLinearArena` 或 `scene` 的违规调用。

### 7.5 核心对象线程访问契约表（响应 `CONCURRENCY-01`）

| 对象/数据 | 修改责任方 | 允许读取方 | 提交/发布时点 | 同步或隔离机制 | 失效条件 |
| --- | --- | --- | --- | --- | --- |
| `DiagnosticSession` | 主线程创建/`finish`；任意线程 `emit` | 任意线程 `enabled`/`recentEntries` | 每次 `emit` 同步落盘并入环 | 内部 `std::mutex` 串行化；`finish` 前必须汇合全 worker | `finish()` 后 `emit` 返回 `InvalidState` |
| `CVarRegistry` | 仅主线程写（或帧边界批量应用） | 帧边界快照 / 主线程读 | 修改即递增 `revision` | 主线程归属 + `AR_ASSERT_MAIN_THREAD` | 会话销毁后失效 |
| `FrameLinearArena` | 单一归属线程 | 同归属线程 | 帧首 `reset()` | 线程独占 + `ThreadOwnerGuard` + `epoch` 校验 | 下帧 `reset()` 后旧指针全部失效 |
| `SlotPool` / `DenseSlotMap` | 外层模块所有者（默认主线程） | 外层协议允许范围 | 外层受控写入点 | 非线程安全；依赖外层同步契约 | `destroy()` 后旧句柄因 `generation` 不匹配失效 |
| `JobSystem` | 任意线程 `submit`；主线程 `stopAccepting`/`shutdown` | 任意线程查询状态 | 提交即入队；前置归零自动入队 | 车道队列（Frame 工作窃取 / Bg 并发队列）+ 原子状态机 + Help-While-Waiting | `stopAccepting()` 拒新任务；`shutdown()` 取消未启动项并 `join` 全线程 |
| `MainThreadInbox<T>` | 任意后台 Worker `tryPush`；主线程 `close`/`drain` | 仅主线程 `drain` | 每帧边界 `drain()` | 有界 MPSC 锁队列；`close()` 置关闭态并唤醒阻塞生产者 | 关闭后 `tryPush` 立即返回 `Closed`；任务终态由 `TaskHandle` 独立保存 |

---

## 8. 确定性关闭协议与同步测试模式

1. **确定性关闭顺序（严禁满队列关闭死锁）**：
   `jobSystem.stopAccepting()` → `cancelSource.cancel()` → **`mainThreadInbox.close()`（立即置关闭态并唤醒任何等待空槽的生产者）** → `jobSystem.shutdown()`（取消未启动项、级联短路所有 DAG 后继、唤醒并 `join` 全部 Frame/Background 线程）→ `mainThreadInbox.clear()`（丢弃未消费条目，所有请求从独立终态收敛）→ `diagnosticSession->finish(...)`（诊断始终最后关闭）。
   - **必测关闭边界用例**：容量为 1 的收件箱已有 1 条未消费消息，第 2 个任务恰在完成投递时触发关闭——断言 `close()` 必然返回不死锁，且两条请求均拥有明确终态。
2. **同步确定性模式（`frameWorkers == 0 && backgroundWorkers == 0`）**：完整保留用于无抖动单元测试、确定性复现与单步调试，DAG 依赖在同步模式下同样严格按拓扑序求值。

---

## 9. Phase 1 切片实施顺序与验收清单

对应总纲 **Phase 1**，拆为 5 个可独立验证、全绿合并的小切片：

| 切片 | 内容 | 核心新增单元测试 |
| --- | --- | --- |
| **P1a：错误、断言与基础工具** | 重构 `Error.h`（保留兼容过渡）、去 `Diagnostics.h` 硬件枚举耦合、新增 `Assert.h` / `ThreadAffinity.h` / `BitFlags.h` / `Clock.h` / `Hash.h` / `Uuid.h` / `NameId.h` / `CVar.h` | `core-error-modern-categories`、`core-hash-and-uuid-determinism`、`core-cvar-registry-bounds`、`core-thread-affinity-guard` |
| **P1b：数学、几何与颜色** | 新增 `Math.h`（CMake 锁定 GLM 宏 + Reverse-Z + TRS）、`Bounds.h`（`Aabb`/`Sphere`/`Ray`/`Frustum`）、`Color.h`（`LinearColor`/`SrgbColor`） | `core-math-reverse-z-and-trs`、`core-bounds-frustum-and-ray`、`core-color-srgb-roundtrip` |
| **P1c：统一句柄与槽表** | 新增 `Handle.h`（8B 位布局/ABA/`std::hash`）、`SlotPool.h`（`SlotPool` + `DenseSlotMap`） | `core-handle-bitlayout-and-aba`、`core-slotpool-lifecycle`、`core-dense-slotmap-swap-pop` |
| **P1d：帧内存与块池** | 新增 `Memory.h`（`kCacheLineSize`、`FrameLinearArena`、`ArenaMemoryResource`、`FixedBlockPool`、`MemoryTag`） | `core-frame-arena-alignment-and-reset`、`core-frame-arena-pmr-vector`、`core-fixed-block-pool-reuse` |
| **P1e：新一代 `JobSystem`** | 双车道隔离、池化 `JobNode`、`WorkStealingDeque` + `WorkStealingRange`、Help-While-Waiting、`TaskOutcome<T>`、DAG 短路传播、异常转 `Error`、`MainThreadInbox<T>` | `core-job-dual-lane-isolation`、`core-job-work-stealing-range`、`core-job-nested-wait-no-deadlock`、`core-job-dag-prereq-and-cancel-cascade`、`core-job-exception-to-error`、`core-job-sync-mode-dag`、`core-main-thread-inbox-generation` |

---

## 10. 需确认的局部设计点

以下为本模块候选实现选择，涉及公共接口或持久格式的变化须单独确认。

1. **数学集中归属**：`ar_core` 通过 `core/Math.h`、`core/Bounds.h`、`core/Color.h` 统一承载 `GLM`（依据 ADR-0005，纯头文件零图形依赖），并通过 CMake `PUBLIC` 宏强制全引擎统一的弧度与 Reverse-Z 深度配置。
2. **CVar 归属方式**：采用 `RuntimeSession` 显式持有的 `core::CVarRegistry`，而非 Flower/Chord 式的全局静态注册表，保证多测试实例完全隔离。
3. **句柄位宽**：推荐 `tag:8 | index:24 | generation:32`（8 字节、单池 1,677 万对象、42.9 亿次世代复用）。
4. **双车道工作窃取策略**：Frame 车道引入缓存行隔离的 `WorkStealingDeque` + `WorkStealingRange` + Help-While-Waiting；Background 车道维持独立线程池处理长耗时 IO/解码/烘焙，两车道物理隔离互不饿死。
