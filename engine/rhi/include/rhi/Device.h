#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "core/Diagnostics.h"
#include "core/Error.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/BufferPool.h"
#include "rhi/Capabilities.h"
#include "rhi/CommandContext.h"
#include "rhi/FrameData.h"
#include "rhi/GpuTimings.h"
#include "rhi/Handles.h"
#include "rhi/Image.h"
#include "rhi/ImagePool.h"
#include "rhi/LoaderSource.h"
#include "rhi/Pipeline.h"
#include "rhi/Queue.h"
#include "rhi/Readback.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"
#include "rhi/Swapchain.h"
#include "rhi/Types.h"
#include "rhi/Uploader.h"

namespace ar::rhi {

struct DeviceDesc {
    LoaderSource loader = SystemLoader{};
    DeviceSelection deviceSelection = FirstEnumerated{};
    std::uint32_t requestedApi = kApiVersion1_4;
    BindingBackendPreference bindingBackend = BindingBackendPreference::Auto;
    BindingPoolLimits bindingLimits{};
    std::uint32_t maxFramesInFlight = 2u;
    std::uint64_t stagingRingBytes = kDefaultStagingRingBytes;
    std::uint64_t asyncUploadStaticRingBytes = kDefaultAsyncUploadStaticRingBytes;
    // Honored in Debug builds (or when validation layer is explicitly requested).
    bool enableValidation = true;
    bool enableSwapchain = false;
    std::vector<std::string> requiredInstanceExtensions;
    std::vector<std::string> requiredDeviceExtensions;
    // Optional directory for persistent VkPipelineCache storage (empty disables disk persistence).
    std::filesystem::path pipelineCacheDirectory;
};

namespace detail {
struct RhiAccess;
}

struct DeviceCreateFailure {
    core::Error error;
    std::vector<core::Error> cleanupErrors;
    std::vector<core::ResidualResource> residualResources;
};

struct ShaderReloadResult {
    std::size_t rebuiltPipelineCount = 0u;
    std::uint64_t newContentHash64 = 0u;
};

// Thin composition root for the 6-layer Vulkan 1.3/1.4 hardware RHI.
// Owns device lifecycle, frame-boundary progression, deterministic shutdown, and sub-manager
// accessors only; contains zero rendering, scene, material, or UI concepts.
// Threading: created, advanced (beginFrame/endFrame), and closed on its owner thread.
class Device {
public:
    struct Impl;

    [[nodiscard]] static std::expected<std::unique_ptr<Device>, DeviceCreateFailure>
    create(const DeviceDesc& desc, core::DiagnosticSession& diagnostics);

    ~Device();

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&&) = delete;
    Device& operator=(Device&&) = delete;

    [[nodiscard]] const DeviceCaps& caps() const noexcept;
    [[nodiscard]] FormatFeatures formatFeatures(Format format) const noexcept;
    [[nodiscard]] std::expected<ImageFormatSupport, core::Error>
    queryImageFormatSupport(const ImageFormatQuery& query) const;
    [[nodiscard]] QueueScheduler& queues() noexcept;
    [[nodiscard]] const QueueScheduler& queues() const noexcept;
    [[nodiscard]] FrameClock& frameClock() noexcept;
    [[nodiscard]] const FrameClock& frameClock() const noexcept;
    [[nodiscard]] RetireQueue& retireQueue() noexcept;
    [[nodiscard]] const RetireQueue& retireQueue() const noexcept;
    [[nodiscard]] BufferStore& buffers() noexcept;
    [[nodiscard]] const BufferStore& buffers() const noexcept;
    [[nodiscard]] ImageStore& images() noexcept;
    [[nodiscard]] const ImageStore& images() const noexcept;
    [[nodiscard]] SamplerLibrary& samplers() noexcept;
    [[nodiscard]] const SamplerLibrary& samplers() const noexcept;
    [[nodiscard]] TransientBufferPool& transientBuffers() noexcept;
    [[nodiscard]] const TransientBufferPool& transientBuffers() const noexcept;
    [[nodiscard]] TransientImagePool& transientImages() noexcept;
    [[nodiscard]] const TransientImagePool& transientImages() const noexcept;
    [[nodiscard]] FrameStagingRing& staging() noexcept;
    [[nodiscard]] const FrameStagingRing& staging() const noexcept;
    [[nodiscard]] AsyncUploader& uploader() noexcept;
    [[nodiscard]] const AsyncUploader& uploader() const noexcept;
    [[nodiscard]] ReadbackChannel& readback() noexcept;
    [[nodiscard]] const ReadbackChannel& readback() const noexcept;
    [[nodiscard]] BindingSystem& binding() noexcept;
    [[nodiscard]] const BindingSystem& binding() const noexcept;
    [[nodiscard]] ShaderLibrary& shaders() noexcept;
    [[nodiscard]] const ShaderLibrary& shaders() const noexcept;
    [[nodiscard]] PipelineCache& pipelines() noexcept;
    [[nodiscard]] const PipelineCache& pipelines() const noexcept;

    [[nodiscard]] std::expected<std::unique_ptr<CommandContext>, core::Error>
    createCommandContext(QueueType queue = QueueType::Graphics);
    [[nodiscard]] std::expected<std::unique_ptr<Swapchain>, core::Error>
    createSwapchain(const SwapchainDesc& desc);

    // Dynamic per-pass GPU timestamps harvested non-blockingly at beginFrame() or on demand.
    [[nodiscard]] const GpuTimingFrame& lastGpuTimings() const noexcept;
    [[nodiscard]] const GpuTimingFrame& harvestGpuTimings();

    // Transactional development-time hot reload: validates candidate SPIR-V + reflection metadata
    // and builds candidate VkShaderModule + all dependent candidate VkPipelines BEFORE modifying
    // any live handle. On failure, destroys candidates and preserves existing handles unchanged; on
    // success, atomically swaps handles and retires old GPU objects via RetireQueue.
    [[nodiscard]] std::expected<ShaderReloadResult, core::Error> reloadShader(
        ShaderHandle target, std::span<const std::uint32_t> newSpirv, const ShaderMeta& newMeta);

    [[nodiscard]] std::expected<ShaderReloadResult, core::Error> reloadShaderFromFiles(
        ShaderHandle target,
        const std::filesystem::path& spvPath,
        const std::filesystem::path& metaPath = {});

    // Refreshes queue timeline progress, throttles in-flight frames via FrameClock (without
    // vkDeviceWaitIdle), and reclaims eligible RetireQueue entries in dependency reverse order.
    [[nodiscard]] std::expected<std::uint64_t, core::Error> beginFrame();

    // Records the completed graphics-queue submission SyncPoint for the current frame slot.
    void endFrame(SyncPoint graphicsSubmitPoint) noexcept;

    [[nodiscard]] bool isDeviceLost() const noexcept;
    [[nodiscard]] bool isClosed() const noexcept;
    [[nodiscard]] std::expected<void, core::Error> waitIdle();

    // Idempotent deterministic teardown. Repeated calls return the cached CloseResult.
    CloseResult close();

private:
    friend struct detail::RhiAccess;

    explicit Device(std::unique_ptr<Impl> impl) noexcept;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
