#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include "TestingHooks.h"
#include "core/BuildInfo.h"
#include "core/Diagnostics.h"
#include "rhi/RhiSession.h"
#include "rhi/RhiVerification.h"
#include "render/CullReference.h"
#include "vulkan/binding/DescriptorHeapLayout.h"
#include "vulkan/binding/SetBindingLimits.h"
#include "vulkan/binding/SetBindingSlots.h"
#include "vulkan/resources/ResourceLifetime.h"

namespace core = ar::core;
namespace rhi = ar::rhi;

namespace {

std::filesystem::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0;
    REQUIRE(_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(buffer != nullptr);
    std::unique_ptr<char, decltype(&std::free)> owned(buffer, &std::free);
    return std::filesystem::path(owned.get());
}

core::RunSummaryIdentity identity() {
    const core::BuildInfo& info = core::buildInfo();
    core::RunSummaryIdentity identity;
    identity.buildId = info.buildId;
    identity.inputHash = info.inputHash;
    identity.configuration = info.configuration;
    identity.source = info.source;
    return identity;
}

// Fresh exclusive run directory per case, as the production contract requires.
std::filesystem::path freshRunDirectory(const std::string& runId) {
    const std::filesystem::path directory = testOutputRoot() / "rhi" / runId;
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory.parent_path());
    return directory;
}

std::unique_ptr<core::DiagnosticSession> makeSession(
    const std::filesystem::path& directory,
    const std::string& runId,
    core::LogLevel level = core::LogLevel::Info) {
    core::DiagnosticConfig config;
    config.outputRoot = directory;
    config.runId = runId;
    config.minLevel = level;
    auto created = core::DiagnosticSession::create(config, identity());
    REQUIRE(created.has_value());
    return std::move(*created);
}

void finishSession(core::DiagnosticSession& session, const std::string& runId) {
    core::RunSummaryInput summary;
    summary.runId = runId;
    summary.identity = identity();
    summary.primaryResult = core::ResultKind::Success;
    const core::EndResult result = session.finish(summary);
    CHECK(result.result == core::ResultKind::Success);
    CHECK(result.diagnosticsComplete);
}

std::filesystem::path systemDirectory() {
    wchar_t buffer[MAX_PATH] = {};
    const UINT length = ::GetSystemDirectoryW(buffer, MAX_PATH);
    REQUIRE(length > 0);
    return std::filesystem::path(buffer);
}

} // namespace

TEST_CASE(
    "an API variant request is rejected before any loader is touched", "[rhi-request-validation]") {
    const std::string runId = "rhi-request-validation";
    const std::filesystem::path directory = freshRunDirectory(runId);
    auto session = makeSession(directory, runId);

    rhi::QueryConfig config;
    // A missing DLL on purpose: reaching the loader would report loader_unavailable instead.
    config.loader = rhi::ExplicitLoaderPath{directory / "absent-loader.dll"};
    config.requestedApi = (1u << 29) | rhi::makeApiVersion(1, 0);

    auto opened = rhi::RhiSession::open(config, *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::InvalidArguments);
    CHECK(failure.error.stage == core::ErrorStage::Validation);
    CHECK(failure.report.result == core::ResultKind::InvalidArguments);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);
    CHECK(failure.report.instanceCreate.requested == config.requestedApi);
    CHECK(
        failure.report.apiVariants.requested ==
        static_cast<std::int32_t>(config.requestedApi >> 29));
    CHECK(failure.report.capabilitySource.kind == "fixture_loader");
    CHECK(failure.report.capabilitySource.simulated);
    CHECK(
        failure.report.capabilitySource.id ==
        std::get<rhi::ExplicitLoaderPath>(config.loader).path.filename().string());
    CHECK_FALSE(failure.report.loaderApi.has_value());
    CHECK_FALSE(failure.report.productTargetSupported);

    finishSession(*session, runId);
}

TEST_CASE("an empty explicit loader path is rejected", "[rhi-request-validation]") {
    const std::string runId = "rhi-empty-loader-path";
    const std::filesystem::path directory = freshRunDirectory(runId);
    auto session = makeSession(directory, runId);

    rhi::QueryConfig config;
    config.loader = rhi::ExplicitLoaderPath{};
    auto opened = rhi::RhiSession::open(config, *session);
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);
    CHECK(opened.error().error.stage == core::ErrorStage::Validation);

    finishSession(*session, runId);
}

TEST_CASE(
    "GBuffer presentation requires render-supplied spec and graph planner",
    "[rhi-request-validation]") {
    const std::string runId = "rhi-gbuffer-requires-spec";
    const std::filesystem::path directory = freshRunDirectory(runId);
    auto session = makeSession(directory, runId);

    const std::vector<std::uint32_t> validSpirv{0x07230203u, 0u, 0u, 0u, 0u};
    auto baseConfig = [&]() {
        rhi::QueryConfig config;
        config.loader = rhi::ExplicitLoaderPath{directory / "absent-loader.dll"};
        config.requestedApi = rhi::makeApiVersion(1, 3);
        config.createGraphicsDevice = true;
        config.presentation =
            rhi::Win32Presentation{reinterpret_cast<void*>(std::uintptr_t{1}), {}, 320u, 180u};
        config.triangleShaders = rhi::TriangleShaders{validSpirv, validSpirv};
        config.enableStaticScene = true;
        config.enableGBuffer = true;
        return config;
    };

    // Legacy RhiSession rejects GBuffer requests now that deferred rendering is owned by Renderer.
    {
        auto config = baseConfig();
        auto opened = rhi::RhiSession::open(config, *session);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);
        CHECK(opened.error().error.stage == core::ErrorStage::Validation);
    }

    finishSession(*session, runId);
}

TEST_CASE("a missing loader file reports loader_unavailable", "[rhi-loader-unavailable]") {
    const std::string runId = "rhi-loader-unavailable";
    const std::filesystem::path directory = freshRunDirectory(runId);
    auto session = makeSession(directory, runId);

    rhi::QueryConfig config;
    const std::filesystem::path missing = directory / "absent-loader.dll";
    config.loader = rhi::ExplicitLoaderPath{missing};
    config.requestedApi = rhi::kApiVersion1_4;

    auto opened = rhi::RhiSession::open(config, *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::LoaderUnavailable);
    CHECK(failure.error.stage == core::ErrorStage::Loader);
    REQUIRE(failure.error.origin.has_value());
    CHECK(failure.error.origin->domain == "os");
    CHECK(failure.error.origin->code != 0);
    CHECK(failure.report.result == core::ResultKind::InitializationFailed);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);
    CHECK(failure.report.capabilitySource.kind == "fixture_loader");
    CHECK(failure.report.capabilitySource.simulated);
    CHECK(failure.report.capabilitySource.id == "absent-loader.dll");
    CHECK_FALSE(failure.report.loaderApi.has_value());

    finishSession(*session, runId);
}

TEST_CASE(
    "a module without vkGetInstanceProcAddr reports loader_symbol_missing",
    "[rhi-loader-symbol-missing]") {
    const std::string runId = "rhi-loader-symbol-missing";
    const std::filesystem::path directory = freshRunDirectory(runId);
    auto session = makeSession(directory, runId);

    rhi::QueryConfig config;
    // A real DLL that certainly lacks the Vulkan entry point.
    config.loader = rhi::ExplicitLoaderPath{systemDirectory() / "kernel32.dll"};

    auto opened = rhi::RhiSession::open(config, *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::LoaderSymbolMissing);
    CHECK(failure.error.stage == core::ErrorStage::Loader);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);

    finishSession(*session, runId);
}

// Not part of the required set: this one depends on the machine's real loader and GPU.
TEST_CASE("the system loader can be queried", "[.][rhi-system]") {
    const std::string runId = "rhi-system";
    const std::filesystem::path directory = freshRunDirectory(runId);
    auto session = makeSession(directory, runId);

    rhi::QueryConfig config;
    config.loader = rhi::SystemLoader{};
    auto opened = rhi::RhiSession::open(config, *session);
    if (!opened.has_value()) {
        WARN("system query failed: " << opened.error().error.message);
        finishSession(*session, runId);
        return;
    }
    const rhi::CapabilityReport& report = opened.value()->report();
    WARN(
        "device: " << report.deviceName << ", deviceApi present: " << report.deviceApi.has_value()
                   << ", descriptor heap: " << static_cast<int>(report.descriptorHeap)
                   << ", product supported: " << report.productTargetSupported);
    const rhi::CloseResult closed = opened.value()->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    // Repeated close returns the cached result and does not touch the OS again.
    const rhi::CloseResult again = opened.value()->close();
    CHECK(again.closed);
    CHECK(again.residualResources.empty());

    finishSession(*session, runId);
}

namespace {

// The fixture DLL is emitted next to this executable, so the path stays valid in any checkout
// and never needs a narrow-encoded build absolute path.
std::filesystem::path fixtureModule() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD length = ::GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    REQUIRE(length > 0);
    return std::filesystem::path(buffer).parent_path() / "ar_rhi_fixture.dll";
}

// The fixture reads this before answering any entry point, so it must be set before open().
rhi::QueryConfig fixtureConfig(const char* spec) {
    REQUIRE(_putenv_s("AR_RHI_FIXTURE_SPEC", spec) == 0);
    rhi::QueryConfig config;
    config.loader = rhi::ExplicitLoaderPath{fixtureModule()};
    config.requestedApi = rhi::kApiVersion1_4;
    return config;
}

// Vulkan result codes used by the fixture; the public rhi headers do not expose VkResult.
constexpr std::int64_t kIncomplete = 5;
constexpr std::int64_t kErrorInitializationFailed = -3;
constexpr std::int64_t kErrorFeatureNotPresent = -8;
constexpr std::int64_t kErrorIncompatibleDriver = -9;

bool containsEvent(
    const std::filesystem::path& directory, const std::string& runId, std::string_view eventId) {
    std::ifstream events(directory / runId / "events.jsonl");
    REQUIRE(events.is_open());
    for (std::string line; std::getline(events, line);) {
        if (line.find(eventId) != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("a real Vulkan 1.3 graphics device starts and closes", "[rhi-device-create]") {
    const std::string runId = "rhi-device-create";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.createGraphicsDevice = true;
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    INFO((opened ? "" : opened.error().error.message));
    REQUIRE(opened.has_value());
    auto& session = **opened;
    CHECK_FALSE(session.report().capabilitySource.simulated);
    const auto device = session.graphicsDeviceInfo();
    REQUIRE(device.has_value());
    CHECK_FALSE(device->descriptorHeap.has_value());
#ifdef _DEBUG
    CHECK(device->validationEnabled);
#else
    CHECK_FALSE(device->validationEnabled);
#endif
    CHECK(session.close().resourcesReleased);
    CHECK_FALSE(session.graphicsDeviceInfo().has_value());
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE("VMA buffers enforce memory access and handle lifetime", "[rhi-vma-buffer]") {
    const std::string runId = "rhi-vma-buffer";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.createGraphicsDevice = true;
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE(opened);
    auto& session = **opened;
#ifdef _DEBUG
    REQUIRE(session.graphicsDeviceInfo()->validationEnabled);
#endif
    CHECK_FALSE(session.createBuffer({0, rhi::BufferMemory::HostVisible}));
    CHECK_FALSE(session.createBuffer({UINT64_MAX, rhi::BufferMemory::HostVisible}));
    const auto host = session.createBuffer({16, rhi::BufferMemory::HostVisible});
    INFO((host ? "" : host.error().message));
    REQUIRE(host);
    const auto local = session.createBuffer({16, rhi::BufferMemory::DeviceLocal});
    REQUIRE(local);
    const std::array data{std::byte{1}, std::byte{7}, std::byte{255}, std::byte{42}};
    std::array<std::byte, data.size()> read{};
    REQUIRE(session.writeBuffer(*host, 12, data));
    REQUIRE(session.readBuffer(*host, 12, read));
    CHECK(read == data);
    CHECK_FALSE(session.readBuffer(*host, 13, read));
    CHECK_FALSE(session.writeBuffer(*host, UINT64_MAX, data));
    CHECK_FALSE(session.writeBuffer(*local, 0, data));
    CHECK_FALSE(session.readBuffer(*local, 0, read));
    REQUIRE(session.destroyBuffer(*host));
    const auto replacement = session.createBuffer({16, rhi::BufferMemory::HostVisible});
    REQUIRE(replacement);
    CHECK(*replacement != *host);
    CHECK_FALSE(session.readBuffer(*host, 0, read));
    CHECK_FALSE(session.destroyBuffer(*host));
    REQUIRE(session.close().resourcesReleased);
    CHECK_FALSE(session.createBuffer({16, rhi::BufferMemory::HostVisible}));
    auto reopened = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE(reopened);
    REQUIRE((*reopened)->createBuffer({16, rhi::BufferMemory::HostVisible}));
    CHECK_FALSE((*reopened)->destroyBuffer(*replacement));
    REQUIRE((*reopened)->close().resourcesReleased);
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE("retired slots stay occupied until completion", "[rhi-resource-retirement]") {
    rhi::detail::ResourceLifetime slot{42};
    CHECK(slot.matches(42));
    slot.retired = true;
    CHECK_FALSE(slot.matches(42));
    CHECK_FALSE(slot.free());
    CHECK_FALSE(slot.reclaimable(true));
    CHECK(slot.reclaimable(false));
    slot = {43};
    CHECK_FALSE(slot.matches(42));
    CHECK(slot.matches(43));
}

TEST_CASE("upload resources retire before the fence is observed", "[rhi-upload-retirement]") {
    const std::string runId = "rhi-upload-retirement";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.createGraphicsDevice = true;
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE(opened);
    auto& session = **opened;
    const std::array<std::byte, 16> bytes{};
    const auto buffer = session.createBuffer({bytes.size(), rhi::BufferMemory::DeviceLocal});
    REQUIRE(buffer);
    const auto upload = session.uploadBuffer(*buffer, bytes);
    REQUIRE(upload);
    REQUIRE(session.destroyBuffer(*buffer));
    CHECK_FALSE(session.destroyBuffer(*buffer));
    CHECK_FALSE(session.uploadBuffer(*buffer, bytes));
    const auto other = session.createBuffer({bytes.size(), rhi::BufferMemory::DeviceLocal});
    REQUIRE(other);
    CHECK(other->slot != buffer->slot);
    REQUIRE(session.waitTransfer(*upload));
    const auto reused = session.createBuffer({bytes.size(), rhi::BufferMemory::DeviceLocal});
    REQUIRE(reused);
    CHECK(reused->slot == buffer->slot);
    CHECK(reused->generation != buffer->generation);
    CHECK_FALSE(session.destroyBuffer(*buffer));

    const auto image = session.createImage({2, 2});
    REQUIRE(image);
    const auto view = session.createImageView(*image);
    REQUIRE(view);
    REQUIRE(session.uploadImage(*image, bytes));
    CHECK_FALSE(session.destroyImage(*image));
    REQUIRE(session.destroyImageView(*view));
    REQUIRE(session.destroyImage(*image));
    CHECK_FALSE(session.createImageView(*image));
    CHECK_FALSE(session.uploadImage(*image, bytes));
    const auto closed = session.close();
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE("staging copies preserve buffer bytes and RGBA8 pixels", "[rhi-upload-readback]") {
    const std::string runId = "rhi-upload-readback";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.createGraphicsDevice = true;
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE(opened);
    auto& session = **opened;
#ifdef _DEBUG
    REQUIRE(session.graphicsDeviceInfo()->validationEnabled);
#endif
    const auto buffer = session.createBuffer({16, rhi::BufferMemory::DeviceLocal});
    const auto image = session.createImage({2, 2});
    REQUIRE(buffer);
    REQUIRE(image);
    std::array<std::byte, 16> input{};
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<std::byte>(i * 13 + 7);
    }
    std::array<std::byte, 16> output{};
    CHECK_FALSE(session.readbackImage(*image, output));
    CHECK_FALSE(session.uploadBuffer(*buffer, std::span(input).first(15)));
    CHECK_FALSE(session.waitTransfer({}));
    const auto bufferToken = session.uploadBuffer(*buffer, input);
    INFO((bufferToken ? "" : bufferToken.error().message));
    REQUIRE(bufferToken);
    REQUIRE(session.pollTransfer(*bufferToken));
    REQUIRE(session.waitTransfer(*bufferToken));
    CHECK(session.pollTransfer(*bufferToken).value_or(false));
    REQUIRE(session.readbackBuffer(*buffer, output));
    CHECK(output == input);
    const auto host = session.createBuffer({input.size(), rhi::BufferMemory::HostVisible});
    REQUIRE(host);
    input[3] = std::byte{0xb1};
    REQUIRE(session.uploadBuffer(*host, input));
    REQUIRE(session.readBuffer(*host, 0, output));
    CHECK(output == input);
    REQUIRE(session.writeBuffer(*host, 0, input));
    input[0] = std::byte{0xfe};
    const auto imageToken = session.uploadImage(*image, input);
    REQUIRE(imageToken);
    REQUIRE(session.readbackImage(*image, output));
    CHECK(session.pollTransfer(*imageToken).value_or(false));
    CHECK(output == input);
    input[1] = std::byte{0xda};
    REQUIRE(session.uploadImage(*image, input));
    REQUIRE(session.readbackImage(*image, output));
    CHECK(output == input);
    REQUIRE(session.close().resourcesReleased);
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE("VMA images outlive their views", "[rhi-vma-image-view]") {
    const std::string runId = "rhi-vma-image-view";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.createGraphicsDevice = true;
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE(opened);
    auto& session = **opened;
#ifdef _DEBUG
    REQUIRE(session.graphicsDeviceInfo()->validationEnabled);
#endif
    CHECK_FALSE(session.createImage({0, 4}));
    CHECK_FALSE(session.createImage({4, 0}));
    CHECK_FALSE(session.createImage({UINT32_MAX, 4}));
    const auto image = session.createImage({16, 8});
    INFO((image ? "" : image.error().message));
    REQUIRE(image);
    const auto first = session.createImageView(*image);
    const auto second = session.createImageView(*image);
    REQUIRE(first);
    REQUIRE(second);
    CHECK_FALSE(session.destroyImage(*image));
    REQUIRE(session.destroyImageView(*first));
    CHECK_FALSE(session.destroyImageView(*first));
    CHECK_FALSE(session.destroyImage(*image));
    REQUIRE(session.destroyImageView(*second));
    REQUIRE(session.destroyImage(*image));
    CHECK_FALSE(session.createImageView(*image));
    const auto replacement = session.createImage({16, 8});
    REQUIRE(replacement);
    REQUIRE(session.createImageView(*replacement));
    CHECK_FALSE(session.destroyImage(*image));
    CHECK_FALSE(session.destroyImageView(*second));
    const auto closed = session.close();
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE(
    "a real Vulkan 1.4 graphics device enables the heap on supported hardware",
    "[rhi-device-vulkan14-heap]") {
    const std::string runId = "rhi-device-vulkan14-heap";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.device = rhi::ExplicitDeviceIndex{0};
    auto probed = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE(probed.has_value());
    const auto& report = (*probed)->report();
    const bool supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                              report.deviceApi >= rhi::kApiVersion1_4 &&
                              report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
    REQUIRE((*probed)->close().resourcesReleased);
    config.requestedApi = rhi::kApiVersion1_4;
    config.createGraphicsDevice = true;
    config.enableDescriptorHeap = true;
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    if (supportsHeap) {
        INFO((opened ? "" : opened.error().error.message));
        REQUIRE(opened.has_value());
        auto& session = **opened;
        CHECK(session.report().effectiveApi == rhi::kApiVersion1_4);
        for (const char* feature :
             {"maintenance5", "maintenance6", "dynamicRenderingLocalRead", "hostImageCopy"}) {
            const auto& facts = session.report().features;
            const auto found = facts.find(feature);
            REQUIRE(found != facts.end());
            CHECK(found->second.status == rhi::QueryStatus::Success);
            CHECK(found->second.supported.has_value());
        }
        const auto info = session.graphicsDeviceInfo();
        REQUIRE(info.has_value());
#ifdef _DEBUG
        CHECK(info->validationEnabled);
#endif
        REQUIRE(info->descriptorHeap.has_value());
        CHECK(info->descriptorHeap->resourceHeapAlignment > 0);
        CHECK(info->descriptorHeap->samplerHeapAlignment > 0);
        CHECK(info->descriptorHeap->imageDescriptorSize > 0);
        CHECK(info->descriptorHeap->imageDescriptorAlignment > 0);
        CHECK(info->descriptorHeap->samplerDescriptorSize > 0);
        CHECK(info->descriptorHeap->samplerDescriptorAlignment > 0);
        CHECK(info->descriptorHeap->bufferDescriptorSize > 0);
        CHECK(info->descriptorHeap->bufferDescriptorAlignment > 0);
        CHECK(info->descriptorHeap->maxPushDataSize > 0);
        CHECK(
            info->descriptorHeap->maxResourceHeapSize >
            info->descriptorHeap->minResourceHeapReservedRange);
        CHECK(
            info->descriptorHeap->maxSamplerHeapSize >
            info->descriptorHeap->minSamplerHeapReservedRange);
        const auto plan = rhi::detail::planDescriptorHeaps(*info->descriptorHeap, {8, 2, 4});
        REQUIRE(plan.has_value());
        CHECK(plan->resourceHeapSize <= info->descriptorHeap->maxResourceHeapSize);
        CHECK(plan->samplerHeapSize <= info->descriptorHeap->maxSamplerHeapSize);
        CHECK(session.close().resourcesReleased);
    } else {
        REQUIRE_FALSE(opened.has_value());
        const auto category = opened.error().error.category;
        CHECK(
            (category == core::ErrorCategory::ApiVersionUnsupported ||
             category == core::ErrorCategory::QueryFailed));
        CHECK(opened.error().residualResources.empty());
    }
    finishSession(*diagnostics, runId);
    CHECK(containsEvent(directory, runId, "rhi.device.descriptor-heap.enabled") == supportsHeap);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE(
    "enhanced device requests reject unsupported API or heap",
    "[rhi-device-enhanced-unavailable]") {
    const std::string runId = "rhi-device-enhanced-unavailable";
    auto diagnostics = makeSession(freshRunDirectory(runId), runId);
    auto config = fixtureConfig("device=1.3");
    config.createGraphicsDevice = true;
    config.enableDescriptorHeap = true;
    auto oldApi = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE_FALSE(oldApi.has_value());
    CHECK(oldApi.error().error.category == core::ErrorCategory::ApiVersionUnsupported);
    CHECK(oldApi.error().residualResources.empty());
    config = fixtureConfig("device=1.4");
    config.createGraphicsDevice = true;
    config.enableDescriptorHeap = true;
    auto noHeap = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE_FALSE(noHeap.has_value());
    CHECK(noHeap.error().error.message.find("VK_EXT_descriptor_heap") != std::string::npos);
    CHECK(noHeap.error().residualResources.empty());
    finishSession(*diagnostics, runId);
}

TEST_CASE("a missing Vulkan 1.3 feature prevents device creation", "[rhi-device-missing-feature]") {
    const std::string runId = "rhi-device-missing-feature";
    auto diagnostics = makeSession(freshRunDirectory(runId), runId);
    auto config = fixtureConfig("device=1.3;dynamic=missing");
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.createGraphicsDevice = true;
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error().error.stage == core::ErrorStage::Capability);
    CHECK(opened.error().error.message.find("dynamicRendering") != std::string::npos);
    CHECK(opened.error().cleanupErrors.empty());
    CHECK(opened.error().residualResources.empty());
    finishSession(*diagnostics, runId);
}

TEST_CASE(
    "graphics selection skips an unsupported adapter and forwards validation",
    "[rhi-device-selection]") {
    const std::string runId = "rhi-device-selection";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    SECTION("the loader and adapter have older patches") {
        config = fixtureConfig("loader=1.3;device=1.3;devices=2;dynamic=first-missing");
    }
    SECTION("only the adapter has an older patch") {
        config = fixtureConfig("loader=1.4;device=1.3;devices=2;dynamic=first-missing");
    }
    // A patch number does not change Vulkan API compatibility.
    config.requestedApi = rhi::makeApiVersion(1, 3, 280);
    config.createGraphicsDevice = true;

    config.device = rhi::ExplicitDeviceIndex{0};
    auto explicitFirst = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE_FALSE(explicitFirst.has_value());
    CHECK(explicitFirst.error().error.message.find("dynamicRendering") != std::string::npos);

    config.device = rhi::FirstEnumerated{};
    rhi::detail::resetProcessCounters();
    auto opened = rhi::RhiSession::open(config, *diagnostics);
    INFO((opened ? "" : opened.error().error.message));
    REQUIRE(opened.has_value());
    const auto device = (*opened)->graphicsDeviceInfo();
    REQUIRE(device.has_value());
    CHECK(device->graphicsQueueFamily == 1);

    const auto overlapping = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE_FALSE(overlapping.has_value());
    CHECK(overlapping.error().error.category == core::ErrorCategory::InvalidState);
    CHECK(rhi::detail::processCounters().loadCalls == 1);

    CHECK((*opened)->close().resourcesReleased);
    CHECK((*opened)->close().resourcesReleased);
#ifdef _DEBUG
    CHECK(rhi::detail::processShutdownOrder() == std::vector<int>{4, 5, 1, 2, 3});
#else
    CHECK(rhi::detail::processShutdownOrder() == std::vector<int>{4, 1, 2, 3});
#endif
    finishSession(*diagnostics, runId);
#ifdef _DEBUG
    CHECK(containsEvent(directory, runId, "rhi.validation.warning"));
#else
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.warning"));
#endif
}

TEST_CASE("a fixture without physical devices reports device_not_found", "[rhi-device-none]") {
    const std::string runId = "rhi-device-none";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("devices=0"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::DeviceNotFound);
    CHECK(failure.error.stage == core::ErrorStage::Enumeration);
    CHECK(failure.report.result == core::ResultKind::InitializationFailed);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::Success);
    CHECK(failure.report.loaderApi.has_value());
    CHECK_FALSE(failure.report.deviceApi.has_value());
    CHECK_FALSE(failure.report.productTargetSupported);
    CHECK(failure.cleanupErrors.empty());

    finishSession(*session, runId);
}

TEST_CASE(
    "an explicit device index beyond the enumeration is invalid_arguments",
    "[rhi-device-index-out-of-range]") {
    const std::string runId = "rhi-device-index-out-of-range";
    auto session = makeSession(freshRunDirectory(runId), runId);

    rhi::QueryConfig config = fixtureConfig("devices=1");
    config.device = rhi::ExplicitDeviceIndex{1};
    auto opened = rhi::RhiSession::open(config, *session);
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);
    CHECK(opened.error().error.stage == core::ErrorStage::Enumeration);
    CHECK(opened.error().report.result == core::ResultKind::InvalidArguments);
    // The instance was created and then released by the failure path.
    CHECK(opened.error().report.instanceCreate.status == rhi::InstanceCreateStatus::Success);
    CHECK(opened.error().cleanupErrors.empty());

    finishSession(*session, runId);
}

TEST_CASE(
    "a loader below the requested version fails without creating an instance",
    "[rhi-api-version-unsupported]") {
    const std::string runId = "rhi-api-version-unsupported";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("loader=1.0"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::ApiVersionUnsupported);
    CHECK(failure.error.stage == core::ErrorStage::Instance);
    CHECK(failure.report.result == core::ResultKind::Unsupported);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);
    REQUIRE(failure.report.loaderApi.has_value());
    CHECK(*failure.report.loaderApi == rhi::makeApiVersion(1, 0));

    finishSession(*session, runId);
}

TEST_CASE(
    "a loader API variant is unsupported and leaves the instance uncreated",
    "[rhi-api-variant-unsupported]") {
    const std::string runId = "rhi-api-variant-unsupported";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("loader-variant=1"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::ApiVariantUnsupported);
    CHECK(failure.report.result == core::ResultKind::Unsupported);
    CHECK(failure.report.variantSupported == rhi::VariantSupport::False);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);
    REQUIRE(failure.report.apiVariants.loader.has_value());
    CHECK(*failure.report.apiVariants.loader == 1);

    finishSession(*session, runId);
}

TEST_CASE(
    "an incompatible driver answer is requested_api_unsupported", "[rhi-instance-incompatible]") {
    const std::string runId = "rhi-instance-incompatible";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("create=incompatible"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::RequestedApiUnsupported);
    CHECK(failure.report.result == core::ResultKind::Unsupported);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::Failed);
    REQUIRE(failure.report.instanceCreate.vkResult.has_value());
    CHECK(failure.report.instanceCreate.vkResult->code == kErrorIncompatibleDriver);
    REQUIRE(failure.error.origin.has_value());
    CHECK(failure.error.origin->domain == "vulkan");
    CHECK(failure.error.origin->code == kErrorIncompatibleDriver);

    finishSession(*session, runId);
}

TEST_CASE("a plain instance failure stays initialization_failed", "[rhi-instance-init-failed]") {
    const std::string runId = "rhi-instance-init-failed";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("create=init-failed"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::InitializationFailed);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::Failed);
    REQUIRE(failure.report.instanceCreate.vkResult.has_value());
    CHECK(failure.report.instanceCreate.vkResult->code == kErrorInitializationFailed);

    finishSession(*session, runId);
}

TEST_CASE(
    "a failing instance extension query keeps the confirmed API facts",
    "[rhi-extension-query-failed]") {
    const std::string runId = "rhi-extension-query-failed";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("instance-ext=failed"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::QueryFailed);
    CHECK(failure.error.stage == core::ErrorStage::Capability);
    CHECK(failure.report.instanceExtensionQuery.status == rhi::QueryStatus::Failed);
    REQUIRE(failure.report.instanceExtensionQuery.vkResult.has_value());
    CHECK(failure.report.instanceExtensionQuery.vkResult->code == kErrorInitializationFailed);
    CHECK(failure.report.loaderApi.has_value());
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::Success);
    CHECK_FALSE(failure.report.deviceApi.has_value());

    finishSession(*session, runId);
}

TEST_CASE(
    "a device extension query failure is reported as query_failed",
    "[rhi-device-extension-query-failed]") {
    const std::string runId = "rhi-device-extension-query-failed";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("device-ext=failed"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::QueryFailed);
    CHECK(failure.error.stage == core::ErrorStage::Capability);
    CHECK(failure.report.deviceExtensionQuery.status == rhi::QueryStatus::Failed);
    REQUIRE(failure.report.deviceExtensionQuery.vkResult.has_value());
    CHECK(failure.report.deviceExtensionQuery.vkResult->code == kErrorFeatureNotPresent);
    // The API facts were already established before the extension query failed.
    CHECK(failure.report.deviceApi.has_value());
    CHECK_FALSE(failure.report.productTargetSupported);

    finishSession(*session, runId);
}

TEST_CASE(
    "a permanently incomplete enumeration gives up with query_failed",
    "[rhi-enumeration-incomplete]") {
    const std::string runId = "rhi-enumeration-incomplete";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("devices=2;enumerate=incomplete"), *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::QueryFailed);
    CHECK(failure.error.stage == core::ErrorStage::Enumeration);
    REQUIRE(failure.error.origin.has_value());
    CHECK(failure.error.origin->code == kIncomplete);
    CHECK(failure.error.message.find("VK_INCOMPLETE") != std::string::npos);

    finishSession(*session, runId);
}

TEST_CASE(
    "a device below the requested version is unsupported but not an error",
    "[rhi-device-version-insufficient]") {
    const std::string runId = "rhi-device-version-insufficient";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("device=1.3"), *session);
    REQUIRE(opened.has_value());
    const rhi::CapabilityReport& report = opened.value()->report();
    CHECK(report.result == core::ResultKind::Unsupported);
    CHECK_FALSE(report.judgments.apiVersionSupported);
    CHECK_FALSE(report.productTargetSupported);
    CHECK(report.descriptorHeap == rhi::DescriptorHeapStatus::Unsupported);
    REQUIRE(report.effectiveApi.has_value());
    CHECK(*report.effectiveApi == rhi::makeApiVersion(1, 3));
    const rhi::CloseResult closed = opened.value()->close();
    CHECK(closed.resourcesReleased);

    finishSession(*session, runId);
}

TEST_CASE(
    "a descriptor heap capable fixture supports the product target",
    "[rhi-descriptor-heap-present]") {
    const std::string runId = "rhi-descriptor-heap-present";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("heap=present"), *session);
    REQUIRE(opened.has_value());
    const rhi::CapabilityReport& report = opened.value()->report();
    CHECK(report.result == core::ResultKind::Success);
    CHECK(report.descriptorHeap == rhi::DescriptorHeapStatus::Supported);
    const auto feature = report.features.find("VK_EXT_descriptor_heap");
    REQUIRE(feature != report.features.end());
    CHECK(feature->second.status == rhi::QueryStatus::Success);
    REQUIRE(feature->second.supported.has_value());
    CHECK(*feature->second.supported);
    CHECK(report.judgments.apiVersionSupported);
    CHECK(report.productTargetSupported);
    CHECK_FALSE(report.rendererRuntimeValidated);
    const rhi::CloseResult closed = opened.value()->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());

    finishSession(*session, runId);
}

TEST_CASE(
    "a retained instance is reported by close instead of being hidden",
    "[rhi-cleanup-instance-retained]") {
    const std::string runId = "rhi-cleanup-instance-retained";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("destroy=missing"), *session);
    REQUIRE(opened.has_value());
    const rhi::CloseResult closed = opened.value()->close();
    CHECK(closed.closed);
    CHECK_FALSE(closed.resourcesReleased);
    REQUIRE(closed.residualResources.size() == 1);
    CHECK(closed.residualResources.front().kind == core::ResourceKind::Instance);
    CHECK(closed.residualResources.front().state == core::ResourceState::Retained);
    REQUIRE(closed.errors.size() == 1);
    CHECK(closed.errors.front().category == core::ErrorCategory::CleanupFailed);
    CHECK(closed.errors.front().stage == core::ErrorStage::Cleanup);

    const rhi::CloseResult again = opened.value()->close();
    CHECK(again.closed);
    CHECK(again.errors.size() == closed.errors.size());
    CHECK(again.residualResources.size() == closed.residualResources.size());

    // This case quarantines the process by design; clear it so a whole-binary run continues
    // from a clean state instead of inheriting the retained instance.
    CHECK(rhi::detail::isProcessQuarantined());
    rhi::detail::clearProcessQuarantine();

    finishSession(*session, runId);
}

TEST_CASE("close is idempotent and keeps a single cleanup record", "[rhi-repeat-close]") {
    const std::string runId = "rhi-repeat-close";
    auto session = makeSession(freshRunDirectory(runId), runId);

    auto opened = rhi::RhiSession::open(fixtureConfig("devices=1"), *session);
    REQUIRE(opened.has_value());
    const rhi::CloseResult first = opened.value()->close();
    const rhi::CloseResult second = opened.value()->close();
    CHECK(first.closed);
    CHECK(second.closed);
    CHECK(first.resourcesReleased);
    CHECK(second.resourcesReleased);
    CHECK(first.errors.empty());
    CHECK(second.errors.empty());
    CHECK(first.residualResources.empty());
    CHECK(second.residualResources.empty());

    // Destroy the RHI owner while diagnostics are still open, so duplicate cleanup is observable.
    opened.value().reset();
    finishSession(*session, runId);
    std::ifstream events(testOutputRoot() / "rhi" / runId / runId / "events.jsonl");
    REQUIRE(events.is_open());
    std::size_t closeStarts = 0;
    for (std::string line; std::getline(events, line);) {
        if (line.find("rhi.close.start") != std::string::npos) {
            ++closeStarts;
        }
    }
    CHECK(closeStarts == 1);
}

TEST_CASE(
    "CapabilityQuerySession executes device-less queries and idempotent teardown",
    "[rhi-repeat-close]") {
    const std::string runId = "rhi-capability-query-session";
    auto session = makeSession(freshRunDirectory(runId), runId);
    rhi::detail::clearProcessQuarantine();
    rhi::detail::resetProcessCounters();

    // 1. Invalid API version is rejected before touching the OS loader.
    rhi::CapabilityQuery invalid{};
    invalid.requestedApi = 0u;
    auto bad = rhi::CapabilityQuerySession::open(invalid, *session);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().error.category == core::ErrorCategory::InvalidArguments);
    CHECK(bad.error().error.stage == core::ErrorStage::Validation);
    CHECK(rhi::detail::processCounters().loadCalls == 0u);

    // 2. Fixture query with 0 devices reports DeviceNotFound at Enumeration stage.
    const rhi::QueryConfig zeroCfg = fixtureConfig("devices=0");
    rhi::CapabilityQuery zeroQuery{
        zeroCfg.loader, zeroCfg.requestedApi, zeroCfg.device, zeroCfg.requiredDeviceExtensions};
    auto none = rhi::CapabilityQuerySession::open(zeroQuery, *session);
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().error.category == core::ErrorCategory::DeviceNotFound);
    CHECK(none.error().error.stage == core::ErrorStage::Enumeration);
    CHECK(none.error().residualResources.empty());

    // 3. Fixture query with 1 device succeeds, fills CapabilityReport, and closes in order 1->2->3.
    rhi::detail::resetProcessCounters();
    const rhi::QueryConfig okCfg = fixtureConfig("devices=1");
    rhi::CapabilityQuery okQuery{
        okCfg.loader, okCfg.requestedApi, okCfg.device, okCfg.requiredDeviceExtensions};
    auto opened = rhi::CapabilityQuerySession::open(okQuery, *session);
    REQUIRE(opened.has_value());
    CHECK(opened.value()->report().productTargetSupported);
    CHECK(opened.value()->report().capabilitySource.simulated);
    const rhi::CloseResult first = opened.value()->close();
    const rhi::CloseResult second = opened.value()->close();
    CHECK(first.closed);
    CHECK(first.resourcesReleased);
    CHECK(second.closed);
    CHECK(second.resourcesReleased);
    CHECK(rhi::detail::processShutdownOrder() == std::vector<int>{1, 2, 3});
    opened.value().reset();
    finishSession(*session, runId);
}

TEST_CASE("report() stays usable only while the session is open", "[rhi-report-after-close]") {
    const std::string runId = "rhi-report-after-close";
    auto session = makeSession(freshRunDirectory(runId), runId);
    rhi::detail::clearProcessQuarantine();
    rhi::detail::resetProcessCounters();

    auto opened = rhi::RhiSession::open(fixtureConfig("devices=1"), *session);
    REQUIRE(opened.has_value());

    // The supported pattern: copy the snapshot before close, then keep using the copy.
    const rhi::CapabilityReport snapshot = opened.value()->report();
    CHECK(rhi::detail::processCounters().reportCallsAfterClose == 0);

    const rhi::CloseResult closed = opened.value()->close();
    CHECK(closed.closed);
    CHECK(snapshot.deviceName == opened.value()->report().deviceName);

    // Misuse is counted instead of dereferencing a destroyed snapshot, so a precondition breach
    // cannot pass silently and no test relies on undefined behaviour.
    CHECK(rhi::detail::processCounters().reportCallsAfterClose == 1);

    finishSession(*session, runId);
}

namespace {

// Runs one child process of this same executable, filtered to the hidden quarantine case, so the
// process-wide flag starts clean and cannot leak into the other cases.
bool runQuarantineChild() {
    wchar_t modulePath[MAX_PATH] = {};
    const DWORD length = ::GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    REQUIRE(length > 0);

    std::wstring commandLine = L"\"";
    commandLine += modulePath;
    commandLine += L"\" \"[.][rhi-quarantine-child]\"";

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const BOOL started = ::CreateProcessW(
        modulePath,
        commandLine.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        nullptr,
        &startup,
        &process);
    REQUIRE(started != FALSE);
    const DWORD wait = ::WaitForSingleObject(process.hProcess, 120000);
    INFO("quarantine child wait result: " << wait << ", timeout=" << (wait == WAIT_TIMEOUT));
    CHECK(wait == WAIT_OBJECT_0);
    if (wait != WAIT_OBJECT_0) {
        // Only terminate the child owned by this test; never leave it running after a timeout.
        CHECK(::TerminateProcess(process.hProcess, 1) != FALSE);
        CHECK(::WaitForSingleObject(process.hProcess, 5000) == WAIT_OBJECT_0);
        ::CloseHandle(process.hThread);
        ::CloseHandle(process.hProcess);
        return false;
    }
    DWORD exitCode = 1;
    CHECK(::GetExitCodeProcess(process.hProcess, &exitCode) != FALSE);
    ::CloseHandle(process.hThread);
    ::CloseHandle(process.hProcess);
    return exitCode == 0;
}

} // namespace

TEST_CASE("a quarantined process refuses to open again", "[rhi-quarantine-reopen]") {
    CHECK(runQuarantineChild());
}

TEST_CASE(
    "the quarantine child scenarios run in a dedicated process", "[.][rhi-quarantine-child]") {
    rhi::detail::clearProcessQuarantine();
    rhi::detail::resetProcessCounters();

    {
        const std::string runId = "rhi-quarantine-plant";
        auto session = makeSession(freshRunDirectory(runId), runId);
        auto opened = rhi::RhiSession::open(fixtureConfig("destroy=missing"), *session);
        REQUIRE(opened.has_value());
        const rhi::CloseResult closed = opened.value()->close();
        CHECK_FALSE(closed.resourcesReleased);
        finishSession(*session, runId);
    }
    REQUIRE(rhi::detail::isProcessQuarantined());

    // The refusal is decided before any OS load, so nothing of this attempt is counted.
    rhi::detail::resetProcessCounters();
    const std::string runId = "rhi-quarantine-reopen";
    auto session = makeSession(freshRunDirectory(runId), runId);
    const rhi::QueryConfig config = fixtureConfig("devices=1");
    auto opened = rhi::RhiSession::open(config, *session);
    REQUIRE_FALSE(opened.has_value());
    const rhi::QueryFailure& failure = opened.error();
    CHECK(failure.error.category == core::ErrorCategory::CleanupFailed);
    CHECK(failure.error.stage == core::ErrorStage::Cleanup);
    REQUIRE(failure.error.origin.has_value());
    CHECK(failure.error.origin->domain == "internal");
    CHECK(failure.error.origin->code == 1);
    CHECK(failure.report.result == core::ResultKind::InitializationFailed);
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);
    CHECK(failure.report.instanceCreate.requested == config.requestedApi);
    CHECK(
        failure.report.apiVariants.requested ==
        static_cast<std::int32_t>(config.requestedApi >> 29));
    CHECK(failure.report.capabilitySource.kind == "fixture_loader");
    CHECK(failure.report.capabilitySource.simulated);
    CHECK(
        failure.report.capabilitySource.id ==
        std::get<rhi::ExplicitLoaderPath>(config.loader).path.filename().string());
    CHECK_FALSE(failure.report.loaderApi.has_value());
    CHECK_FALSE(failure.report.deviceApi.has_value());
    CHECK_FALSE(failure.report.productTargetSupported);
    CHECK(failure.cleanupErrors.empty());

    const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
    CHECK(counters.loadCalls == 0);
    CHECK(counters.volkInitializeCalls == 0);
    CHECK(counters.instanceCreateCalls == 0);

    // A finished diagnostic run does not lift the quarantine.
    finishSession(*session, runId);
    CHECK(rhi::detail::isProcessQuarantined());
}

TEST_CASE("descriptor set limits reject unsupported requests", "[rhi-set-binding-limits]") {
    using rhi::detail::checkSetBinding;
    using rhi::detail::SetBindingCheck;
    using rhi::detail::SetBindingLimits;
    const SetBindingLimits limits{true, 16, 8, 20};
    CHECK(checkSetBinding(limits, 8, 4) == SetBindingCheck::Ready);
    CHECK(checkSetBinding({false, 16, 8, 20}, 8, 4) == SetBindingCheck::MissingFeature);
    CHECK(checkSetBinding(limits, 0, 4) == SetBindingCheck::ImageLimit);
    CHECK(checkSetBinding(limits, 17, 4) == SetBindingCheck::ImageLimit);
    CHECK(checkSetBinding(limits, 8, 0) == SetBindingCheck::SamplerLimit);
    CHECK(checkSetBinding(limits, 8, 9) == SetBindingCheck::SamplerLimit);
    CHECK(checkSetBinding(limits, 16, 8) == SetBindingCheck::StageLimit);

    rhi::detail::SetBindingSlots<int, 3> slots{42};
    CHECK(slots.descriptor(0) == 42);
    CHECK(slots.descriptor(1) == 42);
    CHECK(slots.descriptor(2) == 42);
    const auto first = slots.registerPending(51);
    REQUIRE(first);
    CHECK(first->slot == 1);
    const auto second = slots.registerPending(52);
    REQUIRE(second);
    CHECK(second->slot == 2);
    CHECK_FALSE(slots.registerPending(53));
    REQUIRE(slots.applyCompleted(true, true));
    CHECK(slots.descriptor(0) == 42);
    CHECK(slots.descriptor(1) == 51);
    CHECK(slots.descriptor(2) == 52);
}

TEST_CASE("descriptor set binding creates ready defaults", "[rhi-set-binding-device]") {
    for (const auto level : {core::LogLevel::Info, core::LogLevel::Debug}) {
        const bool debug = level == core::LogLevel::Debug;
        const std::string runId = debug ? "rhi-set-binding-debug" : "rhi-set-binding-info";
        const auto directory = freshRunDirectory(runId);
        auto diagnostics = makeSession(directory, runId, level);
        rhi::QueryConfig config;
        config.requestedApi = rhi::makeApiVersion(1, 3);
        config.createGraphicsDevice = true;
        config.enableSetBinding = true;
        auto opened = rhi::RhiSession::open(config, *diagnostics);
        REQUIRE(opened);
        const auto info = (*opened)->graphicsDeviceInfo();
        REQUIRE(info);
#ifdef _DEBUG
        CHECK(info->validationEnabled);
#else
        CHECK_FALSE(info->validationEnabled);
#endif
        const auto closed = (*opened)->close();
        CHECK(closed.resourcesReleased);
        CHECK(closed.errors.empty());
        finishSession(*diagnostics, runId);
        CHECK(containsEvent(directory, runId, "rhi.binding.set.ready"));
        CHECK(containsEvent(directory, runId, "rhi.binding.set.slot-initialized") == debug);
        CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
    }
}

TEST_CASE(
    "binding slots retain descriptors until both frames finish", "[rhi-set-binding-retirement]") {
    rhi::detail::SetBindingSlots<int, 4> slots{0, 2};
    std::vector<std::pair<std::size_t, int>> writes;
    std::vector<int> releases;
    const auto apply = [&](bool frame0, bool frame1) {
        return slots.applyCompleted(
            frame0,
            frame1,
            [&](std::size_t slot, int value) { writes.emplace_back(slot, value); },
            [&](int retired) { releases.push_back(retired); });
    };
    const auto first = slots.registerPending(42);
    REQUIRE(first);
    CHECK_FALSE(slots.resolve(*first));
    CHECK(slots.descriptor(1) == 0);
    CHECK_FALSE(apply(false, true));
    CHECK(writes.empty());
    REQUIRE(apply(true, true));
    CHECK(writes == std::vector<std::pair<std::size_t, int>>{{1, 42}});
    CHECK(slots.resolve(*first) == 1);
    CHECK(slots.descriptor(1) == 42);
    REQUIRE(slots.retire(*first));
    CHECK_FALSE(slots.resolve(*first));
    CHECK_FALSE(apply(true, false));
    CHECK_FALSE(apply(false, true));
    CHECK(releases.empty());
    CHECK(slots.descriptor(1) == 42);
    CHECK_FALSE(slots.registerPending(43));
    REQUIRE(apply(true, true));
    CHECK(writes == std::vector<std::pair<std::size_t, int>>{{1, 42}, {1, 0}});
    CHECK(releases == std::vector{42});
    CHECK(slots.descriptor(1) == 0);
    const auto next = slots.registerPending(43);
    REQUIRE(next);
    CHECK(next->slot == first->slot);
    CHECK(next->generation != first->generation);
    CHECK_FALSE(slots.retire(*first));
    REQUIRE(slots.retire(*next));
    CHECK(slots.descriptor(1) == 0);
    CHECK(slots.registerPending(44));
}

TEST_CASE("GPU culling matches the fixed CPU reference", "[rhi-gpu-culling-reference]") {
    const std::string runId = "rhi-gpu-culling-reference";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);
    rhi::QueryConfig config;
    config.requestedApi = rhi::makeApiVersion(1, 3);
    config.createGraphicsDevice = true;
    auto session = rhi::RhiSession::open(config, *diagnostics);
    REQUIRE(session);
    const auto path = std::filesystem::path(AR_GPU_CULL_SHADER);
    REQUIRE(std::filesystem::is_regular_file(path));
    const auto bytes = std::filesystem::file_size(path);
    REQUIRE(bytes > 0);
    REQUIRE(bytes % 4 == 0);
    std::vector<std::uint32_t> shader(bytes / 4);
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.read(reinterpret_cast<char*>(shader.data()), static_cast<std::streamsize>(bytes)));

    const auto scene = ar::render::fixedCullScene();
    const auto check = [&](std::span<const ar::render::CullObject> objects, std::size_t capacity) {
        CAPTURE(objects.size(), capacity);
        std::array<std::uint32_t, 4> expected{};
        const auto reference = ar::render::cullReference(scene.frustum, objects, expected);
        std::array<std::uint32_t, 4> ids{};
        std::array<std::array<std::uint32_t, 4>, 4> commands{};
        auto result = rhi::verifyGpuCull(
            **session,
            std::as_bytes(std::span{scene.frustum}),
            std::as_bytes(objects),
            shader,
            std::span{ids}.first(capacity),
            std::span{commands}.first(capacity));
        if (!result) {
            INFO(result.error().message);
            FAIL("GPU culling failed");
        }
        CHECK((*result)[0] == reference.visible);
        REQUIRE((*result)[1] == (std::min)(reference.visible, capacity));
        auto remaining = std::span{expected}.first(reference.written);
        for (std::size_t i = 0; i < (*result)[1]; ++i) {
            const auto found = std::ranges::find(remaining, ids[i]);
            REQUIRE(found != remaining.end());
            std::iter_swap(found, remaining.end() - 1);
            remaining = remaining.first(remaining.size() - 1);
            const auto object = std::ranges::find(objects, ids[i], &ar::render::CullObject::id);
            REQUIRE(object != objects.end());
            CHECK(
                commands[i] ==
                std::array<std::uint32_t, 4>{object->vertexCount, 1, object->firstVertex, 0});
        }
    };
    check(scene.objects, 4);
    check(scene.objects, 3);
    check(scene.objects, 2);
    check(scene.objects, 0);
    check(std::span{scene.objects}.first(1), 1);
    check(std::span{scene.objects}.subspan(1, 1), 1);
    check({}, 4);
    CHECK((*session)->close().resourcesReleased);
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE(
    "descriptor heap layout enforces alignment, reserved ranges, limits and slot retirement",
    "[rhi-descriptor-heap-layout]") {
    using rhi::DescriptorHeapLimits;
    using rhi::detail::DescriptorHeapCapacity;
    using rhi::detail::DescriptorHeapLayoutError;
    using rhi::detail::planDescriptorHeaps;

    DescriptorHeapLimits limits{};
    limits.samplerHeapAlignment = 128;
    limits.resourceHeapAlignment = 256;
    limits.maxSamplerHeapSize = 1024;
    limits.maxResourceHeapSize = 4096;
    limits.minSamplerHeapReservedRange = 256;
    limits.minResourceHeapReservedRange = 512;
    limits.samplerDescriptorSize = 20;
    limits.samplerDescriptorAlignment = 16;
    limits.imageDescriptorSize = 48;
    limits.imageDescriptorAlignment = 32;
    limits.bufferDescriptorSize = 24;
    limits.bufferDescriptorAlignment = 16;
    limits.maxPushDataSize = 128;

    const auto planned = planDescriptorHeaps(limits, DescriptorHeapCapacity{5, 2, 3});
    REQUIRE(planned.has_value());
    CHECK(planned->imageStride == 64);
    CHECK(planned->imageRegionSize == 320);
    CHECK(planned->bufferBaseOffset == 320);
    CHECK(planned->bufferStride == 32);
    CHECK(planned->bufferRegionSize == 64);
    CHECK(planned->resourceReservedOffset == 512);
    CHECK(planned->resourceReservedSize == 512);
    CHECK(planned->resourceHeapSize == 1024);
    CHECK(planned->samplerStride == 32);
    CHECK(planned->samplerRegionSize == 96);
    CHECK(planned->samplerReservedOffset == 128);
    CHECK(planned->samplerReservedSize == 256);
    CHECK(planned->samplerHeapSize == 384);

    // Non-multiple image region aligns up to bufferDescriptorAlignment.
    auto bufferAligned = limits;
    bufferAligned.imageDescriptorSize = 32;
    bufferAligned.imageDescriptorAlignment = 32;
    bufferAligned.bufferDescriptorSize = 48;
    bufferAligned.bufferDescriptorAlignment = 64;
    const auto padded = planDescriptorHeaps(bufferAligned, DescriptorHeapCapacity{3, 1, 2});
    REQUIRE(padded.has_value());
    CHECK(padded->imageRegionSize == 96);
    CHECK(padded->bufferBaseOffset == 128);
    CHECK(padded->bufferStride == 64);
    CHECK(padded->resourceReservedOffset == 256);

    // Zero buffer slots is valid.
    const auto noBuffers = planDescriptorHeaps(limits, DescriptorHeapCapacity{2, 0, 2});
    REQUIRE(noBuffers.has_value());
    CHECK(noBuffers->bufferRegionSize == 0);
    CHECK(noBuffers->bufferBaseOffset == noBuffers->imageRegionSize);

    // Reject invalid limits.
    {
        auto bad = limits;
        bad.resourceHeapAlignment = 48;
        const auto rejected = planDescriptorHeaps(bad, {2, 1, 2});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidLimits);
    }
    {
        auto bad = limits;
        bad.imageDescriptorSize = 0;
        const auto rejected = planDescriptorHeaps(bad, {2, 1, 2});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidLimits);
    }
    {
        auto bad = limits;
        bad.maxPushDataSize = 0;
        const auto rejected = planDescriptorHeaps(bad, {2, 1, 2});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidLimits);
    }
    {
        auto bad = limits;
        bad.maxSamplerHeapSize = bad.minSamplerHeapReservedRange;
        const auto rejected = planDescriptorHeaps(bad, {2, 1, 2});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidLimits);
    }

    // Reject zero image or sampler capacity (slot 0 holds defaults).
    {
        const auto rejected = planDescriptorHeaps(limits, {0, 1, 2});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidCapacity);
    }
    {
        const auto rejected = planDescriptorHeaps(limits, {2, 1, 0});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidCapacity);
    }

    // Reject heap size exceedance.
    {
        const auto rejected = planDescriptorHeaps(limits, {64, 1, 2});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::ResourceHeapExceeded);
    }
    {
        const auto rejected = planDescriptorHeaps(limits, {2, 1, 32});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::SamplerHeapExceeded);
    }

    // Reject arithmetic overflow in alignUp or multiplication.
    {
        auto huge = limits;
        huge.imageDescriptorSize = (std::numeric_limits<std::uint64_t>::max)() - 8;
        huge.maxResourceHeapSize = (std::numeric_limits<std::uint64_t>::max)();
        const auto rejected = planDescriptorHeaps(huge, {2, 0, 1});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::Overflow);
    }
    {
        auto huge = limits;
        huge.imageDescriptorSize = (std::numeric_limits<std::uint64_t>::max)() / 4;
        huge.imageDescriptorAlignment = 1;
        huge.maxResourceHeapSize = (std::numeric_limits<std::uint64_t>::max)();
        const auto rejected = planDescriptorHeaps(huge, {8, 0, 1});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::Overflow);
    }

    // Heap slot retirement reuses the generational slot state machine.
    {
        rhi::detail::SetBindingSlots<std::uint32_t, 4> slots{100u, 2};
        const auto handle = slots.registerPending(201u);
        REQUIRE(handle.has_value());
        CHECK_FALSE(slots.resolve(*handle).has_value());
        CHECK(slots.applyCompleted(true, true));
        REQUIRE(slots.resolve(*handle) == 1u);
        CHECK(slots.retire(*handle));
        CHECK_FALSE(slots.resolve(*handle).has_value());
        CHECK(slots.descriptor(1) == 201u);
        CHECK_FALSE(slots.applyCompleted(true, false));
        CHECK(slots.descriptor(1) == 201u);
        CHECK_FALSE(slots.registerPending(202u).has_value());
        std::uint32_t released = 0;
        CHECK(slots.applyCompleted(
            true,
            true,
            [](std::size_t, std::uint32_t) {},
            [&](std::uint32_t value) { released = value; }));
        CHECK(released == 201u);
        CHECK(slots.descriptor(1) == 100u);
        const auto reused = slots.registerPending(202u);
        REQUIRE(reused.has_value());
        CHECK(reused->slot == 1u);
        CHECK(reused->generation > handle->generation);
    }

    // Fixture checks for Vulkan 1.4 Descriptor Heap entry points and limits.
    const std::string runId = "rhi-descriptor-heap-layout";
    auto diagnostics = makeSession(freshRunDirectory(runId), runId);
    {
        auto config = fixtureConfig("device=1.4;heap=present;heap-entry=missing-push-data");
        config.createGraphicsDevice = true;
        config.enableDescriptorHeap = true;
        auto opened = rhi::RhiSession::open(config, *diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::LoaderSymbolMissing);
        CHECK(opened.error().error.message.find("vkCmdPushDataEXT") != std::string::npos);
        CHECK(opened.error().residualResources.empty());
    }
    {
        auto config = fixtureConfig("device=1.4;heap=present;heap-limits=zero");
        config.createGraphicsDevice = true;
        config.enableDescriptorHeap = true;
        auto opened = rhi::RhiSession::open(config, *diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::QueryFailed);
        CHECK(opened.error().residualResources.empty());
    }
    {
        auto config = fixtureConfig("device=1.4;heap=present");
        config.createGraphicsDevice = true;
        config.enableDescriptorHeap = true;
        auto opened = rhi::RhiSession::open(config, *diagnostics);
        INFO((opened ? "" : opened.error().error.message));
        REQUIRE(opened.has_value());
        const auto info = (*opened)->graphicsDeviceInfo();
        REQUIRE(info.has_value());
        REQUIRE(info->descriptorHeap.has_value());
        const auto fixturePlan = planDescriptorHeaps(*info->descriptorHeap, {8, 2, 4});
        REQUIRE(fixturePlan.has_value());
        CHECK(fixturePlan->resourceHeapSize <= info->descriptorHeap->maxResourceHeapSize);
        CHECK(fixturePlan->samplerHeapSize <= info->descriptorHeap->maxSamplerHeapSize);
        CHECK((*opened)->close().resourcesReleased);
    }
    finishSession(*diagnostics, runId);
}

TEST_CASE(
    "descriptor heap allocates, writes, binds and reads back sampled values",
    "[rhi-descriptor-heap-readback]") {
    const std::string runId = "rhi-descriptor-heap-readback";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);

    const auto shaderPath = std::filesystem::path(AR_HEAP_PROBE_SHADER);
    REQUIRE(std::filesystem::is_regular_file(shaderPath));
    const auto bytes = std::filesystem::file_size(shaderPath);
    REQUIRE(bytes > 0);
    REQUIRE(bytes % 4 == 0);
    std::vector<std::uint32_t> shader(bytes / 4);
    {
        std::ifstream file(shaderPath, std::ios::binary);
        REQUIRE(
            file.read(reinterpret_cast<char*>(shader.data()), static_cast<std::streamsize>(bytes)));
    }

    // Vulkan 1.3 session without Descriptor Heap must reject verifyDescriptorHeap explicitly.
    {
        rhi::QueryConfig config;
        config.requestedApi = rhi::makeApiVersion(1, 3);
        config.createGraphicsDevice = true;
        auto base = rhi::RhiSession::open(config, *diagnostics);
        REQUIRE(base.has_value());
        const std::array singleQuery{rhi::DescriptorHeapSampleQuery{0, 0, 0.5F, 0.5F}};
        const auto rejected = rhi::verifyDescriptorHeap(**base, shader, singleQuery);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().category == core::ErrorCategory::InvalidState);
        CHECK((*base)->close().resourcesReleased);
    }

    rhi::QueryConfig probeConfig;
    probeConfig.requestedApi = rhi::makeApiVersion(1, 3);
    probeConfig.device = rhi::ExplicitDeviceIndex{0};
    auto probed = rhi::RhiSession::open(probeConfig, *diagnostics);
    REQUIRE(probed.has_value());
    const auto& report = (*probed)->report();
    const bool supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                              report.deviceApi >= rhi::kApiVersion1_4 &&
                              report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
    REQUIRE((*probed)->close().resourcesReleased);

    rhi::QueryConfig heapConfig;
    heapConfig.requestedApi = rhi::kApiVersion1_4;
    heapConfig.device = rhi::ExplicitDeviceIndex{0};
    heapConfig.createGraphicsDevice = true;
    heapConfig.enableDescriptorHeap = true;
    auto opened = rhi::RhiSession::open(heapConfig, *diagnostics);
    if (!supportsHeap) {
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().residualResources.empty());
        finishSession(*diagnostics, runId);
        CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
        return;
    }

    INFO((opened ? "" : opened.error().error.message));
    REQUIRE(opened.has_value());
    auto& session = **opened;
    const auto info = session.graphicsDeviceInfo();
    REQUIRE(info.has_value());
    REQUIRE(info->descriptorHeap.has_value());
    const auto& limits = *info->descriptorHeap;

    // Reject empty query list or malformed SPIR-V.
    {
        const auto emptyQueries = rhi::verifyDescriptorHeap(session, shader, {});
        REQUIRE_FALSE(emptyQueries.has_value());
        CHECK(emptyQueries.error().category == core::ErrorCategory::InvalidArguments);
        const std::array badShader{std::uint32_t{0x12345678u}};
        const std::array oneQuery{rhi::DescriptorHeapSampleQuery{0, 0, 0.5F, 0.5F}};
        const auto invalidSpirv = rhi::verifyDescriptorHeap(session, badShader, oneQuery);
        REQUIRE_FALSE(invalidSpirv.has_value());
        CHECK(invalidSpirv.error().category == core::ErrorCategory::InvalidArguments);
    }

    // Q0: slot 0 default white with slot 0 nearest.
    // Q1: slot 2 solid green with slot 0 nearest.
    // Q2: slot 1 non-uniform 2x1 (red|blue) at non-texel-center u=0.45 with slot 0 nearest -> red.
    // Q3: same texture & u=0.45 with non-zero slot 1 linear -> 0.60*red + 0.40*blue.
    // Q4: same texture at midpoint u=0.50 with non-zero slot 1 linear -> 0.50*red + 0.50*blue.
    const std::array queries{
        rhi::DescriptorHeapSampleQuery{0, 0, 0.5F, 0.5F},
        rhi::DescriptorHeapSampleQuery{2, 0, 0.5F, 0.5F},
        rhi::DescriptorHeapSampleQuery{1, 0, 0.45F, 0.5F},
        rhi::DescriptorHeapSampleQuery{1, 1, 0.45F, 0.5F},
        rhi::DescriptorHeapSampleQuery{1, 1, 0.5F, 0.5F},
    };
    const auto result = rhi::verifyDescriptorHeap(session, shader, queries);
    INFO((result ? "" : result.error().message));
    REQUIRE(result.has_value());
    CHECK(result->resourceHeapAddress != 0);
    CHECK(result->samplerHeapAddress != 0);
    CHECK(result->resourceHeapAddress % limits.resourceHeapAlignment == 0);
    CHECK(result->samplerHeapAddress % limits.samplerHeapAlignment == 0);
    REQUIRE(result->samples.size() == queries.size());

    const auto nearValue = [](float actual, float expected, float tolerance = 0.03F) {
        return std::abs(actual - expected) <= tolerance;
    };
    const auto checkColor = [&](std::size_t index, std::array<float, 4> expected) {
        CAPTURE(index, result->samples[index], expected);
        CHECK(nearValue(result->samples[index][0], expected[0]));
        CHECK(nearValue(result->samples[index][1], expected[1]));
        CHECK(nearValue(result->samples[index][2], expected[2]));
        CHECK(nearValue(result->samples[index][3], expected[3]));
    };

    checkColor(0, {1.0F, 1.0F, 1.0F, 1.0F});
    checkColor(1, {0.0F, 1.0F, 0.0F, 1.0F});
    checkColor(2, {1.0F, 0.0F, 0.0F, 1.0F});
    checkColor(3, {0.6F, 0.0F, 0.4F, 1.0F});
    checkColor(4, {0.5F, 0.0F, 0.5F, 1.0F});
    // Explicitly distinguish non-zero linear sampler (Q3) from default nearest sampler (Q2).
    CHECK(std::abs(result->samples[3][2] - result->samples[2][2]) > 0.3F);

    CHECK(session.close().resourcesReleased);
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}

TEST_CASE(
    "descriptor heap retires in-flight slots safely and protects underlying images",
    "[rhi-descriptor-heap-retirement]") {
    // Part A: CPU controlled completion state machine verifies deferred writes,
    // fail-safe write rollback, pending-before-publish release, and full clear.
    {
        rhi::detail::SetBindingSlots<std::uint32_t, 4> slots{100u, 2};
        std::vector<std::pair<std::size_t, std::uint32_t>> writes;
        std::vector<std::uint32_t> releases;

        const auto first = slots.registerPending(201u);
        REQUIRE(first.has_value());
        CHECK_FALSE(slots.resolve(*first).has_value());
        CHECK(slots.descriptor(1) == 100u);

        // Incomplete GPU completion must not publish or write.
        CHECK_FALSE(slots.tryApplyCompleted(
            false,
            true,
            [&](std::size_t slot, std::uint32_t value) {
                writes.emplace_back(slot, value);
                return true;
            },
            [&](std::uint32_t value) { releases.push_back(value); }));
        CHECK(writes.empty());
        CHECK_FALSE(slots.resolve(*first).has_value());

        // Write failure must leave Pending slot unpublished.
        CHECK_FALSE(slots.tryApplyCompleted(
            true,
            true,
            [](std::size_t, std::uint32_t) { return false; },
            [&](std::uint32_t value) { releases.push_back(value); }));
        CHECK_FALSE(slots.resolve(*first).has_value());

        // Successful completion publishes the slot.
        REQUIRE(slots.tryApplyCompleted(
            true,
            true,
            [&](std::size_t slot, std::uint32_t value) {
                writes.emplace_back(slot, value);
                return true;
            },
            [&](std::uint32_t value) { releases.push_back(value); }));
        CHECK(slots.resolve(*first) == 1u);
        CHECK(slots.descriptor(1) == 201u);

        // Retiring invalidates CPU handle immediately while retaining descriptor and slot.
        REQUIRE(slots.retire(*first));
        CHECK_FALSE(slots.resolve(*first).has_value());
        CHECK_FALSE(slots.retire(*first));
        CHECK(slots.descriptor(1) == 201u);
        CHECK_FALSE(slots.registerPending(202u).has_value());

        // Incomplete fence or write failure must not release retired value.
        CHECK_FALSE(slots.tryApplyCompleted(
            true,
            false,
            [&](std::size_t slot, std::uint32_t value) {
                writes.emplace_back(slot, value);
                return true;
            },
            [&](std::uint32_t value) { releases.push_back(value); }));
        CHECK_FALSE(slots.tryApplyCompleted(
            true,
            true,
            [](std::size_t, std::uint32_t) { return false; },
            [&](std::uint32_t value) { releases.push_back(value); }));
        CHECK(releases.empty());
        CHECK(slots.descriptor(1) == 201u);

        // Completion overwrites slot with default and releases underlying value.
        REQUIRE(slots.tryApplyCompleted(
            true,
            true,
            [&](std::size_t slot, std::uint32_t value) {
                writes.emplace_back(slot, value);
                return true;
            },
            [&](std::uint32_t value) { releases.push_back(value); }));
        CHECK(writes == std::vector<std::pair<std::size_t, std::uint32_t>>{{1, 201u}, {1, 100u}});
        CHECK(releases == std::vector<std::uint32_t>{201u});
        CHECK(slots.descriptor(1) == 100u);

        // Slot can now be reused with a strictly greater generation; retiring Pending releases
        // immediately without waiting for GPU completion.
        const auto reused = slots.registerPending(202u);
        REQUIRE(reused.has_value());
        CHECK(reused->slot == 1u);
        CHECK(reused->generation > first->generation);
        CHECK_FALSE(slots.resolve(*first).has_value());
        CHECK_FALSE(slots.retire(*first));
        REQUIRE(slots.retire(*reused, [&](std::uint32_t value) { releases.push_back(value); }));
        CHECK(releases == std::vector<std::uint32_t>{201u, 202u});

        // clear() releases both active user slots and slot 0 default in reverse order.
        const auto active = slots.registerPending(203u);
        REQUIRE(active.has_value());
        std::vector<std::uint32_t> cleared;
        slots.clear([&](std::uint32_t value) { cleared.push_back(value); });
        CHECK(cleared == std::vector<std::uint32_t>{203u, 100u});
    }

    // Part B: Real GPU in-flight submission, immediate retire, image protection, post-fence
    // default overwrite, incremented-generation slot reuse, and ordered shutdown.
    const std::string runId = "rhi-descriptor-heap-retirement";
    const auto directory = freshRunDirectory(runId);
    auto diagnostics = makeSession(directory, runId);

    const auto shaderPath = std::filesystem::path(AR_HEAP_PROBE_SHADER);
    REQUIRE(std::filesystem::is_regular_file(shaderPath));
    const auto bytes = std::filesystem::file_size(shaderPath);
    REQUIRE(bytes > 0);
    REQUIRE(bytes % 4 == 0);
    std::vector<std::uint32_t> shader(bytes / 4);
    {
        std::ifstream file(shaderPath, std::ios::binary);
        REQUIRE(
            file.read(reinterpret_cast<char*>(shader.data()), static_cast<std::streamsize>(bytes)));
    }

    // Vulkan 1.3 session without Descriptor Heap must reject retirement probe explicitly.
    {
        rhi::QueryConfig config;
        config.requestedApi = rhi::makeApiVersion(1, 3);
        config.createGraphicsDevice = true;
        auto base = rhi::RhiSession::open(config, *diagnostics);
        REQUIRE(base.has_value());
        const auto rejected = rhi::verifyDescriptorHeapRetirement(**base, shader);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().category == core::ErrorCategory::InvalidState);
        CHECK((*base)->close().resourcesReleased);
    }

    rhi::QueryConfig probeConfig;
    probeConfig.requestedApi = rhi::makeApiVersion(1, 3);
    probeConfig.device = rhi::ExplicitDeviceIndex{0};
    auto probed = rhi::RhiSession::open(probeConfig, *diagnostics);
    REQUIRE(probed.has_value());
    const auto& report = (*probed)->report();
    const bool supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                              report.deviceApi >= rhi::kApiVersion1_4 &&
                              report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
    REQUIRE((*probed)->close().resourcesReleased);

    rhi::QueryConfig heapConfig;
    heapConfig.requestedApi = rhi::kApiVersion1_4;
    heapConfig.device = rhi::ExplicitDeviceIndex{0};
    heapConfig.createGraphicsDevice = true;
    heapConfig.enableDescriptorHeap = true;
    auto opened = rhi::RhiSession::open(heapConfig, *diagnostics);
    if (!supportsHeap) {
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().residualResources.empty());
        finishSession(*diagnostics, runId);
        CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
        return;
    }

    INFO((opened ? "" : opened.error().error.message));
    REQUIRE(opened.has_value());
    auto& session = **opened;

    // Reject malformed SPIR-V.
    {
        const std::array badShader{std::uint32_t{0x12345678u}};
        const auto invalidSpirv = rhi::verifyDescriptorHeapRetirement(session, badShader);
        REQUIRE_FALSE(invalidSpirv.has_value());
        CHECK(invalidSpirv.error().category == core::ErrorCategory::InvalidArguments);
    }

    const auto result = rhi::verifyDescriptorHeapRetirement(session, shader);
    INFO((result ? "" : result.error().message));
    REQUIRE(result.has_value());

    CHECK(result->pendingRetireFreedImmediately);
    CHECK(result->pendingImageDestroySucceeded);
    CHECK(result->staleImageHandleRejectedOnRetire);
    CHECK(result->duplicateImageRetireRejected);
    CHECK(result->incompletePublishDeferred);
    CHECK(result->inFlightDestroyRejected);
    CHECK(result->inFlightUploadRejected);
    CHECK(result->inFlightReadbackRejected);
    CHECK(result->inFlightReuseBlocked);
    CHECK(result->staleSamplerHandleRejectedOnRetire);
    CHECK(result->duplicateSamplerRetireRejected);
    CHECK(result->inFlightSamplerReuseBlocked);
    CHECK(result->completedPublishApplied);
    CHECK(result->postCompletionReadbackSucceeded);
    CHECK(result->postCompletionUploadSucceeded);
    CHECK(result->postCompletionDestroySucceeded);
    CHECK(result->staleHandleRejectedAfterReuse);
    CHECK(result->orderedCloseReleasedActiveSlotImage);

    CHECK(result->retiredImageSlot == 2u);
    CHECK(result->reusedImageSlot == result->retiredImageSlot);
    CHECK(result->reusedImageGeneration > result->retiredImageGeneration);
    CHECK(result->retiredSamplerSlot == 1u);
    CHECK(result->reusedSamplerSlot == result->retiredSamplerSlot);
    CHECK(result->reusedSamplerGeneration > result->retiredSamplerGeneration);

    const auto nearValue = [](float actual, float expected, float tolerance = 0.03F) {
        return std::abs(actual - expected) <= tolerance;
    };
    const auto checkColor = [&](std::array<float, 4> actual, std::array<float, 4> expected) {
        CAPTURE(actual, expected);
        CHECK(nearValue(actual[0], expected[0]));
        CHECK(nearValue(actual[1], expected[1]));
        CHECK(nearValue(actual[2], expected[2]));
        CHECK(nearValue(actual[3], expected[3]));
    };

    // In-flight submission before fence wait still reads old green image and old linear sampler.
    checkColor(result->inFlightRetiredImageSample, {0.0F, 1.0F, 0.0F, 1.0F});
    checkColor(result->inFlightRetiredSamplerSample, {0.6F, 0.0F, 0.4F, 1.0F});
    // After completion + publish, retired slots read default white and default nearest red.
    checkColor(result->postRetirementDefaultImageSample, {1.0F, 1.0F, 1.0F, 1.0F});
    checkColor(result->postRetirementDefaultSamplerSample, {1.0F, 0.0F, 0.0F, 1.0F});
    CHECK(
        std::abs(
            result->inFlightRetiredSamplerSample[2] -
            result->postRetirementDefaultSamplerSample[2]) > 0.3F);
    // After slot reuse, reused slots read new magenta image and restored linear sampler.
    checkColor(result->reusedImageSample, {1.0F, 0.0F, 1.0F, 1.0F});
    checkColor(result->reusedSamplerSample, {0.6F, 0.0F, 0.4F, 1.0F});

    const auto closed = session.close();
    CHECK(closed.resourcesReleased);
    CHECK(closed.residualResources.empty());
    CHECK(closed.errors.empty());
    finishSession(*diagnostics, runId);
    CHECK_FALSE(containsEvent(directory, runId, "rhi.validation.error"));
}
