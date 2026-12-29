# AR Engine

[![Engine CI](https://github.com/weimo1/AR-Engine/actions/workflows/engine-ci.yml/badge.svg?branch=main)](https://github.com/weimo1/AR-Engine/actions/workflows/engine-ci.yml)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)
![Vulkan](https://img.shields.io/badge/Vulkan-1.4%20%2F%201.3-AC162C?logo=vulkan&logoColor=white)
![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6?logo=windows&logoColor=white)

**English** | [简体中文](README.zh-CN.md)

**AR Engine** is a standalone real-time 3D rendering engine written in **C++23** and **Vulkan 1.4**, built as a graphics engineering research platform and undergraduate thesis project.

It focuses on clean modern rendering architecture—explicit resource lifetimes, a dynamic Render Graph, autonomous effect passes, dual Bindless backends (`VK_EXT_descriptor_heap` + Descriptor Indexing), and a lightweight scene editor for live inspection and verification.

> Gameplay frameworks, physics, networking, and scripting are intentionally out of scope.

---

## Highlights & Current Features

### Rendering & Bindless Backends
- **Dual Bindless Architecture**: **Vulkan 1.4 Descriptor Heap** (`VK_EXT_descriptor_heap`, enabled via `--descriptor-heap`) as the primary development path, with **Vulkan 1.3 Descriptor Indexing** (`DescriptorSet13`) retained for A/B pixel parity and regression verification.
- **GPU-Driven Geometry Pipeline**: Compute frustum culling + `MultiDrawIndirect`, Mega-Buffer mesh & material pools, and incremental per-slot `RenderWorld` instance mirroring with on-demand stream copying.
- **Dynamic Render Graph**: Declarative pass resource reads/writes, automatic subresource layout & barrier derivation, multi-reader WAR dependency tracking, transient resource pooling, and RAII execution receipts.
- **PBR Materials, Lighting & Transparency**:
  - Reverse-Z (`[near=1, far=0]`) deferred GBuffer with metallic-roughness PBR, normal mapping, emissive, and Alpha Mask + alpha-tested shadows.
  - Directional PCF shadow map, HDR image-based lighting (irradiance, prefiltered specular, BRDF LUT), skybox, and up to 64 dynamic local lights (point & spot).
  - Dual transparency paths: back-to-front sorted forward alpha blending and optional **Weighted Blended OIT**.
- **Screen-Space & Post-Processing**:
  - Spatial **GTAO** (Ground Truth Ambient Occlusion) + depth/normal-aware bilateral filter with IBL occlusion modulation and zero-pass graph culling when disabled.
  - **Bloom**, **FXAA**, **ACES / AgX / Reinhard / Neutral** tone mapping, exposure control, and isolated debug visualization modes.
- **Declarative Shader Pipeline**: GLSL → SPIR-V build-time compilation with transitive include tracking, `spirv-val` validation, `ar_shader_reflect` C++/GLSL PushConstant & ABI layout verification, and live shader hot-reload with rollback-on-failure.

### Editor, Configuration & Profiling
- **Docking Workbench**: ImGui + ImGuizmo scene hierarchy, inspector, transform gizmo, content browser, console, and pure-viewport (`F11`) mode.
- **Transactional Editing**: Unified command queue with continuous preview coalescing, Undo/Redo, non-blocking async glTF mesh prefetch, and dirty-state / exit-protection guards.
- **Layered INI + CVar Configuration**: Explicit `CVarRegistry` with `rendering.ini` + per-user `user.ini` overrides, source tracking, atomic save, and zero string lookups on the render hot path.
- **Diagnostics & Profiling**: Per-pass GPU timestamp profiling, CPU frame breakdown, optional Tracy integration (`AR_ENABLE_TRACY`), RenderDoc debug markers, and structured JSON run diagnostics.

---

## Architecture at a Glance

AR Engine enforces strict unidirectional module dependencies verified statically on every commit:

```text
core ◄── platform / assets / scene ◄── rhi ◄── render ◄── runtime ◄── editor
```

- **`engine/rhi`** exposes pure hardware abstractions (device, queues, buffers, images, pipelines, bindless backends, sync, retirement, and hardware queries) with zero dependency on `render` or `runtime`.
- **`engine/render`** is organized around **4 root entry headers** ([Renderer.h](engine/render/include/render/Renderer.h), [RenderPipeline.h](engine/render/include/render/RenderPipeline.h), [RenderWorld.h](engine/render/include/render/RenderWorld.h), [View.h](engine/render/include/render/View.h)), 5 domain header folders (`graph/`, `scene/`, `lighting/`, `frame/`, `presentation/`), and **autonomous effect passes** under `engine/render/src/passes/<category>/` with private headers adjacent to their `.cpp` implementations.
- **`shaders/`** groups product shaders by effect (`geometry/`, `lighting/`, `atmosphere/`, `transparency/`, `postprocess/`, `output/`) with per-effect shared C++/GLSL parameter structs in `shaders/shared/params/`.

### Repository Layout

| Path | Responsibility |
| --- | --- |
| `engine/core` | Math (GLM, Reverse-Z), handles, slot pools, arena memory, JobSystem, CVar, diagnostics |
| `engine/platform` | GLFW windowing and input abstraction |
| `engine/assets` | glTF 2.0 / HDR / image import, immutable asset versions, async request queue |
| `engine/scene` | Authoritative scene hierarchy, transforms, lights, JSON serialization (EnTT) |
| `engine/rhi` | 6-layer Vulkan 1.4/1.3 RHI (volk, VMA, Descriptor Heap & Set bindless, RetireQueue) |
| `engine/render` | `Renderer`, `RenderWorld`, `RenderGraph`, `RenderPipeline`, and autonomous effect passes |
| `engine/runtime` | Session composition, scene/asset/frame coordinators, window & presentation loop |
| `editor` | Standalone ImGui/ImGuizmo editor app, command service, layered config, sample scenes |
| `shaders` | Product GLSL shaders by effect, shared C++/GLSL ABI headers (`shared/params/`), and test shaders (`tests/`) |
| `tools/shader_reflect` | Build-time SPIR-V reflection & C++/GLSL struct offset/size ABI verifier |
| `tests` | 166 CPU & GPU Catch2/Python tests (95/95 standalone public header probes, Heap vs Set parity) |
| `docs`, `openspec` | Architecture docs, ADRs, roadmap, module designs, and OpenSpec contracts |

---

## Building & Running

### Prerequisites
- **OS**: Windows 10/11 x64
- **Compiler**: Visual Studio 2026 (MSVC with C++23 support)
- **Graphics**: Vulkan SDK 1.4+ (with `glslc` and `spirv-val`) and a Vulkan 1.3/1.4 capable GPU driver
- **Tools**: CMake 4.2+, vcpkg (`x64-windows-static-md`), Python 3.12+

### Configure & Build

```powershell
# Configure (using CMake presets + vcpkg)
cmake --preset win-vs2026-debug
cmake --preset win-vs2026-relwithdebinfo

# Build all targets (engine library, shaders, editor, tests)
cmake --build --preset win-vs2026-debug
cmake --build --preset win-vs2026-relwithdebinfo
```

### Run the Editor

```powershell
# Launch with default showroom scene (Descriptor Set 1.3 default)
.\build\RelWithDebInfo\editor\RelWithDebInfo\ar_engine.exe

# Launch with Vulkan 1.4 Descriptor Heap backend
.\build\RelWithDebInfo\editor\RelWithDebInfo\ar_engine.exe --descriptor-heap
```

### Run Tests & Quality Gates

```powershell
# Show the plan without configuring, building or running tests
python scripts/build_checks.py --dev --plan

# Incremental Debug. Infer local changes or choose an area explicitly
python scripts/build_checks.py --dev
python scripts/build_checks.py --dev editor
python scripts/build_checks.py --render
python scripts/build_checks.py --dev shaders

# All Debug tests, then the default pre-commit option (both configs, incremental)
python scripts/build_checks.py --fast
python scripts/build_checks.py

# Clean milestone verification, including compiler command auditing
python scripts/build_checks.py --full
# Alternatively, use a higher compiler budget
python scripts/build_checks.py --full --performance

# Test an unchanged, fully built configuration without rebuilding
python scripts/build_checks.py --resume RelWithDebInfo

# Build only the desktop app, or incrementally build both configurations without testing
python scripts/dev.py build
python scripts/build_checks.py --phase build

# Static C++ formatting & unidirectional module dependency checks
python scripts/check_cpp_quality.py --worktree
```

`--dev` also accepts `core`, `platform`, `assets`, `runtime`, `rhi` and `render`.
Automatic selection uses staged, unstaged and untracked paths. Shared headers, build
files, unknown paths or no local changes select the full Debug suite. Focused runs
check the inventory but skip the standalone public header probe and installation
tests. See the [profile guide](README.zh-CN.md#运行测试与质量检查).
Check `scope` in `build/logs/validation/results.json` before citing a clean run.
Debug-only and resumed runs have separate log subdirectories.

Both `build_checks.py` and `dev.py` default to balanced compilation. They sample
available physical memory before each build and run one MSBuild project at a time.

| Profile | Priority | Worker cap | Memory reserve | Estimated per worker |
| --- | --- | --- | --- | --- |
| Balanced (default) | Below normal | 4 or half the logical CPUs, whichever is lower | 1536 MiB | 896 MiB |
| `--performance` | Normal | 8 or the logical CPU count, whichever is lower | 512 MiB | 448 MiB |

Use performance mode when the desktop can tolerate higher memory pressure. Both
profiles fall back to one worker when memory is low or unknown. `--jobs N` can
lower the cap for MSVC and shader compilation. The budget is fixed for each
build invocation. Neither profile changes which configurations or tests run.

The gate samples memory again before CTest. The default test cap is two with GPU
tests and eight with `--no-gpu`. Use `--test-jobs 1` to run tests serially.
These estimates cannot prevent paging if memory is already low or demand rises
during a build. The full gate builds each configuration once and reuses it for tests.

Each step reports its position and elapsed time. Long commands show the latest
output every 10 seconds. If the console pauses, the runner keeps writing to
`build/logs/validation/<step>.log`. Check `active` in `results.json` for the
current step. Console messages may be dropped if the terminal falls behind.

After a test interruption, use `--resume Debug` or `--resume RelWithDebInfo`.
The runner checks build identity before and after testing, validates the
inventory and reruns the selected suite from the beginning. Include `--no-gpu`
for a CPU-only rerun. Changed inputs require a fresh build. Test-only reports
go to `build/logs/validation/resume-<configuration>/`. The full validation
report stays intact.

---

## Roadmap

Detailed milestones and research notes live in [docs/开发路线.md](docs/开发路线.md); active task tracking lives in [TASK.md](TASK.md).

- **Completed**: 6-layer Vulkan 1.4/1.3 RHI, GPU-Driven Deferred PBR, Alpha Mask & Local Lights, Sorted Transparency & Weighted OIT, Spatial GTAO + Bilateral Filter, Layered INI/CVar Config, and full-engine architecture & header boundary refactoring (`T123–T129`).
- **Up Next**:
  - **E1c**: Comprehensive GTAO quality/performance verification, Bloom/FXAA/Tone-Mapping polish, FeatureTest scene, and CPU/GPU/VRAM baseline benchmarks.
  - **E4b**: Stabilized 4-cascade CSM (per-cascade culling, texel snapping, cascade blending).
- **Long-Term Research**: HZB occlusion culling, Velocity & Camera Jitter, TAA / Temporal GTAO / Upscaling, SDSM & PCSS, Physical Sky Atmosphere, Volumetric Fog & Clouds, Terrain, SSR / SSGI, DDGI, Virtual Texture, Virtual Shadow Maps, and Meshlet / Virtual Geometry.

---

## Documentation & Workflow

- **Documentation Index**: [docs/README.md](docs/README.md)
- **Architecture Decision Records (ADRs)**: [docs/adr/](docs/adr/)
- **Module Designs**: [render](docs/modules/render/README.md) · [rhi](docs/modules/rhi/README.md) · [runtime](docs/modules/runtime/README.md)
- **Engineering & Pass Guidelines**: [Software Architecture & Design](docs/standards/软件架构与代码设计准则.md) · [Render Pass Design](docs/standards/渲染Pass设计规范.md)
- **AI Development Entry**: [AGENTS.md](AGENTS.md) · [SDD & Code Review Guide](docs/workflow/SDD与CodeReview接入指南.md) · [Archive](docs/archive/README.md)

Repository: [github.com/weimo1/AR-Engine](https://github.com/weimo1/AR-Engine)
