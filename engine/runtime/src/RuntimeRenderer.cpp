#include "RuntimeRenderer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <numbers>
#include <string_view>
#include <utility>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "LightGpu.h"
#include "core/Bounds.h"
#include "core/Math.h"
#include "core/Profile.h"
#include "render/EnvironmentResources.h"
#include "render/PresentationSpec.h"
#include "render/Renderer.h"
#include "render/SceneResources.h"
#include "rhi/Device.h"
#include "rhi/Swapchain.h"

#ifdef AR_ENABLE_TEST_HOOKS
#include <atomic>
#include "RenderTestHooks.h"
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ar::runtime::detail {
namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<bool> gFailNextPresentAfterAcquire{false};
#endif

core::Error makeError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

core::ResultKind resultKindFor(core::ErrorCategory category) noexcept {
    switch (category) {
    case core::ErrorCategory::InvalidArguments:
    case core::ErrorCategory::InvalidState:
        return core::ResultKind::InvalidArguments;
    case core::ErrorCategory::ApiVersionUnsupported:
    case core::ErrorCategory::ApiVariantUnsupported:
    case core::ErrorCategory::RequestedApiUnsupported:
        return core::ResultKind::Unsupported;
    case core::ErrorCategory::OutputFailed:
        return core::ResultKind::OutputFailed;
    default:
        return core::ResultKind::InitializationFailed;
    }
}

bool isSrgbFormat(rhi::Format format) noexcept {
    return format == rhi::Format::Rgba8Srgb || format == rhi::Format::Bgra8Srgb;
}

bool isBgraFormat(rhi::Format format) noexcept {
    return format == rhi::Format::Bgra8Unorm || format == rhi::Format::Bgra8Srgb;
}

render::DebugViewMode toRenderDebugView(rhi::DebugViewMode mode) noexcept {
    return static_cast<render::DebugViewMode>(static_cast<std::uint32_t>(mode));
}

std::filesystem::path resolveShaderDirectory(const std::filesystem::path& configured) {
    if (!configured.empty() && std::filesystem::is_directory(configured)) {
        return configured;
    }
#if defined(_WIN32)
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0u) {
            break;
        }
        if (len < buf.size() - 1u) {
            buf.resize(len);
            const std::filesystem::path exeDir = std::filesystem::path(buf).parent_path();
            if (std::filesystem::is_directory(exeDir / "shaders")) {
                return exeDir / "shaders";
            }
            // Also check Visual Studio multi-config build layout: <build>/<Config>/ar_engine.exe
            // where shaders may sit in <build>/shaders/<Config>.
            const std::filesystem::path configName = exeDir.filename();
            const std::filesystem::path buildRoot = exeDir.parent_path();
            if (!buildRoot.empty() &&
                std::filesystem::is_directory(buildRoot / "shaders" / configName)) {
                return buildRoot / "shaders" / configName;
            }
            if (!buildRoot.empty() &&
                std::filesystem::is_directory(buildRoot.parent_path() / "shaders" / configName)) {
                return buildRoot.parent_path() / "shaders" / configName;
            }
            break;
        }
        buf.resize(buf.size() * 2u);
    }
#endif
    if (std::filesystem::is_directory("shaders")) {
        return std::filesystem::path("shaders");
    }
    return configured;
}

rhi::CapabilityReport
buildCapabilityReport(const rhi::DeviceCaps& caps, const rhi::QueryConfig& query) {
    rhi::CapabilityReport report{};
    const std::uint32_t loaderApi = caps.loaderApiVersion;
    const std::uint32_t requestedApi =
        caps.requestedApiVersion != 0u ? caps.requestedApiVersion : query.requestedApi;
    const std::uint32_t effectiveApi = (std::min)({loaderApi, caps.apiVersion, requestedApi});
    report.loaderApi = loaderApi;
    report.deviceApi = caps.apiVersion;
    report.effectiveApi = effectiveApi;
    report.apiVariants.loader = static_cast<std::int32_t>(loaderApi >> 29u);
    report.apiVariants.requested = static_cast<std::int32_t>(requestedApi >> 29u);
    report.apiVariants.device = static_cast<std::int32_t>(caps.apiVersion >> 29u);
    report.instanceCreate.requested = requestedApi;
    report.instanceCreate.status = rhi::InstanceCreateStatus::Success;
    report.instanceExtensionQuery.status = rhi::QueryStatus::Success;
    report.deviceExtensionQuery.status = rhi::QueryStatus::Success;
    report.variantSupported = rhi::VariantSupport::True;
    report.deviceName = caps.deviceName;
    report.driverVersion = caps.driverVersion;
    const bool heapSupported =
        caps.descriptorHeap.has_value() || caps.physicalDeviceSupportsDescriptorHeap;
    report.descriptorHeap = heapSupported ? rhi::DescriptorHeapStatus::Supported
                                          : rhi::DescriptorHeapStatus::Unsupported;
    report.judgments.apiVersionSupported = (caps.apiVersion >= requestedApi);
    report.judgments.requiredCapabilitiesSupported = true;
    report.productTargetSupported =
        (loaderApi >= rhi::kApiVersion1_4 && caps.apiVersion >= rhi::kApiVersion1_4 &&
         heapSupported);
    if (const auto* explicitLoader = std::get_if<rhi::ExplicitLoaderPath>(&query.loader)) {
        const auto name = explicitLoader->path.filename().u8string();
        const std::string id =
            name.empty() ? std::string("explicit_loader") : std::string(name.begin(), name.end());
        report.capabilitySource = {"fixture_loader", id, true};
    } else {
        report.capabilitySource = {"system_loader", "device", false};
    }
    report.result = core::ResultKind::Success;
    return report;
}

std::expected<render::CameraData, core::Error>
buildCameraData(const render::StaticCamera& camera, rhi::Extent2D extent) {
    const auto allFinite = [](auto span) {
        return std::ranges::all_of(span, [](float v) { return std::isfinite(v); });
    };
    if (!allFinite(camera.position) || !allFinite(camera.orientation)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera position or orientation is non-finite"));
    }
    if (!std::isfinite(camera.nearPlane) || !std::isfinite(camera.farPlane) ||
        !(camera.nearPlane > 0.F) || !(camera.farPlane > camera.nearPlane)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera clip planes require 0 < near < far"));
    }
    if (!std::isfinite(camera.verticalFovRadians) || !(camera.verticalFovRadians > 0.F) ||
        !(camera.verticalFovRadians < std::numbers::pi_v<float>)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera vertical FOV must be in (0, pi)"));
    }
    const auto& [px, py, pz] = camera.position;
    const auto& [qx, qy, qz, qw] = camera.orientation;
    const float lenSq = qx * qx + qy * qy + qz * qz + qw * qw;
    if (!std::isfinite(lenSq) || !(lenSq > 0.F)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera orientation quaternion must be non-zero"));
    }
    const float invLen = 1.F / std::sqrt(lenSq);
    const glm::quat orient(qw * invLen, qx * invLen, qy * invLen, qz * invLen);
    const glm::mat4 view = glm::mat4_cast(glm::conjugate(orient)) *
                           glm::translate(glm::mat4(1.F), glm::vec3{-px, -py, -pz});
    const float aspect = (extent.height > 0u)
                             ? static_cast<float>(extent.width) / static_cast<float>(extent.height)
                             : 1.F;
    const glm::mat4 proj =
        glm::perspectiveRH_ZO(camera.verticalFovRadians, aspect, camera.farPlane, camera.nearPlane);
    const glm::mat4 viewProj = proj * view;
    const glm::mat4 invViewProj = glm::inverse(viewProj);

    render::CameraData data{};
    data.view = view;
    data.proj = proj;
    data.viewProj = viewProj;
    data.invViewProj = invViewProj;
    data.position = {px, py, pz};
    data.nearPlane = camera.nearPlane;
    data.farPlane = camera.farPlane;
    data.reverseZ = true;
    data.frustum = core::Frustum::fromViewProjectionReverseZ(viewProj);
    return data;
}

std::expected<void, core::Error> uploadRgbaImage(
    rhi::Device& device,
    rhi::ImageHandle image,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> rgba) {
    rhi::ImageUploadRegion region{};
    region.mipLevel = 0u;
    region.baseArrayLayer = 0u;
    region.imageExtent = {width, height, 1u};
    if (auto queued = device.uploader().enqueueImageUpload(image, region, std::as_bytes(rgba));
        !queued) {
        return std::unexpected(queued.error());
    }
    auto batch = device.uploader().flush();
    if (!batch) {
        return std::unexpected(batch.error());
    }
    if (batch->copyCount == 0u) {
        return {};
    }
    auto acquired = device.uploader().acquireOnGraphics(*batch);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    return device.queues().wait(*acquired);
}

struct FrameTimingMeta {
    std::uint64_t submittedFrame = 0u;
    std::uint64_t presentationFrameNumber = 0u;
    std::optional<std::uint32_t> visibleCount;
    std::optional<std::uint32_t> drawCount;
    bool overflowed = false;
    std::optional<std::uint32_t> indirectCountsSlot;
    std::uint32_t indirectCapacity = 0u;
};

rhi::GpuFrameTimings
mapGpuTimingFrame(const rhi::GpuTimingFrame& raw, const std::optional<FrameTimingMeta>& meta) {
    rhi::GpuFrameTimings out{};
    out.frameNumber = meta ? meta->presentationFrameNumber : raw.submittedFrame;
    out.available = raw.available;
    out.unavailableReason = raw.unavailableReason;
    if (meta) {
        out.visibleCount = meta->visibleCount;
        out.drawCount = meta->drawCount;
        out.overflowed = meta->overflowed;
    }
    if (!raw.available) {
        return out;
    }
    const auto accumulate = [](std::optional<double>& dst, double value) {
        dst = dst.value_or(0.0) + value;
    };
    for (const auto& pass : raw.passes) {
        const std::string_view name = pass.debugName;
        if (name == "CullClear" || name == "GpuCull") {
            accumulate(out.cullMs, pass.durationMs);
        } else if (name == "Shadow") {
            accumulate(out.shadowMs, pass.durationMs);
        } else if (name == "GBuffer") {
            accumulate(out.geometryMs, pass.durationMs);
        } else if (name == "DeferredLighting") {
            accumulate(out.lightingMs, pass.durationMs);
        } else if (name == "Skybox") {
            accumulate(out.skyboxMs, pass.durationMs);
        } else if (name == "DisplayPass") {
            accumulate(out.displayMs, pass.durationMs);
        } else if (name == "OverlayPass") {
            accumulate(out.overlayMs, pass.durationMs);
        }
    }
    out.totalGpuMs = raw.totalGpuMs;
    return out;
}

} // namespace

struct RuntimeRenderer::Impl {
    struct FrameSlotBuffers {
        rhi::BufferHandle light{};
        rhi::BufferHandle overlayVertices{};
        rhi::BufferHandle overlayIndices{};
        rhi::BufferHandle indirectCountsReadback{};
        std::uint64_t overlayVertexCapacity = 0u;
        std::uint64_t overlayIndexCapacity = 0u;
    };

    struct OverlayTextureSlot {
        rhi::ImageHandle image{};
        std::uint32_t generation = 0u;
        bool decodeTexelSrgb = false;
        bool occupied = false;
    };

    core::DiagnosticSession* diagnostics = nullptr;
    rhi::QueryConfig query{};
    rhi::CapabilityReport report{};
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<rhi::Swapchain> swapchain;
    std::unique_ptr<render::Renderer> renderer;

    std::vector<FrameSlotBuffers> frameSlots;
    std::shared_ptr<render::SceneResources> scene;
    std::shared_ptr<render::EnvironmentResources> environment;
    std::optional<render::StaticCamera> camera;
    rhi::DirectionalLightingState lightingState{};
    rhi::SkySettings skySettings{};
    float exposureEV = 0.F;
    rhi::DebugViewMode debugView = rhi::DebugViewMode::Final;
    rhi::SceneOutputMode outputMode = rhi::SceneOutputMode::Direct;

    // Offscreen viewport state (EditorViewport mode).
    rhi::ImageHandle viewportColor{};
    rhi::ViewportSnapshot viewportSnap{};
    std::uint64_t viewportGeneration = 0u;

    // Overlay texture registry (0=font, 1=viewport placeholder, 2..63=user textures).
    std::array<OverlayTextureSlot, rhi::kOverlayTextureCapacity> overlayTextures{};
    bool fontUploaded = false;

    // Probe layout and frame/timing telemetry.
    rhi::AttachmentProbeLayout probeLayout = render::defaultGBufferProbeLayout();
    std::uint64_t presentedFrameCounter = 0u;
    std::uint64_t staticSceneUploads = 0u;
    rhi::CpuFrameTimings lastCpu{};
    rhi::GpuFrameTimings latestGpu{};
    std::vector<rhi::GpuFrameTimings> completedGpu;
    std::vector<FrameTimingMeta> pendingTimingMeta;
    std::uint64_t lastHarvestedSubmittedFrame = 0u;

    bool shadowsEnabled = false;
    std::uint32_t shadowResolution = 2048u;
    rhi::StaticCullMode cullMode = rhi::StaticCullMode::GpuCompute;
    std::uint32_t indirectCapacity = UINT32_MAX;
    bool readIndirectCounts = false;
    bool screenshotEnabled = false;
    bool closed = false;
    rhi::CloseResult cachedClose{};

    void recordHarvestedGpuTiming(const rhi::GpuTimingFrame& raw) {
        if (!raw.available) {
            if (!latestGpu.available && !raw.unavailableReason.empty()) {
                latestGpu.unavailableReason = raw.unavailableReason;
            }
            return;
        }
        if (raw.submittedFrame == 0u || raw.submittedFrame == lastHarvestedSubmittedFrame) {
            return;
        }
        lastHarvestedSubmittedFrame = raw.submittedFrame;
        std::optional<FrameTimingMeta> matched;
        for (auto it = pendingTimingMeta.begin(); it != pendingTimingMeta.end(); ++it) {
            if (it->submittedFrame == raw.submittedFrame) {
                matched = *it;
                pendingTimingMeta.erase(it);
                break;
            }
        }
        if (matched && matched->indirectCountsSlot.has_value() && device &&
            *matched->indirectCountsSlot < frameSlots.size()) {
            const auto& readBuf = frameSlots[*matched->indirectCountsSlot].indirectCountsReadback;
            if (readBuf.valid()) {
                std::array<std::uint32_t, 2> counts{};
                if (device->buffers().read(
                        readBuf, 0u, std::as_writable_bytes(std::span{counts}))) {
                    matched->visibleCount = counts[0];
                    matched->drawCount = counts[1];
                    matched->overflowed = (counts[0] > matched->indirectCapacity);
                }
            }
        }
        rhi::GpuFrameTimings mapped = mapGpuTimingFrame(raw, matched);
        latestGpu = mapped;
        completedGpu.push_back(std::move(mapped));
    }

    std::expected<void, core::Error> ensureOverlayBuffers(
        FrameSlotBuffers& slot, std::uint64_t vertexBytes, std::uint64_t indexBytes) {
        const std::uint64_t neededV = (std::max<std::uint64_t>)(vertexBytes, 4096u);
        if (!slot.overlayVertices.valid() || slot.overlayVertexCapacity < neededV) {
            const std::uint64_t cap = (std::max)(neededV, slot.overlayVertexCapacity * 2u);
            auto buf = device->buffers().create(
                {cap, rhi::BufferUsage::VertexBuffer, rhi::MemoryDomain::CpuToGpu, "OverlayVB"});
            if (!buf) {
                return std::unexpected(buf.error());
            }
            if (slot.overlayVertices.valid()) {
                static_cast<void>(device->buffers().destroy(slot.overlayVertices));
            }
            slot.overlayVertices = *buf;
            slot.overlayVertexCapacity = cap;
        }
        const std::uint64_t neededI = (std::max<std::uint64_t>)(indexBytes, 2048u);
        if (!slot.overlayIndices.valid() || slot.overlayIndexCapacity < neededI) {
            const std::uint64_t cap = (std::max)(neededI, slot.overlayIndexCapacity * 2u);
            auto buf = device->buffers().create(
                {cap, rhi::BufferUsage::IndexBuffer, rhi::MemoryDomain::CpuToGpu, "OverlayIB"});
            if (!buf) {
                return std::unexpected(buf.error());
            }
            if (slot.overlayIndices.valid()) {
                static_cast<void>(device->buffers().destroy(slot.overlayIndices));
            }
            slot.overlayIndices = *buf;
            slot.overlayIndexCapacity = cap;
        }
        return {};
    }

    void destroyOwnedGpuResources() noexcept {
        if (!device) {
            return;
        }
        if (viewportColor.valid()) {
            static_cast<void>(device->images().destroy(viewportColor));
            viewportColor = {};
        }
        for (auto& slot : overlayTextures) {
            if (slot.image.valid()) {
                static_cast<void>(device->images().destroy(slot.image));
                slot.image = {};
            }
            slot.occupied = false;
        }
        for (auto& slot : frameSlots) {
            if (slot.light.valid()) {
                static_cast<void>(device->buffers().destroy(slot.light));
                slot.light = {};
            }
            if (slot.overlayVertices.valid()) {
                static_cast<void>(device->buffers().destroy(slot.overlayVertices));
                slot.overlayVertices = {};
            }
            if (slot.overlayIndices.valid()) {
                static_cast<void>(device->buffers().destroy(slot.overlayIndices));
                slot.overlayIndices = {};
            }
            if (slot.indirectCountsReadback.valid()) {
                static_cast<void>(device->buffers().destroy(slot.indirectCountsReadback));
                slot.indirectCountsReadback = {};
            }
        }
        frameSlots.clear();
        scene.reset();
        environment.reset();
    }
};

RuntimeRenderer::RuntimeRenderer(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

RuntimeRenderer::~RuntimeRenderer() {
    static_cast<void>(close());
}

std::expected<std::unique_ptr<RuntimeRenderer>, rhi::QueryFailure> RuntimeRenderer::open(
    const RuntimeConfig& config,
    const rhi::QueryConfig& query,
    core::DiagnosticSession& diagnostics) {
    auto impl = std::make_unique<Impl>();
    impl->diagnostics = &diagnostics;
    impl->query = query;
    impl->screenshotEnabled = query.enableScreenshot;
    if (query.presentationSpec) {
        impl->probeLayout = query.presentationSpec->probes;
        impl->exposureEV = query.presentationSpec->displayExposureEV;
    } else if (query.deferredLighting) {
        impl->exposureEV = query.deferredLighting->exposureEV;
    }
    if (query.deferredLighting && query.deferredLighting->shadow) {
        impl->shadowsEnabled = true;
        impl->shadowResolution = query.deferredLighting->shadow->resolution;
        impl->lightingState.normalBias = query.deferredLighting->shadow->normalBias;
        impl->lightingState.depthBias = query.deferredLighting->shadow->depthBias;
        impl->lightingState.pcfRadiusTexels = query.deferredLighting->shadow->pcfRadiusTexels;
    }
    if (query.staticIndirect) {
        impl->cullMode = query.staticIndirect->cullMode;
        impl->indirectCapacity = query.staticIndirect->capacity;
        impl->readIndirectCounts = query.staticIndirect->readIndirectCounts;
    }

    static_cast<void>(diagnostics.emit(
        {core::LogLevel::Info,
         "rhi",
         "rhi.query.start",
         "starting modern RHI device initialization",
         std::nullopt}));

    rhi::DeviceDesc desc{};
    desc.loader = query.loader;
    desc.deviceSelection = query.device;
    desc.requestedApi = query.requestedApi;
    if (query.enableDescriptorHeap) {
        desc.bindingBackend = rhi::BindingBackendPreference::DescriptorHeap14;
    } else if (query.enableSetBinding || query.requestedApi < rhi::kApiVersion1_4) {
        desc.bindingBackend = rhi::BindingBackendPreference::DescriptorSet13;
    } else {
        desc.bindingBackend = rhi::BindingBackendPreference::Auto;
    }
    desc.enableSwapchain = query.presentation.has_value();
    if (query.presentation) {
        desc.requiredInstanceExtensions = query.presentation->instanceExtensions;
    }
    desc.requiredDeviceExtensions = query.requiredDeviceExtensions;
    desc.maxFramesInFlight = 2u;

    auto dev = rhi::Device::create(desc, diagnostics);
    if (!dev) {
        rhi::QueryFailure failure{};
        failure.error = std::move(dev.error().error);
        if (query.enableDescriptorHeap &&
            failure.error.category == core::ErrorCategory::RequestedApiUnsupported &&
            failure.error.message.find("VK_EXT_descriptor_heap") != std::string::npos) {
            failure.error.category = core::ErrorCategory::QueryFailed;
        }
        failure.cleanupErrors = std::move(dev.error().cleanupErrors);
        failure.residualResources = std::move(dev.error().residualResources);
        failure.report.result = resultKindFor(failure.error.category);
        return std::unexpected(std::move(failure));
    }
    impl->device = std::move(*dev);
    impl->report = buildCapabilityReport(impl->device->caps(), query);

    const auto failAfterDevice = [&](core::Error err) -> rhi::QueryFailure {
        impl->renderer.reset();
        impl->destroyOwnedGpuResources();
        if (impl->swapchain) {
            impl->swapchain->close();
            impl->swapchain.reset();
        }
        const rhi::CloseResult closed = impl->device->close();
        impl->device.reset();
        rhi::QueryFailure failure{};
        failure.error = std::move(err);
        failure.cleanupErrors = closed.errors;
        failure.residualResources = closed.residualResources;
        failure.report = impl->report;
        failure.report.result = resultKindFor(failure.error.category);
        return failure;
    };

    if (query.presentation) {
        rhi::SwapchainDesc scDesc{};
        scDesc.window = rhi::NativeWindowHandle{query.presentation->windowHandle};
        scDesc.extent = {query.presentation->width, query.presentation->height};
        scDesc.preferredPresentMode = query.presentation->presentMode;
        scDesc.preferredFormat = rhi::Format::Bgra8Srgb;
        if (query.enableScreenshot) {
            scDesc.extraUsage = rhi::ImageUsage::TransferSrc;
        }
        auto sc = impl->device->createSwapchain(scDesc);
        if (!sc) {
            return std::unexpected(failAfterDevice(std::move(sc.error())));
        }
        impl->swapchain = std::move(*sc);
    }

    const std::filesystem::path shaderDir = resolveShaderDirectory(config.shaderDirectory);
    auto renderer = render::Renderer::create(*impl->device, shaderDir);
    if (!renderer) {
        return std::unexpected(failAfterDevice(std::move(renderer.error())));
    }
    impl->renderer = std::move(*renderer);

    if (impl->swapchain) {
        if (auto prepared = impl->renderer->prepareOutput(impl->swapchain->format()); !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
    }
    if (auto prepared = impl->renderer->prepareOutput(rhi::Format::Rgba8Srgb); !prepared) {
        return std::unexpected(failAfterDevice(std::move(prepared.error())));
    }

    const std::uint32_t slotCount = impl->device->frameClock().maxFramesInFlight();
    impl->frameSlots.resize(slotCount);
    for (auto& slot : impl->frameSlots) {
        auto lightBuf = impl->device->buffers().create(
            {sizeof(gpu::LightGpu),
             rhi::BufferUsage::StorageBuffer,
             rhi::MemoryDomain::CpuToGpu,
             "LightGpu"});
        if (!lightBuf) {
            return std::unexpected(failAfterDevice(std::move(lightBuf.error())));
        }
        slot.light = *lightBuf;
        if (impl->readIndirectCounts) {
            auto cntBuf = impl->device->buffers().create(
                {8u,
                 rhi::BufferUsage::TransferDst,
                 rhi::MemoryDomain::GpuToCpu,
                 "IndirectCountsReadback"});
            if (!cntBuf) {
                return std::unexpected(failAfterDevice(std::move(cntBuf.error())));
            }
            slot.indirectCountsReadback = *cntBuf;
        }
    }

    return std::unique_ptr<RuntimeRenderer>(new RuntimeRenderer(std::move(impl)));
}

const rhi::CapabilityReport& RuntimeRenderer::report() const noexcept {
    return m_impl->report;
}

std::expected<rhi::PresentStatus, core::Error> RuntimeRenderer::presentFrame(
    std::uint32_t width,
    std::uint32_t height,
    rhi::FrameScreenshot* screenshot,
    const rhi::OverlayDrawList* overlay) {
    AR_PROFILE_SCOPE_N("RuntimeRenderer.PresentFrame");
    if (m_impl->closed || !m_impl->device || !m_impl->swapchain || !m_impl->renderer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "RuntimeRenderer is closed or has no swapchain"));
    }
    if (width == 0u || height == 0u) {
        return rhi::PresentStatus::Retry;
    }

    const auto cpuStart = std::chrono::steady_clock::now();

    // Pre-validate overlay texture references BEFORE acquiring a swapchain image so validation
    // failures never leave an unsignaled/signaled acquire semaphore stranded.
    if (overlay != nullptr) {
        const bool editorModePre = (m_impl->outputMode == rhi::SceneOutputMode::EditorViewport);
        const bool hasViewportTex =
            editorModePre && m_impl->scene != nullptr && m_impl->camera.has_value() &&
            m_impl->viewportSnap.available && m_impl->viewportColor.valid() &&
            m_impl->viewportSnap.width > 0u && m_impl->viewportSnap.height > 0u;
        for (const auto& cmd : overlay->commands) {
            if (cmd.indexCount == 0u) {
                continue;
            }
            const std::uint32_t idx = cmd.texture.index;
            if (idx >= rhi::kOverlayTextureCapacity || !cmd.texture.valid()) {
                return std::unexpected(makeError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "overlay draw command references invalid texture id"));
            }
            if (idx == rhi::kOverlayViewportTextureIndex) {
                if (!hasViewportTex || cmd.texture != m_impl->viewportSnap.texture) {
                    return std::unexpected(makeError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "overlay draw command references stale or unavailable viewport texture"));
                }
            } else {
                const auto& entry = m_impl->overlayTextures[idx];
                if (!entry.occupied || entry.generation != cmd.texture.generation ||
                    !entry.image.valid()) {
                    return std::unexpected(makeError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "overlay draw command references stale or unregistered texture id"));
                }
            }
        }
    }

    const rhi::Extent2D currentExtent = m_impl->swapchain->extent();
    if (currentExtent.width != width || currentExtent.height != height) {
        auto resized = m_impl->swapchain->resize({width, height});
        if (!resized) {
            return std::unexpected(resized.error());
        }
        if (*resized == rhi::SwapchainStatus::Minimized ||
            *resized == rhi::SwapchainStatus::OutOfDate) {
            return rhi::PresentStatus::Retry;
        }
        if (auto prepared = m_impl->renderer->prepareOutput(m_impl->swapchain->format());
            !prepared) {
            return std::unexpected(prepared.error());
        }
    }

    const bool editorMode = (m_impl->outputMode == rhi::SceneOutputMode::EditorViewport);
    const bool hasScene = (m_impl->scene != nullptr && m_impl->camera.has_value());
    const bool renderScene =
        hasScene &&
        (!editorMode || (m_impl->viewportSnap.available && m_impl->viewportColor.valid() &&
                         m_impl->viewportSnap.width > 0u && m_impl->viewportSnap.height > 0u));

    const rhi::Extent2D preSceneExtent =
        editorMode ? rhi::Extent2D{m_impl->viewportSnap.width, m_impl->viewportSnap.height}
                   : m_impl->swapchain->extent();

    render::CameraData cameraData{};
    if (renderScene) {
        auto cam = buildCameraData(*m_impl->camera, preSceneExtent);
        if (!cam) {
            return std::unexpected(cam.error());
        }
        cameraData = *cam;
    }

    auto acquired = m_impl->swapchain->acquireNextImage();
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (acquired->status == rhi::SwapchainStatus::OutOfDate) {
        static_cast<void>(m_impl->swapchain->resize({width, height}));
        return rhi::PresentStatus::Retry;
    }
    if (!acquired->usable()) {
        return rhi::PresentStatus::Retry;
    }

    // RAII guard: if any failure occurs after acquireNextImage() and before present() consumes the
    // acquired image and binary semaphore, cancel the active frame and rebuild the swapchain so no
    // acquired image or signaled imageAvailable semaphore is ever stranded.
    struct AcquireRecoveryGuard {
        rhi::Swapchain* swapchain = nullptr;
        render::Renderer* renderer = nullptr;
        rhi::Extent2D extent{};
        bool armed = true;

        void disarm() noexcept {
            armed = false;
        }
        ~AcquireRecoveryGuard() {
            if (armed && swapchain != nullptr) {
                if (renderer != nullptr) {
                    renderer->cancelFrame();
                }
                static_cast<void>(swapchain->resize(extent));
            }
        }
    };
    AcquireRecoveryGuard acquireGuard{
        m_impl->swapchain.get(), m_impl->renderer.get(), acquired->extent};

#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailNextPresentAfterAcquire.exchange(false, std::memory_order_relaxed)) {
        return std::unexpected(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Validation,
            "injected post-acquire failure to verify swapchain recovery"));
    }
#endif

    auto frameIdx = m_impl->renderer->prepareFrame();
    if (!frameIdx) {
        return std::unexpected(frameIdx.error());
    }
    m_impl->recordHarvestedGpuTiming(m_impl->renderer->lastGpuTimings());

    const std::uint32_t slotIdx = m_impl->device->frameClock().currentFrameSlot();
    auto& slot = m_impl->frameSlots[slotIdx];
    auto& graph = m_impl->renderer->graph();

    const rhi::Extent2D sceneExtent =
        editorMode ? rhi::Extent2D{m_impl->viewportSnap.width, m_impl->viewportSnap.height}
                   : acquired->extent;

    // Optional CPU frustum culling (for CpuFrustum mode).
    std::optional<double> cpuCullMs;
    std::optional<std::uint32_t> cpuVisibleCount;
    std::optional<std::uint32_t> cpuDrawCount;
    bool cpuOverflowed = false;
    std::vector<render::SceneDrawCommand> mainCpuDraws;
    std::vector<render::SceneDrawCommand> shadowCpuDraws;

    const bool useGpuCull = (m_impl->cullMode == rhi::StaticCullMode::GpuCompute);
    const bool enableShadows = m_impl->shadowsEnabled && m_impl->lightingState.shadowEnabled &&
                               !m_impl->lightingState.legacyViewSpace;
    const bool enableIbl = (m_impl->environment != nullptr);
    const bool enableSkybox = (m_impl->environment != nullptr && m_impl->skySettings.renderSkybox);

    if (renderScene) {
        if (sceneExtent.width != preSceneExtent.width ||
            sceneExtent.height != preSceneExtent.height) {
            auto cam = buildCameraData(*m_impl->camera, sceneExtent);
            if (!cam) {
                return std::unexpected(cam.error());
            }
            cameraData = *cam;
        }

        if (!useGpuCull) {
            const auto cullStart = std::chrono::steady_clock::now();
            const auto instances = m_impl->scene->instances(false);
            const std::uint32_t cap =
                (std::min)(m_impl->indirectCapacity, static_cast<std::uint32_t>(instances.size()));
            auto mainResult = render::cpuCullReference(instances, cameraData.viewProj, cap);
            cpuVisibleCount = mainResult.visibleCount;
            cpuDrawCount = static_cast<std::uint32_t>(mainResult.commands.size());
            cpuOverflowed = (mainResult.visibleCount > cap);
            mainCpuDraws = std::move(mainResult.commands);

            if (enableShadows) {
                glm::mat4 lightVp{1.F};
                std::memcpy(&lightVp, m_impl->lightingState.lightViewProj.data(), sizeof(lightVp));
                const auto casters = m_impl->scene->instances(true);
                const std::uint32_t casterCap =
                    (std::min)(m_impl->indirectCapacity,
                               static_cast<std::uint32_t>(casters.size()));
                auto shadowResult = render::cpuCullReference(casters, lightVp, casterCap);
                shadowCpuDraws = std::move(shadowResult.commands);
            }
            const auto cullEnd = std::chrono::steady_clock::now();
            cpuCullMs = std::chrono::duration<double, std::milli>(cullEnd - cullStart).count();
        }

        // Upload LightGpu for this frame slot.
        gpu::LightGpu lightGpu{};
        if (m_impl->lightingState.legacyViewSpace) {
            const glm::vec3 worldDir = glm::normalize(
                glm::transpose(glm::mat3(cameraData.view)) * glm::vec3{0.F, 0.F, 1.F});
            lightGpu.directionAndIntensity = {
                worldDir.x, worldDir.y, worldDir.z, m_impl->lightingState.intensity};
        } else {
            glm::vec3 towardLight{
                -m_impl->lightingState.directionWorld[0],
                -m_impl->lightingState.directionWorld[1],
                -m_impl->lightingState.directionWorld[2]};
            const float len = glm::length(towardLight);
            if (len > 1e-6F) {
                towardLight /= len;
            } else {
                towardLight = {0.F, 1.F, 0.F};
            }
            lightGpu.directionAndIntensity = {
                towardLight.x, towardLight.y, towardLight.z, m_impl->lightingState.intensity};
        }
        lightGpu.colorAndShadowBias = {
            m_impl->lightingState.color[0],
            m_impl->lightingState.color[1],
            m_impl->lightingState.color[2],
            m_impl->lightingState.normalBias};
        std::memcpy(
            &lightGpu.lightViewProj,
            m_impl->lightingState.lightViewProj.data(),
            sizeof(lightGpu.lightViewProj));
        const float maxSpecMip =
            m_impl->environment && m_impl->environment->specularMipCount() > 0u
                ? static_cast<float>(m_impl->environment->specularMipCount() - 1u)
                : 0.F;
        lightGpu.envParams = {0.F, 0.F, maxSpecMip, m_impl->skySettings.intensity};

        if (auto written = m_impl->device->buffers().write(
                slot.light, 0u, std::as_bytes(std::span{&lightGpu, 1u}));
            !written) {
            m_impl->renderer->cancelFrame();
            return std::unexpected(written.error());
        }
    }

    // Prepare Overlay draw data if provided.
    std::vector<render::OverlayTextureBinding> overlayBindings;
    std::vector<render::OverlayDrawCommand> overlayCommands;
    std::optional<render::OverlayPassInputs> overlayInputs;
    std::vector<render::OverlayVertex> overlayVerts;

    const auto buildOverlayInputs =
        [&](std::optional<render::RgTexture> viewportTex) -> std::expected<void, core::Error> {
        if (overlay == nullptr || overlay->commands.empty() || overlay->vertices.empty() ||
            overlay->indices.empty()) {
            return {};
        }
        const std::uint64_t vBytes =
            static_cast<std::uint64_t>(overlay->vertices.size()) * sizeof(rhi::OverlayVertex);
        const std::uint64_t iBytes =
            static_cast<std::uint64_t>(overlay->indices.size()) * sizeof(std::uint16_t);
        if (auto ok = m_impl->ensureOverlayBuffers(slot, vBytes, iBytes); !ok) {
            return ok;
        }
        if (auto ok = m_impl->device->buffers().write(
                slot.overlayVertices, 0u, std::as_bytes(std::span{overlay->vertices}));
            !ok) {
            return ok;
        }
        if (auto ok = m_impl->device->buffers().write(
                slot.overlayIndices, 0u, std::as_bytes(std::span{overlay->indices}));
            !ok) {
            return ok;
        }

        // Map referenced OverlayTextureId slots into compact RenderGraph texture list.
        std::array<std::int32_t, rhi::kOverlayTextureCapacity> slotToLocal{};
        slotToLocal.fill(-1);
        overlayBindings.clear();
        overlayCommands.clear();
        overlayCommands.reserve(overlay->commands.size());

        for (const auto& cmd : overlay->commands) {
            if (cmd.indexCount == 0u) {
                continue;
            }
            const std::uint32_t idx = cmd.texture.index;
            if (idx >= rhi::kOverlayTextureCapacity || !cmd.texture.valid()) {
                return std::unexpected(makeError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "overlay draw command references invalid texture id"));
            }
            std::int32_t localIndex = slotToLocal[idx];
            if (localIndex < 0) {
                if (idx == rhi::kOverlayViewportTextureIndex) {
                    if (!viewportTex.has_value() || cmd.texture != m_impl->viewportSnap.texture) {
                        return std::unexpected(makeError(
                            core::ErrorCategory::InvalidArguments,
                            core::ErrorStage::Validation,
                            "overlay draw command references stale or unavailable viewport "
                            "texture"));
                    }
                    localIndex = static_cast<std::int32_t>(overlayBindings.size());
                    overlayBindings.push_back({*viewportTex, false});
                } else {
                    const auto& entry = m_impl->overlayTextures[idx];
                    if (!entry.occupied || entry.generation != cmd.texture.generation ||
                        !entry.image.valid()) {
                        return std::unexpected(makeError(
                            core::ErrorCategory::InvalidArguments,
                            core::ErrorStage::Validation,
                            "overlay draw command references stale or unregistered texture id"));
                    }
                    const render::RgTexture imported = graph.importTexture(
                        idx == rhi::kOverlayFontTextureIndex ? "OverlayFont" : "OverlayUserTex",
                        m_impl->device->images(),
                        entry.image);
                    localIndex = static_cast<std::int32_t>(overlayBindings.size());
                    overlayBindings.push_back({imported, entry.decodeTexelSrgb});
                }
                slotToLocal[idx] = localIndex;
            }

            render::OverlayDrawCommand rc{};
            rc.indexOffset = cmd.indexOffset;
            rc.indexCount = cmd.indexCount;
            rc.vertexOffset = cmd.vertexOffset;
            rc.clipX = cmd.clipX;
            rc.clipY = cmd.clipY;
            rc.clipWidth = cmd.clipWidth;
            rc.clipHeight = cmd.clipHeight;
            rc.textureIndex = static_cast<std::uint32_t>(localIndex);
            overlayCommands.push_back(rc);
        }

        if (overlayCommands.empty()) {
            return {};
        }

        const render::RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
        overlayVerts.resize(overlay->vertices.size());
        std::memcpy(overlayVerts.data(), overlay->vertices.data(), vBytes);

        render::OverlayPassInputs inputs{};
        inputs.vertexBuffer =
            graph.importBuffer("OverlayVB", m_impl->device->buffers(), slot.overlayVertices, host);
        inputs.indexBuffer =
            graph.importBuffer("OverlayIB", m_impl->device->buffers(), slot.overlayIndices, host);
        inputs.textures = overlayBindings;
        inputs.drawData.displayWidth = overlay->displayWidth;
        inputs.drawData.displayHeight = overlay->displayHeight;
        inputs.drawData.vertices = overlayVerts;
        inputs.drawData.indices = overlay->indices;
        inputs.drawData.commands = overlayCommands;
        overlayInputs = inputs;
        return {};
    };

    std::optional<render::RenderPipelineOutputs> sceneOut;
    render::RgTexture finalSwapchainTex{};

    const render::RenderOutputTarget swapchainTarget{
        acquired->image,
        acquired->format,
        acquired->extent,
        rhi::ImageLayout::PresentSrc,
        isSrgbFormat(acquired->format),
        true};

    if (renderScene) {
        const render::RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
        const auto importedGeom =
            m_impl->scene->import(graph, mainCpuDraws, shadowCpuDraws, m_impl->indirectCapacity);

        render::RenderPipelineInputs pipeInputs{};
        pipeInputs.geometry = importedGeom.main;
        pipeInputs.light =
            graph.importBuffer("LightGpu", m_impl->device->buffers(), slot.light, host);
        if (enableShadows) {
            pipeInputs.shadowCasters = importedGeom.casters;
            pipeInputs.shadowView.lightViewProj = m_impl->lightingState.lightViewProj;
            pipeInputs.shadowView.resolution = m_impl->shadowResolution;
            pipeInputs.shadowView.normalBias = m_impl->lightingState.normalBias;
            pipeInputs.shadowView.depthBias = m_impl->lightingState.depthBias;
            pipeInputs.shadowView.pcfRadiusTexels = m_impl->lightingState.pcfRadiusTexels;
        }
        if (enableIbl) {
            pipeInputs.environment =
                m_impl->environment->importLighting(graph, m_impl->skySettings.rotationRadians);
            pipeInputs.environmentIntensity = m_impl->skySettings.intensity;
            pipeInputs.environmentRotation = m_impl->skySettings.rotationRadians;
        }
        if (enableSkybox) {
            pipeInputs.skybox = m_impl->environment->importSkybox(graph);
        }

        render::ViewDesc view{};
        view.viewId = 0u;
        view.camera = cameraData;
        view.renderExtent = sceneExtent;
        view.config.enableShadows = enableShadows;
        view.config.enableIbl = enableIbl;
        view.config.enableSkybox = enableSkybox;
        view.config.enableGpuCull = useGpuCull;
        view.config.exposureEV = m_impl->exposureEV;
        view.config.debugView = toRenderDebugView(m_impl->debugView);

        if (!editorMode) {
            if (auto ok = buildOverlayInputs(std::nullopt); !ok) {
                m_impl->renderer->cancelFrame();
                return std::unexpected(ok.error());
            }
            view.output = swapchainTarget;
            view.output.clearBeforeOverlay = false;
            view.config.enableOverlay = overlayInputs.has_value();
            if (overlayInputs) {
                pipeInputs.overlay = *overlayInputs;
            }
            auto out = m_impl->renderer->renderView(view, std::move(pipeInputs));
            if (!out) {
                m_impl->renderer->cancelFrame();
                return std::unexpected(out.error());
            }
            sceneOut = *out;
            finalSwapchainTex = sceneOut->color;
        } else {
            view.output = render::RenderOutputTarget{
                m_impl->viewportColor,
                rhi::Format::Rgba8Srgb,
                sceneExtent,
                rhi::ImageLayout::ShaderReadOnly,
                true,
                false};
            view.config.enableOverlay = false;
            auto out = m_impl->renderer->renderView(view, std::move(pipeInputs));
            if (!out) {
                m_impl->renderer->cancelFrame();
                return std::unexpected(out.error());
            }
            sceneOut = *out;

            if (auto ok = buildOverlayInputs(sceneOut->color); !ok) {
                m_impl->renderer->cancelFrame();
                return std::unexpected(ok.error());
            }
            render::OverlayPassInputs compositeInputs{};
            if (overlayInputs) {
                compositeInputs = *overlayInputs;
            }
            auto comp = m_impl->renderer->renderOverlay(swapchainTarget, compositeInputs);
            if (!comp) {
                m_impl->renderer->cancelFrame();
                return std::unexpected(comp.error());
            }
            finalSwapchainTex = *comp;
        }
    } else {
        if (auto ok = buildOverlayInputs(std::nullopt); !ok) {
            m_impl->renderer->cancelFrame();
            return std::unexpected(ok.error());
        }
        render::OverlayPassInputs compositeInputs{};
        if (overlayInputs) {
            compositeInputs = *overlayInputs;
        }
        auto comp = m_impl->renderer->renderOverlay(swapchainTarget, compositeInputs);
        if (!comp) {
            m_impl->renderer->cancelFrame();
            return std::unexpected(comp.error());
        }
        finalSwapchainTex = *comp;
    }

    // Optional synchronous capture (FrameScreenshot + GBuffer probes + IndirectVisibility).
    rhi::BufferHandle captureBuf{};
    std::uint64_t rgbaBytes = 0u;
    std::uint64_t probeOffset = 0u;
    std::uint64_t probeBytes = 0u;
    std::uint64_t indirectCountsOffset = 0u;
    std::uint64_t indirectCmdsOffset = 0u;
    std::uint32_t indirectReadCap = 0u;
    std::vector<std::array<std::uint32_t, 2>> probePixels;
    bool captureProbes = false;
    bool captureIndirect = false;

    const auto alignUp = [](std::uint64_t value, std::uint64_t alignment) noexcept {
        return (value + alignment - 1u) & ~(alignment - 1u);
    };

    if (screenshot != nullptr && m_impl->screenshotEnabled) {
        rgbaBytes = std::uint64_t{acquired->extent.width} * acquired->extent.height * 4u;
        std::uint64_t totalBytes = alignUp(rgbaBytes, 16u);

        if (sceneOut && !m_impl->probeLayout.normalizedCoords.empty() &&
            m_impl->probeLayout.sampleStrideBytes > 0u) {
            captureProbes = true;
            probeOffset = totalBytes;
            probePixels.reserve(m_impl->probeLayout.normalizedCoords.size());
            for (const auto& uv : m_impl->probeLayout.normalizedCoords) {
                const auto px = static_cast<std::uint32_t>(std::clamp(
                    std::floor(uv[0] * static_cast<float>(sceneExtent.width)),
                    0.F,
                    static_cast<float>(sceneExtent.width - 1u)));
                const auto py = static_cast<std::uint32_t>(std::clamp(
                    std::floor(uv[1] * static_cast<float>(sceneExtent.height)),
                    0.F,
                    static_cast<float>(sceneExtent.height - 1u)));
                probePixels.push_back({px, py});
            }
            probeBytes = std::uint64_t{m_impl->probeLayout.sampleStrideBytes} * probePixels.size();
            totalBytes = alignUp(probeOffset + probeBytes, 16u);
        }

        if (sceneOut && sceneOut->visible.has_value() && m_impl->scene) {
            captureIndirect = true;
            indirectReadCap =
                (std::min)(m_impl->indirectCapacity,
                           static_cast<std::uint32_t>(m_impl->scene->instances(false).size()));
            indirectCountsOffset = totalBytes;
            totalBytes = alignUp(indirectCountsOffset + 8u, 16u);
            indirectCmdsOffset = totalBytes;
            totalBytes = alignUp(
                indirectCmdsOffset + std::uint64_t{(std::max)(1u, indirectReadCap)} *
                                         sizeof(render::SceneDrawCommand),
                16u);
        }

        auto buf = m_impl->device->buffers().create(
            {totalBytes,
             rhi::BufferUsage::TransferDst,
             rhi::MemoryDomain::GpuToCpu,
             "FrameCaptureReadback"});
        if (!buf) {
            m_impl->renderer->cancelFrame();
            return std::unexpected(buf.error());
        }
        captureBuf = *buf;

        const render::RgBuffer dstRg = graph.importBuffer(
            "CaptureDst",
            m_impl->device->buffers(),
            captureBuf,
            render::RgBufferSyncState{},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

        struct CaptureData {
            render::RgTransferTexture colorSrc{};
            render::RgTransferTexture baseColorSrc{};
            render::RgTransferTexture normalSrc{};
            render::RgTransferTexture materialSrc{};
            render::RgTransferTexture depthSrc{};
            render::RgTransferTexture hdrSrc{};
            render::RgTransferTexture emissiveAoSrc{};
            render::RgTransferBuffer countsSrc{};
            render::RgTransferBuffer cmdsSrc{};
            render::RgTransferBuffer dst{};
            rhi::Extent2D swapExtent{};
            bool hasProbes = false;
            bool hasIndirect = false;
            std::uint64_t probeOffset = 0u;
            std::uint32_t probeStride = 0u;
            std::array<std::uint32_t, 6> probeOffsets{};
            std::uint64_t countsOffset = 0u;
            std::uint64_t cmdsOffset = 0u;
            std::uint32_t cmdCount = 0u;
        };

        const auto* pixelsPtr = &probePixels;
        static_cast<void>(graph.addTransferPass<CaptureData>(
            "FrameCaptureReadback",
            [&](render::TransferPassBuilder& b, CaptureData& d) {
                b.markSideEffect();
                d.colorSrc = b.readTexture(finalSwapchainTex);
                d.swapExtent = acquired->extent;
                d.hasProbes = captureProbes;
                d.hasIndirect = captureIndirect;
                d.probeOffset = probeOffset;
                d.probeStride = m_impl->probeLayout.sampleStrideBytes;
                d.probeOffsets = m_impl->probeLayout.attachmentByteOffsets;
                d.countsOffset = indirectCountsOffset;
                d.cmdsOffset = indirectCmdsOffset;
                d.cmdCount = indirectReadCap;
                if (captureProbes) {
                    d.baseColorSrc = b.readTexture(sceneOut->gbuffer.baseColor);
                    d.normalSrc = b.readTexture(sceneOut->gbuffer.normal);
                    d.materialSrc = b.readTexture(sceneOut->gbuffer.material);
                    d.depthSrc = b.readTexture(
                        sceneOut->gbuffer.depth,
                        render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                    d.hdrSrc = b.readTexture(sceneOut->hdr);
                    d.emissiveAoSrc = b.readTexture(sceneOut->gbuffer.emissiveAo);
                }
                if (captureIndirect) {
                    d.countsSrc = b.readBuffer(sceneOut->visible->counts);
                    d.cmdsSrc = b.readBuffer(sceneOut->visible->commands);
                }
                d.dst = b.writeBuffer(dstRg).token;
            },
            [pixelsPtr](render::TransferContext& ctx, const CaptureData& d) {
                rhi::BufferImageCopyRegion full{};
                full.bufferOffset = 0u;
                full.aspect = rhi::ImageAspect::Color;
                full.imageExtent = {d.swapExtent.width, d.swapExtent.height, 1u};
                ctx.copyImageToBuffer(d.colorSrc, d.dst, std::span{&full, 1u});

                if (d.hasProbes && pixelsPtr != nullptr) {
                    const std::array<std::pair<render::RgTransferTexture, rhi::ImageAspect>, 6>
                        sources{{
                            {d.baseColorSrc, rhi::ImageAspect::Color},
                            {d.normalSrc, rhi::ImageAspect::Color},
                            {d.materialSrc, rhi::ImageAspect::Color},
                            {d.depthSrc, rhi::ImageAspect::Depth},
                            {d.hdrSrc, rhi::ImageAspect::Color},
                            {d.emissiveAoSrc, rhi::ImageAspect::Color},
                        }};
                    for (std::size_t a = 0u; a < sources.size(); ++a) {
                        if (a == 5u && d.probeOffsets[5] == 0u) {
                            continue;
                        }
                        std::vector<rhi::BufferImageCopyRegion> regions;
                        regions.reserve(pixelsPtr->size());
                        for (std::size_t j = 0u; j < pixelsPtr->size(); ++j) {
                            rhi::BufferImageCopyRegion r{};
                            r.bufferOffset = d.probeOffset + std::uint64_t{j} * d.probeStride +
                                             d.probeOffsets[a];
                            r.aspect = sources[a].second;
                            r.imageOffset = {
                                static_cast<std::int32_t>((*pixelsPtr)[j][0]),
                                static_cast<std::int32_t>((*pixelsPtr)[j][1]),
                                0};
                            r.imageExtent = {1u, 1u, 1u};
                            regions.push_back(r);
                        }
                        ctx.copyImageToBuffer(sources[a].first, d.dst, regions);
                    }
                }

                if (d.hasIndirect) {
                    const rhi::BufferCopyRegion cntCopy{0u, d.countsOffset, 8u};
                    ctx.copyBuffer(d.countsSrc, d.dst, std::span{&cntCopy, 1u});
                    if (d.cmdCount > 0u) {
                        const std::uint64_t wantBytes =
                            std::uint64_t{d.cmdCount} * sizeof(render::SceneDrawCommand);
                        const std::uint64_t copyBytes =
                            (std::min)(ctx.bufferSize(d.cmdsSrc), wantBytes);
                        if (copyBytes > 0u) {
                            const rhi::BufferCopyRegion cmdCopy{0u, d.cmdsOffset, copyBytes};
                            ctx.copyBuffer(d.cmdsSrc, d.dst, std::span{&cmdCopy, 1u});
                        }
                    }
                }
            }));
    }

    // Optional lightweight async 8B indirect count readback for benchmark telemetry.
    std::optional<std::uint32_t> asyncCountsSlot;
    if (m_impl->readIndirectCounts && useGpuCull && sceneOut && sceneOut->visible.has_value() &&
        slot.indirectCountsReadback.valid()) {
        const render::RgBuffer dstCounts = graph.importBuffer(
            "AsyncIndirectCountsDst",
            m_impl->device->buffers(),
            slot.indirectCountsReadback,
            render::RgBufferSyncState{},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
        struct AsyncCountsData {
            render::RgTransferBuffer src{};
            render::RgTransferBuffer dst{};
        };
        static_cast<void>(graph.addTransferPass<AsyncCountsData>(
            "IndirectCountsReadback",
            [&](render::TransferPassBuilder& b, AsyncCountsData& d) {
                b.markSideEffect();
                d.src = b.readBuffer(sceneOut->visible->counts);
                d.dst = b.writeBuffer(dstCounts).token;
            },
            [](render::TransferContext& ctx, const AsyncCountsData& d) {
                const rhi::BufferCopyRegion region{0u, 0u, 8u};
                ctx.copyBuffer(d.src, d.dst, std::span{&region, 1u});
            }));
        asyncCountsSlot = slotIdx;
    }

    const auto recordSubmitStart = std::chrono::steady_clock::now();
    auto submitted = m_impl->renderer->endFrame(m_impl->swapchain.get());
    if (!submitted) {
        if (captureBuf.valid()) {
            static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
        }
        return std::unexpected(submitted.error());
    }

    auto presented = m_impl->swapchain->present(acquired->imageIndex);
    acquireGuard.disarm();
    const auto cpuEnd = std::chrono::steady_clock::now();

    if (!presented) {
        if (captureBuf.valid()) {
            static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
        }
        return std::unexpected(presented.error());
    }
    if (*presented == rhi::SwapchainStatus::OutOfDate) {
        if (captureBuf.valid()) {
            static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
        }
        return rhi::PresentStatus::Retry;
    }

    ++m_impl->presentedFrameCounter;
    m_impl->lastCpu = rhi::CpuFrameTimings{};
    m_impl->lastCpu.frameNumber = m_impl->presentedFrameCounter;
    m_impl->lastCpu.cullMs = cpuCullMs;
    m_impl->lastCpu.recordSubmitMs =
        std::chrono::duration<double, std::milli>(cpuEnd - recordSubmitStart).count();
    m_impl->lastCpu.totalCpuMs =
        std::chrono::duration<double, std::milli>(cpuEnd - cpuStart).count();
    m_impl->lastCpu.visibleCount = cpuVisibleCount;
    m_impl->lastCpu.drawCount = cpuDrawCount;
    m_impl->lastCpu.overflowed = cpuOverflowed;

    m_impl->pendingTimingMeta.push_back(
        FrameTimingMeta{
            *frameIdx,
            m_impl->presentedFrameCounter,
            cpuVisibleCount,
            cpuDrawCount,
            cpuOverflowed,
            asyncCountsSlot,
            m_impl->indirectCapacity});
    if (m_impl->pendingTimingMeta.size() > 64u) {
        m_impl->pendingTimingMeta.erase(m_impl->pendingTimingMeta.begin());
    }

    if (captureBuf.valid() && screenshot != nullptr) {
        auto waited = m_impl->device->queues().wait(*submitted);
        if (!waited) {
            static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
            return std::unexpected(waited.error());
        }

        screenshot->width = acquired->extent.width;
        screenshot->height = acquired->extent.height;
        screenshot->rgba.resize(static_cast<std::size_t>(rgbaBytes));
        if (auto read = m_impl->device->buffers().read(
                captureBuf, 0u, std::as_writable_bytes(std::span{screenshot->rgba}));
            !read) {
            static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
            return std::unexpected(read.error());
        }
        if (isBgraFormat(acquired->format)) {
            for (std::size_t i = 0u; i + 3u < screenshot->rgba.size(); i += 4u) {
                std::swap(screenshot->rgba[i], screenshot->rgba[i + 2u]);
            }
        }

        if (captureProbes) {
            auto& raw = screenshot->rawProbes.emplace();
            raw.sampleStrideBytes = m_impl->probeLayout.sampleStrideBytes;
            raw.attachmentByteOffsets = m_impl->probeLayout.attachmentByteOffsets;
            raw.pixels = std::move(probePixels);
            raw.includesHdr = true;
            raw.extentWidth = sceneExtent.width;
            raw.extentHeight = sceneExtent.height;
            raw.bytes.resize(static_cast<std::size_t>(probeBytes));
            if (auto read = m_impl->device->buffers().read(captureBuf, probeOffset, raw.bytes);
                !read) {
                static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
                return std::unexpected(read.error());
            }
        } else if (
            !m_impl->probeLayout.normalizedCoords.empty() &&
            m_impl->probeLayout.sampleStrideBytes > 0u) {
            // Empty-scene GBuffer capture: synthesize zero-depth probe samples matching clear
            // state.
            auto& raw = screenshot->rawProbes.emplace();
            raw.sampleStrideBytes = m_impl->probeLayout.sampleStrideBytes;
            raw.attachmentByteOffsets = m_impl->probeLayout.attachmentByteOffsets;
            raw.includesHdr = true;
            raw.extentWidth = acquired->extent.width;
            raw.extentHeight = acquired->extent.height;
            raw.pixels.reserve(m_impl->probeLayout.normalizedCoords.size());
            for (const auto& uv : m_impl->probeLayout.normalizedCoords) {
                const auto px = static_cast<std::uint32_t>(std::clamp(
                    std::floor(uv[0] * static_cast<float>(acquired->extent.width)),
                    0.F,
                    static_cast<float>(acquired->extent.width - 1u)));
                const auto py = static_cast<std::uint32_t>(std::clamp(
                    std::floor(uv[1] * static_cast<float>(acquired->extent.height)),
                    0.F,
                    static_cast<float>(acquired->extent.height - 1u)));
                raw.pixels.push_back({px, py});
            }
            raw.bytes.assign(
                static_cast<std::size_t>(raw.sampleStrideBytes) * raw.pixels.size(), std::byte{0});
        }

        if (captureIndirect) {
            std::array<std::uint32_t, 2> counts{};
            if (auto read = m_impl->device->buffers().read(
                    captureBuf, indirectCountsOffset, std::as_writable_bytes(std::span{counts}));
                !read) {
                static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
                return std::unexpected(read.error());
            }
            const std::uint32_t emitted = (std::min)(counts[1], indirectReadCap);
            auto& vis = screenshot->indirect.emplace();
            vis.visible =
                (!useGpuCull && cpuVisibleCount.has_value()) ? *cpuVisibleCount : counts[0];
            vis.drawnIds.clear();
            if (emitted > 0u) {
                std::vector<render::SceneDrawCommand> cmds(emitted);
                if (auto read = m_impl->device->buffers().read(
                        captureBuf, indirectCmdsOffset, std::as_writable_bytes(std::span{cmds}));
                    !read) {
                    static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
                    return std::unexpected(read.error());
                }
                const auto objectIds = m_impl->scene->objectIds();
                vis.drawnIds.reserve(emitted);
                for (const auto& cmd : cmds) {
                    if (cmd.firstInstance < objectIds.size()) {
                        vis.drawnIds.push_back(objectIds[cmd.firstInstance]);
                    }
                }
                std::ranges::sort(vis.drawnIds);
            }
        }

        static_cast<void>(m_impl->device->buffers().destroy(captureBuf));
    }

    return rhi::PresentStatus::Presented;
}

std::expected<void, core::Error>
RuntimeRenderer::replaceStaticScene(const render::StaticRenderInput& input, bool verifyRollback) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (verifyRollback) {
#ifdef AR_ENABLE_TEST_HOOKS
        render::detail::failNextSceneUploadForTesting();
#else
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "verifyRollback requires AR_ENABLE_TEST_HOOKS"));
#endif
    }
    auto candidate = render::SceneResources::create(*m_impl->device, input, m_impl->scene);
    if (!candidate) {
        core::Error err = candidate.error();
        if (verifyRollback) {
            err.category = core::ErrorCategory::OutputFailed;
            err.stage = core::ErrorStage::Output;
            err.message = "injected failure after first candidate mesh upload";
        }
        if (m_impl->diagnostics) {
            static_cast<void>(m_impl->diagnostics->emit(
                {verifyRollback ? core::LogLevel::Info : core::LogLevel::Warning,
                 "rhi",
                 "rhi.static-scene.rollback",
                 err.message,
                 std::nullopt}));
        }
        return std::unexpected(std::move(err));
    }
    m_impl->scene = std::move(*candidate);
    m_impl->camera = input.camera;
    ++m_impl->staticSceneUploads;
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::setCamera(const render::StaticCamera& camera) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (auto valid = buildCameraData(camera, {1u, 1u}); !valid) {
        return std::unexpected(valid.error());
    }
    m_impl->camera = camera;
    return {};
}

std::expected<void, core::Error>
RuntimeRenderer::setDirectionalLighting(const rhi::DirectionalLightingState& state) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    m_impl->lightingState = state;
    if (m_impl->diagnostics) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.lighting.directional",
             state.shadowEnabled ? "directional lighting updated (shadows=on)"
                                 : "directional lighting updated (shadows=off)",
             std::nullopt}));
    }
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::setExposureEV(float exposureEV) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (!std::isfinite(exposureEV)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "exposureEV must be finite"));
    }
    m_impl->exposureEV = exposureEV;
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::setDebugView(rhi::DebugViewMode mode) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (static_cast<std::uint32_t>(mode) >= rhi::kDebugViewModeCount) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unsupported debug view mode"));
    }
    if (mode == rhi::DebugViewMode::ShadowDepth && !m_impl->shadowsEnabled) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "shadow_depth debug view requires enabled directional shadows"));
    }
    m_impl->debugView = mode;
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::setSceneOutputMode(rhi::SceneOutputMode mode) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    m_impl->outputMode = mode;
    return {};
}

rhi::SceneOutputMode RuntimeRenderer::sceneOutputMode() const noexcept {
    return m_impl->outputMode;
}

std::expected<rhi::ViewportSnapshot, core::Error>
RuntimeRenderer::configureViewport(rhi::ViewportRequest request) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (request.width == 0u || request.height == 0u) {
        if (m_impl->viewportColor.valid()) {
            static_cast<void>(m_impl->device->images().destroy(m_impl->viewportColor));
            m_impl->viewportColor = {};
        }
        m_impl->viewportSnap = rhi::ViewportSnapshot{};
        return m_impl->viewportSnap;
    }
    if (m_impl->viewportSnap.available && m_impl->viewportSnap.width == request.width &&
        m_impl->viewportSnap.height == request.height && m_impl->viewportColor.valid()) {
        return m_impl->viewportSnap;
    }

    rhi::ImageDesc desc{};
    desc.type = rhi::ImageType::Image2D;
    desc.format = rhi::Format::Rgba8Srgb;
    desc.width = request.width;
    desc.height = request.height;
    desc.mipLevels = 1u;
    desc.arrayLayers = 1u;
    desc.usage =
        rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferSrc;
    desc.debugName = "EditorViewportColor";
    auto img = m_impl->device->images().create(desc);
    if (!img) {
        return std::unexpected(img.error());
    }
    if (m_impl->viewportColor.valid()) {
        static_cast<void>(m_impl->device->images().destroy(m_impl->viewportColor));
    }
    m_impl->viewportColor = *img;
    ++m_impl->viewportGeneration;
    const auto gen32 = static_cast<std::uint32_t>(m_impl->viewportGeneration & 0xffffffffu);
    m_impl->viewportSnap = rhi::ViewportSnapshot{
        rhi::OverlayTextureId{rhi::kOverlayViewportTextureIndex, gen32 == 0u ? 1u : gen32},
        m_impl->viewportGeneration,
        request.width,
        request.height,
        true};
    return m_impl->viewportSnap;
}

rhi::ViewportSnapshot RuntimeRenderer::viewportSnapshot() const noexcept {
    return m_impl->viewportSnap;
}

std::expected<void, core::Error>
RuntimeRenderer::uploadOverlayFont(const rhi::OverlayFontAtlas& atlas) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    const std::size_t expectedBytes =
        static_cast<std::size_t>(atlas.width) * static_cast<std::size_t>(atlas.height) * 4u;
    if (atlas.width == 0u || atlas.height == 0u || atlas.rgba.size() != expectedBytes) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "overlay font atlas dimensions or byte size invalid"));
    }

    rhi::ImageDesc desc{};
    desc.type = rhi::ImageType::Image2D;
    desc.format = rhi::Format::Rgba8Unorm;
    desc.width = atlas.width;
    desc.height = atlas.height;
    desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    desc.debugName = "OverlayFontAtlas";
    auto img = m_impl->device->images().create(desc);
    if (!img) {
        return std::unexpected(img.error());
    }
    if (auto uploaded =
            uploadRgbaImage(*m_impl->device, *img, atlas.width, atlas.height, atlas.rgba);
        !uploaded) {
        static_cast<void>(m_impl->device->images().destroy(*img));
        return uploaded;
    }
    auto& slot = m_impl->overlayTextures[rhi::kOverlayFontTextureIndex];
    if (slot.image.valid()) {
        static_cast<void>(m_impl->device->images().destroy(slot.image));
    }
    slot.image = *img;
    slot.generation = 1u;
    slot.decodeTexelSrgb = false;
    slot.occupied = true;
    m_impl->fontUploaded = true;
    return {};
}

std::expected<rhi::OverlayTextureId, core::Error>
RuntimeRenderer::registerOverlayTexture(const rhi::OverlayTextureDesc& desc) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    const std::size_t expectedBytes =
        static_cast<std::size_t>(desc.width) * static_cast<std::size_t>(desc.height) * 4u;
    if (desc.width == 0u || desc.height == 0u || desc.rgba.size() != expectedBytes) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "overlay texture dimensions or byte size invalid"));
    }

    std::uint32_t freeSlot = rhi::kOverlayTextureCapacity;
    for (std::uint32_t i = rhi::kOverlayUserTextureBaseIndex; i < rhi::kOverlayTextureCapacity;
         ++i) {
        if (!m_impl->overlayTextures[i].occupied) {
            freeSlot = i;
            break;
        }
    }
    if (freeSlot == rhi::kOverlayTextureCapacity) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "overlay user texture registry is full"));
    }

    rhi::ImageDesc imgDesc{};
    imgDesc.type = rhi::ImageType::Image2D;
    imgDesc.format = desc.srgb ? rhi::Format::Rgba8Srgb : rhi::Format::Rgba8Unorm;
    imgDesc.width = desc.width;
    imgDesc.height = desc.height;
    imgDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    imgDesc.debugName = "OverlayUserTexture";
    auto img = m_impl->device->images().create(imgDesc);
    if (!img) {
        return std::unexpected(img.error());
    }
    if (auto uploaded = uploadRgbaImage(*m_impl->device, *img, desc.width, desc.height, desc.rgba);
        !uploaded) {
        static_cast<void>(m_impl->device->images().destroy(*img));
        return std::unexpected(uploaded.error());
    }

    auto& entry = m_impl->overlayTextures[freeSlot];
    entry.image = *img;
    entry.generation = (entry.generation + 1u == 0u) ? 1u : (entry.generation + 1u);
    entry.decodeTexelSrgb = false;
    entry.occupied = true;
    return rhi::OverlayTextureId{freeSlot, entry.generation};
}

std::expected<void, core::Error>
RuntimeRenderer::unregisterOverlayTexture(rhi::OverlayTextureId id) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (id.index < rhi::kOverlayUserTextureBaseIndex || id.index >= rhi::kOverlayTextureCapacity ||
        !id.valid()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid overlay user texture id"));
    }
    auto& entry = m_impl->overlayTextures[id.index];
    if (!entry.occupied || entry.generation != id.generation) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "stale or unregistered overlay texture id"));
    }
    if (entry.image.valid()) {
        static_cast<void>(m_impl->device->images().destroy(entry.image));
        entry.image = {};
    }
    entry.occupied = false;
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::replaceEnvironment(
    const rhi::EnvironmentUpload& upload,
    bool verifyRollback,
    std::optional<rhi::SkySettings> atomicSkySettings) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (atomicSkySettings) {
        if (!std::isfinite(atomicSkySettings->intensity) || atomicSkySettings->intensity < 0.F ||
            !std::isfinite(atomicSkySettings->rotationRadians)) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "invalid sky settings"));
        }
    }

    if (verifyRollback) {
#ifdef AR_ENABLE_TEST_HOOKS
        render::detail::failNextEnvironmentUploadForTesting();
#else
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "verifyRollback requires AR_ENABLE_TEST_HOOKS"));
#endif
    }

    auto candidate = render::EnvironmentResources::create(*m_impl->device, upload);
    if (!candidate) {
        if (m_impl->diagnostics) {
            static_cast<void>(m_impl->diagnostics->emit(
                {verifyRollback ? core::LogLevel::Info : core::LogLevel::Warning,
                 "rhi",
                 "rhi.environment.rollback",
                 candidate.error().message,
                 std::nullopt}));
        }
        return std::unexpected(candidate.error());
    }

    m_impl->environment = std::move(*candidate);
    if (atomicSkySettings) {
        m_impl->skySettings = *atomicSkySettings;
    }
    if (m_impl->diagnostics) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.environment.ready",
             "published environment IBL resources",
             std::nullopt}));
    }
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::setSkySettings(const rhi::SkySettings& settings) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (!std::isfinite(settings.intensity) || settings.intensity < 0.F ||
        !std::isfinite(settings.rotationRadians)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "sky settings intensity must be non-negative finite and rotation must be finite"));
    }
    m_impl->skySettings = settings;
    return {};
}

rhi::SkySettings RuntimeRenderer::activeSkySettings() const noexcept {
    return m_impl->skySettings;
}

rhi::PresentMode RuntimeRenderer::activePresentMode() const noexcept {
    return m_impl->swapchain ? m_impl->swapchain->presentMode() : rhi::PresentMode::Fifo;
}

rhi::CpuFrameTimings RuntimeRenderer::lastCpuTimings() const noexcept {
    return m_impl->lastCpu;
}

rhi::GpuFrameTimings RuntimeRenderer::latestGpuTimings() const noexcept {
    return m_impl->latestGpu;
}

std::vector<rhi::GpuFrameTimings> RuntimeRenderer::takeCompletedGpuTimings() {
    if (!m_impl->closed && m_impl->renderer) {
        m_impl->recordHarvestedGpuTiming(m_impl->renderer->harvestGpuTimings());
    }
    std::vector<rhi::GpuFrameTimings> out;
    out.swap(m_impl->completedGpu);
    return out;
}

std::expected<std::vector<rhi::GpuFrameTimings>, core::Error>
RuntimeRenderer::drainCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->device || !m_impl->renderer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (auto idle = m_impl->device->waitIdle(); !idle) {
        return std::unexpected(idle.error());
    }
    m_impl->recordHarvestedGpuTiming(m_impl->renderer->harvestGpuTimings());
    std::vector<rhi::GpuFrameTimings> out;
    out.swap(m_impl->completedGpu);
    return out;
}

bool RuntimeRenderer::shadowMappingEnabled() const noexcept {
    return m_impl->shadowsEnabled;
}

std::uint64_t RuntimeRenderer::staticSceneUploadCount() const noexcept {
    return m_impl->staticSceneUploads;
}

rhi::CloseResult RuntimeRenderer::close() {
    if (m_impl->closed) {
        return m_impl->cachedClose;
    }
    rhi::CloseResult result{};
    if (m_impl->renderer) {
        if (auto closed = m_impl->renderer->close(); !closed) {
            result.errors.push_back(closed.error());
        }
        m_impl->renderer.reset();
    }
    m_impl->destroyOwnedGpuResources();
    if (m_impl->swapchain) {
        m_impl->swapchain->close();
        m_impl->swapchain.reset();
    }
    if (m_impl->device) {
        const rhi::CloseResult devClose = m_impl->device->close();
        result.errors.insert(result.errors.end(), devClose.errors.begin(), devClose.errors.end());
        result.residualResources = devClose.residualResources;
        result.resourcesReleased = result.errors.empty() && devClose.resourcesReleased;
        m_impl->device.reset();
    } else {
        result.resourcesReleased = result.errors.empty();
    }
    m_impl->cachedClose = result;
    m_impl->closed = true;
    return m_impl->cachedClose;
}

#ifdef AR_ENABLE_TEST_HOOKS
void failNextPresentAfterAcquireForTesting() noexcept {
    gFailNextPresentAfterAcquire.store(true, std::memory_order_relaxed);
}
#endif

} // namespace ar::runtime::detail
