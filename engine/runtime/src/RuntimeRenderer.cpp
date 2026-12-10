#include "RuntimeRenderer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>
#include <utility>

#include <glm/mat4x4.hpp>

#include "core/Profile.h"
#include "render/EnvironmentResources.h"
#include "render/FrameCapture.h"
#include "render/FrameTelemetry.h"
#include "render/OverlayResources.h"
#include "render/PresentationSpec.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"
#include "render/ViewPreparation.h"
#include "render/ViewportTargets.h"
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

std::expected<void, core::Error> uploadRgba8Image(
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

std::expected<rhi::BufferHandle, core::Error> createAndUploadBuffer(
    rhi::Device& device,
    rhi::BufferUsage usage,
    std::span<const std::byte> data,
    const char* debugName) {
    auto buffer = device.buffers().create(
        rhi::BufferDesc{
            data.size(),
            usage | rhi::BufferUsage::TransferDst,
            rhi::MemoryDomain::DeviceLocal,
            debugName});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    if (auto staged = device.staging().stageBufferCopy(*buffer, 0u, data); !staged) {
        static_cast<void>(device.buffers().destroy(*buffer));
        return std::unexpected(staged.error());
    }
    auto sync = device.staging().flushCopies();
    if (!sync) {
        static_cast<void>(device.buffers().destroy(*buffer));
        return std::unexpected(sync.error());
    }
    if (auto waited = device.queues().wait(*sync); !waited) {
        static_cast<void>(device.buffers().destroy(*buffer));
        return std::unexpected(waited.error());
    }
    return *buffer;
}

std::expected<void, core::Error> verifyBindingSamplePixel(
    const render::CaptureResult& result,
    std::array<std::uint8_t, 3> expectedRgb,
    std::string_view label) {
    if (result.width == 0u || result.height == 0u ||
        result.rgba.size() < std::size_t{result.width} * result.height * 4u) {
        return std::unexpected(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            std::string("binding retirement capture missing RGBA data for ") + std::string(label)));
    }
    const std::size_t x = (std::size_t{result.width} * 3u) / 8u;
    const std::size_t y = std::size_t{result.height} / 2u;
    const std::size_t idx = (y * result.width + x) * 4u;
    for (std::size_t c = 0u; c < 3u; ++c) {
        if (std::abs(static_cast<int>(result.rgba[idx + c]) - static_cast<int>(expectedRgb[c])) >
            4) {
            return std::unexpected(makeError(
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                std::string("binding retirement pixel mismatch for ") + std::string(label) +
                    ": got (" + std::to_string(result.rgba[idx]) + "," +
                    std::to_string(result.rgba[idx + 1u]) + "," +
                    std::to_string(result.rgba[idx + 2u]) + ")"));
        }
    }
    return {};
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

} // namespace

struct RuntimeRenderer::Impl {
    core::DiagnosticSession* diagnostics = nullptr;
    rhi::QueryConfig query{};
    rhi::CapabilityReport report{};
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<rhi::Swapchain> swapchain;
    std::unique_ptr<render::Renderer> renderer;
    render::TrianglePass triangle;
    render::StaticPreviewPass preview;
    struct BindingSampleState {
        render::BindingSamplePass pass;
        rhi::ImageHandle stripesImage{};
        rhi::ImageHandle blueImage{};
        rhi::ImageViewHandle stripesView{};
        rhi::ImageViewHandle blueView{};
        rhi::BindingInfo stripesPrimary{};
        rhi::BindingInfo stripesSecondary{};
        rhi::BindingInfo bluePrimary{};
        rhi::BindingInfo replacementSlot1{};
        rhi::BindingInfo activeSlot1{};
        rhi::ImageHandle activeSlot1Image{};
        std::vector<render::CaptureTicket> deferredCaptures;
        std::uint32_t presentedFrames = 0u;
        std::uint32_t retirementWaits = 0u;
        bool retirementExecuted = false;
        bool retirementVerified = false;
        bool active = false;
    } bindingSample;
    struct GpuDrivenDemoState {
        render::GpuDrivenDemoPass pass;
        rhi::BufferHandle planesBuffer{};
        rhi::BufferHandle objectsBuffer{};
        rhi::BufferHandle verticesBuffer{};
        std::uint32_t objectCount = 0u;
        std::uint32_t capacity = 0u;
        bool active = false;
    } gpuDrivenDemo;
    render::ViewportTargets viewportTargets;
    render::OverlayResources overlayResources;
    render::FrameCapture frameCapture;
    render::FrameTelemetry frameTelemetry;

    std::shared_ptr<render::RenderWorld> world;

    rhi::AttachmentProbeLayout probeLayout = render::defaultGBufferProbeLayout();
    std::uint64_t staticSceneUploads = 0u;
    render::WorldUploadStats lastWorldUpdate{};

    bool shadowsEnabled = false;
    std::uint32_t shadowResolution = 2048u;
    rhi::StaticCullMode cullMode = rhi::StaticCullMode::GpuCompute;
    std::uint32_t indirectCapacity = UINT32_MAX;
    bool readIndirectCounts = false;
    bool screenshotEnabled = false;
    bool swapchainUnrecoverable = false;
    bool swapchainSuboptimal = false;
    bool closed = false;
    rhi::CloseResult cachedClose{};

    void destroyOwnedGpuResources() noexcept {
        if (!device) {
            return;
        }
        for (auto& ticket : bindingSample.deferredCaptures) {
            frameCapture.discardSubmitted(*device, ticket);
        }
        bindingSample.deferredCaptures.clear();
        bindingSample.pass.release(device->binding());
        const auto unregisterBinding = [&](rhi::BindingInfo& info) noexcept {
            if (info.handle.valid()) {
                device->binding().unregister(info.handle);
                info = {};
            }
        };
        unregisterBinding(bindingSample.stripesPrimary);
        unregisterBinding(bindingSample.stripesSecondary);
        unregisterBinding(bindingSample.bluePrimary);
        unregisterBinding(bindingSample.replacementSlot1);
        bindingSample.activeSlot1 = {};
        bindingSample.activeSlot1Image = {};
        if (bindingSample.stripesImage.valid()) {
            static_cast<void>(device->images().destroy(bindingSample.stripesImage));
            bindingSample.stripesImage = {};
            bindingSample.stripesView = {};
        }
        if (bindingSample.blueImage.valid()) {
            static_cast<void>(device->images().destroy(bindingSample.blueImage));
            bindingSample.blueImage = {};
            bindingSample.blueView = {};
        }
        bindingSample.active = false;
        if (gpuDrivenDemo.planesBuffer.valid()) {
            static_cast<void>(device->buffers().destroy(gpuDrivenDemo.planesBuffer));
            gpuDrivenDemo.planesBuffer = {};
        }
        if (gpuDrivenDemo.objectsBuffer.valid()) {
            static_cast<void>(device->buffers().destroy(gpuDrivenDemo.objectsBuffer));
            gpuDrivenDemo.objectsBuffer = {};
        }
        if (gpuDrivenDemo.verticesBuffer.valid()) {
            static_cast<void>(device->buffers().destroy(gpuDrivenDemo.verticesBuffer));
            gpuDrivenDemo.verticesBuffer = {};
        }
        gpuDrivenDemo.active = false;
        preview.release(device->binding());
        viewportTargets.release(*device);
        overlayResources.release(*device);
        frameTelemetry.release(*device);
        world.reset();
    }
};

RuntimeRenderer::RuntimeRenderer(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

RuntimeRenderer::~RuntimeRenderer() {
    static_cast<void>(close());
}

bool RuntimeRenderer::supportsStaticPreview(
    const RuntimeConfig& config, const rhi::QueryConfig& query) {
    if (!query.triangleShaders) {
        return false;
    }
    try {
        const auto directory = resolveShaderDirectory(config.shaderDirectory);
        // A legacy-only deployment remains valid through its original entry.
        for (const char* name :
             {"shader-manifest.json",
              "render_static_preview.vert.spv",
              "render_static_preview.frag.spv"}) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(directory / name, ec) || ec) {
                return false;
            }
        }
        const auto matches = [&](const char* name, const std::vector<std::uint32_t>& words) {
            std::ifstream file(directory / name, std::ios::binary | std::ios::ate);
            if (!file ||
                file.tellg() != static_cast<std::streamoff>(words.size() * sizeof(std::uint32_t))) {
                return false;
            }
            std::vector<std::uint32_t> stored(words.size());
            return bool(file.seekg(0).read(
                       reinterpret_cast<char*>(stored.data()),
                       static_cast<std::streamsize>(stored.size() * sizeof(std::uint32_t)))) &&
                   stored == words;
        };
        return matches("static_scene.vert.spv", query.triangleShaders->vertex) &&
               matches("static_scene.frag.spv", query.triangleShaders->fragment);
    } catch (const std::filesystem::filesystem_error&) {
        return false;
    }
}

bool RuntimeRenderer::supportsBindingSample(
    const RuntimeConfig& config, const rhi::QueryConfig& query) {
    if (!query.triangleShaders) {
        return false;
    }
    try {
        const auto directory = resolveShaderDirectory(config.shaderDirectory);
        for (const char* name :
             {"shader-manifest.json",
              "render_binding_sample.vert.spv",
              "render_binding_sample.frag.spv"}) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(directory / name, ec) || ec) {
                return false;
            }
        }
        const auto matches = [&](const char* name, const std::vector<std::uint32_t>& words) {
            std::ifstream file(directory / name, std::ios::binary | std::ios::ate);
            if (!file ||
                file.tellg() != static_cast<std::streamoff>(words.size() * sizeof(std::uint32_t))) {
                return false;
            }
            std::vector<std::uint32_t> stored(words.size());
            return bool(file.seekg(0).read(
                       reinterpret_cast<char*>(stored.data()),
                       static_cast<std::streamsize>(stored.size() * sizeof(std::uint32_t)))) &&
                   stored == words;
        };
        return matches("set_binding.vert.spv", query.triangleShaders->vertex) &&
               matches("set_binding.frag.spv", query.triangleShaders->fragment);
    } catch (const std::filesystem::filesystem_error&) {
        return false;
    }
}

bool RuntimeRenderer::supportsGpuDrivenDemo(
    const RuntimeConfig& config, const rhi::QueryConfig& query) {
    if (!query.triangleShaders || !query.gpuDriven) {
        return false;
    }
    const auto& gd = *query.gpuDriven;
    if (gd.planes.size() != 96u || gd.objects.empty() || (gd.objects.size() % 32u) != 0u ||
        gd.positions.size() < 9u || (gd.positions.size() % 3u) != 0u) {
        return false;
    }
    try {
        const auto directory = resolveShaderDirectory(config.shaderDirectory);
        for (const char* name :
             {"shader-manifest.json",
              "render_gpu_driven_cull.comp.spv",
              "render_gpu_driven_draw.vert.spv",
              "render_gpu_driven_draw.frag.spv"}) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(directory / name, ec) || ec) {
                return false;
            }
        }
        const auto matches = [&](const char* name, const std::vector<std::uint32_t>& words) {
            std::ifstream file(directory / name, std::ios::binary | std::ios::ate);
            if (!file ||
                file.tellg() != static_cast<std::streamoff>(words.size() * sizeof(std::uint32_t))) {
                return false;
            }
            std::vector<std::uint32_t> stored(words.size());
            return bool(file.seekg(0).read(
                       reinterpret_cast<char*>(stored.data()),
                       static_cast<std::streamsize>(stored.size() * sizeof(std::uint32_t)))) &&
                   stored == words;
        };
        return matches("gpu_cull.comp.spv", gd.compute) &&
               matches("gpu_draw.vert.spv", query.triangleShaders->vertex) &&
               matches("gpu_draw.frag.spv", query.triangleShaders->fragment);
    } catch (const std::filesystem::filesystem_error&) {
        return false;
    }
}

std::optional<core::Error> validateQueryConfig(const rhi::QueryConfig& config) {
    const auto validSpirv = [](const auto& words) {
        return words.size() >= 5u && words.front() == 0x07230203u;
    };
    const std::uint32_t version = config.requestedApi;
    const std::uint32_t major = (version >> 22u) & 0x7Fu;
    const std::uint32_t minor = (version >> 12u) & 0x3FFu;
    if (version == 0u || (version >> 29u) != 0u || major != 1u || minor > 4u) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "requested_api must name a valid Vulkan 1.x (<= 1.4) version");
    }
    if (config.createGraphicsDevice && version < rhi::makeApiVersion(1, 3)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "a graphics device requires a Vulkan API request of at least 1.3");
    }
    if (config.enableSetBinding && config.enableDescriptorHeap) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "descriptor set binding and descriptor heap cannot be enabled together");
    }
    if (config.enableDescriptorHeap &&
        (!config.createGraphicsDevice || version < rhi::kApiVersion1_4)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "descriptor heap requires a Vulkan 1.4 graphics device");
    }
    if (config.enableDescriptorHeap && config.presentation &&
        (!config.enableGBuffer || !config.enableStaticScene)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "descriptor heap presentation requires GBuffer and static scene");
    }
    if (config.staticIndirect) {
        const auto& si = *config.staticIndirect;
        const bool badSpirv =
            (!si.graphics.vertex.empty() && !validSpirv(si.graphics.vertex)) ||
            (!si.graphics.fragment.empty() && !validSpirv(si.graphics.fragment)) ||
            (!si.compute.empty() && !validSpirv(si.compute));
        if (!config.enableGBuffer || !config.enableStaticScene || badSpirv) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "static indirect requires GBuffer, static scene and valid SPIR-V");
        }
    }
    if (config.deferredLighting) {
        const auto& lighting = *config.deferredLighting;
        const bool badSpirv =
            (!lighting.vertex.empty() && !validSpirv(lighting.vertex)) ||
            (!lighting.directFragment.empty() && !validSpirv(lighting.directFragment)) ||
            (!lighting.displayFragment.empty() && !validSpirv(lighting.displayFragment));
        if (!config.enableGBuffer || badSpirv || !std::isfinite(lighting.exposureEV) ||
            std::abs(lighting.exposureEV) > 16.F) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "deferred lighting requires GBuffer, valid SPIR-V and EV in [-16, 16]");
        }
        if (!lighting.skyboxFragment.empty() &&
            (!lighting.environmentLighting || !validSpirv(lighting.skyboxFragment))) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "skybox pass requires environment lighting and valid fragment SPIR-V");
        }
        if (lighting.shadow) {
            const auto& sh = *lighting.shadow;
            const bool pow2 = sh.resolution >= 256u && sh.resolution <= 4096u &&
                              (sh.resolution & (sh.resolution - 1u)) == 0u;
            const bool hasLegacyIndirect =
                config.staticIndirect.has_value() && !config.staticIndirect->compute.empty();
            const bool badShadowSpirv =
                (!sh.directVertex.empty() && !validSpirv(sh.directVertex)) ||
                (hasLegacyIndirect && !validSpirv(sh.indirectVertex)) ||
                (!sh.indirectVertex.empty() && !validSpirv(sh.indirectVertex));
            if (!pow2 || badShadowSpirv || !std::isfinite(sh.normalBias) || sh.normalBias < 0.F ||
                !std::isfinite(sh.depthBias) || sh.depthBias < 0.F ||
                !std::isfinite(sh.pcfRadiusTexels) || sh.pcfRadiusTexels < 0.F) {
                return makeError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "invalid shadow map configuration");
            }
        }
    }
    if (config.presentationSpec && config.presentationSpec->buildDisplayPush) {
        const auto probe = config.presentationSpec->buildDisplayPush(rhi::DisplayPushParams{});
        if (probe.size > 20u) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "display push constant size exceeds 20-byte contract");
        }
    }
    if (config.presentation &&
        (!config.createGraphicsDevice || config.presentation->windowHandle == nullptr ||
         config.presentation->width == 0u || config.presentation->height == 0u)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "presentation requires a graphics device and a nonempty window");
    }
    return std::nullopt;
}

std::expected<std::unique_ptr<RuntimeRenderer>, rhi::QueryFailure> RuntimeRenderer::open(
    const RuntimeConfig& config,
    const rhi::QueryConfig& query,
    core::DiagnosticSession& diagnostics) {
    if (auto invalid = validateQueryConfig(query)) {
        rhi::QueryFailure failure{};
        failure.error = std::move(*invalid);
        failure.report.result = resultKindFor(failure.error.category);
        return std::unexpected(std::move(failure));
    }
    auto impl = std::make_unique<Impl>();
    impl->diagnostics = &diagnostics;
    impl->query = query;
    impl->screenshotEnabled = query.enableScreenshot;
    if (query.presentationSpec) {
        impl->probeLayout = query.presentationSpec->probes;
    }
    if (query.deferredLighting && query.deferredLighting->shadow) {
        impl->shadowsEnabled = true;
        impl->shadowResolution = query.deferredLighting->shadow->resolution;
    }
    if (!query.enableGBuffer && query.enableStaticScene) {
        impl->cullMode = rhi::StaticCullMode::CpuFrustum;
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

    const std::filesystem::path shaderDir =
        (query.enableGBuffer || query.enableStaticScene || query.enableSetBindingSample ||
         query.gpuDriven.has_value())
            ? resolveShaderDirectory(config.shaderDirectory)
            : std::filesystem::path{};
    auto renderer = render::Renderer::create(*impl->device, shaderDir);
    if (!renderer) {
        return std::unexpected(failAfterDevice(std::move(renderer.error())));
    }
    impl->renderer = std::move(*renderer);

    if (!query.enableGBuffer && !query.enableStaticScene && !query.enableSetBindingSample &&
        !query.gpuDriven && query.triangleShaders && impl->swapchain) {
        render::PassPrepareContext context(*impl->device);
        auto prepared = impl->triangle.prepare(
            context,
            impl->swapchain->format(),
            query.triangleShaders->vertex,
            query.triangleShaders->fragment);
        if (!prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
    }

    if (!query.enableGBuffer && query.gpuDriven && impl->swapchain) {
        render::PassPrepareContext context(*impl->device);
        if (auto prepared = impl->gpuDrivenDemo.pass.prepare(context, impl->swapchain->format());
            !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
        auto planesBuf = createAndUploadBuffer(
            *impl->device,
            rhi::BufferUsage::StorageBuffer,
            query.gpuDriven->planes,
            "GpuDrivenDemo/planes");
        if (!planesBuf) {
            return std::unexpected(failAfterDevice(std::move(planesBuf.error())));
        }
        impl->gpuDrivenDemo.planesBuffer = *planesBuf;

        auto objectsBuf = createAndUploadBuffer(
            *impl->device,
            rhi::BufferUsage::StorageBuffer,
            query.gpuDriven->objects,
            "GpuDrivenDemo/objects");
        if (!objectsBuf) {
            return std::unexpected(failAfterDevice(std::move(objectsBuf.error())));
        }
        impl->gpuDrivenDemo.objectsBuffer = *objectsBuf;

        auto verticesBuf = createAndUploadBuffer(
            *impl->device,
            rhi::BufferUsage::VertexBuffer,
            std::as_bytes(std::span{query.gpuDriven->positions}),
            "GpuDrivenDemo/vertices");
        if (!verticesBuf) {
            return std::unexpected(failAfterDevice(std::move(verticesBuf.error())));
        }
        impl->gpuDrivenDemo.verticesBuffer = *verticesBuf;
        impl->gpuDrivenDemo.objectCount =
            static_cast<std::uint32_t>(query.gpuDriven->objects.size() / 32u);
        impl->gpuDrivenDemo.capacity = impl->gpuDrivenDemo.objectCount;
        impl->gpuDrivenDemo.active = true;
    }

    if (!query.enableGBuffer && query.enableSetBindingSample && impl->swapchain) {
        render::PassPrepareContext context(*impl->device);
        if (auto prepared = impl->bindingSample.pass.prepare(context, impl->swapchain->format());
            !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
        auto stripesImg = impl->device->images().create(
            rhi::ImageDesc{
                rhi::ImageType::Image2D,
                rhi::Format::Rgba8Unorm,
                2u,
                1u,
                1u,
                1u,
                1u,
                rhi::SampleCount::Count1,
                rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst,
                "BindingSample/stripes"});
        if (!stripesImg) {
            return std::unexpected(failAfterDevice(std::move(stripesImg.error())));
        }
        impl->bindingSample.stripesImage = *stripesImg;

        auto blueImg = impl->device->images().create(
            rhi::ImageDesc{
                rhi::ImageType::Image2D,
                rhi::Format::Rgba8Unorm,
                1u,
                1u,
                1u,
                1u,
                1u,
                rhi::SampleCount::Count1,
                rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst,
                "BindingSample/blue"});
        if (!blueImg) {
            return std::unexpected(failAfterDevice(std::move(blueImg.error())));
        }
        impl->bindingSample.blueImage = *blueImg;

        constexpr std::array<std::uint8_t, 8> kStripesRgba{255u, 0u, 0u, 255u, 0u, 255u, 0u, 255u};
        constexpr std::array<std::uint8_t, 4> kBlueRgba{0u, 0u, 255u, 255u};
        if (auto up = uploadRgba8Image(
                *impl->device, impl->bindingSample.stripesImage, 2u, 1u, kStripesRgba);
            !up) {
            return std::unexpected(failAfterDevice(std::move(up.error())));
        }
        if (auto up =
                uploadRgba8Image(*impl->device, impl->bindingSample.blueImage, 1u, 1u, kBlueRgba);
            !up) {
            return std::unexpected(failAfterDevice(std::move(up.error())));
        }

        auto stripesView = impl->device->images().getDefaultView(impl->bindingSample.stripesImage);
        if (!stripesView) {
            return std::unexpected(failAfterDevice(std::move(stripesView.error())));
        }
        impl->bindingSample.stripesView = *stripesView;

        auto blueView = impl->device->images().getDefaultView(impl->bindingSample.blueImage);
        if (!blueView) {
            return std::unexpected(failAfterDevice(std::move(blueView.error())));
        }
        impl->bindingSample.blueView = *blueView;

        auto stripesPrimary = impl->device->binding().registerSampledImage(*stripesView);
        if (!stripesPrimary) {
            return std::unexpected(failAfterDevice(std::move(stripesPrimary.error())));
        }
        impl->bindingSample.stripesPrimary = *stripesPrimary;

        auto bluePrimary = impl->device->binding().registerSampledImage(*blueView);
        if (!bluePrimary) {
            return std::unexpected(failAfterDevice(std::move(bluePrimary.error())));
        }
        impl->bindingSample.bluePrimary = *bluePrimary;

        if (query.verifyBindingRetirement) {
            auto stripesSecondary = impl->device->binding().registerSampledImage(*stripesView);
            if (!stripesSecondary) {
                return std::unexpected(failAfterDevice(std::move(stripesSecondary.error())));
            }
            impl->bindingSample.stripesSecondary = *stripesSecondary;
        }
        impl->bindingSample.activeSlot1 = impl->bindingSample.stripesPrimary;
        impl->bindingSample.activeSlot1Image = impl->bindingSample.stripesImage;
        impl->bindingSample.active = true;
    }

    if (!query.enableGBuffer && query.enableStaticScene && impl->swapchain) {
        render::PassPrepareContext context(*impl->device);
        if (auto prepared = impl->preview.prepare(context, impl->swapchain->format()); !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
    }
    if (impl->swapchain && query.enableGBuffer) {
        if (auto prepared = impl->renderer->prepareOutput(impl->swapchain->format()); !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
    }
    if (query.enableGBuffer) {
        if (auto prepared = impl->renderer->prepareOutput(rhi::Format::Rgba8Srgb); !prepared) {
            return std::unexpected(failAfterDevice(std::move(prepared.error())));
        }
    }

    const std::uint32_t slotCount = impl->device->frameClock().maxFramesInFlight();
    impl->overlayResources.init(slotCount);
    if (auto ok = impl->frameTelemetry.init(*impl->device, slotCount, impl->readIndirectCounts);
        !ok) {
        return std::unexpected(failAfterDevice(std::move(ok.error())));
    }
    auto world = render::RenderWorld::create(*impl->device);
    if (!world) {
        return std::unexpected(failAfterDevice(std::move(world.error())));
    }
    impl->world = std::move(*world);

    if (!query.enableGBuffer && query.enableStaticScene) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.renderer.graph-static-preview",
             std::string("static preview uses RenderGraph srgb=") +
                 (isSrgbFormat(impl->swapchain->format()) ? "1" : "0"),
             std::nullopt}));
    }
    if (impl->bindingSample.active) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.renderer.graph-binding-sample",
             std::string("binding sample uses RenderGraph retirement=") +
                 (query.verifyBindingRetirement ? "1" : "0"),
             std::nullopt}));
    }
    if (impl->gpuDrivenDemo.active) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.renderer.graph-gpu-driven-demo",
             "gpu-driven demo uses RenderGraph objects=" +
                 std::to_string(impl->gpuDrivenDemo.objectCount),
             std::nullopt}));
    }
    if (!query.enableGBuffer && !query.enableStaticScene && !query.enableSetBindingSample &&
        !query.gpuDriven && !query.triangleShaders && impl->swapchain) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.presentation.ready",
             "Vulkan swapchain ready for RenderGraph clear",
             std::nullopt}));
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.renderer.graph-clear",
             "clear-only presentation uses RenderGraph",
             std::nullopt}));
    }
    if (!query.enableGBuffer && query.triangleShaders) {
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.presentation.triangle-pipeline",
             "RenderGraph triangle pipeline created",
             std::nullopt}));
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.presentation.ready",
             "Vulkan swapchain ready for RenderGraph triangle",
             std::nullopt}));
        static_cast<void>(diagnostics.emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.renderer.graph-triangle",
             "triangle presentation uses RenderGraph",
             std::nullopt}));
    }
    return std::unique_ptr<RuntimeRenderer>(new RuntimeRenderer(std::move(impl)));
}

const rhi::CapabilityReport& RuntimeRenderer::report() const noexcept {
    return m_impl->report;
}

std::expected<rhi::PresentStatus, core::Error>
RuntimeRenderer::presentFrame(const FrameParams& params) {
    AR_PROFILE_SCOPE_N("RuntimeRenderer.PresentFrame");
    if (m_impl->closed || !m_impl->device || !m_impl->swapchain || !m_impl->renderer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "RuntimeRenderer is closed or has no swapchain"));
    }
    if (m_impl->swapchainUnrecoverable) {
        return std::unexpected(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "RuntimeRenderer swapchain is in an unrecoverable error state"));
    }
    if (params.width == 0u || params.height == 0u) {
        return rhi::PresentStatus::Retry;
    }

    const auto cpuStart = std::chrono::steady_clock::now();

    // Stage 1: Pre-acquire validation & swapchain extent negotiation.
    const bool editorMode = (params.outputMode == rhi::SceneOutputMode::EditorViewport);
    const bool hasScene =
        (m_impl->world != nullptr && m_impl->world->hasScene() && params.camera.has_value());
    const bool renderScene = hasScene && (!editorMode || m_impl->viewportTargets.available());

    if (params.overlay != nullptr) {
        if (auto ok = m_impl->overlayResources.validateDrawList(
                *params.overlay, m_impl->viewportTargets, editorMode && renderScene);
            !ok) {
            return std::unexpected(ok.error());
        }
    }

    const rhi::Extent2D currentExtent = m_impl->swapchain->extent();
    if (currentExtent.width != params.width || currentExtent.height != params.height ||
        m_impl->swapchainSuboptimal) {
        auto resized = m_impl->swapchain->resize({params.width, params.height});
        if (!resized) {
            return std::unexpected(resized.error());
        }
        m_impl->swapchainSuboptimal = false;
        if (*resized == rhi::SwapchainStatus::Minimized ||
            *resized == rhi::SwapchainStatus::OutOfDate) {
            return rhi::PresentStatus::Retry;
        }
        if (!m_impl->query.enableGBuffer && !m_impl->query.enableStaticScene &&
            !m_impl->query.enableSetBindingSample && !m_impl->query.gpuDriven &&
            m_impl->query.triangleShaders) {
            render::PassPrepareContext context(*m_impl->device);
            auto prepared = m_impl->triangle.prepare(
                context,
                m_impl->swapchain->format(),
                m_impl->query.triangleShaders->vertex,
                m_impl->query.triangleShaders->fragment);
            if (!prepared) {
                return std::unexpected(prepared.error());
            }
        }
        if (m_impl->bindingSample.active) {
            render::PassPrepareContext context(*m_impl->device);
            if (auto prepared =
                    m_impl->bindingSample.pass.prepare(context, m_impl->swapchain->format());
                !prepared) {
                return std::unexpected(prepared.error());
            }
        }
        if (m_impl->gpuDrivenDemo.active) {
            render::PassPrepareContext context(*m_impl->device);
            if (auto prepared =
                    m_impl->gpuDrivenDemo.pass.prepare(context, m_impl->swapchain->format());
                !prepared) {
                return std::unexpected(prepared.error());
            }
        }
        if (!m_impl->query.enableGBuffer && m_impl->query.enableStaticScene) {
            render::PassPrepareContext context(*m_impl->device);
            if (auto prepared = m_impl->preview.prepare(context, m_impl->swapchain->format());
                !prepared) {
                return std::unexpected(prepared.error());
            }
        }
        if (m_impl->query.enableGBuffer) {
            if (auto prepared = m_impl->renderer->prepareOutput(m_impl->swapchain->format());
                !prepared) {
                return std::unexpected(prepared.error());
            }
        }
    }

    const rhi::Extent2D preSceneExtent =
        editorMode ? m_impl->viewportTargets.extent() : m_impl->swapchain->extent();

    render::CameraData cameraData{};
    if (renderScene) {
        auto cam = render::buildCameraData(*params.camera, preSceneExtent);
        if (!cam) {
            return std::unexpected(cam.error());
        }
        cameraData = *cam;
    }

    // Execute binding-retirement verification transition before frame 2 renders.
    if (m_impl->bindingSample.active && m_impl->query.verifyBindingRetirement &&
        m_impl->bindingSample.presentedFrames == 2u && !m_impl->bindingSample.retirementExecuted) {
        auto& bs = m_impl->bindingSample;
        const std::uint32_t primarySlot = bs.stripesPrimary.shaderIndex;
        m_impl->device->binding().unregister(bs.stripesPrimary.handle);
        bs.stripesPrimary = {};
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Debug,
             "rhi",
             "rhi.binding.retirement.request",
             "slot=" + std::to_string(primarySlot) + " resource=stripes_view_1",
             std::nullopt}));

        auto tickets = std::move(bs.deferredCaptures);
        bs.deferredCaptures.clear();
        for (std::size_t i = 0u; i < tickets.size(); ++i) {
            auto& ticket = tickets[i];
            const std::uint64_t frameId = ticket.submittedFrame;
            const std::uint64_t subVal = ticket.syncPoint ? ticket.syncPoint->value : 0u;
            const std::string waitPrefix = "frame=" + std::to_string(frameId) +
                                           " submission=" + std::to_string(subVal) +
                                           " reason=descriptor_update";
            static_cast<void>(m_impl->diagnostics->emit(
                {core::LogLevel::Debug,
                 "rhi",
                 "rhi.binding.wait",
                 waitPrefix + " phase=begin",
                 std::nullopt}));
            auto decoded = m_impl->frameCapture.waitAndDecode(*m_impl->device, ticket);
            static_cast<void>(m_impl->diagnostics->emit(
                {core::LogLevel::Debug,
                 "rhi",
                 "rhi.binding.wait",
                 waitPrefix + " phase=complete",
                 std::nullopt}));
            ++bs.retirementWaits;
            if (!decoded) {
                for (std::size_t j = i + 1u; j < tickets.size(); ++j) {
                    m_impl->frameCapture.discardSubmitted(*m_impl->device, tickets[j]);
                }
                return std::unexpected(decoded.error());
            }
            if (auto checked = verifyBindingSamplePixel(
                    *decoded, {255u, 0u, 0u}, "old_frame_" + std::to_string(i));
                !checked) {
                for (std::size_t j = i + 1u; j < tickets.size(); ++j) {
                    m_impl->frameCapture.discardSubmitted(*m_impl->device, tickets[j]);
                }
                return std::unexpected(checked.error());
            }
        }

        auto completed = m_impl->device->queues().refreshCompletedValues();
        if (!completed) {
            return std::unexpected(completed.error());
        }
        m_impl->device->retireQueue().reclaim(*completed);
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Debug,
             "rhi",
             "rhi.binding.publish",
             "slot=" + std::to_string(primarySlot) + " before=stripes_view_1 after=default",
             std::nullopt}));

        const std::uint32_t secondarySlot = bs.stripesSecondary.shaderIndex;
        m_impl->device->binding().unregister(bs.stripesSecondary.handle);
        bs.stripesSecondary = {};
        completed = m_impl->device->queues().refreshCompletedValues();
        if (!completed) {
            return std::unexpected(completed.error());
        }
        m_impl->device->retireQueue().reclaim(*completed);
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Debug,
             "rhi",
             "rhi.binding.retirement.request",
             "slot=" + std::to_string(secondarySlot) + " resource=stripes_view_2",
             std::nullopt}));
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Debug,
             "rhi",
             "rhi.binding.publish",
             "slot=" + std::to_string(secondarySlot) + " before=stripes_view_2 after=default",
             std::nullopt}));

        auto replacement = m_impl->device->binding().registerSampledImage(bs.blueView);
        if (!replacement) {
            return std::unexpected(replacement.error());
        }
        bs.replacementSlot1 = *replacement;
        bs.activeSlot1 = bs.replacementSlot1;
        bs.activeSlot1Image = bs.blueImage;
        bs.retirementExecuted = true;
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Debug,
             "rhi",
             "rhi.binding.register",
             "slot=" + std::to_string(bs.replacementSlot1.shaderIndex) +
                 " resource=blue_replacement_view",
             std::nullopt}));
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Debug,
             "rhi",
             "rhi.binding.publish",
             "slot=" + std::to_string(bs.replacementSlot1.shaderIndex) +
                 " before=default after=blue_replacement_view",
             std::nullopt}));
    }

    // Stage 2: Prepare frame slot, harvest previous slot counts & GPU timings independently,
    // upload frame-slot buffers, and (in EditorViewport mode) record the swapchain-independent
    // 3D viewport before acquire.
    auto slotInfo = m_impl->renderer->prepareFrame();
    if (!slotInfo) {
        return std::unexpected(slotInfo.error());
    }
    struct PreAcquireFrameGuard {
        render::Renderer* renderer = nullptr;
        bool armed = true;

        void disarm() noexcept {
            armed = false;
        }
        ~PreAcquireFrameGuard() {
            if (armed && renderer != nullptr) {
                renderer->cancelFrame();
            }
        }
    };
    PreAcquireFrameGuard preAcquireGuard{m_impl->renderer.get()};

    const std::uint32_t slotIdx = slotInfo->slotIndex;
    m_impl->frameTelemetry.onSlotReady(*m_impl->device, slotIdx);
    m_impl->frameTelemetry.ingestGpuTiming(
        m_impl->renderer->lastGpuTimings(), m_impl->device.get());

    struct WorldFrameGuard {
        render::RenderWorld& world;
        ~WorldFrameGuard() {
            world.cancelFrame();
        }
    } worldGuard{*m_impl->world};
    std::optional<render::WorldFrame> worldFrame;
    render::PackedLightGpu packedLight{};
    const auto environment = m_impl->world->environment();
    auto& graph = m_impl->renderer->graph();

    std::optional<double> cpuCullMs;
    std::optional<std::uint32_t> cpuVisibleCount;
    std::optional<std::uint32_t> cpuDrawCount;
    bool cpuOverflowed = false;
    std::vector<render::SceneDrawCommand> mainCpuDraws;
    std::vector<render::SceneDrawCommand> shadowCpuDraws;

    const bool useGpuCull = (m_impl->cullMode == rhi::StaticCullMode::GpuCompute);
    const bool enableShadows =
        m_impl->shadowsEnabled && params.lighting.shadowEnabled && !params.lighting.legacyViewSpace;
    const bool enableIbl = (environment != nullptr);
    const bool enableSkybox = (environment != nullptr && params.sky.renderSkybox);

    const auto prepareCpuCullAndLight =
        [&](const render::CameraData& camData) -> std::expected<void, core::Error> {
        if (!useGpuCull) {
            const auto cullStart = std::chrono::steady_clock::now();
            const auto instances = m_impl->world->instances(false);
            const std::uint32_t cap =
                (std::min)(m_impl->indirectCapacity, static_cast<std::uint32_t>(instances.size()));
            auto mainResult = render::cpuCullReference(instances, camData.viewProj, cap);
            cpuVisibleCount = mainResult.visibleCount;
            cpuDrawCount = static_cast<std::uint32_t>(mainResult.commands.size());
            cpuOverflowed = (mainResult.visibleCount > cap);
            mainCpuDraws = std::move(mainResult.commands);
            if (!m_impl->query.enableGBuffer && m_impl->query.enableStaticScene) {
                // StaticSceneSession extracts visible draws in stable object-id order, while
                // InstanceTable rows may swap during deletion. Preserve the painter order.
                const auto ids = m_impl->world->objectIds();
                std::ranges::sort(mainCpuDraws, {}, [ids](const render::SceneDrawCommand& draw) {
                    return ids[draw.firstInstance];
                });
            }

            if (enableShadows) {
                glm::mat4 lightVp{1.F};
                std::memcpy(&lightVp, params.lighting.lightViewProj.data(), sizeof(lightVp));
                const auto casters = m_impl->world->instances(true);
                const std::uint32_t casterCap =
                    (std::min)(m_impl->indirectCapacity,
                               static_cast<std::uint32_t>(casters.size()));
                auto shadowResult = render::cpuCullReference(casters, lightVp, casterCap);
                shadowCpuDraws = std::move(shadowResult.commands);
            }
            const auto cullEnd = std::chrono::steady_clock::now();
            cpuCullMs = std::chrono::duration<double, std::milli>(cullEnd - cullStart).count();
        }

        const std::uint32_t specMips = environment ? environment->specularMipCount() : 0u;
        packedLight =
            render::packLightGpu(params.lighting, camData, params.sky.intensity, specMips);
        return {};
    };

    const auto makeScenePipelineInputs = [&]() -> render::RenderPipelineInputs {
        const render::RgBufferSyncState ready{
            rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
        const auto importedGeom = worldFrame->import(
            graph, *m_impl->device, mainCpuDraws, shadowCpuDraws, m_impl->indirectCapacity);

        render::RenderPipelineInputs pipeInputs{};
        pipeInputs.geometry = importedGeom.main;
        pipeInputs.light =
            graph.importBuffer("LightGpu", m_impl->device->buffers(), worldFrame->light, ready);
        if (enableShadows) {
            pipeInputs.shadowCasters = importedGeom.casters;
            pipeInputs.shadowView.lightViewProj = params.lighting.lightViewProj;
            pipeInputs.shadowView.resolution = m_impl->shadowResolution;
            pipeInputs.shadowView.normalBias = params.lighting.normalBias;
            pipeInputs.shadowView.depthBias = params.lighting.depthBias;
            pipeInputs.shadowView.pcfRadiusTexels = params.lighting.pcfRadiusTexels;
        }
        if (enableIbl) {
            pipeInputs.environment =
                worldFrame->environment->importLighting(graph, params.sky.rotationRadians);
            pipeInputs.environmentIntensity = params.sky.intensity;
            pipeInputs.environmentRotation = params.sky.rotationRadians;
        }
        if (enableSkybox) {
            pipeInputs.skybox = worldFrame->environment->importSkybox(graph);
        }
        return pipeInputs;
    };

    std::optional<render::RenderPipelineOutputs> sceneOut;
    if (renderScene) {
        if (auto ok = prepareCpuCullAndLight(cameraData); !ok) {
            return std::unexpected(ok.error());
        }
        if (auto waited = m_impl->world->waitForSlot(slotIdx); !waited) {
            return std::unexpected(waited.error());
        }
        auto completed = m_impl->device->queues().refreshCompletedValues();
        if (!completed) {
            return std::unexpected(completed.error());
        }
        auto preparedWorld = m_impl->world->prepareFrame(slotIdx, packedLight, *completed);
        if (!preparedWorld) {
            return std::unexpected(preparedWorld.error());
        }
        worldFrame.emplace(std::move(*preparedWorld));
        m_impl->lastWorldUpdate.mainInstanceBytes = worldFrame->uploaded.mainInstanceBytes;
        m_impl->lastWorldUpdate.shadowInstanceBytes = worldFrame->uploaded.shadowInstanceBytes;
        m_impl->lastWorldUpdate.materialBytes = worldFrame->uploaded.materialBytes;
        m_impl->lastWorldUpdate.lightBytes = worldFrame->uploaded.lightBytes;
        if (editorMode) {
            render::ViewDesc view{};
            view.viewId = 0u;
            view.camera = cameraData;
            view.renderExtent = preSceneExtent;
            view.output = m_impl->viewportTargets.makeOutputTarget();
            view.config.enableShadows = enableShadows;
            view.config.enableIbl = enableIbl;
            view.config.enableSkybox = enableSkybox;
            view.config.enableGpuCull = useGpuCull;
            view.config.exposureEV = params.exposureEV;
            view.config.postProcess = params.postProcess;
            view.config.debugView = toRenderDebugView(params.debugView);
            view.config.enableOverlay = false;

            auto out = m_impl->renderer->renderView(view, makeScenePipelineInputs());
            if (!out) {
                return std::unexpected(out.error());
            }
            sceneOut = *out;
        }
    }

    // Stage 3: Acquire swapchain output image.
    auto acquired = m_impl->swapchain->acquireNextImage();
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (acquired->status == rhi::SwapchainStatus::OutOfDate) {
        preAcquireGuard.disarm();
        m_impl->renderer->cancelFrame();
        if (auto rebuilt = m_impl->swapchain->resize({params.width, params.height}); !rebuilt) {
            m_impl->swapchainUnrecoverable = true;
            return std::unexpected(rebuilt.error());
        }
        return rhi::PresentStatus::Retry;
    }
    if (!acquired->usable()) {
        return rhi::PresentStatus::Retry;
    }

    // Stage 4: Post-acquire composition & submission.
    // RAII guard: if any failure occurs after acquireNextImage() and before endFrame() submits,
    // abort any unsubmitted capture ticket, cancel the active frame, and rebuild the swapchain.
    // If recovery resize() itself fails, mark the swapchain unrecoverable.
    preAcquireGuard.disarm();
    render::CaptureTicket captureTicket{};
    struct PostAcquireRecoveryGuard {
        rhi::Device* device = nullptr;
        rhi::Swapchain* swapchain = nullptr;
        render::Renderer* renderer = nullptr;
        render::FrameCapture* capture = nullptr;
        render::CaptureTicket* ticket = nullptr;
        bool* unrecoverable = nullptr;
        rhi::Extent2D extent{};
        bool armed = true;

        void disarm() noexcept {
            armed = false;
        }
        ~PostAcquireRecoveryGuard() {
            if (!armed) {
                return;
            }
            if (capture != nullptr && device != nullptr && ticket != nullptr && ticket->valid()) {
                capture->onAborted(*device, *ticket);
            }
            if (renderer != nullptr) {
                renderer->cancelFrame();
            }
            if (swapchain != nullptr) {
                if (auto rec = swapchain->resize(extent); !rec && unrecoverable != nullptr) {
                    *unrecoverable = true;
                }
            }
        }
    };
    PostAcquireRecoveryGuard postAcquireGuard{
        m_impl->device.get(),
        m_impl->swapchain.get(),
        m_impl->renderer.get(),
        &m_impl->frameCapture,
        &captureTicket,
        &m_impl->swapchainUnrecoverable,
        acquired->extent};

#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailNextPresentAfterAcquire.exchange(false, std::memory_order_relaxed)) {
        return std::unexpected(makeError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Validation,
            "injected post-acquire failure to verify swapchain recovery"));
    }
#endif

    const rhi::Extent2D sceneExtent = editorMode ? preSceneExtent : acquired->extent;
    if (renderScene && !editorMode &&
        (sceneExtent.width != preSceneExtent.width ||
         sceneExtent.height != preSceneExtent.height)) {
        auto cam = render::buildCameraData(*params.camera, sceneExtent);
        if (!cam) {
            return std::unexpected(cam.error());
        }
        cameraData = *cam;
        // Extent changes projection, not view; packLightGpu therefore remains byte-identical.
        if (auto ok = prepareCpuCullAndLight(cameraData); !ok) {
            return std::unexpected(ok.error());
        }
    }

    render::RgTexture finalSwapchainTex{};
    const render::RenderOutputTarget swapchainTarget{
        acquired->image,
        acquired->format,
        acquired->extent,
        rhi::ImageLayout::PresentSrc,
        isSrgbFormat(acquired->format),
        true};

    if (!m_impl->query.enableGBuffer && m_impl->query.enableStaticScene) {
        auto target = graph.importTexture(
            "StaticPreviewOutput",
            m_impl->device->images(),
            acquired->image,
            rhi::ImageLayout::PresentSrc);
        render::SceneGeometryInputs geometry{};
        if (renderScene) {
            geometry = makeScenePipelineInputs().geometry;
            render::ViewDesc view{};
            view.camera = cameraData;
            view.renderExtent = sceneExtent;
            view.output = swapchainTarget;
            auto frame = m_impl->renderer->prepareViewFrame(view);
            if (!frame) {
                return std::unexpected(frame.error());
            }
            geometry.frame = *frame;
        }
        auto preview = m_impl->preview.addToGraph(
            graph, geometry, target, rhi::ClearColorValue{rhi::PresentationSpec{}.clearColor});
        if (!preview) {
            return std::unexpected(preview.error());
        }
        finalSwapchainTex = *preview;
    } else if (m_impl->bindingSample.active) {
        auto target = graph.importTexture(
            "BindingSampleOutput",
            m_impl->device->images(),
            acquired->image,
            rhi::ImageLayout::PresentSrc);
        const std::array<rhi::ImageHandle, 3> groupImages{
            m_impl->device->binding().defaultSampledImage(),
            m_impl->bindingSample.activeSlot1Image,
            m_impl->bindingSample.blueImage};
        render::BindingSampleInputs inputs{};
        inputs.textures = graph.importBindlessGroup(
            "BindingSampleTextures", m_impl->device->images(), groupImages);
        inputs.defaultTextureSlot = rhi::kBindlessDefaultSlot;
        inputs.slot1TextureSlot = m_impl->bindingSample.activeSlot1.shaderIndex;
        inputs.blueTextureSlot = m_impl->bindingSample.bluePrimary.shaderIndex;
        auto output = m_impl->bindingSample.pass.addToGraph(
            graph, inputs, target, rhi::ClearColorValue{rhi::PresentationSpec{}.clearColor});
        if (!output) {
            return std::unexpected(output.error());
        }
        finalSwapchainTex = *output;
    } else if (m_impl->gpuDrivenDemo.active) {
        auto target = graph.importTexture(
            "GpuDrivenDemoOutput",
            m_impl->device->images(),
            acquired->image,
            rhi::ImageLayout::PresentSrc);
        const render::RgBufferSyncState ready{
            rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
        render::GpuDrivenDemoInputs inputs{};
        inputs.planes = graph.importBuffer(
            "GpuDrivenDemoPlanes",
            m_impl->device->buffers(),
            m_impl->gpuDrivenDemo.planesBuffer,
            ready);
        inputs.objects = graph.importBuffer(
            "GpuDrivenDemoObjects",
            m_impl->device->buffers(),
            m_impl->gpuDrivenDemo.objectsBuffer,
            ready);
        inputs.vertices = graph.importBuffer(
            "GpuDrivenDemoVertices",
            m_impl->device->buffers(),
            m_impl->gpuDrivenDemo.verticesBuffer,
            ready);
        inputs.objectCount = m_impl->gpuDrivenDemo.objectCount;
        inputs.capacity = m_impl->gpuDrivenDemo.capacity;
        auto output = m_impl->gpuDrivenDemo.pass.addToGraph(
            graph, inputs, target, rhi::ClearColorValue{rhi::PresentationSpec{}.clearColor});
        if (!output) {
            return std::unexpected(output.error());
        }
        finalSwapchainTex = *output;
    } else if (!m_impl->query.enableGBuffer && m_impl->query.triangleShaders) {
        auto target = graph.importTexture(
            "TriangleOutput",
            m_impl->device->images(),
            acquired->image,
            rhi::ImageLayout::PresentSrc);
        auto output = m_impl->triangle.addToGraph(
            graph, target, rhi::ClearColorValue{rhi::PresentationSpec{}.clearColor});
        if (!output) {
            return std::unexpected(output.error());
        }
        finalSwapchainTex = *output;
    } else if (
        !m_impl->query.enableGBuffer && !m_impl->query.enableStaticScene &&
        !m_impl->bindingSample.active && !m_impl->gpuDrivenDemo.active &&
        !m_impl->query.triangleShaders) {
        auto target = graph.importTexture(
            "ClearOutput", m_impl->device->images(), acquired->image, rhi::ImageLayout::PresentSrc);
        const auto clear = rhi::ClearColorValue{rhi::PresentationSpec{}.clearColor};
        graph.addRasterPass<int>(
            "ClearOnly",
            [&](render::RasterPassBuilder& b, int&) {
                target = b.writeColor(0u, target, rhi::LoadOp::Clear, rhi::StoreOp::Store, clear);
            },
            [](render::RasterContext&, const int&) {});
        finalSwapchainTex = target;
    } else if (renderScene && !editorMode) {
        auto overlayInputs = m_impl->overlayResources.preparePassInputs(
            *m_impl->device, graph, slotIdx, params.overlay, m_impl->viewportTargets, std::nullopt);
        if (!overlayInputs) {
            return std::unexpected(overlayInputs.error());
        }

        render::RenderPipelineInputs pipeInputs = makeScenePipelineInputs();
        render::ViewDesc view{};
        view.viewId = 0u;
        view.camera = cameraData;
        view.renderExtent = sceneExtent;
        view.output = swapchainTarget;
        view.output.clearBeforeOverlay = false;
        view.config.enableShadows = enableShadows;
        view.config.enableIbl = enableIbl;
        view.config.enableSkybox = enableSkybox;
        view.config.enableGpuCull = useGpuCull;
        view.config.exposureEV = params.exposureEV;
        view.config.postProcess = params.postProcess;
        view.config.debugView = toRenderDebugView(params.debugView);
        view.config.enableOverlay = overlayInputs->has_value();
        if (overlayInputs->has_value()) {
            pipeInputs.overlay = *(*overlayInputs);
        }

        auto out = m_impl->renderer->renderView(view, std::move(pipeInputs));
        if (!out) {
            return std::unexpected(out.error());
        }
        sceneOut = *out;
        finalSwapchainTex = sceneOut->color;
    } else {
        const std::optional<render::RgTexture> viewportTex =
            (editorMode && sceneOut.has_value()) ? std::optional<render::RgTexture>{sceneOut->color}
                                                 : std::nullopt;
        auto overlayInputs = m_impl->overlayResources.preparePassInputs(
            *m_impl->device, graph, slotIdx, params.overlay, m_impl->viewportTargets, viewportTex);
        if (!overlayInputs) {
            return std::unexpected(overlayInputs.error());
        }
        render::OverlayPassInputs compositeInputs{};
        if (overlayInputs->has_value()) {
            compositeInputs = *(*overlayInputs);
        }
        auto comp = m_impl->renderer->renderOverlay(swapchainTarget, compositeInputs);
        if (!comp) {
            return std::unexpected(comp.error());
        }
        finalSwapchainTex = *comp;
    }

    // Optional synchronous capture (FrameScreenshot + GBuffer probes + IndirectVisibility),
    // or automatic capture for binding-retirement pixel verification.
    const bool needRetirementCapture =
        m_impl->bindingSample.active && m_impl->query.verifyBindingRetirement;
    if ((params.screenshot != nullptr && m_impl->screenshotEnabled) || needRetirementCapture) {
        render::CaptureRequest captureReq{};
        captureReq.viewId = 0u;
        captureReq.submittedFrame = slotInfo->frameIndex;
        captureReq.colorTarget = finalSwapchainTex;
        captureReq.outputExtent = acquired->extent;
        captureReq.outputFormat = acquired->format;
        captureReq.sceneExtent = sceneExtent;
        captureReq.camera = cameraData;
        captureReq.sceneOutputs = sceneOut.has_value() ? &(*sceneOut) : nullptr;
        captureReq.probeLayout = &m_impl->probeLayout;
        captureReq.scene = worldFrame ? worldFrame->scene : nullptr;
        captureReq.indirectCapacity = m_impl->indirectCapacity;
        if (!useGpuCull && cpuVisibleCount.has_value()) {
            captureReq.cpuVisibleCountOverride = *cpuVisibleCount;
        }

        auto ticket = m_impl->frameCapture.addToGraph(*m_impl->device, graph, captureReq);
        if (!ticket) {
            return std::unexpected(ticket.error());
        }
        captureTicket = std::move(*ticket);
    }

    // Optional lightweight async 8B indirect count readback for benchmark telemetry.
    bool scheduledGpuCounts = false;
    if (useGpuCull && sceneOut && sceneOut->visible.has_value()) {
        auto scheduled = m_impl->frameTelemetry.addIndirectCountsReadback(
            *m_impl->device, graph, slotIdx, sceneOut->visible->counts);
        if (!scheduled) {
            return std::unexpected(scheduled.error());
        }
        scheduledGpuCounts = *scheduled;
    }

    const auto recordSubmitStart = std::chrono::steady_clock::now();
    auto submitted = m_impl->renderer->endFrame(m_impl->swapchain.get());
    if (!submitted) {
        return std::unexpected(submitted.error());
    }

    m_impl->world->onSubmitted(*submitted);

    // Stage 5: Post-submit presentation & result collection.
    postAcquireGuard.disarm();
    m_impl->frameCapture.onSubmitted(captureTicket, *submitted);

    auto presented = m_impl->swapchain->present(acquired->imageIndex);
    const auto cpuEnd = std::chrono::steady_clock::now();

    if (!presented) {
        m_impl->frameCapture.discardSubmitted(*m_impl->device, captureTicket);
        m_impl->swapchainUnrecoverable = true;
        return std::unexpected(presented.error());
    }
    if (*presented == rhi::SwapchainStatus::OutOfDate ||
        *presented == rhi::SwapchainStatus::Minimized) {
        m_impl->frameCapture.discardSubmitted(*m_impl->device, captureTicket);
        return rhi::PresentStatus::Retry;
    }
    if (*presented == rhi::SwapchainStatus::Suboptimal) {
        m_impl->swapchainSuboptimal = true;
    }

    render::CpuFrameTimingInput cpuTiming{};
    cpuTiming.cullMs = cpuCullMs;
    cpuTiming.recordSubmitMs =
        std::chrono::duration<double, std::milli>(cpuEnd - recordSubmitStart).count();
    cpuTiming.totalCpuMs = std::chrono::duration<double, std::milli>(cpuEnd - cpuStart).count();
    cpuTiming.visibleCount = cpuVisibleCount;
    cpuTiming.drawCount = cpuDrawCount;
    cpuTiming.overflowed = cpuOverflowed;
    cpuTiming.scheduledGpuCountsReadback = scheduledGpuCounts;
    cpuTiming.indirectCapacity = m_impl->indirectCapacity;
    m_impl->frameTelemetry.recordPresentedFrame(slotInfo->frameIndex, slotIdx, cpuTiming);

    if (m_impl->bindingSample.active) {
        ++m_impl->bindingSample.presentedFrames;
        if (needRetirementCapture && captureTicket.valid()) {
            if (!m_impl->bindingSample.retirementExecuted) {
                m_impl->bindingSample.deferredCaptures.push_back(std::move(captureTicket));
                captureTicket = {};
            } else {
                auto decoded = m_impl->frameCapture.waitAndDecode(*m_impl->device, captureTicket);
                if (!decoded) {
                    return std::unexpected(decoded.error());
                }
                if (auto checked =
                        verifyBindingSamplePixel(*decoded, {0u, 0u, 255u}, "replacement_frame");
                    !checked) {
                    return std::unexpected(checked.error());
                }
                m_impl->bindingSample.retirementVerified = true;
                static_cast<void>(m_impl->diagnostics->emit(
                    {core::LogLevel::Info,
                     "rhi",
                     "rhi.binding.retirement.verified",
                     "old_frames=2 replacement_frames=1",
                     std::nullopt}));
            }
        }
    }

    if (captureTicket.valid() && params.screenshot != nullptr) {
        auto decoded = m_impl->frameCapture.waitAndDecode(*m_impl->device, captureTicket);
        if (!decoded) {
            return std::unexpected(decoded.error());
        }
        params.screenshot->width = decoded->width;
        params.screenshot->height = decoded->height;
        params.screenshot->rgba = std::move(decoded->rgba);
        params.screenshot->rawProbes = std::move(decoded->rawProbes);
        if (decoded->indirect.has_value()) {
            auto& vis = params.screenshot->indirect.emplace();
            vis.visible = decoded->indirect->visible;
            vis.drawnIds = std::move(decoded->indirect->drawnIds);
        }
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
    auto candidate = render::RenderWorld::create(*m_impl->device, input, m_impl->world);
    if (!candidate) {
        core::Error err = candidate.error();
        if (verifyRollback && err.message == "Injected candidate scene upload failure") {
            err.category = core::ErrorCategory::OutputFailed;
            err.stage = core::ErrorStage::Output;
            err.message = "injected failure after world candidate resources were prepared";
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
    m_impl->world = std::move(*candidate);
    m_impl->lastWorldUpdate = m_impl->world->candidateUploads();
    ++m_impl->staticSceneUploads;
    if (!m_impl->query.enableGBuffer && m_impl->query.enableStaticScene) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.static-scene.ready",
             "draws=" + std::to_string(input.draws.size()),
             std::nullopt}));
    }
    return {};
}

std::expected<void, core::Error> RuntimeRenderer::applyStaticSceneDelta(
    const render::StaticRenderInput& fallback, const render::StaticSceneDelta& delta) {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    if (!m_impl->world->supportsDelta(delta)) {
        return replaceStaticScene(fallback);
    }
    if (auto applied = m_impl->world->applyDelta(delta); !applied) {
        return applied;
    }
    m_impl->lastWorldUpdate = m_impl->world->candidateUploads();
    ++m_impl->staticSceneUploads;
    return {};
}

std::expected<rhi::ViewportSnapshot, core::Error>
RuntimeRenderer::configureViewport(rhi::ViewportRequest request) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "offscreen viewport requires deferred lighting, GBuffer, static scene, and overlay "
            "rendering"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->viewportTargets.configure(*m_impl->device, request);
}

rhi::ViewportSnapshot RuntimeRenderer::viewportSnapshot() const noexcept {
    return m_impl->viewportTargets.snapshot();
}

std::expected<void, core::Error>
RuntimeRenderer::uploadOverlayFont(const rhi::OverlayFontAtlas& atlas) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->overlayResources.uploadFont(*m_impl->device, atlas);
}

std::expected<rhi::OverlayTextureId, core::Error>
RuntimeRenderer::registerOverlayTexture(const rhi::OverlayTextureDesc& desc) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->overlayResources.registerTexture(*m_impl->device, desc);
}

std::expected<void, core::Error>
RuntimeRenderer::unregisterOverlayTexture(rhi::OverlayTextureId id) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    return m_impl->overlayResources.unregisterTexture(*m_impl->device, id);
}

std::expected<void, core::Error>
RuntimeRenderer::replaceEnvironment(const rhi::EnvironmentUpload& upload, bool verifyRollback) {
    if (!m_impl->query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "environment lighting is not enabled"));
    }
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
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

    auto candidate = m_impl->world->replaceEnvironment(upload);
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

rhi::PresentMode RuntimeRenderer::activePresentMode() const noexcept {
    return m_impl->swapchain ? m_impl->swapchain->presentMode() : rhi::PresentMode::Fifo;
}

rhi::CpuFrameTimings RuntimeRenderer::lastCpuTimings() const noexcept {
    return m_impl->frameTelemetry.lastCpuTimings();
}

rhi::GpuFrameTimings RuntimeRenderer::latestGpuTimings() const noexcept {
    return m_impl->frameTelemetry.latestGpuTimings();
}

std::vector<rhi::GpuFrameTimings> RuntimeRenderer::takeCompletedGpuTimings() {
    if (!m_impl->closed && m_impl->renderer) {
        m_impl->frameTelemetry.ingestGpuTiming(
            m_impl->renderer->harvestGpuTimings(), m_impl->device.get());
    }
    return m_impl->frameTelemetry.takeCompletedGpuTimings();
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
    m_impl->frameTelemetry.harvestAllPendingSlots(*m_impl->device);
    m_impl->frameTelemetry.ingestGpuTiming(
        m_impl->renderer->harvestGpuTimings(), m_impl->device.get());
    return m_impl->frameTelemetry.takeCompletedGpuTimings();
}

bool RuntimeRenderer::shadowMappingEnabled() const noexcept {
    return m_impl->shadowsEnabled;
}

std::uint64_t RuntimeRenderer::staticSceneUploadCount() const noexcept {
    return m_impl->staticSceneUploads;
}

render::WorldUploadStats RuntimeRenderer::lastWorldUpdateStats() const noexcept {
    return m_impl->lastWorldUpdate;
}

std::expected<ShaderReloadSummary, core::Error> RuntimeRenderer::reloadChangedShaders() {
    if (m_impl->closed || !m_impl->device) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "RuntimeRenderer is closed"));
    }
    ShaderReloadSummary summary{};
    const auto sources = m_impl->device->shaders().loadedSources();
    summary.checkedCount = sources.size();
    for (const auto& src : sources) {
        const rhi::ShaderMeta* activeMeta = m_impl->device->shaders().findMeta(src.handle);
        if (!src.metaPath.empty()) {
            const auto diskMeta = rhi::ShaderLibrary::parseMetaFile(src.metaPath);
            if (diskMeta && activeMeta != nullptr && activeMeta->contentHash64 != 0u &&
                diskMeta->contentHash64 == activeMeta->contentHash64) {
                continue;
            }
        }
        auto reloaded =
            m_impl->device->reloadShaderFromFiles(src.handle, src.spvPath, src.metaPath);
        if (!reloaded) {
            const std::string errText = src.debugId + ": " + reloaded.error().message;
            summary.errors.push_back(errText);
            if (m_impl->diagnostics) {
                core::Event evt{};
                evt.level = core::LogLevel::Error;
                evt.module = "runtime";
                evt.eventId = "runtime.shader.reload.failed";
                evt.message = errText;
                static_cast<void>(m_impl->diagnostics->emit(evt));
            }
            continue;
        }
        ++summary.reloadedCount;
        summary.rebuiltPipelines += reloaded->rebuiltPipelineCount;
        summary.reloadedIds.push_back(src.debugId);
        if (m_impl->diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Info;
            evt.module = "runtime";
            evt.eventId = "runtime.shader.reloaded";
            evt.message = src.debugId + " (rebuilt " +
                          std::to_string(reloaded->rebuiltPipelineCount) + " PSOs)";
            static_cast<void>(m_impl->diagnostics->emit(evt));
        }
    }
    return summary;
}

rhi::CloseResult RuntimeRenderer::close() {
    if (m_impl->closed) {
        return m_impl->cachedClose;
    }
    rhi::CloseResult result{};
    const bool emitBindingSummary =
        m_impl->query.verifyBindingRetirement && m_impl->bindingSample.retirementExecuted;
    const std::uint32_t bindingWaits = m_impl->bindingSample.retirementWaits;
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
    if (emitBindingSummary) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "rhi",
             "rhi.binding.summary",
             "published=3 retired=2 reused=1 waits=" + std::to_string(bindingWaits),
             core::ErrorStage::Cleanup}));
    }
    if (!m_impl->query.enableGBuffer &&
        (m_impl->query.triangleShaders || m_impl->query.presentation)) {
        static_cast<void>(m_impl->diagnostics->emit(
            {result.resourcesReleased ? core::LogLevel::Info : core::LogLevel::Error,
             "rhi",
             "rhi.close.complete",
             result.resourcesReleased ? "all Vulkan resources were released"
                                      : "some Vulkan resources were retained",
             core::ErrorStage::Cleanup}));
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
