#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/Diagnostics.h"
#include "core/Error.h"
#include "rhi/Capabilities.h"
#include "rhi/FrameOutput.h"
#include "rhi/LoaderSource.h"
#include "rhi/Overlay.h"
#include "rhi/PresentationSpec.h"
#include "rhi/StaticSceneDraw.h"

namespace ar::rhi {

struct TriangleShaders {
    std::vector<std::uint32_t> vertex;
    std::vector<std::uint32_t> fragment;
};

struct StaticIndirectShaders {
    TriangleShaders graphics;
    std::vector<std::uint32_t> compute;
    std::uint32_t capacity = UINT32_MAX;
    StaticCullMode cullMode = StaticCullMode::GpuCompute;
    CpuFrustumCullFn cpuCull = nullptr;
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
    LoaderSource loader = SystemLoader{};
    std::uint32_t requestedApi = kApiVersion1_4;
    DeviceSelection device = FirstEnumerated{};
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
    std::optional<PresentationSpec> presentationSpec;
    std::optional<StaticIndirectShaders> staticIndirect;
    std::optional<OverlayShaders> overlayShaders;
};

// Narrow device-less Vulkan capability query request (zero rendering or presentation switches).
struct CapabilityQuery {
    LoaderSource loader = SystemLoader{};
    std::uint32_t requestedApi = kApiVersion1_4;
    DeviceSelection device = FirstEnumerated{};
    // Optional device extensions the caller requires. A missing entry only clears the
    // required_capabilities_supported judgment; product eligibility is runtime's decision.
    std::vector<std::string> requiredDeviceExtensions;
};

// Returned when a query or session open fails. The report holds whatever was already established
// and is owned by the caller. A rollback that could not release everything lists the leftovers in
// residualResources, so the caller's summary can state them instead of implying a clean release.
struct QueryFailure {
    core::Error error;
    std::vector<core::Error> cleanupErrors;
    std::vector<core::ResidualResource> residualResources;
    CapabilityReport report;
};

// Device-less Vulkan capability query session owning only the loaded Vulkan loader and temporary
// VkInstance until close(). Never creates a logical VkDevice, swapchain, or presentation pipeline.
// Threading: owner thread only; keep diagnostics alive through close().
class CapabilityQuerySession {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<CapabilityQuerySession>, QueryFailure>
    open(const CapabilityQuery& query, core::DiagnosticSession& diagnostics);

    ~CapabilityQuerySession();

    CapabilityQuerySession(const CapabilityQuerySession&) = delete;
    CapabilityQuerySession& operator=(const CapabilityQuerySession&) = delete;
    CapabilityQuerySession(CapabilityQuerySession&&) = delete;
    CapabilityQuerySession& operator=(CapabilityQuerySession&&) = delete;

    // Valid until close(); copy first if the report must outlive the session.
    [[nodiscard]] const CapabilityReport& report() const noexcept;

    // First call destroys the temporary instance, finalizes volk and unloads the loader.
    // Repeated calls return the cached result without touching the OS again.
    CloseResult close();

private:
    struct Impl;
    explicit CapabilityQuerySession(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
