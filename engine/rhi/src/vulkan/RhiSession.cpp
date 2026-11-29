#include "rhi/RhiSession.h"
#include "rhi/RhiVerification.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cmath>
#include <windows.h>

#include <volk.h>
#include <vulkan/vulkan_win32.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Presentation.h"
#include "PresentationUtil.h"
#include "TestingHooks.h"
#include "VulkanResult.h"
#include "binding/DescriptorHeapLayout.h"
#include "binding/DescriptorHeapProbe.h"
#include "binding/DescriptorHeapTable.h"
#include "binding/SetBindingLimits.h"
#include "binding/SetBindingTable.h"
#include "resources/DeviceResources.h"
#include "resources/StaticSceneDraw.h"

namespace ar::rhi {

namespace {

constexpr const char* kModuleName = "rhi";
constexpr int kMaxEnumerationAttempts = 3;

// Process-wide facts, not per-session: a cleanup that retained resources leaves the loaded
// library and possibly the volk entry table behind, so reusing them from a new session would
// silently work on a polluted process. P0 runs one owner thread, so plain members are enough.
struct ProcessState {
    bool active = false;
    bool quarantined = false;
#ifdef AR_ENABLE_TEST_HOOKS
    std::size_t loadCalls = 0;
    std::size_t volkInitializeCalls = 0;
    std::size_t instanceCreateCalls = 0;
    std::size_t destroyInstanceCalls = 0;
    std::size_t volkFinalizeCalls = 0;
    std::size_t unloadCalls = 0;
    std::size_t reportCallsAfterClose = 0;
    std::size_t quarantineChecks = 0;
    // Release steps in execution order, as defined in TestingHooks.h.
    std::vector<int> shutdownOrder;
    // Injected once by runtime-cleanup-failure: the OS refuses to unload an already destroyed
    // instance's module. The module stays loaded until process exit, which is what the assertion
    // about a retained OS module describes.
    bool failUnloadOnce = false;
#endif
};

ProcessState g_process;

core::Error makeError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vulkanOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

std::optional<core::ErrorOrigin> osOrigin() {
    return core::ErrorOrigin{"os", static_cast<std::int64_t>(::GetLastError())};
}

// The only project-internal origin code in P0: the process was quarantined by an earlier
// cleanup failure, so this refusal did not load anything.
constexpr const char* kInternalOriginDomain = "internal";
constexpr std::int64_t kQuarantinedProcessCode = 1;

core::ResultKind resultKindFor(core::ErrorCategory category) {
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

VulkanResultInfo describe(VkResult result) {
    return VulkanResultInfo{static_cast<std::int32_t>(result), detail::vkResultName(result)};
}

// Every event is best-effort: an emit failure is sticky inside core and surfaces at finish,
// so the query keeps running and reports what it actually measured.
void emitEvent(
    core::DiagnosticSession& diagnostics,
    core::LogLevel level,
    std::string_view eventId,
    std::string message,
    std::optional<core::ErrorStage> stage = std::nullopt,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    if (!diagnostics.enabled(level)) {
        return;
    }
    core::Event event;
    event.level = level;
    event.module = kModuleName;
    event.eventId = std::string(eventId);
    event.message = std::move(message);
    event.stage = stage;
    event.origin = std::move(origin);
    (void)diagnostics.emit(event);
}

VKAPI_ATTR VkBool32 VKAPI_CALL validationCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* userData) noexcept {
    const bool error = severity == VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    try {
        emitEvent(
            *static_cast<core::DiagnosticSession*>(userData),
            error ? core::LogLevel::Error : core::LogLevel::Warning,
            error ? "rhi.validation.error" : "rhi.validation.warning",
            data->pMessage);
    } catch (...) {
        // The C callback must not unwind through Vulkan.
        std::fputs("rhi: could not forward a Vulkan validation message\n", stderr);
    }
    return VK_FALSE;
}

constexpr bool validationBuild() noexcept {
#ifdef _DEBUG
    return true;
#else
    return false;
#endif
}

constexpr std::uint32_t compatibilityVersion(std::uint32_t version) noexcept {
    return VK_MAKE_API_VERSION(
        VK_API_VERSION_VARIANT(version),
        VK_API_VERSION_MAJOR(version),
        VK_API_VERSION_MINOR(version),
        0);
}

std::string apiText(std::uint32_t apiVersion) {
    const std::uint32_t major = (apiVersion >> 22) & 0x7Fu;
    const std::uint32_t minor = (apiVersion >> 12) & 0x3FFu;
    const std::uint32_t patch = apiVersion & 0xFFFu;
    std::string text = std::to_string(major) + "." + std::to_string(minor);
    if (patch != 0) {
        text += "." + std::to_string(patch);
    }
    return text;
}

std::optional<core::Error> validateRequest(const QueryConfig& config) {
    const std::uint32_t version = config.requestedApi;
    const std::uint32_t major = (version >> 22) & 0x7Fu;
    const std::uint32_t minor = (version >> 12) & 0x3FFu;
    if (version == 0) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "requested_api must name a Vulkan version");
    }
    if (detail::apiVariant(version) != 0) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "requested_api variant must be 0");
    }
    if (major != 1) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "requested_api major version must be 1");
    }
    if (minor > 4) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "requested_api above 1.4 is not a known Vulkan version");
    }
    if (config.createGraphicsDevice && version < VK_API_VERSION_1_3) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "a graphics device requires a Vulkan API request of at least 1.3");
    }
    if (config.deferredLighting) {
        const auto& lighting = *config.deferredLighting;
        const auto validSpirv = [](const auto& words) {
            return words.size() >= 5 && words.front() == 0x07230203u;
        };
        if (!config.enableGBuffer || !validSpirv(lighting.vertex) ||
            !validSpirv(lighting.directFragment) || !validSpirv(lighting.displayFragment) ||
            !std::isfinite(lighting.exposureEV) || std::abs(lighting.exposureEV) > 16.F) {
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
        if (!config.presentationSpec || !config.presentationSpec->buildDisplayPush) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "deferred lighting requires a render-supplied display push builder");
        }
        const auto unormPush = config.presentationSpec->buildDisplayPush(
            DisplayPushParams{
                config.presentationSpec->displayExposureEV,
                false,
                DebugViewMode::Final,
                0.1F,
                50.F});
        const auto srgbPush = config.presentationSpec->buildDisplayPush(
            DisplayPushParams{
                config.presentationSpec->displayExposureEV,
                true,
                DebugViewMode::Final,
                0.1F,
                50.F});
        if (unormPush.size == 0 || unormPush.size > unormPush.bytes.size() || srgbPush.size == 0 ||
            srgbPush.size > srgbPush.bytes.size() ||
            (config.enableDescriptorHeap && (unormPush.size > 20u || srgbPush.size > 20u))) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "display push builder returned an invalid byte size");
        }
        if (lighting.shadow) {
            const auto& shadow = *lighting.shadow;
            const bool needIndirect =
                config.staticIndirect.has_value() || !shadow.indirectVertex.empty();
            if (!validSpirv(shadow.directVertex) ||
                (needIndirect && !validSpirv(shadow.indirectVertex)) || shadow.resolution < 64u ||
                shadow.resolution > 4096u || !std::isfinite(shadow.normalBias) ||
                shadow.normalBias < 0.F || !std::isfinite(shadow.depthBias) ||
                shadow.depthBias < 0.F || !std::isfinite(shadow.pcfRadiusTexels) ||
                shadow.pcfRadiusTexels < 0.F) {
                return makeError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "shadow map config requires valid SPIR-V, resolution in [64, 4096] and "
                    "non-negative finite biases");
            }
        }
    }
    if (config.enableGBuffer && !config.enableStaticScene) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "GBuffer requires static scene presentation");
    }
    if (config.enableGBuffer && (!config.presentationSpec || !config.planPresentation)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "GBuffer presentation requires a presentation spec and graph planner");
    }
    if (config.presentationSpec) {
        const auto& spec = *config.presentationSpec;
        const auto finite = [](float value) { return std::isfinite(value); };
        if (!std::ranges::all_of(spec.clearColor, finite) || !std::isfinite(spec.depthClear) ||
            !std::isfinite(spec.displayExposureEV) || std::abs(spec.displayExposureEV) > 16.F ||
            spec.depthFormat != AttachmentFormat::D32Sfloat ||
            spec.hdrFormat == AttachmentFormat::D32Sfloat ||
            std::ranges::any_of(spec.gbufferFormats, [](AttachmentFormat format) {
                return format == AttachmentFormat::D32Sfloat;
            })) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "presentation spec has invalid attachment formats or clear values");
        }
        const auto& probes = spec.probes;
        if (!probes.normalizedCoords.empty()) {
            if (probes.normalizedCoords.size() > 1024u || probes.sampleStrideBytes < 8u ||
                (probes.sampleStrideBytes % 8u) != 0u) {
                return makeError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "presentation probe layout has invalid count or stride alignment");
            }
            for (const auto& coord : probes.normalizedCoords) {
                if (!std::isfinite(coord[0]) || !std::isfinite(coord[1]) || coord[0] < 0.F ||
                    coord[0] > 1.F || coord[1] < 0.F || coord[1] > 1.F) {
                    return makeError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "presentation probe coordinates must be finite and within [0, 1]");
                }
            }
            const std::array<AttachmentFormat, 6> formats{
                spec.gbufferFormats[0],
                spec.gbufferFormats[1],
                spec.gbufferFormats[2],
                spec.depthFormat,
                spec.hdrFormat,
                spec.gbufferFormats[3]};
            for (std::size_t i = 0; i < formats.size(); ++i) {
                if (i == 4u && !config.deferredLighting) {
                    continue;
                }
                const std::uint32_t texelBytes = detail::presentation::formatTexelBytes(formats[i]);
                const std::uint32_t offset = probes.attachmentByteOffsets[i];
                if (texelBytes == 0u || (offset % texelBytes) != 0u ||
                    offset > probes.sampleStrideBytes ||
                    texelBytes > probes.sampleStrideBytes - offset) {
                    return makeError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "presentation probe attachment offset is misaligned or out of bounds");
                }
                for (std::size_t j = 0; j < i; ++j) {
                    if (j == 4u && !config.deferredLighting) {
                        continue;
                    }
                    const std::uint32_t prevOffset = probes.attachmentByteOffsets[j];
                    const std::uint32_t prevBytes =
                        detail::presentation::formatTexelBytes(formats[j]);
                    if (offset < prevOffset + prevBytes && prevOffset < offset + texelBytes) {
                        return makeError(
                            core::ErrorCategory::InvalidArguments,
                            core::ErrorStage::Validation,
                            "presentation probe attachment ranges overlap");
                    }
                }
            }
        }
    }
    if (config.staticIndirect) {
        const auto validShader = [](const auto& words) {
            return words.size() >= 5 && words.front() == 0x07230203u;
        };
        const bool cpuCull = config.staticIndirect->cullMode == StaticCullMode::CpuFrustum;
        if (!config.enableGBuffer || (!config.enableSetBinding && !config.enableDescriptorHeap) ||
            !config.planPresentation || config.gpuDriven ||
            !validShader(config.staticIndirect->graphics.vertex) ||
            !validShader(config.staticIndirect->graphics.fragment) ||
            (!cpuCull && !validShader(config.staticIndirect->compute)) ||
            (cpuCull && config.staticIndirect->cpuCull == nullptr)) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "static indirect requires the bindless GBuffer graph and valid shaders or CPU "
                "cull callback");
        }
    }
    if (config.overlayShaders) {
        const auto validShader = [](const auto& words) {
            return words.size() >= 5 && words.front() == 0x07230203u;
        };
        if (!config.presentation || !validShader(config.overlayShaders->vertex) ||
            !validShader(config.overlayShaders->fragment)) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "overlay rendering requires presentation and valid vertex/fragment SPIR-V");
        }
    }
    if (config.enableStaticScene &&
        (!config.presentation || !config.triangleShaders || config.gpuDriven ||
         config.enableSetBindingSample || (config.enableSetBinding && !config.enableGBuffer) ||
         (config.enableDescriptorHeap && !config.enableGBuffer))) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "static scene requires presentation and dedicated graphics shaders");
    }
    if (config.verifyBindingRetirement &&
        (!config.enableSetBindingSample || !config.enableScreenshot)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "binding retirement verification requires sample and capture");
    }
    if (config.enableSetBindingSample &&
        (!config.enableSetBinding || !config.presentation || !config.triangleShaders)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "binding sample requires descriptor sets, presentation and shaders");
    }
    if (config.enableSetBinding && !config.createGraphicsDevice) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "Descriptor Set binding requires a graphics device");
    }
    if (config.enableDescriptorHeap && config.enableSetBinding) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "choose either Descriptor Set or Descriptor Heap binding");
    }
    if (config.enableDescriptorHeap &&
        (!config.createGraphicsDevice || version < VK_API_VERSION_1_4)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "Descriptor Heap requires a Vulkan 1.4 graphics device request");
    }
    if (config.enableDescriptorHeap && config.presentation && !config.enableStaticScene) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "Descriptor Heap presentation requires static scene GBuffer");
    }
    if (config.gpuDriven && (!config.presentation || !config.triangleShaders ||
                             config.enableSetBinding || config.enableDescriptorHeap)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "GPU-driven draw requires presentation and shaders");
    }
    if (config.triangleShaders &&
        (!config.presentation || config.triangleShaders->vertex.size() < 5 ||
         config.triangleShaders->fragment.size() < 5 ||
         config.triangleShaders->vertex.front() != 0x07230203u ||
         config.triangleShaders->fragment.front() != 0x07230203u)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "triangle shaders require presentation and valid SPIR-V headers");
    }
    if (config.enableScreenshot && !config.presentation) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "screenshots require presentation");
    }
    if (config.presentation &&
        (!config.createGraphicsDevice || !config.presentation->windowHandle ||
         config.presentation->width == 0 || config.presentation->height == 0)) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "presentation requires a graphics device and a nonempty window");
    }
    if (const auto* explicitPath = std::get_if<ExplicitLoaderPath>(&config.loader);
        explicitPath != nullptr && explicitPath->path.empty()) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "explicit loader path is empty");
    }
    return std::nullopt;
}

CapabilitySource sourceFor(const QueryConfig& config) {
    if (const auto* explicitPath = std::get_if<ExplicitLoaderPath>(&config.loader);
        explicitPath != nullptr) {
        return CapabilitySource{"fixture_loader", explicitPath->path.filename().string(), true};
    }
    return CapabilitySource{"system_loader", std::string{}, false};
}

bool hasExtension(
    const std::vector<ExtensionInfo>& extensions, ExtensionScope scope, std::string_view name) {
    return std::any_of(extensions.begin(), extensions.end(), [&](const ExtensionInfo& extension) {
        return extension.scope == scope && extension.name == name;
    });
}

struct QueueFamilies {
    std::uint32_t graphics;
    std::uint32_t present;
};

} // namespace

struct RhiSession::Impl {
    explicit Impl(core::DiagnosticSession& session) : diagnostics(&session) {}

    core::DiagnosticSession* diagnostics = nullptr;
    CapabilityReport report;
    std::vector<core::Error> cleanupErrors;
    std::vector<core::ResidualResource> residualResources;

    QueryConfig config;
    HMODULE module = nullptr;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice graphicsDevice = VK_NULL_HANDLE;
    VkPhysicalDevice graphicsPhysical = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    std::optional<detail::Presentation> presenter;
    std::optional<detail::DeviceResources> resources;
    std::optional<detail::StaticSceneDraw> staticScene;
    std::array<std::optional<detail::DeviceResources>, 2> cullFrames;
    std::optional<detail::SetBindingTable> setBinding;
    std::optional<detail::DescriptorHeapTable> descriptorHeap;
    detail::DescriptorHeapDispatch heapDispatch{};
    LegacyImageHandle retirementImage;
    VkImageView replacementView = VK_NULL_HANDLE;
    unsigned retirementFrame = 0;
    std::size_t bindingPublications = 0;
    std::size_t bindingRetirements = 0;
    std::size_t bindingReuses = 0;
    std::size_t bindingWaits = 0;
    std::uint64_t staticSceneUploadCount = 0;

    void traceBinding(
        std::string_view event,
        detail::SetBindingTable::ImageBinding handle,
        std::string_view mapping) {
        if (diagnostics->enabled(core::LogLevel::Debug)) {
            emitEvent(
                *diagnostics,
                core::LogLevel::Debug,
                event,
                "type=image slot=" + std::to_string(handle.slot) + " generation=" +
                    std::to_string(handle.generation) + " " + std::string(mapping));
        }
    }
    std::optional<GraphicsDeviceInfo> graphicsInfo;
    bool ownsProcess = false;
    bool volkInitialized = false;
    bool closed = false;
    CloseResult closeResult;

    std::expected<detail::DeviceResources*, core::Error> resourcesForCreation() {
        if (closed || !graphicsDevice || report.capabilitySource.simulated) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "resource creation requires an open real graphics device"));
        }
        if (!resources) {
            resources.emplace(
                instance,
                graphicsPhysical,
                graphicsDevice,
                graphicsQueue,
                graphicsInfo->graphicsQueueFamily,
                compatibilityVersion(config.requestedApi),
                config.enableDescriptorHeap);
        }
        return &*resources;
    }

    void noteCleanup(core::Error error) {
        report.errors.push_back(ReportError{error.stage, error.category, std::nullopt});
        cleanupErrors.push_back(std::move(error));
    }

    void retain(core::ResourceKind kind) {
        residualResources.push_back(core::ResidualResource{kind, core::ResourceState::Retained});
    }

    std::expected<void, core::Error> loadModule() {
#ifdef AR_ENABLE_TEST_HOOKS
        ++g_process.loadCalls;
#endif
        if (const auto* explicitPath = std::get_if<ExplicitLoaderPath>(&config.loader);
            explicitPath != nullptr) {
            module = ::LoadLibraryW(explicitPath->path.wstring().c_str());
        } else {
            module = ::LoadLibraryW(L"vulkan-1.dll");
        }
        if (module == nullptr) {
            const auto origin = osOrigin();
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderUnavailable,
                core::ErrorStage::Loader,
                "the Vulkan loader could not be loaded",
                origin));
        }
        getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            ::GetProcAddress(module, "vkGetInstanceProcAddr"));
        if (getInstanceProcAddr == nullptr) {
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Loader,
                "the loaded module has no vkGetInstanceProcAddr export"));
        }
        volkInitializeCustom(getInstanceProcAddr);
        volkInitialized = true;
#ifdef AR_ENABLE_TEST_HOOKS
        ++g_process.volkInitializeCalls;
#endif
        if (vkGetInstanceProcAddr == nullptr) {
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Loader,
                "volk did not receive a usable vkGetInstanceProcAddr"));
        }
        return {};
    }

    std::expected<void, core::Error> queryLoaderApi() {
        std::uint32_t loaderVersion = VK_API_VERSION_1_0;
        if (vkEnumerateInstanceVersion != nullptr) {
            const VkResult result = vkEnumerateInstanceVersion(&loaderVersion);
            if (result != VK_SUCCESS) {
                report.errors.push_back(
                    ReportError{
                        core::ErrorStage::Loader,
                        core::ErrorCategory::QueryFailed,
                        describe(result)});
                return std::unexpected(makeError(
                    core::ErrorCategory::QueryFailed,
                    core::ErrorStage::Loader,
                    "vkEnumerateInstanceVersion failed",
                    vulkanOrigin(result)));
            }
        }
        report.loaderApi = loaderVersion;
        report.apiVariants.loader = detail::apiVariant(loaderVersion);
        return {};
    }

    std::expected<void, core::Error> createInstance() {
        if (report.apiVariants.loader.has_value() && *report.apiVariants.loader != 0) {
            report.variantSupported = VariantSupport::False;
            return std::unexpected(makeError(
                core::ErrorCategory::ApiVariantUnsupported,
                core::ErrorStage::Instance,
                "the loader reports API variant " + std::to_string(*report.apiVariants.loader)));
        }
        if (report.loaderApi.has_value() &&
            compatibilityVersion(config.requestedApi) > compatibilityVersion(*report.loaderApi)) {
            return std::unexpected(makeError(
                core::ErrorCategory::ApiVersionUnsupported,
                core::ErrorStage::Instance,
                "the loader supports " + apiText(*report.loaderApi) + " but " +
                    apiText(config.requestedApi) + " was requested"));
        }
        if (vkCreateInstance == nullptr) {
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Loader,
                "vkCreateInstance is not available from the loader"));
        }

        VkApplicationInfo applicationInfo{};
        applicationInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        applicationInfo.pApplicationName = "AR Engine";
        applicationInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
        applicationInfo.pEngineName = "AR Engine";
        applicationInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
        applicationInfo.apiVersion = config.requestedApi;

        VkInstanceCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        createInfo.pApplicationInfo = &applicationInfo;

        constexpr const char* validationLayer = "VK_LAYER_KHRONOS_validation";
        std::vector<const char*> extensions;
        if (config.presentation) {
            for (const auto& name : config.presentation->instanceExtensions) {
                extensions.push_back(name.c_str());
            }
            extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
            extensions.push_back(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
        }
        VkDebugUtilsMessengerCreateInfoEXT debugInfo{};
        const bool enableValidation = config.createGraphicsDevice && validationBuild();
        if (enableValidation) {
            debugInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
            debugInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            debugInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            debugInfo.pfnUserCallback = validationCallback;
            debugInfo.pUserData = diagnostics;
            createInfo.pNext = &debugInfo;
            createInfo.enabledLayerCount = 1;
            createInfo.ppEnabledLayerNames = &validationLayer;
        }
        if (enableValidation || config.gpuDriven) {
            extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }
        std::ranges::sort(extensions, {}, [](const char* name) { return std::string_view(name); });
        const auto duplicates = std::ranges::unique(
            extensions, {}, [](const char* name) { return std::string_view(name); });
        extensions.erase(duplicates.begin(), duplicates.end());
        createInfo.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
        createInfo.ppEnabledExtensionNames = extensions.data();

        report.instanceCreate.requested = config.requestedApi;
#ifdef AR_ENABLE_TEST_HOOKS
        ++g_process.instanceCreateCalls;
#endif
        const VkResult result = vkCreateInstance(&createInfo, nullptr, &instance);
        report.instanceCreate.vkResult = describe(result);
        if (result != VK_SUCCESS) {
            report.instanceCreate.status = InstanceCreateStatus::Failed;
            instance = VK_NULL_HANDLE;
            const bool incompatible = result == VK_ERROR_INCOMPATIBLE_DRIVER;
            return std::unexpected(makeError(
                incompatible ? core::ErrorCategory::RequestedApiUnsupported
                             : core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Instance,
                incompatible
                    ? "the loader rejected the requested API version"
                    : (enableValidation && result == VK_ERROR_LAYER_NOT_PRESENT
                           ? "VK_LAYER_KHRONOS_validation is required for Debug device creation"
                       : config.presentation && result == VK_ERROR_EXTENSION_NOT_PRESENT
                           ? "a required Win32 presentation or diagnostic instance extension is "
                             "unavailable"
                       : enableValidation && result == VK_ERROR_EXTENSION_NOT_PRESENT
                           ? "VK_EXT_debug_utils is required for Debug device creation"
                           : "vkCreateInstance failed"),
                vulkanOrigin(result)));
        }
        report.instanceCreate.status = InstanceCreateStatus::Success;
        volkLoadInstance(instance);
        if (enableValidation) {
            if (vkCreateDebugUtilsMessengerEXT == nullptr ||
                vkDestroyDebugUtilsMessengerEXT == nullptr) {
                return std::unexpected(makeError(
                    core::ErrorCategory::LoaderSymbolMissing,
                    core::ErrorStage::Instance,
                    "Vulkan debug messenger entry points are unavailable"));
            }
            const VkResult debugResult =
                vkCreateDebugUtilsMessengerEXT(instance, &debugInfo, nullptr, &debugMessenger);
            if (debugResult != VK_SUCCESS) {
                debugMessenger = VK_NULL_HANDLE;
                return std::unexpected(makeError(
                    core::ErrorCategory::InitializationFailed,
                    core::ErrorStage::Instance,
                    "vkCreateDebugUtilsMessengerEXT failed",
                    vulkanOrigin(debugResult)));
            }
            if (config.presentation) {
                emitEvent(
                    *diagnostics,
                    core::LogLevel::Info,
                    "rhi.validation.enabled",
                    "Vulkan Validation messenger enabled");
            }
        }
        return {};
    }

    std::expected<void, core::Error> createSurface() {
        const auto createWin32Surface = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
            getInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
        if (!createWin32Surface || !vkDestroySurfaceKHR || !vkGetPhysicalDeviceSurfaceSupportKHR) {
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Instance,
                "Win32 surface entry points are unavailable"));
        }
        const auto window = static_cast<HWND>(config.presentation->windowHandle);
        VkWin32SurfaceCreateInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        info.hwnd = window;
        info.hinstance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(window, GWLP_HINSTANCE));
        if (!info.hinstance) {
            return std::unexpected(makeError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Instance,
                "could not obtain the window's HINSTANCE",
                osOrigin()));
        }
        const VkResult result = createWin32Surface(instance, &info, nullptr, &surface);
        if (result != VK_SUCCESS) {
            surface = VK_NULL_HANDLE;
            return std::unexpected(makeError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Instance,
                "vkCreateWin32SurfaceKHR failed",
                vulkanOrigin(result)));
        }
        return {};
    }

    std::expected<void, core::Error> queryInstanceExtensions() {
        std::uint32_t count = 0;
        VkResult result = vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
        if (result != VK_SUCCESS) {
            report.instanceExtensionQuery.status = QueryStatus::Failed;
            report.instanceExtensionQuery.vkResult = describe(result);
            return std::unexpected(makeError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "vkEnumerateInstanceExtensionProperties failed",
                vulkanOrigin(result)));
        }
        std::vector<VkExtensionProperties> properties(count);
        if (count > 0) {
            result = vkEnumerateInstanceExtensionProperties(nullptr, &count, properties.data());
            if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
                report.instanceExtensionQuery.status = QueryStatus::Failed;
                report.instanceExtensionQuery.vkResult = describe(result);
                return std::unexpected(makeError(
                    core::ErrorCategory::QueryFailed,
                    core::ErrorStage::Capability,
                    "vkEnumerateInstanceExtensionProperties failed",
                    vulkanOrigin(result)));
            }
            properties.resize(std::min<std::size_t>(properties.size(), count));
        }
        report.instanceExtensionQuery.status = QueryStatus::Success;
        for (const VkExtensionProperties& property : properties) {
            report.extensions.push_back(
                ExtensionInfo{
                    ExtensionScope::Instance, property.extensionName, property.specVersion});
        }
        return {};
    }

    std::expected<std::vector<VkPhysicalDevice>, core::Error> enumerateDevices() {
        std::vector<VkPhysicalDevice> devices;
        for (int attempt = 0; attempt < kMaxEnumerationAttempts; ++attempt) {
            std::uint32_t count = 0;
            VkResult result = vkEnumeratePhysicalDevices(instance, &count, nullptr);
            if (result != VK_SUCCESS) {
                return std::unexpected(makeError(
                    core::ErrorCategory::QueryFailed,
                    core::ErrorStage::Enumeration,
                    "vkEnumeratePhysicalDevices failed while counting devices",
                    vulkanOrigin(result)));
            }
            devices.resize(count);
            if (count == 0) {
                return devices;
            }
            result = vkEnumeratePhysicalDevices(instance, &count, devices.data());
            if (result == VK_SUCCESS) {
                devices.resize(std::min<std::size_t>(devices.size(), count));
                return devices;
            }
            if (result != VK_INCOMPLETE) {
                return std::unexpected(makeError(
                    core::ErrorCategory::QueryFailed,
                    core::ErrorStage::Enumeration,
                    "vkEnumeratePhysicalDevices failed",
                    vulkanOrigin(result)));
            }
        }
        return std::unexpected(makeError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Enumeration,
            "vkEnumeratePhysicalDevices kept returning VK_INCOMPLETE after 3 attempts",
            vulkanOrigin(VK_INCOMPLETE)));
    }

    std::expected<VkPhysicalDevice, core::Error>
    selectDevice(const std::vector<VkPhysicalDevice>& devices) {
        if (devices.empty()) {
            return std::unexpected(makeError(
                core::ErrorCategory::DeviceNotFound,
                core::ErrorStage::Enumeration,
                "vkEnumeratePhysicalDevices returned no physical device"));
        }
        if (const auto* explicitIndex = std::get_if<ExplicitDeviceIndex>(&config.device);
            explicitIndex != nullptr) {
            if (explicitIndex->index >= devices.size()) {
                return std::unexpected(makeError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Enumeration,
                    "explicit device index " + std::to_string(explicitIndex->index) +
                        " is out of range (" + std::to_string(devices.size()) +
                        " device(s) enumerated)"));
            }
            return devices[explicitIndex->index];
        }
        return devices.front();
    }

    std::expected<void, core::Error> checkPresentationSupport(VkPhysicalDevice physical) {
        std::uint32_t count = 0;
        VkResult result = vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
        if (result == VK_SUCCESS && count > 0) {
            std::vector<VkExtensionProperties> extensions(count);
            result =
                vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, extensions.data());
            if (result == VK_SUCCESS) {
                extensions.resize(count);
                for (const char* name :
                     {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                      VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME}) {
                    if (std::ranges::none_of(extensions, [name](const auto& extension) {
                            return std::string_view(extension.extensionName) == name;
                        })) {
                        return std::unexpected(makeError(
                            core::ErrorCategory::QueryFailed,
                            core::ErrorStage::Capability,
                            std::string("presentation requires ") + name));
                    }
                }
                VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR maintenance{};
                maintenance.sType =
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR;
                VkPhysicalDeviceFeatures2 features{};
                features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                features.pNext = &maintenance;
                vkGetPhysicalDeviceFeatures2(physical, &features);
                if (maintenance.swapchainMaintenance1 == VK_TRUE) {
                    return {};
                }
                return std::unexpected(makeError(
                    core::ErrorCategory::QueryFailed,
                    core::ErrorStage::Capability,
                    "the device cannot enable swapchainMaintenance1 presentation fences"));
            }
        }
        return std::unexpected(makeError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            "could not enumerate device extensions for presentation",
            vulkanOrigin(result)));
    }

    std::expected<QueueFamilies, core::Error> graphicsFamilies(VkPhysicalDevice physical) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        if (detail::apiVariant(properties.apiVersion) != 0 ||
            compatibilityVersion(properties.apiVersion) <
                compatibilityVersion(config.requestedApi)) {
            return std::unexpected(makeError(
                core::ErrorCategory::ApiVersionUnsupported,
                core::ErrorStage::Capability,
                "the physical device does not support requested Vulkan API " +
                    apiText(config.requestedApi)));
        }
        VkPhysicalDeviceVulkan13Features core13{};
        core13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &core13;
        vkGetPhysicalDeviceFeatures2(physical, &features);
        if (core13.dynamicRendering != VK_TRUE || core13.synchronization2 != VK_TRUE) {
            const char* missing =
                core13.dynamicRendering != VK_TRUE ? "dynamicRendering" : "synchronization2";
            return std::unexpected(makeError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                std::string("missing required Vulkan 1.3 feature: ") + missing));
        }
        if (surface != VK_NULL_HANDLE) {
            if (auto support = checkPresentationSupport(physical); !support) {
                return std::unexpected(std::move(support.error()));
            }
        }

        std::uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> queues(count);
        if (!queues.empty()) {
            vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, queues.data());
        }
        std::optional<std::uint32_t> graphics;
        std::optional<std::uint32_t> present;
        for (std::uint32_t family = 0; family < count; ++family) {
            if (queues[family].queueCount == 0) {
                continue;
            }
            const bool canDraw = (queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
            if (canDraw && !graphics) {
                graphics = family;
            }
            if (surface == VK_NULL_HANDLE) {
                if (canDraw) {
                    return QueueFamilies{family, family};
                }
                continue;
            }
            VkBool32 canPresent = VK_FALSE;
            const VkResult result =
                vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &canPresent);
            if (result != VK_SUCCESS) {
                return std::unexpected(makeError(
                    core::ErrorCategory::QueryFailed,
                    core::ErrorStage::Capability,
                    "vkGetPhysicalDeviceSurfaceSupportKHR failed",
                    vulkanOrigin(result)));
            }
            if (canPresent == VK_TRUE) {
                if (canDraw) {
                    return QueueFamilies{family, family};
                }
                if (!present) {
                    present = family;
                }
            }
        }
        if (graphics && present) {
            return QueueFamilies{*graphics, *present};
        }
        return std::unexpected(makeError(
            core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            graphics ? "the physical device exposes no queue for this surface"
                     : "the physical device exposes no graphics queue"));
    }

    std::expected<QueueFamilies, core::Error>
    selectGraphicsDevice(const std::vector<VkPhysicalDevice>& devices, VkPhysicalDevice& selected) {
        if (vkGetPhysicalDeviceProperties == nullptr || vkGetPhysicalDeviceFeatures2 == nullptr ||
            vkGetPhysicalDeviceQueueFamilyProperties == nullptr ||
            (surface != VK_NULL_HANDLE && vkEnumerateDeviceExtensionProperties == nullptr)) {
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Capability,
                "Vulkan graphics device discovery entry points are unavailable"));
        }
        auto family = graphicsFamilies(selected);
        if (family || std::holds_alternative<ExplicitDeviceIndex>(config.device)) {
            return family;
        }
        for (std::size_t index = 1; index < devices.size(); ++index) {
            if (auto alternative = graphicsFamilies(devices[index]); alternative) {
                selected = devices[index];
                return alternative;
            }
        }
        return family;
    }

    void queryVulkan14Features(VkPhysicalDevice physical) {
        VkPhysicalDeviceVulkan14Features core14{};
        core14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &core14;
        vkGetPhysicalDeviceFeatures2(physical, &features);
        report.features["maintenance5"] =
            FeatureInfo{QueryStatus::Success, core14.maintenance5 == VK_TRUE};
        report.features["maintenance6"] =
            FeatureInfo{QueryStatus::Success, core14.maintenance6 == VK_TRUE};
        report.features["dynamicRenderingLocalRead"] =
            FeatureInfo{QueryStatus::Success, core14.dynamicRenderingLocalRead == VK_TRUE};
        report.features["hostImageCopy"] =
            FeatureInfo{QueryStatus::Success, core14.hostImageCopy == VK_TRUE};
    }

    std::expected<DescriptorHeapLimits, core::Error> queryHeapLimits(VkPhysicalDevice physical) {
        if (report.descriptorHeap != DescriptorHeapStatus::Supported ||
            !hasExtension(
                report.extensions,
                ExtensionScope::Device,
                VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME)) {
            return std::unexpected(makeError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "VK_EXT_descriptor_heap, its descriptorHeap feature, or its shader dependency is "
                "unavailable"));
        }
        if (vkGetPhysicalDeviceProperties2 == nullptr || vkGetDeviceProcAddr == nullptr) {
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Capability,
                "Vulkan Descriptor Heap property or device lookup entry point is unavailable"));
        }

        VkPhysicalDeviceVulkan12Features heap12{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceMaintenance5Features heapMaint5{};
        heapMaint5.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES;
        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &heap12;
        heap12.pNext = &heapMaint5;
        vkGetPhysicalDeviceFeatures2(physical, &features);
        if (heap12.bufferDeviceAddress != VK_TRUE ||
            heap12.shaderSampledImageArrayNonUniformIndexing != VK_TRUE ||
            (config.enableGBuffer && heap12.runtimeDescriptorArray != VK_TRUE) ||
            heapMaint5.maintenance5 != VK_TRUE) {
            return std::unexpected(makeError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "Descriptor Heap requires bufferDeviceAddress, non-uniform sampled image "
                "indexing, runtimeDescriptorArray (for GBuffer), and maintenance5"));
        }

        VkPhysicalDeviceDescriptorHeapPropertiesEXT heap{};
        heap.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &heap;
        vkGetPhysicalDeviceProperties2(physical, &properties);
        const DescriptorHeapLimits limits{
            heap.samplerHeapAlignment,
            heap.resourceHeapAlignment,
            heap.maxSamplerHeapSize,
            heap.maxResourceHeapSize,
            heap.minSamplerHeapReservedRange,
            heap.minResourceHeapReservedRange,
            heap.samplerDescriptorSize,
            heap.samplerDescriptorAlignment,
            heap.imageDescriptorSize,
            heap.imageDescriptorAlignment,
            heap.bufferDescriptorSize,
            heap.bufferDescriptorAlignment,
            heap.maxPushDataSize};
        if (!detail::validateDescriptorHeapLimits(limits)) {
            return std::unexpected(makeError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "Vulkan reports unusable Descriptor Heap limits"));
        }
        if (config.enableStaticScene && limits.maxPushDataSize < 128u) {
            return std::unexpected(makeError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "Descriptor Heap scene rendering requires maxPushDataSize >= 128"));
        }
        return limits;
    }

    std::expected<void, core::Error>
    createDevice(VkPhysicalDevice physical, QueueFamilies families) {
        if (vkCreateDevice == nullptr || vkDestroyDevice == nullptr ||
            vkGetDeviceQueue == nullptr) {
            return std::unexpected(makeError(
                core::ErrorCategory::LoaderSymbolMissing,
                core::ErrorStage::Capability,
                "Vulkan logical device entry points are unavailable"));
        }
        constexpr float priority = 1.0F;
        VkDeviceQueueCreateInfo queue{};
        queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queue.queueFamilyIndex = families.graphics;
        queue.queueCount = 1;
        queue.pQueuePriorities = &priority;
        std::array queues{queue, queue};
        queues[1].queueFamilyIndex = families.present;
        VkPhysicalDeviceVulkan13Features core13{};
        core13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        core13.dynamicRendering = VK_TRUE;
        core13.synchronization2 = VK_TRUE;
        VkDeviceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        info.pNext = &core13;
        info.queueCreateInfoCount = families.graphics == families.present ? 1u : 2u;
        info.pQueueCreateInfos = queues.data();

        std::vector<const char*> extensions;
        std::optional<DescriptorHeapLimits> heapLimits;
        VkPhysicalDeviceVulkan12Features core12{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        bool enableCore12 = false;
        VkPhysicalDeviceMaintenance5Features heapMaint5{};
        VkPhysicalDeviceDescriptorHeapFeaturesEXT heap{};
        if (config.enableDescriptorHeap) {
            auto limits = queryHeapLimits(physical);
            if (!limits) {
                return std::unexpected(std::move(limits.error()));
            }
            heapLimits = *limits;
            core12.bufferDeviceAddress = VK_TRUE;
            core12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            if (config.enableGBuffer) {
                core12.runtimeDescriptorArray = VK_TRUE;
            }
            enableCore12 = true;
            heapMaint5.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES;
            heapMaint5.maintenance5 = VK_TRUE;
            heap.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT;
            heap.descriptorHeap = VK_TRUE;
            core13.pNext = &heapMaint5;
            heapMaint5.pNext = &heap;
            extensions.push_back(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
        }
        VkPhysicalDeviceFeatures drawFeatures{};
        bool staticIndirect = false;
        if (config.staticIndirect) {
            VkPhysicalDeviceVulkan12Features queried12{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features.pNext = &queried12;
            vkGetPhysicalDeviceFeatures2(physical, &features);
            std::uint32_t queueCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(physical, &queueCount, nullptr);
            std::vector<VkQueueFamilyProperties> availableQueues(queueCount);
            vkGetPhysicalDeviceQueueFamilyProperties(physical, &queueCount, availableQueues.data());
            staticIndirect = queried12.drawIndirectCount && features.features.multiDrawIndirect &&
                             features.features.drawIndirectFirstInstance &&
                             (availableQueues[families.graphics].queueFlags & VK_QUEUE_COMPUTE_BIT);
            if (staticIndirect) {
                drawFeatures.multiDrawIndirect = VK_TRUE;
                drawFeatures.drawIndirectFirstInstance = VK_TRUE;
                info.pEnabledFeatures = &drawFeatures;
                core12.drawIndirectCount = VK_TRUE;
                enableCore12 = true;
            } else {
                const char* reason =
                    !features.features.drawIndirectFirstInstance ? "drawIndirectFirstInstance"
                    : !queried12.drawIndirectCount               ? "drawIndirectCount"
                    : !features.features.multiDrawIndirect       ? "multiDrawIndirect"
                                                                 : "compute on the graphics queue";
                emitEvent(
                    *diagnostics,
                    core::LogLevel::Info,
                    "rhi.static-indirect.fallback",
                    std::string("unavailable: ") + reason);
            }
        }
        if (config.gpuDriven) {
            VkPhysicalDeviceVulkan12Features queried12{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features.pNext = &queried12;
            vkGetPhysicalDeviceFeatures2(physical, &features);
            if (!queried12.drawIndirectCount || !features.features.multiDrawIndirect) {
                return std::unexpected(makeError(
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    "GPU-driven draw requires drawIndirectCount and multiDrawIndirect"));
            }
            drawFeatures.multiDrawIndirect = VK_TRUE;
            info.pEnabledFeatures = &drawFeatures;
            core12.drawIndirectCount = VK_TRUE;
            enableCore12 = true;
        }
        VkPhysicalDeviceDescriptorIndexingFeatures indexing{};
        detail::SetBindingLimits bindingLimits{};
        const bool bindlessMaterials = config.enableStaticScene && config.enableSetBinding;
        auto bindingImageCount = detail::kSetImageCount;
        if (config.enableSetBinding) {
            indexing.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
            VkPhysicalDeviceFeatures2 features{};
            features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            features.pNext = &indexing;
            vkGetPhysicalDeviceFeatures2(physical, &features);
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(physical, &properties);
            const auto& limits = properties.limits;
            bindingLimits = {
                indexing.shaderSampledImageArrayNonUniformIndexing == VK_TRUE,
                std::min(
                    limits.maxPerStageDescriptorSampledImages,
                    limits.maxDescriptorSetSampledImages),
                std::min(limits.maxPerStageDescriptorSamplers, limits.maxDescriptorSetSamplers),
                limits.maxPerStageResources};
            if (bindlessMaterials) {
                if (!indexing.runtimeDescriptorArray) {
                    return std::unexpected(makeError(
                        core::ErrorCategory::RequestedApiUnsupported,
                        core::ErrorStage::Capability,
                        "Bindless materials require runtimeDescriptorArray"));
                }
                const auto stageImages = bindingLimits.total > detail::kSetSamplerCount
                                             ? bindingLimits.total - detail::kSetSamplerCount
                                             : 0;
                bindingImageCount =
                    std::min({bindingLimits.images, stageImages, detail::kStaticSceneImageLimit});
            }
            const auto check =
                detail::checkSetBinding(bindingLimits, bindingImageCount, detail::kSetSamplerCount);
            if (check != detail::SetBindingCheck::Ready) {
                const char* reason = "maxPerStageResources";
                switch (check) {
                case detail::SetBindingCheck::MissingFeature:
                    reason = "shaderSampledImageArrayNonUniformIndexing";
                    break;
                case detail::SetBindingCheck::ImageLimit:
                    reason = "sampled image descriptor limits";
                    break;
                case detail::SetBindingCheck::SamplerLimit:
                    reason = "sampler descriptor limits";
                    break;
                case detail::SetBindingCheck::StageLimit:
                case detail::SetBindingCheck::Ready:
                    break;
                }
                return std::unexpected(makeError(
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    std::string("Descriptor Set binding requires ") + reason));
            }
            indexing = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
            indexing.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            indexing.runtimeDescriptorArray = bindlessMaterials ? VK_TRUE : VK_FALSE;
            if (enableCore12) {
                core12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
                core12.runtimeDescriptorArray = bindlessMaterials ? VK_TRUE : VK_FALSE;
            } else {
                indexing.pNext = core13.pNext;
                core13.pNext = &indexing;
            }
        }
        if (enableCore12) {
            core12.pNext = core13.pNext;
            core13.pNext = &core12;
        }
        VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR maintenance{};
        if (surface != VK_NULL_HANDLE) {
            maintenance.sType =
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR;
            maintenance.swapchainMaintenance1 = VK_TRUE;
            maintenance.pNext = core13.pNext;
            core13.pNext = &maintenance;
            extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            extensions.push_back(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        }
        info.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        const VkResult result = vkCreateDevice(physical, &info, nullptr, &graphicsDevice);
        if (result != VK_SUCCESS) {
            graphicsDevice = VK_NULL_HANDLE;
            return std::unexpected(makeError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreateDevice failed",
                vulkanOrigin(result)));
        }
        vkGetDeviceQueue(graphicsDevice, families.graphics, 0, &graphicsQueue);
        if (graphicsQueue == VK_NULL_HANDLE) {
            return std::unexpected(makeError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkGetDeviceQueue did not return the graphics queue"));
        }
        graphicsPhysical = physical;
        if (heapLimits) {
            const auto resolveHeapCommand = [&](const char* command) -> PFN_vkVoidFunction {
                return vkGetDeviceProcAddr(graphicsDevice, command);
            };
            const std::array<std::pair<const char*, PFN_vkVoidFunction*>, 5> commands{{
                {"vkWriteResourceDescriptorsEXT",
                 reinterpret_cast<PFN_vkVoidFunction*>(&heapDispatch.writeResourceDescriptors)},
                {"vkWriteSamplerDescriptorsEXT",
                 reinterpret_cast<PFN_vkVoidFunction*>(&heapDispatch.writeSamplerDescriptors)},
                {"vkCmdBindResourceHeapEXT",
                 reinterpret_cast<PFN_vkVoidFunction*>(&heapDispatch.cmdBindResourceHeap)},
                {"vkCmdBindSamplerHeapEXT",
                 reinterpret_cast<PFN_vkVoidFunction*>(&heapDispatch.cmdBindSamplerHeap)},
                {"vkCmdPushDataEXT",
                 reinterpret_cast<PFN_vkVoidFunction*>(&heapDispatch.cmdPushData)},
            }};
            for (const auto& [command, slot] : commands) {
                const PFN_vkVoidFunction entry = resolveHeapCommand(command);
                if (entry == nullptr) {
                    heapDispatch = {};
                    return std::unexpected(makeError(
                        core::ErrorCategory::LoaderSymbolMissing,
                        core::ErrorStage::Capability,
                        std::string("enabled Descriptor Heap has no device entry point: ") +
                            command));
                }
                *slot = entry;
            }
            emitEvent(
                *diagnostics,
                core::LogLevel::Info,
                "rhi.device.descriptor-heap.enabled",
                "VK_EXT_descriptor_heap enabled and write/bind/push device entry points resolved");
        }
        graphicsInfo =
            GraphicsDeviceInfo{families.graphics, debugMessenger != VK_NULL_HANDLE, heapLimits};
        if (config.enableDescriptorHeap && config.enableStaticScene) {
            auto owner = resourcesForCreation();
            if (!owner) {
                return std::unexpected(std::move(owner.error()));
            }
            constexpr std::array white{
                std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255}};
            auto whiteImage = (*owner)->createSampledImage({1, 1}, white);
            if (!whiteImage) {
                return std::unexpected(std::move(whiteImage.error()));
            }
            VkSamplerCreateInfo nearestRepeat{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            nearestRepeat.magFilter = VK_FILTER_NEAREST;
            nearestRepeat.minFilter = VK_FILTER_NEAREST;
            nearestRepeat.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            nearestRepeat.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            nearestRepeat.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            nearestRepeat.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;

            VkSamplerCreateInfo nearestClamp{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            nearestClamp.magFilter = VK_FILTER_NEAREST;
            nearestClamp.minFilter = VK_FILTER_NEAREST;
            nearestClamp.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            nearestClamp.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            nearestClamp.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            nearestClamp.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

            VkSamplerCreateInfo linearClamp{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            linearClamp.magFilter = VK_FILTER_LINEAR;
            linearClamp.minFilter = VK_FILTER_LINEAR;
            linearClamp.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            linearClamp.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            linearClamp.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            linearClamp.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            linearClamp.maxLod = VK_LOD_CLAMP_NONE;

            const detail::DescriptorHeapCapacity capacity{
                detail::kHeapTotalSceneImages,
                detail::kHeapSceneBufferCount,
                detail::kHeapSceneSamplerCount};
            descriptorHeap.emplace();
            if (auto opened = descriptorHeap->open(
                    physical,
                    graphicsDevice,
                    **owner,
                    *heapLimits,
                    heapDispatch,
                    capacity,
                    *whiteImage,
                    VK_FORMAT_R8G8B8A8_UNORM,
                    nearestRepeat);
                !opened) {
                return opened;
            }
            auto clampSlot = descriptorHeap->registerSampler(nearestClamp);
            if (!clampSlot) {
                return std::unexpected(std::move(clampSlot.error()));
            }
            auto envSlot = descriptorHeap->registerSampler(linearClamp);
            if (!envSlot) {
                return std::unexpected(std::move(envSlot.error()));
            }
            const VkSamplerCreateInfo shadowCompare =
                detail::presentation::makeShadowCompareSamplerInfo(physical);
            auto shadowSlot = descriptorHeap->registerSampler(shadowCompare);
            if (!shadowSlot) {
                return std::unexpected(std::move(shadowSlot.error()));
            }
            if (auto published = descriptorHeap->publishCompleted(true); !published) {
                return std::unexpected(std::move(published.error()));
            }
            if (descriptorHeap->resolveSampler(*clampSlot) != 1u ||
                descriptorHeap->resolveSampler(*envSlot) != 2u ||
                descriptorHeap->resolveSampler(*shadowSlot) != 3u) {
                return std::unexpected(makeError(
                    core::ErrorCategory::InternalError,
                    core::ErrorStage::Capability,
                    "Descriptor Heap fixed sampler slots did not map to slots 1, 2 and 3"));
            }
            emitEvent(
                *diagnostics,
                core::LogLevel::Info,
                "rhi.binding.heap.ready",
                "path=descriptor-heap images=" + std::to_string(detail::kHeapTotalSceneImages) +
                    " buffers=" + std::to_string(detail::kHeapSceneBufferCount) +
                    " samplers=" + std::to_string(detail::kHeapSceneSamplerCount) +
                    " validation=" + (graphicsInfo->validationEnabled ? "enabled" : "disabled"));
        }
        if (config.enableSetBinding) {
            auto owner = resourcesForCreation();
            if (!owner) {
                return std::unexpected(std::move(owner.error()));
            }
            constexpr std::array white{
                std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255}};
            const auto makeBoundView =
                [owner](LegacyImageHandle image) -> std::expected<VkImageView, core::Error> {
                auto handle = (*owner)->createImageView(image);
                if (!handle) {
                    return std::unexpected(std::move(handle.error()));
                }
                return (*owner)->retainSampledView(*handle);
            };
            auto whiteImage = (*owner)->createSampledImage({1, 1}, white);
            if (!whiteImage) {
                return std::unexpected(std::move(whiteImage.error()));
            }
            auto view = makeBoundView(*whiteImage);
            if (!view) {
                return std::unexpected(std::move(view.error()));
            }
            setBinding.emplace(graphicsDevice, **owner);
            if (auto opened = setBinding->open(*view, bindingImageCount, bindlessMaterials);
                !opened) {
                return opened;
            }
            if (config.enableSetBindingSample) {
                constexpr std::array stripes{
                    std::byte{255},
                    std::byte{0},
                    std::byte{0},
                    std::byte{255},
                    std::byte{0},
                    std::byte{255},
                    std::byte{0},
                    std::byte{255}};
                constexpr std::array blue{
                    std::byte{0}, std::byte{0}, std::byte{255}, std::byte{255}};
                auto stripesImage = (*owner)->createSampledImage({2, 1}, stripes);
                if (!stripesImage) {
                    return std::unexpected(std::move(stripesImage.error()));
                }
                retirementImage = *stripesImage;
                auto stripesView = makeBoundView(*stripesImage);
                if (!stripesView) {
                    return std::unexpected(std::move(stripesView.error()));
                }
                auto secondView = makeBoundView(*stripesImage);
                if (!secondView) {
                    return std::unexpected(std::move(secondView.error()));
                }
                auto blueImage = (*owner)->createSampledImage({1, 1}, blue);
                if (!blueImage) {
                    return std::unexpected(std::move(blueImage.error()));
                }
                auto blueView = makeBoundView(*blueImage);
                if (!blueView) {
                    return std::unexpected(std::move(blueView.error()));
                }
                const auto checkTransfers = [&]() -> std::expected<void, core::Error> {
                    std::array<std::byte, stripes.size()> bytes{};
                    const auto upload = (*owner)->uploadImage(*stripesImage, stripes);
                    const auto read = (*owner)->readbackImage(*stripesImage, bytes);
                    if (upload || read ||
                        upload.error().category != core::ErrorCategory::InvalidState ||
                        read.error().category != core::ErrorCategory::InvalidState) {
                        return std::unexpected(makeError(
                            core::ErrorCategory::InternalError,
                            core::ErrorStage::Capability,
                            "binding sample expected upload and readback to reject the shared "
                            "image"));
                    }
                    return {};
                };
                if (auto checked = checkTransfers(); !checked) {
                    return checked;
                }
                if (config.verifyBindingRetirement) {
                    auto replacement = makeBoundView(*blueImage);
                    if (!replacement) {
                        return std::unexpected(std::move(replacement.error()));
                    }
                    replacementView = *replacement;
                }
                if (auto populated =
                        setBinding->populateSample(*stripesView, *blueView, *secondView);
                    !populated) {
                    return populated;
                }
                if (auto checked = checkTransfers(); !checked) {
                    return checked;
                }
            }
            emitEvent(
                *diagnostics,
                core::LogLevel::Info,
                "rhi.binding.set.ready",
                "path=descriptor-set images=" + std::to_string(bindingImageCount) +
                    " samplers=" + std::to_string(detail::kSetSamplerCount) +
                    " default_slot=0 shaderSampledImageArrayNonUniformIndexing=true" +
                    " image_limit=" + std::to_string(bindingLimits.images) +
                    " sampler_limit=" + std::to_string(bindingLimits.samplers) +
                    " stage_limit=" + std::to_string(bindingLimits.total) + " log_level=" +
                    core::toString(
                        diagnostics->enabled(core::LogLevel::Debug) ? core::LogLevel::Debug
                                                                    : core::LogLevel::Info) +
                    " validation=" + (graphicsInfo->validationEnabled ? "enabled" : "disabled"));
            if (diagnostics->enabled(core::LogLevel::Debug)) {
                const auto reportSlots = [&](std::string_view kind, std::uint32_t count) {
                    for (std::uint32_t slot = 0; slot < count; ++slot) {
                        emitEvent(
                            *diagnostics,
                            core::LogLevel::Debug,
                            "rhi.binding.set.slot-initialized",
                            "type=" + std::string(kind) + " slot=" + std::to_string(slot) +
                                " default_slot=0");
                    }
                };
                reportSlots("image", bindingImageCount);
                reportSlots("sampler", detail::kSetSamplerCount);
            }
        }
        if (surface != VK_NULL_HANDLE) {
            VkQueue presentQueue = VK_NULL_HANDLE;
            vkGetDeviceQueue(graphicsDevice, families.present, 0, &presentQueue);
            if (!presentQueue) {
                return std::unexpected(makeError(
                    core::ErrorCategory::InitializationFailed,
                    core::ErrorStage::Capability,
                    "vkGetDeviceQueue did not return the present queue"));
            }
            presenter.emplace(graphicsDevice, graphicsQueue, presentQueue);
            if (config.gpuDriven) {
                const auto& input = *config.gpuDriven;
                const auto count = input.objects.size() / 32;
                if (input.positions.empty() || input.positions.size() % 3 != 0) {
                    return std::unexpected(makeError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Capability,
                        "GPU-driven draw requires packed XYZ vertex positions"));
                }
                VkPhysicalDeviceProperties properties{};
                vkGetPhysicalDeviceProperties(physical, &properties);
                if (count > properties.limits.maxDrawIndirectCount || count > UINT32_MAX) {
                    return std::unexpected(makeError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Capability,
                        "GPU-driven capacity exceeds maxDrawIndirectCount"));
                }
                for (auto& frame : cullFrames) {
                    frame.emplace(
                        instance,
                        physical,
                        graphicsDevice,
                        graphicsQueue,
                        families.graphics,
                        compatibilityVersion(config.requestedApi));
                    if (auto ready = frame->prepareCull(
                            input.planes,
                            input.objects,
                            input.compute,
                            static_cast<std::uint32_t>(count),
                            input.positions);
                        !ready) {
                        return ready;
                    }
                }
                presenter->setCullFrames(
                    {&*cullFrames[0], &*cullFrames[1]}, static_cast<std::uint32_t>(count));
            }
            if (config.enableStaticScene) {
                auto owner = resourcesForCreation();
                if (!owner) {
                    return std::unexpected(owner.error());
                }
                staticScene.emplace(
                    **owner,
                    config.enableGBuffer,
                    bindlessMaterials ? &*setBinding : nullptr,
                    descriptorHeap ? &*descriptorHeap : nullptr);
                if (auto ready =
                        staticScene->open(staticIndirect ? &*config.staticIndirect : nullptr);
                    !ready) {
                    return ready;
                }
            }
            detail::DeviceResources* presentationResources = resources ? &*resources : nullptr;
            if (!presentationResources &&
                (config.overlayShaders || config.deferredLighting || config.enableStaticScene)) {
                auto owner = resourcesForCreation();
                if (!owner) {
                    return std::unexpected(owner.error());
                }
                presentationResources = *owner;
            }
            if (auto opened = presenter->open(
                    physical,
                    surface,
                    families.graphics,
                    families.present,
                    {config.presentation->width, config.presentation->height},
                    staticIndirect           ? &config.staticIndirect->graphics
                    : config.triangleShaders ? &*config.triangleShaders
                                             : nullptr,
                    config.enableScreenshot,
                    staticScene                     ? staticScene->layout()
                    : config.enableSetBindingSample ? setBinding->layout()
                                                    : VK_NULL_HANDLE,
                    config.enableSetBindingSample ? setBinding->set() : VK_NULL_HANDLE,
                    staticScene ? &*staticScene : nullptr,
                    config.enableGBuffer,
                    config.deferredLighting ? &*config.deferredLighting : nullptr,
                    config.planPresentation,
                    config.presentationSpec ? &*config.presentationSpec : nullptr,
                    descriptorHeap ? &*descriptorHeap : nullptr,
                    presentationResources,
                    config.overlayShaders ? &*config.overlayShaders : nullptr,
                    config.presentation->presentMode);
                !opened) {
                return opened;
            }
            presenter->deferCapture(config.verifyBindingRetirement);
            if (config.triangleShaders) {
                emitEvent(
                    *diagnostics,
                    core::LogLevel::Info,
                    "rhi.presentation.triangle-pipeline",
                    "Dynamic Rendering triangle pipeline created");
            }
            emitEvent(
                *diagnostics,
                core::LogLevel::Info,
                "rhi.presentation.ready",
                "Vulkan swapchain ready with " + std::to_string(presenter->imageCount()) +
                    " images and two frame contexts");
        }
        return {};
    }

    void queryDeviceFacts(VkPhysicalDevice device) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device, &properties);
        report.deviceApi = properties.apiVersion;
        report.apiVariants.device = detail::apiVariant(properties.apiVersion);
        report.deviceName = properties.deviceName;
        report.driverVersion = properties.driverVersion;

        std::uint32_t count = 0;
        VkResult result = vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
        if (result != VK_SUCCESS) {
            report.deviceExtensionQuery.status = QueryStatus::Failed;
            report.deviceExtensionQuery.vkResult = describe(result);
            report.errors.push_back(
                ReportError{
                    core::ErrorStage::Capability,
                    core::ErrorCategory::QueryFailed,
                    describe(result)});
            return;
        }
        std::vector<VkExtensionProperties> propertiesList(count);
        if (count > 0) {
            result = vkEnumerateDeviceExtensionProperties(
                device, nullptr, &count, propertiesList.data());
            if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
                report.deviceExtensionQuery.status = QueryStatus::Failed;
                report.deviceExtensionQuery.vkResult = describe(result);
                report.errors.push_back(
                    ReportError{
                        core::ErrorStage::Capability,
                        core::ErrorCategory::QueryFailed,
                        describe(result)});
                return;
            }
            propertiesList.resize(std::min<std::size_t>(propertiesList.size(), count));
        }
        report.deviceExtensionQuery.status = QueryStatus::Success;
        for (const VkExtensionProperties& property : propertiesList) {
            report.extensions.push_back(
                ExtensionInfo{
                    ExtensionScope::Device, property.extensionName, property.specVersion});
        }
        queryDescriptorHeap(device);
    }

    void queryDescriptorHeap(VkPhysicalDevice device) {
        constexpr std::string_view kExtension = "VK_EXT_descriptor_heap";
        report.features["VK_EXT_descriptor_heap"] = FeatureInfo{};
        if (!hasExtension(report.extensions, ExtensionScope::Device, kExtension)) {
            report.descriptorHeap = DescriptorHeapStatus::Unsupported;
            report.features["VK_EXT_descriptor_heap"] =
                FeatureInfo{QueryStatus::Success, std::optional<bool>(false)};
            return;
        }
#if defined(VK_EXT_descriptor_heap)
        VkPhysicalDeviceDescriptorHeapFeaturesEXT heapFeatures{};
        heapFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &heapFeatures;
        vkGetPhysicalDeviceFeatures2(device, &features);
        const bool supported = heapFeatures.descriptorHeap == VK_TRUE;
        report.descriptorHeap =
            supported ? DescriptorHeapStatus::Supported : DescriptorHeapStatus::Unsupported;
        report.features["VK_EXT_descriptor_heap"] =
            FeatureInfo{QueryStatus::Success, std::optional<bool>(supported)};
#else
        // The headers predate the extension, so the feature cannot be read faithfully.
        report.descriptorHeap = DescriptorHeapStatus::NotQueried;
        report.features["VK_EXT_descriptor_heap"] = FeatureInfo{};
#endif
    }

    void judge() {
        // Resolve the variant question first: the version judgment below depends on it.
        if (report.variantSupported == VariantSupport::Unknown) {
            if (report.apiVariants.loader.has_value() && report.apiVariants.device.has_value()) {
                report.variantSupported =
                    (*report.apiVariants.loader == 0 && *report.apiVariants.device == 0)
                        ? VariantSupport::True
                        : VariantSupport::False;
            }
        }

        const bool loaderEnough =
            report.loaderApi.has_value() && *report.loaderApi >= kApiVersion1_4;
        const bool deviceEnough =
            report.deviceApi.has_value() && *report.deviceApi >= kApiVersion1_4;
        const bool requestedEnough = config.requestedApi >= kApiVersion1_4;
        const bool created = report.instanceCreate.status == InstanceCreateStatus::Success;
        report.judgments.apiVersionSupported = loaderEnough && deviceEnough && requestedEnough &&
                                               created &&
                                               report.variantSupported == VariantSupport::True;

        const bool requiredPresent = std::all_of(
            config.requiredDeviceExtensions.begin(),
            config.requiredDeviceExtensions.end(),
            [&](const std::string& name) {
                return hasExtension(report.extensions, ExtensionScope::Device, name);
            });
        report.judgments.requiredCapabilitiesSupported = requiredPresent;

        if (report.loaderApi.has_value() && report.deviceApi.has_value()) {
            report.effectiveApi =
                std::min({*report.loaderApi, *report.deviceApi, config.requestedApi});
        }
    }

    // Releases whatever was acquired, in reverse order, and records what could not be released.
    void shutdown() {
        if (!std::exchange(ownsProcess, false)) {
            return;
        }
        bool retainPresentation = false;
        if (presenter) {
            if (auto error = presenter->close()) {
                noteCleanup(std::move(*error));
            }
            retainPresentation = presenter->hasSwapchain();
            presenter.reset();
        }
        bool retainResources = false;
        if (resources) {
            if (auto settled = resources->settleTransfer(true); !settled) {
                auto error = std::move(settled.error());
                error.stage = core::ErrorStage::Cleanup;
                error.category = core::ErrorCategory::CleanupFailed;
                noteCleanup(std::move(error));
            }
            retainResources =
                resources->hasPendingTransfer() ||
                (retainPresentation &&
                 (setBinding.has_value() || descriptorHeap.has_value() || staticScene.has_value()));
            if (staticScene && retainResources) {
                staticScene->abandon();
            }
            staticScene.reset();
            if (descriptorHeap && (retainPresentation || retainResources)) {
                descriptorHeap->abandon();
            }
            descriptorHeap.reset();
            if (retainResources) {
                resources->abandon();
            }
        }
        if (setBinding && (retainPresentation || retainResources)) {
            setBinding->abandon();
        }
        if (setBinding) {
            emitEvent(
                *diagnostics,
                core::LogLevel::Info,
                "rhi.binding.summary",
                "published=" + std::to_string(bindingPublications) +
                    " retired=" + std::to_string(bindingRetirements) + " reused=" +
                    std::to_string(bindingReuses) + " waits=" + std::to_string(bindingWaits));
        }
        setBinding.reset();
        for (auto& frame : cullFrames) {
            if (retainPresentation && frame) {
                frame->abandon();
            }
            frame.reset();
        }
        resources.reset();
        graphicsInfo.reset();
        if (graphicsDevice != VK_NULL_HANDLE && !retainPresentation && !retainResources) {
#ifdef AR_ENABLE_TEST_HOOKS
            g_process.shutdownOrder.push_back(4);
#endif
            vkDestroyDevice(graphicsDevice, nullptr);
            graphicsDevice = VK_NULL_HANDLE;
            graphicsQueue = VK_NULL_HANDLE;
        }
        if (surface != VK_NULL_HANDLE && !retainPresentation) {
            vkDestroySurfaceKHR(instance, surface, nullptr);
            surface = VK_NULL_HANDLE;
        }
        if (debugMessenger != VK_NULL_HANDLE) {
#ifdef AR_ENABLE_TEST_HOOKS
            g_process.shutdownOrder.push_back(5);
#endif
            vkDestroyDebugUtilsMessengerEXT(instance, debugMessenger, nullptr);
            debugMessenger = VK_NULL_HANDLE;
        }
        if (retainPresentation || retainResources) {
            if (retainPresentation) {
                retain(core::ResourceKind::Presentation);
            }
            if (retainResources) {
                retain(core::ResourceKind::DeviceResources);
            }
            retain(core::ResourceKind::Instance);
            retain(core::ResourceKind::OsModule);
            g_process.quarantined = true;
            g_process.active = false;
            return;
        }
        if (instance != VK_NULL_HANDLE) {
#ifdef AR_ENABLE_TEST_HOOKS
            ++g_process.destroyInstanceCalls;
            g_process.shutdownOrder.push_back(1);
#endif
            if (vkDestroyInstance != nullptr) {
                vkDestroyInstance(instance, nullptr);
            } else {
                retain(core::ResourceKind::Instance);
                noteCleanup(makeError(
                    core::ErrorCategory::CleanupFailed,
                    core::ErrorStage::Cleanup,
                    "vkDestroyInstance is unavailable, the instance was not released"));
            }
            instance = VK_NULL_HANDLE;
        }
        if (!residualResources.empty()) {
            // The instance is still alive: unloading the module or clearing the volk table would
            // leave a live instance behind a dangling entry table. Keep both, quarantine the
            // process, and let process exit release them (proposal: instance and module retained).
            g_process.quarantined = true;
            g_process.active = false;
            return;
        }
        if (volkInitialized) {
#ifdef AR_ENABLE_TEST_HOOKS
            ++g_process.volkFinalizeCalls;
            g_process.shutdownOrder.push_back(2);
#endif
            volkFinalize();
            volkInitialized = false;
        }
        if (module != nullptr) {
#ifdef AR_ENABLE_TEST_HOOKS
            ++g_process.unloadCalls;
            g_process.shutdownOrder.push_back(3);
            bool unloaded = false;
            if (g_process.failUnloadOnce) {
                g_process.failUnloadOnce = false;
                ::SetLastError(ERROR_INVALID_HANDLE);
            } else {
                unloaded = ::FreeLibrary(module) != FALSE;
            }
#else
            const bool unloaded = ::FreeLibrary(module) != FALSE;
#endif
            if (!unloaded) {
                retain(core::ResourceKind::OsModule);
                noteCleanup(makeError(
                    core::ErrorCategory::CleanupFailed,
                    core::ErrorStage::Cleanup,
                    "the loader module could not be unloaded",
                    osOrigin()));
            }
            module = nullptr;
        }
        getInstanceProcAddr = nullptr;
        if (!residualResources.empty()) {
            // Nothing about this state is retryable in P0: the leftover module or instance is
            // released only by process exit, and a second open would reuse a polluted process.
            g_process.quarantined = true;
        }
        g_process.active = false;
    }

    std::expected<void, core::Error> query() {
        report.capabilitySource = sourceFor(config);
        report.apiVariants.requested = detail::apiVariant(config.requestedApi);
        report.instanceCreate.requested = config.requestedApi;

        // Checked before any OS load, volk initialisation or instance creation: a process that
        // retained resources must not reuse the previously loaded entry table.
#ifdef AR_ENABLE_TEST_HOOKS
        ++g_process.quarantineChecks;
#endif
        if (g_process.quarantined) {
            report.productTargetSupported = false;
            report.result = core::ResultKind::InitializationFailed;
            report.errors.push_back(
                ReportError{
                    core::ErrorStage::Cleanup, core::ErrorCategory::CleanupFailed, std::nullopt});
            return std::unexpected(makeError(
                core::ErrorCategory::CleanupFailed,
                core::ErrorStage::Cleanup,
                "the process is quarantined: a previous cleanup retained resources",
                core::ErrorOrigin{kInternalOriginDomain, kQuarantinedProcessCode}));
        }
        if (auto error = validateRequest(config)) {
            return std::unexpected(std::move(*error));
        }
        if (g_process.active) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "a Vulkan session is already active in this process"));
        }
        g_process.active = true;
        ownsProcess = true;

        emitEvent(
            *diagnostics,
            core::LogLevel::Info,
            "rhi.query.start",
            "querying Vulkan capabilities for API " + apiText(config.requestedApi),
            core::ErrorStage::Validation);

        if (auto loaded = loadModule(); !loaded) {
            return loaded;
        }
        if (auto loaderApi = queryLoaderApi(); !loaderApi) {
            return loaderApi;
        }
        if (auto created = createInstance(); !created) {
            return created;
        }
        if (config.presentation) {
            if (auto created = createSurface(); !created) {
                return created;
            }
        }
        if (auto instanceExtensions = queryInstanceExtensions(); !instanceExtensions) {
            return instanceExtensions;
        }
        auto devices = enumerateDevices();
        if (!devices) {
            return std::unexpected(std::move(devices.error()));
        }
        auto device = selectDevice(*devices);
        if (!device) {
            return std::unexpected(std::move(device.error()));
        }
        std::optional<QueueFamilies> family;
        if (config.createGraphicsDevice) {
            auto selected = selectGraphicsDevice(*devices, *device);
            if (!selected) {
                return std::unexpected(std::move(selected.error()));
            }
            family = *selected;
        }
        queryDeviceFacts(*device);
        judge();

        if (report.deviceExtensionQuery.status == QueryStatus::Failed) {
            return std::unexpected(makeError(
                core::ErrorCategory::QueryFailed,
                core::ErrorStage::Capability,
                "the device extension list could not be queried"));
        }
        if (family) {
            if (config.requestedApi >= VK_API_VERSION_1_4) {
                queryVulkan14Features(*device);
            }
            if (auto created = createDevice(*device, *family); !created) {
                return created;
            }
        }

        report.productTargetSupported =
            report.judgments.apiVersionSupported && report.judgments.requiredCapabilitiesSupported;
        report.result = report.judgments.apiVersionSupported ? core::ResultKind::Success
                                                             : core::ResultKind::Unsupported;

        emitEvent(
            *diagnostics,
            core::LogLevel::Info,
            "rhi.query.complete",
            "device '" + report.deviceName + "' reports API " + apiText(*report.deviceApi) +
                ", descriptor heap " +
                (report.descriptorHeap == DescriptorHeapStatus::Supported ? "supported"
                                                                          : "not supported"),
            core::ErrorStage::Capability);
        return {};
    }

    QueryFailure failure(core::Error error) {
        shutdown();
        closed = true;
        report.productTargetSupported = false;
        report.result = resultKindFor(error.category);
        report.errors.push_back(
            ReportError{
                error.stage,
                error.category,
                error.origin.has_value() && error.origin->domain == "vulkan"
                    ? std::optional<VulkanResultInfo>(VulkanResultInfo{
                          static_cast<std::int32_t>(error.origin->code),
                          detail::vkResultName(static_cast<VkResult>(error.origin->code))})
                    : std::nullopt});
        emitEvent(
            *diagnostics,
            core::LogLevel::Error,
            "rhi.query.failed",
            error.message,
            error.stage,
            error.origin);
        QueryFailure result;
        result.error = std::move(error);
        result.cleanupErrors = cleanupErrors;
        // A rollback that could not release everything must report that fact upward; without it a
        // failed start would look like a clean release and the runtime summary would lose it.
        result.residualResources = residualResources;
        result.report = report;
        return result;
    }

    CloseResult doClose() {
        emitEvent(
            *diagnostics,
            core::LogLevel::Info,
            "rhi.close.start",
            "releasing Vulkan session resources",
            core::ErrorStage::Cleanup);
        shutdown();
        // Terminal for this session: a second close() returns the cached result, and a destructor
        // after an explicit close no longer retries the failed steps.
        closed = true;
        closeResult.closed = true;
        closeResult.errors = cleanupErrors;
        closeResult.residualResources = residualResources;
        closeResult.resourcesReleased = residualResources.empty();
        emitEvent(
            *diagnostics,
            closeResult.resourcesReleased ? core::LogLevel::Info : core::LogLevel::Error,
            "rhi.close.complete",
            closeResult.resourcesReleased ? "all Vulkan resources were released"
                                          : "some Vulkan resources were retained",
            core::ErrorStage::Cleanup);
        return closeResult;
    }
};

RhiSession::RhiSession(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

RhiSession::~RhiSession() {
    if (!m_impl || m_impl->closed) {
        return;
    }
    const CloseResult result = m_impl->doClose();
    if (!result.errors.empty()) {
        std::fputs("rhi: session destroyed without close; cleanup reported errors\n", stderr);
    }
}

std::expected<std::unique_ptr<RhiSession>, QueryFailure>
RhiSession::open(const QueryConfig& config, core::DiagnosticSession& diagnostics) {
    auto impl = std::make_unique<Impl>(diagnostics);
    impl->config = config;
    auto session = std::unique_ptr<RhiSession>(new RhiSession(std::move(impl)));
    if (auto queried = session->m_impl->query(); !queried) {
        return std::unexpected(session->m_impl->failure(std::move(queried.error())));
    }
    return session;
}

const CapabilityReport& RhiSession::report() const noexcept {
    if (m_impl->closed) {
        // The contract allows report() only while open and not closed. The frozen snapshot is
        // kept alive instead of dangling so this misuse stays observable rather than undefined;
        // test builds count it so the precondition breach cannot pass unnoticed.
#ifdef AR_ENABLE_TEST_HOOKS
        ++g_process.reportCallsAfterClose;
#endif
    }
    return m_impl->report;
}

CloseResult RhiSession::close() {
    if (m_impl->closed) {
        return m_impl->closeResult;
    }
    return m_impl->doClose();
}

std::optional<GraphicsDeviceInfo> RhiSession::graphicsDeviceInfo() const noexcept {
    return m_impl->graphicsInfo;
}

std::expected<PresentStatus, core::Error> RhiSession::presentFrame(
    std::uint32_t width,
    std::uint32_t height,
    FrameScreenshot* screenshot,
    const OverlayDrawList* overlay) {
    if (!m_impl->presenter) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this RHI session has no active swapchain"));
    }
    if (m_impl->config.verifyBindingRetirement && m_impl->retirementFrame == 2) {
        auto& table = *m_impl->setBinding;
        auto& presenter = *m_impl->presenter;
        auto& resources = *m_impl->resources;
        const auto first = *table.sampleImages()[0];
        const auto second = *table.sampleImages()[2];
        const auto failure = [](const char* message) {
            return std::unexpected(makeError(
                core::ErrorCategory::InternalError, core::ErrorStage::Capability, message));
        };
        if (!table.retireImage(first) || table.resolveImage(first)) {
            return failure("retired binding remained visible");
        }
        if (m_impl->diagnostics->enabled(core::LogLevel::Debug)) {
            emitEvent(
                *m_impl->diagnostics,
                core::LogLevel::Debug,
                "rhi.binding.retirement.request",
                "slot=" + std::to_string(first.slot) +
                    " generation=" + std::to_string(first.generation) + " image=" +
                    std::to_string(m_impl->retirementImage.slot) + " submitted_frames=2");
        }
        ++m_impl->bindingRetirements;
        std::array<std::byte, 8> pixels{};
        auto protectedImage = resources.readbackImage(m_impl->retirementImage, pixels);
        if (protectedImage ||
            protectedImage.error().category != core::ErrorCategory::InvalidState) {
            return failure("retiring image lost transfer protection");
        }
        if (auto waited =
                presenter.waitForBindingFrames(*m_impl->diagnostics, m_impl->bindingWaits);
            !waited) {
            return std::unexpected(std::move(waited.error()));
        }
        for (std::size_t frame = 0; frame < 2; ++frame) {
            FrameScreenshot old;
            if (auto captured = presenter.collectCapture(frame, old); !captured) {
                return std::unexpected(std::move(captured.error()));
            }
            const auto offset =
                (static_cast<std::size_t>(old.height / 2) * old.width + old.width * 3 / 8) * 4;
            if (old.rgba[offset] != 255 || old.rgba[offset + 1] != 0 || old.rgba[offset + 2] != 0) {
                return failure("old frame did not preserve its red texture");
            }
        }
        table.publishCompleted(true, true);
        ++m_impl->bindingPublications;
        m_impl->traceBinding("rhi.binding.publish", first, "before=stripes_view_1 after=default");
        protectedImage = resources.readbackImage(m_impl->retirementImage, pixels);
        if (protectedImage ||
            protectedImage.error().category != core::ErrorCategory::InvalidState) {
            return failure("remaining image binding lost transfer protection");
        }
        if (!table.retireImage(second) || !table.publishCompleted(true, true)) {
            return failure("second view did not retire");
        }
        ++m_impl->bindingRetirements;
        ++m_impl->bindingPublications;
        m_impl->traceBinding("rhi.binding.retirement.request", second, "resource=stripes_view_2");
        m_impl->traceBinding("rhi.binding.publish", second, "before=stripes_view_2 after=default");
        if (auto read = resources.readbackImage(m_impl->retirementImage, pixels); !read) {
            return std::unexpected(std::move(read.error()));
        }
        if (auto uploaded = resources.uploadImage(m_impl->retirementImage, pixels); !uploaded) {
            return std::unexpected(std::move(uploaded.error()));
        } else if (auto finished = resources.waitTransfer(*uploaded); !finished) {
            return std::unexpected(std::move(finished.error()));
        }
        const auto reused = table.registerImage(m_impl->replacementView);
        if (!reused || reused->slot != first.slot || reused->generation == first.generation ||
            table.resolveImage(*reused)) {
            return failure("descriptor slot was not safely reserved");
        }
        m_impl->traceBinding("rhi.binding.register", *reused, "resource=blue_replacement_view");
        if (!table.publishCompleted(true, true) || table.resolveImage(*reused) != reused->slot) {
            return failure("descriptor slot was not safely reused");
        }
        if (m_impl->diagnostics->enabled(core::LogLevel::Debug)) {
            emitEvent(
                *m_impl->diagnostics,
                core::LogLevel::Debug,
                "rhi.binding.retirement.reused",
                "slot=" + std::to_string(reused->slot) +
                    " generation=" + std::to_string(reused->generation) + " completed_frames=2");
        }
        ++m_impl->bindingPublications;
        ++m_impl->bindingReuses;
        m_impl->traceBinding(
            "rhi.binding.publish", *reused, "before=default after=blue_replacement_view");
        ++m_impl->retirementFrame;
    }
    if (m_impl->setBinding && m_impl->setBinding->hasChanges() && width != 0 && height != 0) {
        if (auto completed =
                m_impl->presenter->waitForBindingFrames(*m_impl->diagnostics, m_impl->bindingWaits);
            !completed) {
            return std::unexpected(std::move(completed.error()));
        }
        if (m_impl->setBinding->publishCompleted(true, true)) {
            ++m_impl->bindingPublications;
        }
    }
    auto result = m_impl->presenter->presentFrame({width, height}, screenshot, overlay);
    if (!m_impl->config.verifyBindingRetirement || !result || *result != PresentStatus::Presented) {
        return result;
    }
    if (m_impl->retirementFrame++ == 3) {
        FrameScreenshot replacement;
        if (auto captured = m_impl->presenter->collectCapture(0, replacement); !captured) {
            return std::unexpected(std::move(captured.error()));
        }
        const auto offset = (static_cast<std::size_t>(replacement.height / 2) * replacement.width +
                             replacement.width * 3 / 8) *
                            4;
        if (replacement.rgba[offset] != 0 || replacement.rgba[offset + 1] != 0 ||
            replacement.rgba[offset + 2] != 255) {
            return std::unexpected(makeError(
                core::ErrorCategory::InternalError,
                core::ErrorStage::Capability,
                "reused descriptor slot did not sample the replacement blue texture"));
        }
        emitEvent(
            *m_impl->diagnostics,
            core::LogLevel::Info,
            "rhi.binding.retirement.verified",
            "old_frames=2 replacement_frames=1");
        m_impl->presenter->deferCapture(false);
    }
    return result;
}

namespace detail {

struct VerificationAccess {
    static RhiSession::Impl& impl(RhiSession& session) noexcept {
        return *session.m_impl;
    }
};

} // namespace detail

std::expected<std::array<std::uint32_t, 2>, core::Error> verifyGpuCull(
    RhiSession& session,
    std::span<const std::byte> planes,
    std::span<const std::byte> objects,
    std::span<const std::uint32_t> shader,
    std::span<std::uint32_t> ids,
    std::span<std::array<std::uint32_t, 4>> commands) {
    auto& impl = detail::VerificationAccess::impl(session);
    auto resources = impl.resourcesForCreation();
    if (!resources) {
        return std::unexpected(std::move(resources.error()));
    }
    return (*resources)->verifyGpuCull(planes, objects, shader, ids, commands);
}

std::expected<DescriptorHeapProbeResult, core::Error> verifyDescriptorHeap(
    RhiSession& session,
    std::span<const std::uint32_t> computeShader,
    std::span<const DescriptorHeapSampleQuery> queries) {
    auto& impl = detail::VerificationAccess::impl(session);
    if (!impl.graphicsInfo || !impl.graphicsInfo->descriptorHeap) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "Descriptor Heap verification requires a session with Descriptor Heap enabled"));
    }
    auto resources = impl.resourcesForCreation();
    if (!resources) {
        return std::unexpected(std::move(resources.error()));
    }
    return detail::runDescriptorHeapProbe(
        impl.graphicsPhysical,
        impl.graphicsDevice,
        impl.graphicsQueue,
        impl.graphicsInfo->graphicsQueueFamily,
        **resources,
        *impl.graphicsInfo->descriptorHeap,
        impl.heapDispatch,
        computeShader,
        queries);
}

std::expected<DescriptorHeapRetirementResult, core::Error>
verifyDescriptorHeapRetirement(RhiSession& session, std::span<const std::uint32_t> computeShader) {
    auto& impl = detail::VerificationAccess::impl(session);
    if (!impl.graphicsInfo || !impl.graphicsInfo->descriptorHeap) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "Descriptor Heap verification requires a session with Descriptor Heap enabled"));
    }
    auto resources = impl.resourcesForCreation();
    if (!resources) {
        return std::unexpected(std::move(resources.error()));
    }
    return detail::runDescriptorHeapRetirementProbe(
        impl.graphicsPhysical,
        impl.graphicsDevice,
        impl.graphicsQueue,
        impl.graphicsInfo->graphicsQueueFamily,
        **resources,
        *impl.graphicsInfo->descriptorHeap,
        impl.heapDispatch,
        computeShader);
}

std::expected<void, core::Error> RhiSession::replaceStaticScene(
    std::span<const StaticMeshUpload> meshes,
    std::span<const StaticInstanceDraw> draws,
    bool verifyRollback,
    const StaticIndirectGeometry* indirect) {
    if (m_impl->closed || !m_impl->staticScene || !m_impl->presenter) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene presenter"));
    }
#ifndef AR_ENABLE_TEST_HOOKS
    if (verifyRollback) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "static scene rollback verification requires test hooks"));
    }
#endif
    auto candidate = m_impl->staticScene->prepare(meshes, draws, verifyRollback);
    if (!candidate) {
        emitEvent(
            *m_impl->diagnostics,
            core::LogLevel::Info,
            "rhi.static-scene.rollback",
            candidate.error().message);
        return std::unexpected(candidate.error());
    }
    auto indirectCandidate = m_impl->staticScene->prepareIndirect(*candidate, indirect);
    if (!indirectCandidate) {
        emitEvent(
            *m_impl->diagnostics,
            core::LogLevel::Info,
            "rhi.static-scene.rollback",
            indirectCandidate.error().message);
        return std::unexpected(indirectCandidate.error());
    }
    if (auto published = m_impl->presenter->publishStaticScene(
            std::move(*candidate), std::move(*indirectCandidate));
        !published) {
        return published;
    }
    ++m_impl->staticSceneUploadCount;
    emitEvent(
        *m_impl->diagnostics,
        core::LogLevel::Info,
        "rhi.static-scene.ready",
        "draws=" + std::to_string(draws.size()));
    return {};
}

std::expected<void, core::Error> RhiSession::setFrameView(const FrameView& view) {
    if (m_impl->closed || !m_impl->staticScene || !m_impl->presenter) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene presenter"));
    }
    const auto allFinite = [](std::span<const float> values) {
        return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
    };
    if (!allFinite(view.view) || !allFinite(view.clipFromWorld) ||
        !allFinite(view.inverseProjection) || !allFinite(view.viewToWorld)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "frame view contains non-finite values"));
    }
    m_impl->presenter->setFrameView(view);
    return {};
}

std::expected<void, core::Error>
RhiSession::setDirectionalLighting(const DirectionalLightingState& state) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.deferredLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "deferred lighting is not active"));
    }
    const auto allFinite = [](std::span<const float> values) {
        return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
    };
    if (!allFinite(state.directionWorld) || !allFinite(state.color) ||
        !std::isfinite(state.intensity) || state.intensity < 0.F ||
        !std::isfinite(state.normalBias) || state.normalBias < 0.F ||
        !std::isfinite(state.depthBias) || state.depthBias < 0.F ||
        !std::isfinite(state.pcfRadiusTexels) || state.pcfRadiusTexels < 0.F ||
        std::ranges::any_of(state.color, [](float channel) { return channel < 0.F; })) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "directional lighting state contains invalid parameters"));
    }
    DirectionalLightingState normalized = state;
    if (!normalized.legacyViewSpace) {
        const float dx = normalized.directionWorld[0];
        const float dy = normalized.directionWorld[1];
        const float dz = normalized.directionWorld[2];
        const float lengthSquared = dx * dx + dy * dy + dz * dz;
        if (!std::isfinite(lengthSquared) || lengthSquared <= 1e-12F) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "directional lighting direction must be non-zero"));
        }
        const float invLength = 1.F / std::sqrt(lengthSquared);
        normalized.directionWorld = {dx * invLength, dy * invLength, dz * invLength};
    }
    if (normalized.shadowEnabled) {
        if (!m_impl->config.deferredLighting->shadow) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "directional shadow mapping is not enabled on this session"));
        }
        if (!allFinite(normalized.lightViewProj)) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "directional shadow lightViewProj contains non-finite values"));
        }
    }
    m_impl->presenter->setDirectionalLighting(normalized);
    emitEvent(
        *m_impl->diagnostics,
        core::LogLevel::Info,
        "rhi.lighting.directional",
        std::string("mode=") + (normalized.legacyViewSpace ? "legacy" : "world") +
            " shadow_pipeline=" + (m_impl->config.deferredLighting->shadow ? "on" : "off") +
            " shadow_active=" + (normalized.shadowEnabled ? "on" : "off"));
    return {};
}

std::expected<void, core::Error> RhiSession::setExposureEV(float exposureEV) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.deferredLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "deferred lighting is not active"));
    }
    if (!std::isfinite(exposureEV) || std::abs(exposureEV) > 16.F) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "exposure EV must be finite and within [-16, 16]"));
    }
    m_impl->presenter->setExposureEV(exposureEV);
    return {};
}

std::expected<void, core::Error> RhiSession::setDebugView(DebugViewMode mode) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.deferredLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "deferred lighting is not active"));
    }
    if (static_cast<std::uint32_t>(mode) >= kDebugViewModeCount) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "debug view mode is out of range"));
    }
    if (mode == DebugViewMode::ShadowDepth && !m_impl->config.deferredLighting->shadow) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "shadow depth debug view requires directional shadows to be enabled"));
    }
    m_impl->presenter->setDebugView(mode);
    return {};
}

std::expected<void, core::Error> RhiSession::setSceneOutputMode(SceneOutputMode mode) {
    if (m_impl->closed || !m_impl->presenter) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active presentation session"));
    }
    return m_impl->presenter->setSceneOutputMode(mode);
}

SceneOutputMode RhiSession::sceneOutputMode() const noexcept {
    if (m_impl->closed || !m_impl->presenter) {
        return SceneOutputMode::Direct;
    }
    return m_impl->presenter->sceneOutputMode();
}

std::expected<ViewportSnapshot, core::Error>
RhiSession::configureViewport(ViewportRequest request) {
    if (m_impl->closed || !m_impl->presenter) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active presentation session"));
    }
    return m_impl->presenter->configureViewport(request);
}

ViewportSnapshot RhiSession::viewportSnapshot() const noexcept {
    if (m_impl->closed || !m_impl->presenter) {
        return ViewportSnapshot{};
    }
    return m_impl->presenter->viewportSnapshot();
}

std::expected<void, core::Error> RhiSession::uploadOverlayFont(const OverlayFontAtlas& atlas) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.overlayShaders) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    return m_impl->presenter->uploadOverlayFont(atlas);
}

std::expected<OverlayTextureId, core::Error>
RhiSession::registerOverlayTexture(const OverlayTextureDesc& desc) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.overlayShaders) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    return m_impl->presenter->registerOverlayTexture(desc);
}

std::expected<void, core::Error> RhiSession::unregisterOverlayTexture(OverlayTextureId id) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.overlayShaders) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "overlay rendering is not enabled on this session"));
    }
    return m_impl->presenter->unregisterOverlayTexture(id);
}

PresentMode RhiSession::activePresentMode() const noexcept {
    if (m_impl->closed || !m_impl->presenter) {
        return PresentMode::Fifo;
    }
    return m_impl->presenter->activePresentMode();
}

CpuFrameTimings RhiSession::lastCpuTimings() const noexcept {
    if (m_impl->closed || !m_impl->presenter) {
        return CpuFrameTimings{};
    }
    return m_impl->presenter->lastCpuTimings();
}

GpuFrameTimings RhiSession::latestGpuTimings() const noexcept {
    if (m_impl->closed || !m_impl->presenter) {
        GpuFrameTimings unavailable{};
        unavailable.unavailableReason = "no active presenter";
        return unavailable;
    }
    return m_impl->presenter->latestGpuTimings();
}

std::vector<GpuFrameTimings> RhiSession::takeCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->presenter) {
        return {};
    }
    return m_impl->presenter->takeCompletedGpuTimings();
}

std::expected<std::vector<GpuFrameTimings>, core::Error> RhiSession::drainCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->presenter) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active presenter"));
    }
    return m_impl->presenter->drainCompletedGpuTimings();
}

bool RhiSession::shadowMappingEnabled() const noexcept {
    return !m_impl->closed && m_impl->config.deferredLighting.has_value() &&
           m_impl->config.deferredLighting->shadow.has_value();
}

std::uint64_t RhiSession::staticSceneUploadCount() const noexcept {
    return m_impl->staticSceneUploadCount;
}

bool RhiSession::staticIndirectEnabled() const noexcept {
    return m_impl->staticScene && m_impl->staticScene->indirectEnabled();
}

std::expected<void, core::Error> RhiSession::replaceEnvironment(
    const EnvironmentUpload& upload,
    bool verifyRollback,
    std::optional<SkySettings> atomicSkySettings) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.deferredLighting ||
        !m_impl->config.deferredLighting->environmentLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "environment lighting is not enabled"));
    }
    if (atomicSkySettings) {
        if (!std::isfinite(atomicSkySettings->intensity) || atomicSkySettings->intensity < 0.F ||
            atomicSkySettings->intensity > 64.F ||
            !std::isfinite(atomicSkySettings->rotationRadians)) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "sky settings intensity must be in [0, 64] and rotation must be finite"));
        }
        if (atomicSkySettings->renderSkybox &&
            m_impl->config.deferredLighting->skyboxFragment.empty()) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "skybox rendering requires skybox fragment shader to be configured"));
        }
    }
#ifndef AR_ENABLE_TEST_HOOKS
    if (verifyRollback) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "environment rollback verification requires test hooks"));
    }
#endif
    auto published =
        m_impl->presenter->publishEnvironment(upload, verifyRollback, atomicSkySettings);
    emitEvent(
        *m_impl->diagnostics,
        core::LogLevel::Info,
        published ? "rhi.environment.ready" : "rhi.environment.rollback",
        published ? ("diffuse=" + std::to_string(upload.diffuseExtent) +
                     " specular=" + std::to_string(upload.specularExtent) + "x" +
                     std::to_string(upload.specularMipCount) +
                     " brdf=" + std::to_string(upload.brdfExtent) +
                     " skybox=" + std::to_string(upload.skyboxExtent))
                  : published.error().message);
    return published;
}

std::expected<void, core::Error> RhiSession::setSkySettings(const SkySettings& settings) {
    if (m_impl->closed || !m_impl->presenter || !m_impl->config.deferredLighting ||
        !m_impl->config.deferredLighting->environmentLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "environment lighting is not enabled"));
    }
    if (!std::isfinite(settings.intensity) || settings.intensity < 0.F ||
        settings.intensity > 64.F || !std::isfinite(settings.rotationRadians)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "sky settings intensity must be in [0, 64] and rotation must be finite"));
    }
    if (settings.renderSkybox && m_impl->config.deferredLighting->skyboxFragment.empty()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "skybox rendering requires skybox fragment shader to be configured"));
    }
    m_impl->presenter->setSkySettings(settings);
    return {};
}

SkySettings RhiSession::activeSkySettings() const noexcept {
    if (m_impl->closed || !m_impl->presenter) {
        return {};
    }
    return m_impl->presenter->activeSkySettings();
}

std::expected<LegacyBufferHandle, core::Error> RhiSession::createBuffer(LegacyBufferDesc desc) {
    auto resources = m_impl->resourcesForCreation();
    if (!resources) {
        return std::unexpected(std::move(resources.error()));
    }
    return (*resources)->createBuffer(desc);
}

std::expected<void, core::Error> RhiSession::writeBuffer(
    LegacyBufferHandle handle, std::uint64_t offset, std::span<const std::byte> bytes) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active buffer resources"));
    }
    return m_impl->resources->writeBuffer(handle, offset, bytes);
}

std::expected<void, core::Error> RhiSession::readBuffer(
    LegacyBufferHandle handle, std::uint64_t offset, std::span<std::byte> bytes) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active buffer resources"));
    }
    return m_impl->resources->readBuffer(handle, offset, bytes);
}

std::expected<void, core::Error> RhiSession::destroyBuffer(LegacyBufferHandle handle) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active buffer resources"));
    }
    return m_impl->resources->destroyBuffer(handle);
}

std::expected<LegacyImageHandle, core::Error> RhiSession::createImage(LegacyImageDesc desc) {
    auto resources = m_impl->resourcesForCreation();
    if (!resources) {
        return std::unexpected(std::move(resources.error()));
    }
    return (*resources)->createImage(desc);
}

std::expected<LegacyImageViewHandle, core::Error>
RhiSession::createImageView(LegacyImageHandle image) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active image resources"));
    }
    return m_impl->resources->createImageView(image);
}

std::expected<void, core::Error> RhiSession::destroyImageView(LegacyImageViewHandle handle) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active image resources"));
    }
    return m_impl->resources->destroyImageView(handle);
}

std::expected<void, core::Error> RhiSession::destroyImage(LegacyImageHandle handle) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active image resources"));
    }
    return m_impl->resources->destroyImage(handle);
}

std::expected<TransferToken, core::Error>
RhiSession::uploadBuffer(LegacyBufferHandle handle, std::span<const std::byte> bytes) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active transfer resources"));
    }
    return m_impl->resources->uploadBuffer(handle, bytes);
}

std::expected<TransferToken, core::Error>
RhiSession::uploadImage(LegacyImageHandle handle, std::span<const std::byte> bytes) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active transfer resources"));
    }
    return m_impl->resources->uploadImage(handle, bytes);
}

std::expected<void, core::Error>
RhiSession::readbackBuffer(LegacyBufferHandle handle, std::span<std::byte> bytes) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active transfer resources"));
    }
    return m_impl->resources->readbackBuffer(handle, bytes);
}

std::expected<void, core::Error>
RhiSession::readbackImage(LegacyImageHandle handle, std::span<std::byte> bytes) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active transfer resources"));
    }
    return m_impl->resources->readbackImage(handle, bytes);
}

std::expected<bool, core::Error> RhiSession::pollTransfer(TransferToken token) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active transfer resources"));
    }
    return m_impl->resources->pollTransfer(token);
}

std::expected<void, core::Error> RhiSession::waitTransfer(TransferToken token) {
    if (!m_impl->resources) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "there are no active transfer resources"));
    }
    return m_impl->resources->waitTransfer(token);
}

#ifdef AR_ENABLE_TEST_HOOKS

namespace detail {

bool isProcessQuarantined() noexcept {
    return g_process.quarantined;
}

void clearProcessQuarantine() noexcept {
    g_process.quarantined = false;
}

ProcessCounters processCounters() noexcept {
    return ProcessCounters{
        g_process.loadCalls,
        g_process.volkInitializeCalls,
        g_process.instanceCreateCalls,
        g_process.destroyInstanceCalls,
        g_process.volkFinalizeCalls,
        g_process.unloadCalls,
        g_process.reportCallsAfterClose,
        g_process.quarantineChecks};
}

void resetProcessCounters() noexcept {
    g_process.loadCalls = 0;
    g_process.volkInitializeCalls = 0;
    g_process.instanceCreateCalls = 0;
    g_process.destroyInstanceCalls = 0;
    g_process.volkFinalizeCalls = 0;
    g_process.unloadCalls = 0;
    g_process.reportCallsAfterClose = 0;
    g_process.quarantineChecks = 0;
    g_process.shutdownOrder.clear();
}

std::vector<int> processShutdownOrder() {
    return g_process.shutdownOrder;
}

void failNextUnloadForTesting() noexcept {
    g_process.failUnloadOnce = true;
}

} // namespace detail

#endif // AR_ENABLE_TEST_HOOKS

} // namespace ar::rhi
