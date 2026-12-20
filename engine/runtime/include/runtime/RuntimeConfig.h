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

// High-level options for constructing a product interactive/offscreen window RuntimeConfig
// without wiring low-level QueryConfig flags manually at every application entry point.
struct ProductWindowRuntimeOptions {
    bool descriptorHeap = false;
    bool visible = true;
    std::string windowTitle = "AR Engine";
    int windowWidth = 1280;
    int windowHeight = 720;
    bool enableScreenshot = false;
    std::uint32_t shadowResolution = 2048u;
    float initialExposureEV = 0.F;
    rhi::PresentMode presentMode = rhi::PresentMode::Fifo;
    std::filesystem::path staticAssetRoot;
    std::filesystem::path shaderDirectory;
    std::filesystem::path diagnosticsOutputRoot;
    std::string diagnosticsRunId;
    std::optional<std::size_t> assetWorkerCount;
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
    // Background worker count for async scene/HDR decode & IBL baking. Defaults to 2 when enabled;
    // set to 0 for deterministic synchronous execution on the caller thread.
    std::optional<std::size_t> environmentWorkerCount;

    [[nodiscard]] static RuntimeConfig forCapabilityQuery(
        QueryMode queryMode = QueryMode::Inspect,
        std::optional<std::uint32_t> requestedApi = std::nullopt) {
        RuntimeConfig config{};
        config.mode = queryMode;
        if (requestedApi.has_value()) {
            // Preserve explicit caller-specified API version so RuntimeSession::start() rejects
            // mode/API conflicts explicitly rather than silently downgrading.
            config.query.requestedApi = *requestedApi;
        } else {
            config.query.requestedApi = (queryMode == QueryMode::Development)
                                            ? rhi::makeApiVersion(1, 3)
                                            : rhi::kApiVersion1_4;
        }
        config.query.createGraphicsDevice = false;
        return config;
    }

    [[nodiscard]] static RuntimeConfig forProductWindow(const ProductWindowRuntimeOptions& opts) {
        RuntimeConfig config{};
        config.mode = opts.descriptorHeap ? QueryMode::RequireProduct : QueryMode::Development;
        config.query.requestedApi =
            opts.descriptorHeap ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableDescriptorHeap = opts.descriptorHeap;
        config.query.enableSetBinding = !opts.descriptorHeap;
        config.query.enableGBuffer = true;
        config.query.enableScreenshot = opts.enableScreenshot;
        config.query.staticIndirect.emplace();
        config.query.staticIndirect->capacity = UINT32_MAX;
        config.query.deferredLighting.emplace();
        config.query.deferredLighting->exposureEV = opts.initialExposureEV;
        config.query.deferredLighting->environmentLighting = true;
        config.query.deferredLighting->shadow.emplace();
        config.query.deferredLighting->shadow->resolution = opts.shadowResolution;
        config.staticAssetRoot = opts.staticAssetRoot;
        config.shaderDirectory = opts.shaderDirectory;
        config.presentMode = opts.presentMode;
        config.environmentWorkerCount = opts.assetWorkerCount;
        config.window.emplace();
        config.window->width = opts.windowWidth;
        config.window->height = opts.windowHeight;
        config.window->title = opts.windowTitle;
        config.window->visible = opts.visible;
        config.diagnostics.outputRoot = opts.diagnosticsOutputRoot;
        config.diagnostics.runId = opts.diagnosticsRunId;
        return config;
    }
};

} // namespace ar::runtime
