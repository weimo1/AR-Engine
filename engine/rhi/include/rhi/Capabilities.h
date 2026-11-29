#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/Error.h"

namespace ar::rhi {

// Raw Vulkan result kept next to its symbolic name. rhi owns the name text so reports stay
// readable without exposing Vulkan headers through the public interface.
struct VulkanResultInfo {
    std::int32_t code = 0;
    std::string name;
};

enum class QueryStatus {
    NotQueried,
    Success,
    Failed,
};

enum class InstanceCreateStatus {
    NotAttempted,
    Success,
    Failed,
};

// Three-valued on purpose: an unreadable variant field must not be reported as supported.
enum class VariantSupport {
    False,
    True,
    Unknown,
};

enum class DescriptorHeapStatus {
    NotQueried,
    QueryFailed,
    Unsupported,
    Supported,
};

enum class ExtensionScope {
    Instance,
    Device,
};

struct ExtensionInfo {
    ExtensionScope scope = ExtensionScope::Instance;
    std::string name;
    std::uint32_t specVersion = 0;
};

struct FeatureInfo {
    QueryStatus status = QueryStatus::NotQueried;
    std::optional<bool> supported;
};

struct ExtensionQuery {
    QueryStatus status = QueryStatus::NotQueried;
    std::optional<VulkanResultInfo> vkResult;
};

// Where the capability numbers came from: "system_loader", "fixture_loader" or
// "fixture_vulkan_api". A simulated source always carries a stable id.
struct CapabilitySource {
    std::string kind;
    std::string id;
    bool simulated = false;
};

struct Judgments {
    bool apiVersionSupported = false;
    bool requiredCapabilitiesSupported = false;
};

struct ReportError {
    core::ErrorStage stage = core::ErrorStage::Validation;
    core::ErrorCategory category = core::ErrorCategory::InternalError;
    std::optional<VulkanResultInfo> vkResult;
};

// The variant bits of the three API versions. requested is always known because it is an input.
struct ApiVariants {
    std::optional<std::int32_t> loader;
    std::int32_t requested = 0;
    std::optional<std::int32_t> device;
};

struct InstanceCreate {
    std::uint32_t requested = 0;
    InstanceCreateStatus status = InstanceCreateStatus::NotAttempted;
    std::optional<VulkanResultInfo> vkResult;
};

// Owned query facts. Mirrors the D1 field names; the run summary encoder adds mode and identity.
struct CapabilityReport {
    std::optional<std::uint32_t> loaderApi;
    std::optional<std::uint32_t> deviceApi;
    ApiVariants apiVariants;
    InstanceCreate instanceCreate;
    ExtensionQuery instanceExtensionQuery;
    ExtensionQuery deviceExtensionQuery;
    std::vector<ExtensionInfo> extensions;
    std::map<std::string, FeatureInfo> features;
    CapabilitySource capabilitySource;
    VariantSupport variantSupported = VariantSupport::Unknown;
    std::optional<std::uint32_t> effectiveApi;
    Judgments judgments;
    bool productTargetSupported = false;
    std::string deviceName;
    std::optional<std::uint32_t> driverVersion;
    DescriptorHeapStatus descriptorHeap = DescriptorHeapStatus::NotQueried;
    // P0 never runs a renderer, so this stays false for every report.
    bool rendererRuntimeValidated = false;
    core::ResultKind result = core::ResultKind::Success;
    std::vector<ReportError> errors;
};

struct DescriptorHeapLimits {
    std::uint64_t samplerHeapAlignment = 0u;
    std::uint64_t resourceHeapAlignment = 0u;
    std::uint64_t maxSamplerHeapSize = 0u;
    std::uint64_t maxResourceHeapSize = 0u;
    std::uint64_t minSamplerHeapReservedRange = 0u;
    std::uint64_t minResourceHeapReservedRange = 0u;
    std::uint64_t samplerDescriptorSize = 0u;
    std::uint64_t samplerDescriptorAlignment = 0u;
    std::uint64_t imageDescriptorSize = 0u;
    std::uint64_t imageDescriptorAlignment = 0u;
    std::uint64_t bufferDescriptorSize = 0u;
    std::uint64_t bufferDescriptorAlignment = 0u;
    std::uint64_t maxPushDataSize = 0u;
};

enum class BindingBackend : std::uint8_t {
    DescriptorSet13 = 0u,
    DescriptorHeap14 = 1u,
};

enum class BindingBackendPreference : std::uint8_t {
    Auto = 0u,
    DescriptorSet13 = 1u,
    DescriptorHeap14 = 2u,
};

// Materialized once during Device::create() and immutable for the lifetime of the device.
struct DeviceCaps {
    std::uint32_t apiVersion = 0u;
    std::uint32_t vendorId = 0u;
    std::uint32_t deviceId = 0u;
    std::uint32_t driverVersion = 0u;
    std::array<std::uint8_t, 16> pipelineCacheUuid{};
    std::string deviceName;

    BindingBackend bindingBackend = BindingBackend::DescriptorSet13;
    bool validationEnabled = false;
    bool debugUtilsEnabled = false;

    std::uint32_t graphicsQueueFamily = (std::numeric_limits<std::uint32_t>::max)();
    std::uint32_t asyncComputeQueueFamily = (std::numeric_limits<std::uint32_t>::max)();
    std::uint32_t asyncTransferQueueFamily = (std::numeric_limits<std::uint32_t>::max)();
    bool hasAsyncComputeQueue = false;
    bool hasAsyncTransferQueue = false;

    float timestampPeriodNs = 0.0F;
    bool graphicsSupportsTimestamps = false;
    std::uint64_t minUniformBufferOffsetAlignment = 256u;
    std::uint64_t minStorageBufferOffsetAlignment = 64u;
    std::uint64_t maxBufferSize = 0u;
    std::uint32_t maxPushConstantsSize = 128u;
    std::uint32_t maxImageDimension2D = 4096u;
    std::uint32_t maxDrawIndirectCount = 0u;
    float maxSamplerAnisotropy = 1.0F;
    std::uint32_t maxPerStageSampledImages = 0u;
    std::uint32_t maxPerStageStorageImages = 0u;
    std::uint32_t maxPerStageStorageBuffers = 0u;
    std::uint32_t maxPerStageUniformBuffers = 12u;
    std::uint32_t maxPerStageSamplers = 0u;

    bool supportsMultiDrawIndirect = false;
    bool supportsMultiDrawIndirectCount = false;
    bool supportsDrawIndirectFirstInstance = false;
    bool supportsBufferDeviceAddress = false;
    bool supportsTimelineSemaphore = false;
    bool supportsSwapchainMaintenance1 = false;
    bool supportsSamplerAnisotropy = false;
    bool supportsMaintenance5 = false;
    bool supportsMaintenance6 = false;
    bool supportsDynamicRenderingLocalRead = false;
    bool supportsHostImageCopy = false;
    bool supportsDescriptorPartiallyBound = false;
    bool supportsUpdateUnusedWhilePending = false;
    bool supportsSampledImageUpdateAfterBind = false;
    bool supportsStorageImageUpdateAfterBind = false;
    bool supportsStorageBufferUpdateAfterBind = false;
    bool supportsUniformBufferUpdateAfterBind = false;

    std::optional<DescriptorHeapLimits> descriptorHeap;
};

} // namespace ar::rhi
