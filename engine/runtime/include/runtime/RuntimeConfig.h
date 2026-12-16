#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core/Diagnostics.h"
#include "platform/Window.h"
#include "render/presentation/OverlayTypes.h"
#include "render/presentation/PresentationSpec.h"
#include "render/scene/StaticSceneDraw.h"
#include "rhi/Query.h"
#include "rhi/Types.h"

namespace ar::runtime {

struct Win32Presentation {
    // Borrowed HWND. Keep the window alive through close, or until process exit if
    // close reports a retained Presentation.
    void* windowHandle = nullptr;
    std::vector<std::string> instanceExtensions;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    rhi::PresentMode presentMode = rhi::PresentMode::Fifo;
};

struct TriangleShaders {
    std::vector<std::uint32_t> vertex;
    std::vector<std::uint32_t> fragment;
};

struct StaticIndirectShaders {
    TriangleShaders graphics;
    std::vector<std::uint32_t> compute;
    std::uint32_t capacity = UINT32_MAX;
    render::StaticCullMode cullMode = render::StaticCullMode::GpuCompute;
    render::CpuFrustumCullFn cpuCull = nullptr;
    bool readIndirectCounts = false;
};

struct ShadowMapConfig {
    std::vector<std::uint32_t> directVertex;
    std::vector<std::uint32_t> indirectVertex;
    std::uint32_t resolution = 2048u;
    float normalBias = 0.02F;
    float depthBias = 0.0005F;
    float pcfRadiusTexels = 1.0F;
};

struct DeferredLighting {
    std::vector<std::uint32_t> vertex;
    std::vector<std::uint32_t> directFragment;
    std::vector<std::uint32_t> displayFragment;
    float exposureEV = 0.F;
    bool environmentLighting = false;
    std::optional<ShadowMapConfig> shadow;
    // Optional Reverse-Z skybox fragment shader (reuses vertex = fullscreen.vert).
    std::vector<std::uint32_t> skyboxFragment{};
};

struct GpuDrivenInput {
    std::vector<std::byte> planes;
    std::vector<std::byte> objects;
    std::vector<std::uint32_t> compute;
    std::vector<float> positions;
};

// Runtime startup configuration shared between device-less capability queries and graphics
// presentation. Query mode (inspect / require-product / development) is runtime policy.
struct QueryConfig {
    std::optional<GpuDrivenInput> gpuDriven;
    rhi::LoaderSource loader = rhi::SystemLoader{};
    std::uint32_t requestedApi = rhi::kApiVersion1_4;
    rhi::DeviceSelection device = rhi::FirstEnumerated{};
    // Optional device extensions the caller requires. A missing entry only clears the
    // required_capabilities_supported judgment; product eligibility is runtime's decision.
    std::vector<std::string> requiredDeviceExtensions;
    bool createGraphicsDevice = false;
    // Opt-in for a Vulkan 1.4 graphics device. Unsupported requests fail explicitly.
    bool enableDescriptorHeap = false;
    std::optional<Win32Presentation> presentation;
    std::optional<TriangleShaders> triangleShaders;
    bool enableScreenshot = false;
    bool enableSetBinding = false;
    bool enableSetBindingSample = false;
    bool verifyBindingRetirement = false;
    bool enableStaticScene = false;
    bool enableGBuffer = false;
    std::optional<DeferredLighting> deferredLighting;
    std::optional<render::PresentationSpec> presentationSpec;
    std::optional<StaticIndirectShaders> staticIndirect;
    std::optional<render::OverlayShaders> overlayShaders;
};

// P0 query policy. rhi only reports facts; the mode decides which facts are required.
enum class QueryMode {
    // Accepts API 1.3 or 1.4. A complete query succeeds even when the product target is not met.
    Inspect,
    // Requires a 1.4 query and a met product target; otherwise the start fails as unsupported.
    RequireProduct,
    // Requires an explicit API 1.3 query. Never downgrades an unspecified request.
    Development,
};

// Leaving window unset keeps the surface-free query and device paths.
struct RuntimeConfig {
    QueryMode mode = QueryMode::Inspect;
    core::DiagnosticConfig diagnostics;
    QueryConfig query;
    std::optional<platform::WindowConfig> window;
    std::optional<std::filesystem::path> staticAssetRoot;
    // Shader directory containing compiled .spv + .meta.json for the RenderGraph pipeline.
    std::filesystem::path shaderDirectory;
    rhi::PresentMode presentMode = rhi::PresentMode::Fifo;
    // Background worker count for async HDR decode & IBL baking. Defaults to 2 when environment
    // lighting is enabled; set to 0 for deterministic synchronous execution on the caller thread.
    std::optional<std::size_t> environmentWorkerCount;
};

} // namespace ar::runtime
