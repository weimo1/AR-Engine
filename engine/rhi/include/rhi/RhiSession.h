#pragma once

#include <array>

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <cstddef>
#include <string>
#include <variant>
#include <vector>

#include "core/Diagnostics.h"
#include "core/Error.h"
#include "rhi/Capabilities.h"
#include "rhi/EnvironmentUpload.h"
#include "rhi/FrameTimings.h"
#include "rhi/LoaderSource.h"
#include "rhi/Overlay.h"
#include "rhi/PresentationGraph.h"
#include "rhi/PresentationSpec.h"
#include "rhi/StaticSceneDraw.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct VerificationAccess;
}

struct TransferToken {
    std::uint64_t value = 0;
};

enum class BufferMemory { HostVisible, DeviceLocal };

struct LegacyBufferDesc {
    std::uint64_t bytes = 0;
    BufferMemory memory = BufferMemory::DeviceLocal;
};

struct LegacyBufferHandle {
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;
    bool operator==(const LegacyBufferHandle&) const = default;
};

// A single-mip, single-layer RGBA8 UNORM image for the legacy RhiSession path.
struct LegacyImageDesc {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct LegacyImageHandle {
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;
    bool operator==(const LegacyImageHandle&) const = default;
};

struct LegacyImageViewHandle {
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;
    bool operator==(const LegacyImageViewHandle&) const = default;
};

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

struct GBufferProbe {
    std::array<std::uint32_t, 2> pixel{};
    std::array<float, 4> baseColor{};
    std::array<float, 3> normal{};
    std::array<float, 2> material{};
    float depth = 0;
    std::array<float, 3> viewPosition{};
    std::optional<std::array<float, 3>> hdrColor;
    std::array<float, 3> emissive{0.F, 0.F, 0.F};
    float ambientOcclusion = 1.F;
};

struct FrameScreenshot {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    // Diagnostic GBuffer samples decoded by render from rawProbes.
    std::vector<GBufferProbe> gbuffer{};
    std::optional<RawProbeCapture> rawProbes;
    struct IndirectVisibility {
        std::uint32_t visible;
        std::vector<std::uint64_t> drawnIds;
    };
    std::optional<IndirectVisibility> indirect;
};

enum class PresentStatus { Presented, Retry };

struct Win32Presentation {
    // Borrowed HWND. Keep the window alive through close, or until process exit if
    // close reports a retained Presentation.
    void* windowHandle = nullptr;
    std::vector<std::string> instanceExtensions;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    PresentMode presentMode = PresentMode::Fifo;
};

// Everything open needs. Query mode (inspect / require-product / development) is runtime policy
// and deliberately absent here.
struct GpuDrivenInput {
    std::vector<std::byte> planes;
    std::vector<std::byte> objects;
    std::vector<std::uint32_t> compute;
    std::vector<float> positions;
};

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
    PlanPresentationGraph planPresentation = nullptr;
    std::optional<StaticIndirectShaders> staticIndirect;
    std::optional<OverlayShaders> overlayShaders;
};

struct GraphicsDeviceInfo {
    std::uint32_t graphicsQueueFamily = 0;
    bool validationEnabled = false;
    // Populated only after enabling the extension and resolving the required device commands.
    std::optional<DescriptorHeapLimits> descriptorHeap;
};

// Returned when open cannot produce a session. The report holds whatever was already established
// and is owned by the caller. A rollback that could not release everything lists the leftovers in
// residualResources, so the caller's summary can state them instead of implying a clean release.
struct QueryFailure {
    core::Error error;
    std::vector<core::Error> cleanupErrors;
    std::vector<core::ResidualResource> residualResources;
    CapabilityReport report;
};

// Owns the Vulkan loader, instance and optional graphics device. One live session per process;
// use it on its owner thread and keep diagnostics alive through close().
class RhiSession {
public:
    static std::expected<std::unique_ptr<RhiSession>, QueryFailure>
    open(const QueryConfig& config, core::DiagnosticSession& diagnostics);

    ~RhiSession();

    RhiSession(const RhiSession&) = delete;
    RhiSession& operator=(const RhiSession&) = delete;
    RhiSession(RhiSession&&) = delete;
    RhiSession& operator=(RhiSession&&) = delete;

    // Valid until close(); copy first if the report must outlive the session.
    [[nodiscard]] const CapabilityReport& report() const noexcept;
    [[nodiscard]] std::optional<GraphicsDeviceInfo> graphicsDeviceInfo() const noexcept;

    // Presented counts one accepted presentation, including VK_SUBOPTIMAL_KHR.
    // Retry requests another call with the latest framebuffer size and does not update screenshot.
    // A failed frame stops further submissions until the session is closed.
    [[nodiscard]] std::expected<PresentStatus, core::Error> presentFrame(
        std::uint32_t width,
        std::uint32_t height,
        FrameScreenshot* screenshot = nullptr,
        const OverlayDrawList* overlay = nullptr);

    [[nodiscard]] std::expected<void, core::Error> replaceStaticScene(
        std::span<const StaticMeshUpload> meshes,
        std::span<const StaticInstanceDraw> draws,
        bool verifyRollback = false,
        const StaticIndirectGeometry* indirect = nullptr);
    [[nodiscard]] std::expected<void, core::Error> setFrameView(const FrameView& view);
    [[nodiscard]] std::expected<void, core::Error>
    setDirectionalLighting(const DirectionalLightingState& state);
    [[nodiscard]] std::expected<void, core::Error> setExposureEV(float exposureEV);
    [[nodiscard]] std::expected<void, core::Error> setDebugView(DebugViewMode mode);
    [[nodiscard]] std::expected<void, core::Error> setSceneOutputMode(SceneOutputMode mode);
    [[nodiscard]] SceneOutputMode sceneOutputMode() const noexcept;
    [[nodiscard]] std::expected<ViewportSnapshot, core::Error>
    configureViewport(ViewportRequest request);
    [[nodiscard]] ViewportSnapshot viewportSnapshot() const noexcept;
    [[nodiscard]] std::expected<void, core::Error> uploadOverlayFont(const OverlayFontAtlas& atlas);
    [[nodiscard]] std::expected<OverlayTextureId, core::Error>
    registerOverlayTexture(const OverlayTextureDesc& desc);
    [[nodiscard]] std::expected<void, core::Error> unregisterOverlayTexture(OverlayTextureId id);
    [[nodiscard]] PresentMode activePresentMode() const noexcept;
    [[nodiscard]] CpuFrameTimings lastCpuTimings() const noexcept;
    [[nodiscard]] GpuFrameTimings latestGpuTimings() const noexcept;
    [[nodiscard]] std::vector<GpuFrameTimings> takeCompletedGpuTimings();
    [[nodiscard]] std::expected<std::vector<GpuFrameTimings>, core::Error>
    drainCompletedGpuTimings();
    [[nodiscard]] bool shadowMappingEnabled() const noexcept;
    [[nodiscard]] std::uint64_t staticSceneUploadCount() const noexcept;
    [[nodiscard]] bool staticIndirectEnabled() const noexcept;
    [[nodiscard]] std::expected<void, core::Error> replaceEnvironment(
        const EnvironmentUpload& upload,
        bool verifyRollback = false,
        std::optional<SkySettings> atomicSkySettings = std::nullopt);
    [[nodiscard]] std::expected<void, core::Error> setSkySettings(const SkySettings& settings);
    [[nodiscard]] SkySettings activeSkySettings() const noexcept;

    [[nodiscard]] std::expected<LegacyBufferHandle, core::Error>
    createBuffer(LegacyBufferDesc desc);
    // Byte offsets refer to the logical size. Only HostVisible buffers allow direct CPU access.
    [[nodiscard]] std::expected<void, core::Error>
    writeBuffer(LegacyBufferHandle handle, std::uint64_t offset, std::span<const std::byte> bytes);
    [[nodiscard]] std::expected<void, core::Error>
    readBuffer(LegacyBufferHandle handle, std::uint64_t offset, std::span<std::byte> bytes);
    [[nodiscard]] std::expected<void, core::Error> destroyBuffer(LegacyBufferHandle handle);

    [[nodiscard]] std::expected<LegacyImageHandle, core::Error> createImage(LegacyImageDesc desc);
    [[nodiscard]] std::expected<LegacyImageViewHandle, core::Error>
    createImageView(LegacyImageHandle image);
    [[nodiscard]] std::expected<void, core::Error> destroyImageView(LegacyImageViewHandle handle);
    [[nodiscard]] std::expected<void, core::Error> destroyImage(LegacyImageHandle handle);

    [[nodiscard]] std::expected<TransferToken, core::Error>
    uploadBuffer(LegacyBufferHandle handle, std::span<const std::byte> bytes);
    [[nodiscard]] std::expected<TransferToken, core::Error>
    uploadImage(LegacyImageHandle handle, std::span<const std::byte> bytes);
    [[nodiscard]] std::expected<void, core::Error>
    readbackBuffer(LegacyBufferHandle handle, std::span<std::byte> bytes);
    [[nodiscard]] std::expected<void, core::Error>
    readbackImage(LegacyImageHandle handle, std::span<std::byte> bytes);
    [[nodiscard]] std::expected<bool, core::Error> pollTransfer(TransferToken token);
    [[nodiscard]] std::expected<void, core::Error> waitTransfer(TransferToken token);

    // First call closes presentation, device, surface, messenger, instance, volk and loader.
    // Repeated calls return the cached result without touching the OS again.
    CloseResult close();

private:
    struct Impl;
    friend struct detail::VerificationAccess;

    explicit RhiSession(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
