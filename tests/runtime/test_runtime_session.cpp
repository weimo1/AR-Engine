#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <numbers>
#include <sstream>
#include <string>
#include <vector>

#include <windows.h>

#include <nlohmann/json.hpp>

#include "RenderTestHooks.h"
#include "RuntimeTestHooks.h"
#include "TestingHooks.h"
#include "core/BuildInfo.h"
#include "core/Diagnostics.h"
#include "core/Error.h"
#include "platform/Window.h"
#include "render/lighting/DirectionalShadow.h"
#include "render/lighting/EnvironmentLighting.h"
#include "render/scene/FreeCameraController.h"
#include "render/presentation/PresentationSpec.h"
#include "support/render/StaticSceneRenderer.h"
#include "rhi/Capabilities.h"
#include "rhi/Query.h"
#include "RuntimeRenderer.h"
#include "FrameCoordinator.h"
#include "runtime/RuntimeConfig.h"
#include "runtime/RuntimeSession.h"
#include "support/render/OverlayTextureRegistry.h"
#include "vulkan/binding/DescriptorHeapLayout.h"
#include "vulkan/resources/ShadowIndirectBatching.h"

namespace core = ar::core;
namespace render = ar::render;
namespace rhi = ar::rhi;
namespace runtime = ar::runtime;

namespace {

using Json = nlohmann::json;

std::filesystem::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0;
    REQUIRE(_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(buffer != nullptr);
    std::unique_ptr<char, decltype(&std::free)> owned(buffer, &std::free);
    return std::filesystem::path(owned.get());
}

// Fresh exclusive run directory per case: the diagnostic session refuses an existing one.
std::filesystem::path freshRunDirectory(const std::string& runId) {
    const std::filesystem::path directory = testOutputRoot() / "runtime" / runId;
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory.parent_path());
    return directory;
}

std::filesystem::path fixtureModule() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD length = ::GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    REQUIRE(length > 0);
    return std::filesystem::path(buffer).parent_path() / "ar_rhi_fixture.dll";
}

runtime::RuntimeConfig fixtureConfig(
    const std::string& runId,
    const char* spec,
    runtime::QueryMode mode = runtime::QueryMode::Inspect) {
    REQUIRE(_putenv_s("AR_RHI_FIXTURE_SPEC", spec) == 0);
    runtime::RuntimeConfig config;
    config.mode = mode;
    config.diagnostics.outputRoot = freshRunDirectory(runId);
    config.diagnostics.runId = runId;
    config.query.loader = rhi::ExplicitLoaderPath{fixtureModule()};
    config.query.requestedApi = rhi::kApiVersion1_4;
    return config;
}

Json readJson(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    Json value;
    input >> value;
    return value;
}

bool hasDiagnosticError(
    const core::EndResult& result, core::ErrorStage stage, core::ErrorCategory category) {
    for (const core::Error& error : result.diagnosticErrors) {
        if (error.stage == stage && error.category == category) {
            return true;
        }
    }
    return false;
}

// Runs one hidden case in a child process we own. A hung child is terminated through the exact
// handle we created, so a failing case can never leave a stray test process behind.
int runChildCase(const char* tag, DWORD timeoutMs = 120000) {
    wchar_t executable[MAX_PATH] = {};
    REQUIRE(::GetModuleFileNameW(nullptr, executable, MAX_PATH) > 0);

    std::wstring commandLine = L"\"";
    commandLine += executable;
    commandLine += L"\" \"";
    commandLine.append(tag, tag + std::strlen(tag));
    commandLine += L"\"";
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    REQUIRE(
        ::CreateProcessW(
            nullptr,
            mutableCommand.data(),
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            nullptr,
            &startup,
            &process) != FALSE);

    const DWORD wait = ::WaitForSingleObject(process.hProcess, timeoutMs);
    if (wait == WAIT_TIMEOUT) {
        ::TerminateProcess(process.hProcess, 97);
        ::WaitForSingleObject(process.hProcess, 10000);
    }
    DWORD exitCode = 1;
    ::GetExitCodeProcess(process.hProcess, &exitCode);
    ::CloseHandle(process.hThread);
    ::CloseHandle(process.hProcess);
    REQUIRE(wait != WAIT_TIMEOUT);
    return static_cast<int>(exitCode);
}

// Shown only when the assertion after it fails, so a machine whose real loader refuses to start
// says why (missing vulkan-1.dll, no device, ...) instead of a bare "false".
std::string describeStart(
    const std::expected<std::unique_ptr<runtime::RuntimeSession>, runtime::StartFailure>& started) {
    if (started.has_value()) {
        return "started";
    }
    if (!started.error().endResult.primaryError.has_value()) {
        return "start failed without a primary error";
    }
    const core::Error& error = *started.error().endResult.primaryError;
    std::string text = std::string("start failed: ") + core::toString(error.category) + " at " +
                       core::toString(error.stage) + ": " + error.message;
    if (error.origin.has_value()) {
        text += " (" + error.origin->domain + " " + std::to_string(error.origin->code) + ")";
    }
    return text;
}

} // namespace

TEST_CASE("a failed start rolls every acquired resource back in order", "[runtime-rollback]") {
    SECTION("an absent loader never creates an instance") {
        runtime::RuntimeConfig config = fixtureConfig("runtime-rollback-absent", "devices=1");
        config.query.loader = rhi::ExplicitLoaderPath{
            freshRunDirectory("runtime-rollback-absent") / "absent-loader.dll"};
        rhi::detail::resetProcessCounters();

        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        const runtime::StartFailure& failure = started.error();
        CHECK(failure.endResult.result == core::ResultKind::InitializationFailed);
        CHECK(failure.endResult.primaryError.has_value());
        CHECK(failure.endResult.primaryError->category == core::ErrorCategory::LoaderUnavailable);
        CHECK(failure.diagnosticsAvailable);
        CHECK(failure.endResult.resourcesReleased);
        CHECK(failure.endResult.cleanupErrors.empty());
        CHECK(failure.endResult.residualResources.empty());
        const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
        CHECK(counters.instanceCreateCalls == 0);
        CHECK(counters.destroyInstanceCalls == 0);
        CHECK(counters.volkInitializeCalls == 0);
        CHECK(
            ::GetFileAttributesW(
                (config.diagnostics.outputRoot / config.diagnostics.runId / "summary.json")
                    .c_str()) != INVALID_FILE_ATTRIBUTES);
    }

    SECTION("a missing entry point unloads the module it loaded") {
        runtime::RuntimeConfig config = fixtureConfig("runtime-rollback-symbol", "devices=1");
        wchar_t systemDirectory[MAX_PATH] = {};
        REQUIRE(::GetSystemDirectoryW(systemDirectory, MAX_PATH) > 0);
        config.query.loader =
            rhi::ExplicitLoaderPath{std::filesystem::path(systemDirectory) / "kernel32.dll"};
        rhi::detail::resetProcessCounters();

        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        CHECK(
            started.error().endResult.primaryError->category ==
            core::ErrorCategory::LoaderSymbolMissing);
        const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
        CHECK(counters.loadCalls == 1);
        CHECK(counters.volkInitializeCalls == 0);
        CHECK(counters.instanceCreateCalls == 0);
        CHECK(counters.destroyInstanceCalls == 0);
        CHECK(counters.unloadCalls == 1);
        CHECK(started.error().endResult.resourcesReleased);
    }

    SECTION("an instance creation failure has nothing left to destroy") {
        runtime::RuntimeConfig config =
            fixtureConfig("runtime-rollback-create", "create=init-failed");
        rhi::detail::resetProcessCounters();

        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        CHECK(
            started.error().endResult.primaryError->category ==
            core::ErrorCategory::InitializationFailed);
        const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
        CHECK(counters.loadCalls == 1);
        CHECK(counters.volkInitializeCalls == 1);
        CHECK(counters.instanceCreateCalls == 1);
        CHECK(counters.destroyInstanceCalls == 0);
        CHECK(counters.unloadCalls == 1);
        CHECK(started.error().endResult.cleanupErrors.empty());
        CHECK(started.error().endResult.residualResources.empty());
    }

    SECTION("an enumeration failure destroys the instance before unloading the module") {
        runtime::RuntimeConfig config = fixtureConfig("runtime-rollback-enumerate", "devices=0");
        rhi::detail::resetProcessCounters();

        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        CHECK(
            started.error().endResult.primaryError->category ==
            core::ErrorCategory::DeviceNotFound);
        const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
        CHECK(counters.instanceCreateCalls == 1);
        CHECK(counters.destroyInstanceCalls == 1);
        CHECK(counters.volkFinalizeCalls == 1);
        CHECK(counters.unloadCalls == 1);
        // Order, not just totals: the instance goes first, then the entry table, then the module.
        CHECK(rhi::detail::processShutdownOrder() == std::vector<int>{1, 2, 3});
        CHECK(started.error().endResult.resourcesReleased);
        CHECK(started.error().endResult.cleanupErrors.empty());
        CHECK(started.error().endResult.residualResources.empty());
    }
}

TEST_CASE("no physical device fails the start without switching devices", "[runtime-device-none]") {
    const std::string runId = "runtime-device-none";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=0");

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE_FALSE(started.has_value());
    const runtime::StartFailure& failure = started.error();
    CHECK(failure.endResult.result == core::ResultKind::InitializationFailed);
    CHECK(failure.endResult.primaryResult == core::ResultKind::InitializationFailed);
    CHECK(failure.endResult.primaryError->category == core::ErrorCategory::DeviceNotFound);
    CHECK(failure.endResult.primaryError->stage == core::ErrorStage::Enumeration);
    CHECK_FALSE(failure.report.deviceApi.has_value());
    CHECK_FALSE(failure.report.productTargetSupported);
    CHECK(failure.report.deviceName.empty());
    CHECK(failure.endResult.diagnosticsComplete);

    const Json summary = readJson(config.diagnostics.outputRoot / runId / "summary.json");
    CHECK(summary["result"] == "initialization_failed");
    CHECK(summary["primary_error"]["category"] == "device_not_found");
    CHECK(summary["capability"].is_null());
}

TEST_CASE("an out-of-range device index is invalid_arguments", "[runtime-device-index-invalid]") {
    const std::string runId = "runtime-device-index-invalid";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");
    config.query.device = rhi::ExplicitDeviceIndex{1};

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE_FALSE(started.has_value());
    const runtime::StartFailure& failure = started.error();
    CHECK(failure.endResult.result == core::ResultKind::InvalidArguments);
    CHECK(failure.endResult.primaryError->category == core::ErrorCategory::InvalidArguments);
    CHECK(failure.endResult.primaryError->stage == core::ErrorStage::Enumeration);
    // No runtime session and no device was selected; the instance used for enumeration is
    // destroyed during rollback, which the rollback case asserts precisely.
    CHECK(failure.endResult.residualResources.empty());
    CHECK(failure.endResult.resourcesReleased);

    const Json summary = readJson(config.diagnostics.outputRoot / runId / "summary.json");
    CHECK(summary["result"] == "invalid_arguments");
}

TEST_CASE(
    "an unavailable destroy entry retains the instance in its own process",
    "[.][runtime-cleanup-destroy-child]") {
    {
        const std::string runId = "runtime-cleanup-failure-destroy";
        runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1;destroy=missing");
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE(started.has_value());
        runtime::RuntimeSession& session = **started;
        const rhi::CapabilityReport before = session.report();
        const rhi::detail::ProcessCounters beforeClose = rhi::detail::processCounters();

        const core::EndResult first = session.close();
        CHECK(first.primaryResult == core::ResultKind::Success);
        CHECK(first.result == core::ResultKind::InitializationFailed);
        CHECK_FALSE(first.primaryError.has_value());
        REQUIRE(first.cleanupErrors.size() == 1);
        CHECK(first.cleanupErrors.front().stage == core::ErrorStage::Cleanup);
        CHECK(first.cleanupErrors.front().category == core::ErrorCategory::CleanupFailed);
        CHECK_FALSE(first.resourcesReleased);
        REQUIRE(first.residualResources.size() == 1);
        CHECK(first.residualResources.front().kind == core::ResourceKind::Instance);
        // The instance could not be released, so the loader module and the volk entry table stay
        // loaded: unloading them under a live instance would leave a dangling entry table. The
        // counters are process-wide, so this compares deltas around close().
        const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
        CHECK(counters.destroyInstanceCalls == beforeClose.destroyInstanceCalls + 1);
        CHECK(counters.volkFinalizeCalls == beforeClose.volkFinalizeCalls);
        CHECK(counters.unloadCalls == beforeClose.unloadCalls);

        const core::EndResult second = session.close();
        CHECK(second.result == first.result);
        CHECK(second.cleanupErrors.size() == first.cleanupErrors.size());
        CHECK(session.report().deviceName == before.deviceName);
        // The retained instance quarantines the process for later opens; this case only asserts
        // one cleanup, so the flag is cleared before the process exits.
        CHECK(rhi::detail::isProcessQuarantined());
        // The destructor is a fallback only: it must not clean up a second time.
        const rhi::detail::ProcessCounters beforeDestroy = rhi::detail::processCounters();
        started->reset();
        const rhi::detail::ProcessCounters afterDestroy = rhi::detail::processCounters();
        CHECK(afterDestroy.destroyInstanceCalls == beforeDestroy.destroyInstanceCalls);
        CHECK(afterDestroy.volkFinalizeCalls == beforeDestroy.volkFinalizeCalls);
        CHECK(afterDestroy.unloadCalls == beforeDestroy.unloadCalls);
    }
}

TEST_CASE(
    "an unload failure retains the OS module in its own process",
    "[.][runtime-cleanup-unload-child]") {
    {
        const std::string runId = "runtime-cleanup-failure-unload";
        runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE(started.has_value());
        runtime::RuntimeSession& session = **started;

        rhi::detail::failNextUnloadForTesting();
        const core::EndResult first = session.close();
        CHECK(first.result == core::ResultKind::InitializationFailed);
        REQUIRE(first.cleanupErrors.size() == 1);
        CHECK(first.cleanupErrors.front().category == core::ErrorCategory::CleanupFailed);
        REQUIRE(first.residualResources.size() == 1);
        CHECK(first.residualResources.front().kind == core::ResourceKind::OsModule);
        // A retained module also quarantines the process, and the destructor must not retry.
        CHECK(rhi::detail::isProcessQuarantined());
        const rhi::detail::ProcessCounters beforeDestroy = rhi::detail::processCounters();
        started->reset();
        const rhi::detail::ProcessCounters afterDestroy = rhi::detail::processCounters();
        CHECK(afterDestroy.destroyInstanceCalls == beforeDestroy.destroyInstanceCalls);
        CHECK(afterDestroy.volkFinalizeCalls == beforeDestroy.volkFinalizeCalls);
        CHECK(afterDestroy.unloadCalls == beforeDestroy.unloadCalls);
    }
}

TEST_CASE(
    "a cleanup failure is recorded without replacing the business result",
    "[runtime-cleanup-failure]") {
    SECTION("an unavailable destroy entry retains the instance") {
        CHECK(runChildCase("[.][runtime-cleanup-destroy-child]") == 0);
    }
    SECTION("an unload failure retains the OS module after the instance is gone") {
        CHECK(runChildCase("[.][runtime-cleanup-unload-child]") == 0);
    }
}

TEST_CASE("a start without an instance has nothing to clean up", "[runtime-cleanup-empty]") {
    const std::string runId = "runtime-cleanup-empty";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");
    config.query.loader = rhi::ExplicitLoaderPath{freshRunDirectory(runId) / "absent-loader.dll"};

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE_FALSE(started.has_value());
    const core::EndResult& result = started.error().endResult;
    CHECK(result.resourcesReleased);
    CHECK(result.residualResources.empty());
    CHECK(result.cleanupErrors.empty());
    CHECK(result.diagnosticsComplete);
    CHECK(result.primaryError->category == core::ErrorCategory::LoaderUnavailable);
}

TEST_CASE(
    "a quarantined process refuses a second open in a dedicated process",
    "[runtime-quarantine-reopen]") {
    CHECK(runChildCase("[.][runtime-quarantine-child]") == 0);
}

TEST_CASE(
    "repeated close returns the cached result and writes one summary", "[runtime-repeat-close]") {
    const std::string runId = "runtime-repeat-close";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");
    rhi::detail::resetProcessCounters();

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE(started.has_value());
    runtime::RuntimeSession& session = **started;
    const rhi::CapabilityReport snapshot = session.report();

    const core::EndResult first = session.close();
    const Json summaryPath = readJson(config.diagnostics.outputRoot / runId / "summary.json");
    const auto summaryWriteTime =
        std::filesystem::last_write_time(config.diagnostics.outputRoot / runId / "summary.json");
    const rhi::detail::ProcessCounters afterFirst = rhi::detail::processCounters();

    const core::EndResult second = session.close();
    const core::EndResult third = session.close();
    CHECK(second.result == first.result);
    CHECK(third.result == first.result);
    CHECK(second.diagnosticsComplete == first.diagnosticsComplete);
    CHECK(second.cleanupErrors.size() == first.cleanupErrors.size());
    CHECK(
        std::filesystem::last_write_time(config.diagnostics.outputRoot / runId / "summary.json") ==
        summaryWriteTime);
    const rhi::detail::ProcessCounters afterThird = rhi::detail::processCounters();
    CHECK(afterThird.destroyInstanceCalls == afterFirst.destroyInstanceCalls);
    CHECK(afterThird.unloadCalls == afterFirst.unloadCalls);
    CHECK(session.report().deviceName == snapshot.deviceName);
    CHECK(summaryPath["run_id"] == runId);
    CHECK(summaryPath["result"] == "success");
}

TEST_CASE(
    "the summary embeds the runtime capability snapshot as an object",
    "[runtime-summary-capability]") {
    const std::string runId = "runtime-summary-capability";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE(started.has_value());
    runtime::RuntimeSession& session = **started;
    const core::EndResult result = session.close();
    CHECK(result.result == core::ResultKind::Success);
    CHECK(result.diagnosticsComplete);

    const Json summary = readJson(config.diagnostics.outputRoot / runId / "summary.json");
    REQUIRE(summary.contains("capability"));
    CHECK(summary["capability"].is_object());
    CHECK_FALSE(summary.contains("capability_json"));
    const Json& capability = summary["capability"];
    CHECK(capability["schema_version"] == 1);
    CHECK(capability["run_id"] == runId);
    CHECK(capability["mode"] == "inspect");
    CHECK(capability["build_id"] == core::buildInfo().buildId);
    CHECK(capability["capability_source"]["simulated"] == true);
    CHECK(capability["variant_supported"].is_string());
    // proposal D1: descriptor_heap is an object carrying a status, not a bare string.
    REQUIRE(capability["descriptor_heap"].is_object());
    CHECK(capability["descriptor_heap"]["status"].is_string());
    CHECK(capability["product_target_supported"].is_boolean());
    CHECK(capability["result"] == "success");
    CHECK(capability["errors"].is_array());
}

TEST_CASE(
    "a real system loader reports inspect facts without claiming 1.4", "[runtime-system-inspect]") {
    const std::string runId = "runtime-system-inspect";
    runtime::RuntimeConfig config;
    config.mode = runtime::QueryMode::Inspect;
    config.diagnostics.outputRoot = freshRunDirectory(runId);
    config.diagnostics.runId = runId;
    config.query.loader = rhi::SystemLoader{};
    config.query.requestedApi = rhi::kApiVersion1_4;

    auto started = runtime::RuntimeSession::start(config);
    INFO(describeStart(started));
    REQUIRE(started.has_value());
    runtime::RuntimeSession& session = **started;
    const rhi::CapabilityReport& report = session.report();
    CHECK(report.capabilitySource.kind == "system_loader");
    CHECK_FALSE(report.capabilitySource.simulated);
    CHECK(report.capabilitySource.id.empty());
    CHECK(report.loaderApi.has_value());
    CHECK_FALSE(report.rendererRuntimeValidated);
    const bool productMet = report.productTargetSupported;
    CHECK(report.judgments.apiVersionSupported == productMet);

    const core::EndResult closed = session.close();
    CHECK(closed.result == core::ResultKind::Success);
}

TEST_CASE(
    "development mode queries an explicit 1.3 API without drawing",
    "[runtime-system-development]") {
    const std::string runId = "runtime-system-development";
    runtime::RuntimeConfig config;
    config.mode = runtime::QueryMode::Development;
    config.diagnostics.outputRoot = freshRunDirectory(runId);
    config.diagnostics.runId = runId;
    config.query.loader = rhi::SystemLoader{};
    config.query.requestedApi = rhi::makeApiVersion(1, 3);

    auto started = runtime::RuntimeSession::start(config);
    INFO(describeStart(started));
    REQUIRE(started.has_value());
    runtime::RuntimeSession& session = **started;
    const rhi::CapabilityReport& report = session.report();
    // APIVariants carries the encoded variant number, and an explicit 1.3 request uses variant 0.
    CHECK(report.apiVariants.requested == 0);
    CHECK(report.instanceCreate.requested == rhi::makeApiVersion(1, 3));
    CHECK_FALSE(report.rendererRuntimeValidated);
    // The product target is 1.4, so an explicit 1.3 development query cannot satisfy it.
    CHECK_FALSE(report.productTargetSupported);

    const core::EndResult closed = session.close();
    CHECK(closed.result == core::ResultKind::Success);
    CHECK(closed.diagnosticsComplete);
}

TEST_CASE(
    "require_product rejects a complete query that misses the product target",
    "[runtime-require-product]") {
    const std::string runId = "runtime-require-product";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1;device=1.3");
    config.mode = runtime::QueryMode::RequireProduct;
    config.query.requestedApi = rhi::kApiVersion1_4;

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE_FALSE(started.has_value());
    const runtime::StartFailure& failure = started.error();
    // The query itself completed; only the 1.4 product verdict failed, so the result is
    // unsupported rather than an initialization failure.
    CHECK(failure.endResult.result == core::ResultKind::Unsupported);
    CHECK(failure.endResult.primaryResult == core::ResultKind::Unsupported);
    REQUIRE(failure.endResult.primaryError.has_value());
    CHECK(failure.endResult.primaryError->category == core::ErrorCategory::ApiVersionUnsupported);
    CHECK(failure.endResult.primaryError->stage == core::ErrorStage::Capability);
    CHECK_FALSE(failure.report.productTargetSupported);
    CHECK(failure.report.deviceApi.has_value());
    CHECK(failure.diagnosticsAvailable);
    CHECK(failure.endResult.diagnosticsComplete);

    const Json summary = readJson(config.diagnostics.outputRoot / runId / "summary.json");
    CHECK(summary["result"] == "unsupported");
    CHECK(summary["primary_error"]["category"] == "api_version_unsupported");
    REQUIRE(summary["capability"].is_object());
    CHECK(summary["capability"]["mode"] == "require_product");
    CHECK(summary["capability"]["product_target_supported"] == false);
}

TEST_CASE(
    "a requested API that contradicts the mode fails before loading Vulkan",
    "[runtime-mode-mismatch]") {
    struct Case {
        runtime::QueryMode mode;
        std::uint32_t requested;
        const char* runId;
    };
    const Case cases[] = {
        {runtime::QueryMode::Inspect, rhi::makeApiVersion(1, 2), "runtime-mode-mismatch-inspect"},
        {runtime::QueryMode::RequireProduct,
         rhi::makeApiVersion(1, 3),
         "runtime-mode-mismatch-require"},
        {runtime::QueryMode::Development,
         rhi::makeApiVersion(1, 4),
         "runtime-mode-mismatch-development"},
    };

    for (const Case& item : cases) {
        INFO("run " << item.runId);
        runtime::RuntimeConfig config = fixtureConfig(item.runId, "devices=1");
        config.mode = item.mode;
        config.query.requestedApi = item.requested;
        rhi::detail::resetProcessCounters();

        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        const runtime::StartFailure& failure = started.error();
        CHECK(failure.endResult.result == core::ResultKind::InvalidArguments);
        REQUIRE(failure.endResult.primaryError.has_value());
        CHECK(failure.endResult.primaryError->category == core::ErrorCategory::InvalidArguments);
        CHECK(failure.endResult.primaryError->stage == core::ErrorStage::Validation);
        // Rejected before the diagnostic session exists, so no run directory is created.
        CHECK_FALSE(failure.diagnosticsAvailable);
        CHECK_FALSE(failure.endResult.diagnosticsComplete);
        CHECK(failure.endResult.resourcesReleased);
        CHECK(failure.endResult.cleanupErrors.empty());
        // A rejected start must describe itself, not inherit the report's default success.
        CHECK(failure.report.result == core::ResultKind::InvalidArguments);
        CHECK_FALSE(
            std::filesystem::exists(config.diagnostics.outputRoot / item.runId / "summary.json"));

        const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
        CHECK(counters.loadCalls == 0);
        CHECK(counters.quarantineChecks == 0);
        CHECK(counters.instanceCreateCalls == 0);
    }
}

TEST_CASE(
    "a diagnostic output failure ends as output_failed without probing quarantine",
    "[runtime-diagnostic-create-failure]") {
    const std::string runId = "runtime-diagnostic-create-failure";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");
    // A regular file where the session expects its run directory: create() fails before the
    // diagnostic session exists, so the rhi layer must never run, not even the quarantine probe.
    const std::filesystem::path caseDirectory = freshRunDirectory(runId);
    std::filesystem::create_directories(caseDirectory);
    const std::filesystem::path blocker = caseDirectory / "blocker";
    {
        std::ofstream out(blocker);
        REQUIRE(out.good());
        out << "not a directory";
    }
    REQUIRE(std::filesystem::is_regular_file(blocker));
    config.diagnostics.outputRoot = blocker;
    rhi::detail::resetProcessCounters();
    rhi::detail::clearProcessQuarantine();

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE_FALSE(started.has_value());
    const runtime::StartFailure& failure = started.error();
    CHECK(failure.endResult.result == core::ResultKind::OutputFailed);
    CHECK_FALSE(failure.endResult.diagnosticsComplete);
    CHECK(failure.endResult.resourcesReleased);
    CHECK_FALSE(failure.diagnosticsAvailable);
    CHECK(failure.report.result == core::ResultKind::OutputFailed);

    const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
    CHECK(counters.quarantineChecks == 0);
    CHECK(counters.loadCalls == 0);
    CHECK(counters.volkInitializeCalls == 0);
    CHECK(counters.instanceCreateCalls == 0);
    CHECK_FALSE(rhi::detail::isProcessQuarantined());
}

TEST_CASE(
    "a summary that cannot be written ends the run as output_failed",
    "[runtime-summary-output-failure]") {
    SECTION("an unwritable summary keeps the business result and the primary error slot empty") {
        const std::string runId = "runtime-summary-unwritable";
        runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1;destroy=missing");
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE(started.has_value());
        runtime::RuntimeSession& session = **started;

        // The run directory was created by the session, so a directory in the summary slot makes
        // the write fail without disturbing anything the start already reported.
        const std::filesystem::path summaryPath =
            config.diagnostics.outputRoot / runId / "summary.json";
        std::error_code ec;
        std::filesystem::create_directory(summaryPath, ec);
        REQUIRE_FALSE(ec);

        const core::EndResult closed = session.close();
        CHECK(closed.result == core::ResultKind::OutputFailed);
        CHECK(closed.primaryResult == core::ResultKind::Success);
        CHECK_FALSE(closed.primaryError.has_value());
        CHECK_FALSE(closed.diagnosticsComplete);
        CHECK(hasDiagnosticError(
            closed, core::ErrorStage::Summary, core::ErrorCategory::OutputFailed));
        // The close-time cleanup failure is still reported as its own fact.
        REQUIRE(closed.cleanupErrors.size() == 1);
        CHECK(closed.cleanupErrors.front().category == core::ErrorCategory::CleanupFailed);
        CHECK(rhi::detail::isProcessQuarantined());
        rhi::detail::clearProcessQuarantine();
    }

    SECTION("an over-budget summary falls back and drops the capability payload") {
        const std::string runId = "runtime-summary-budget";
        runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");
        config.diagnostics.quota.summaryBytes = 400;
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE(started.has_value());
        runtime::RuntimeSession& session = **started;

        const core::EndResult closed = session.close();
        CHECK(closed.result == core::ResultKind::OutputFailed);
        CHECK(closed.primaryResult == core::ResultKind::Success);
        CHECK_FALSE(closed.diagnosticsComplete);

        const Json summary = readJson(config.diagnostics.outputRoot / runId / "summary.json");
        CHECK(summary["summary_truncated"] == true);
        CHECK(summary["capability"].is_null());
        CHECK(summary["result"] == "output_failed");
        CHECK(summary["primary_result"] == "success");
    }
}

TEST_CASE(
    "an unencodable capability fails the summary without touching the business result",
    "[runtime-capability-encode-failure]") {
    const std::string runId = "runtime-capability-encode-failure";
    // The fixture device name carries raw 0xC3 0x28, which is not valid UTF-8, so the capability
    // encoder hits a real serialization boundary instead of a stubbed fault.
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1;device-name-hex=C328");
    auto started = runtime::RuntimeSession::start(config);
    REQUIRE(started.has_value());
    runtime::RuntimeSession& session = **started;
    const rhi::CapabilityReport snapshot = session.report();

    const core::EndResult closed = session.close();
    CHECK(closed.result == core::ResultKind::OutputFailed);
    CHECK_FALSE(closed.primaryError.has_value());
    CHECK_FALSE(closed.diagnosticsComplete);
    CHECK(hasDiagnosticError(closed, core::ErrorStage::Summary, core::ErrorCategory::OutputFailed));

    const Json summary = readJson(config.diagnostics.outputRoot / runId / "summary.json");
    CHECK(summary["capability"].is_null());
    CHECK(summary["result"] == "output_failed");
    CHECK(summary["primary_result"] == "success");
    // The runtime snapshot itself is unaffected: only the encoded payload failed.
    CHECK(snapshot.deviceName == session.report().deviceName);
}

TEST_CASE(
    "the destructor releases the loader but never finishes the diagnostics",
    "[runtime-destructor]") {
    const std::string runId = "runtime-destructor";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1");
    const rhi::detail::ProcessCounters beforeStart = rhi::detail::processCounters();

    auto started = runtime::RuntimeSession::start(config);
    REQUIRE(started.has_value());
    const rhi::detail::ProcessCounters beforeDestroy = rhi::detail::processCounters();
    CHECK(beforeDestroy.unloadCalls == beforeStart.unloadCalls);

    started->reset();

    // The fallback path releases the loader resources in the documented order but leaves the
    // diagnostics unfinished: no summary.json is invented after the fact.
    const rhi::detail::ProcessCounters afterDestroy = rhi::detail::processCounters();
    CHECK(afterDestroy.destroyInstanceCalls == beforeDestroy.destroyInstanceCalls + 1);
    CHECK(afterDestroy.volkFinalizeCalls == beforeDestroy.volkFinalizeCalls + 1);
    CHECK(afterDestroy.unloadCalls == beforeDestroy.unloadCalls + 1);
    CHECK_FALSE(std::filesystem::exists(config.diagnostics.outputRoot / runId / "summary.json"));
}

TEST_CASE(
    "a quarantined child asserts the exact runtime rejection", "[.][runtime-quarantine-child]") {
    const std::string runId = "runtime-quarantine-child";
    runtime::RuntimeConfig config = fixtureConfig(runId, "devices=1;destroy=missing");

    auto first = runtime::RuntimeSession::start(config);
    REQUIRE(first.has_value());
    const core::EndResult firstClose = (*first)->close();
    CHECK(firstClose.result == core::ResultKind::InitializationFailed);
    CHECK(rhi::detail::isProcessQuarantined());

    rhi::detail::resetProcessCounters();
    runtime::RuntimeConfig second = config;
    second.diagnostics.outputRoot = freshRunDirectory("runtime-quarantine-child-second");
    second.diagnostics.runId = "runtime-quarantine-child-second";
    auto reopened = runtime::RuntimeSession::start(second);
    REQUIRE_FALSE(reopened.has_value());
    const runtime::StartFailure& failure = reopened.error();
    CHECK(failure.endResult.result == core::ResultKind::InitializationFailed);
    REQUIRE(failure.endResult.primaryError.has_value());
    CHECK(failure.endResult.primaryError->category == core::ErrorCategory::CleanupFailed);
    CHECK(failure.endResult.primaryError->stage == core::ErrorStage::Cleanup);
    REQUIRE(failure.endResult.primaryError->origin.has_value());
    CHECK(failure.endResult.primaryError->origin->domain == "internal");
    CHECK(failure.endResult.primaryError->origin->code == 1);
    CHECK(failure.endResult.resourcesReleased);
    CHECK(failure.endResult.residualResources.empty());
    CHECK(failure.endResult.cleanupErrors.empty());
    CHECK(failure.report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);
    CHECK_FALSE(failure.report.loaderApi.has_value());
    CHECK_FALSE(failure.report.deviceApi.has_value());
    CHECK_FALSE(failure.report.productTargetSupported);

    const rhi::detail::ProcessCounters counters = rhi::detail::processCounters();
    CHECK(counters.loadCalls == 0);
    CHECK(counters.volkInitializeCalls == 0);
    CHECK(counters.instanceCreateCalls == 0);
    CHECK(rhi::detail::isProcessQuarantined());

    // A second consecutive open is refused exactly like the first: the quarantine is sticky.
    runtime::RuntimeConfig third = config;
    third.diagnostics.outputRoot = freshRunDirectory("runtime-quarantine-child-third");
    third.diagnostics.runId = "runtime-quarantine-child-third";
    auto again = runtime::RuntimeSession::start(third);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().endResult.result == core::ResultKind::InitializationFailed);
    REQUIRE(again.error().endResult.primaryError.has_value());
    CHECK(again.error().endResult.primaryError->category == core::ErrorCategory::CleanupFailed);
    CHECK(again.error().report.instanceCreate.status == rhi::InstanceCreateStatus::NotAttempted);
    CHECK(rhi::detail::processCounters().instanceCreateCalls == 0);

    // A diagnostic output failure in an already quarantined process ends as output_failed and
    // must not even reach the quarantine check, nor lift it.
    const std::filesystem::path blockedRoot = freshRunDirectory("runtime-quarantine-child-blocked");
    {
        std::ofstream blocker(blockedRoot);
        REQUIRE(blocker.good());
    }
    REQUIRE(std::filesystem::is_regular_file(blockedRoot));
    const rhi::detail::ProcessCounters beforeBlocked = rhi::detail::processCounters();
    runtime::RuntimeConfig fourth = config;
    fourth.diagnostics.outputRoot = blockedRoot;
    fourth.diagnostics.runId = "runtime-quarantine-child";
    auto blocked = runtime::RuntimeSession::start(fourth);
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().endResult.result == core::ResultKind::OutputFailed);
    CHECK_FALSE(blocked.error().diagnosticsAvailable);
    CHECK(rhi::detail::processCounters().quarantineChecks == beforeBlocked.quarantineChecks);
    CHECK(rhi::detail::isProcessQuarantined());
}

TEST_CASE("Hidden window rebuilds, pauses, restores and closes", "[sample-resize]") {
    runtime::RuntimeConfig config;
    config.mode = runtime::QueryMode::Development;
    config.query.requestedApi = rhi::makeApiVersion(1, 3);
    config.query.createGraphicsDevice = true;
    config.query.enableScreenshot = true;
    bool graph = false;
    SECTION("triangle") {}
    SECTION("GBuffer graph") {
        graph = true;
    }
    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };
    config.query.triangleShaders = runtime::TriangleShaders{
        shader(graph ? "gbuffer.vert.spv" : "triangle.vert.spv"),
        shader(graph ? "gbuffer.frag.spv" : "triangle.frag.spv")};
    config.window.emplace();
    config.window->visible = false;
    config.window->title = "AR resize test " + std::to_string(GetCurrentProcessId());
    config.diagnostics.runId = "sample-resize";
    config.diagnostics.outputRoot = freshRunDirectory(config.diagnostics.runId);
    if (graph) {
        config.query.enableGBuffer = true;
        config.staticAssetRoot = config.diagnostics.outputRoot / "assets";
        std::filesystem::create_directories(*config.staticAssetRoot);
    }
    auto session = runtime::RuntimeSession::start(config);
    REQUIRE(session);
    if (!graph) {
        const auto unavailable = [](const auto& result) {
            REQUIRE_FALSE(result);
            CHECK(result.error().category == core::ErrorCategory::InvalidState);
            CHECK(result.error().stage == core::ErrorStage::Capability);
        };
        unavailable((*session)->setExposureEV(0));
        unavailable((*session)->setDebugView(render::DebugViewMode::Final));
        unavailable((*session)->setSkySettings({}));
        unavailable((*session)->setSceneOutputMode(render::SceneOutputMode::EditorViewport));
        unavailable((*session)->configureViewport({64, 64}));
        unavailable((*session)->uploadOverlayFont({}));
        unavailable((*session)->registerOverlayTexture({}));
        unavailable((*session)->unregisterOverlayTexture({}));
        unavailable((*session)->replaceEnvironment({}));
        CHECK((*session)->sceneOutputMode() == render::SceneOutputMode::Direct);
    }
    const std::wstring title(config.window->title.begin(), config.window->title.end());
    const HWND window = FindWindowW(nullptr, title.c_str());
    REQUIRE(window != nullptr);
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    REQUIRE(owner == GetCurrentProcessId());
    REQUIRE_FALSE(IsWindowVisible(window));

    const auto present = [&](render::FrameScreenshot* screenshot = nullptr) {
        auto result = (*session)->presentFrame(screenshot);
        REQUIRE(result);
        return *result;
    };
    REQUIRE(present() == runtime::FrameStatus::Presented);
    render::FrameScreenshot before;
    REQUIRE(present(&before) == runtime::FrameStatus::Presented);
    REQUIRE(before.width > 0);
    REQUIRE(before.height > 0);
    REQUIRE(
        SetWindowPos(window, nullptr, 0, 0, 840, 520, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    RECT client{};
    REQUIRE(GetClientRect(window, &client));
    render::FrameScreenshot after;
    REQUIRE(present(&after) == runtime::FrameStatus::Presented);
    CHECK(after.width == static_cast<std::uint32_t>(client.right));
    CHECK(after.height == static_cast<std::uint32_t>(client.bottom));
    CHECK(after.width != before.width);
    CHECK(after.height != before.height);
    REQUIRE(after.rgba.size() == static_cast<std::size_t>(after.width) * after.height * 4);
    const auto center =
        (static_cast<std::size_t>(after.height / 2) * after.width + after.width / 2) * 4;
    if (graph) {
        REQUIRE(after.gbuffer.size() == 3);
        for (const auto& probe : after.gbuffer) {
            CHECK(probe.depth == 0.F);
            CHECK(probe.pixel[0] < after.width);
            CHECK(probe.pixel[1] < after.height);
        }
        // Reuse the rebuilt slots with both capture modes.
        REQUIRE(present() == runtime::FrameStatus::Presented);
        REQUIRE(present(&after) == runtime::FrameStatus::Presented);
        REQUIRE(after.gbuffer.size() == 3);
        REQUIRE(after.rawProbes.has_value());
        CHECK(after.rawProbes->extentWidth == after.width);
        CHECK(after.rawProbes->extentHeight == after.height);

        // Verify post-acquire failure recovery: swapchain image & binary semaphore must be
        // cleanly recovered so subsequent frames across a full rotation succeed with zero
        // validation errors.
        runtime::detail::failNextPresentAfterAcquireForTesting();
        const auto injectedFail = (*session)->presentFrame(&after);
        REQUIRE_FALSE(injectedFail.has_value());
        for (int recover = 0; recover < 4; ++recover) {
            REQUIRE(present() == runtime::FrameStatus::Presented);
        }
        REQUIRE(present(&after) == runtime::FrameStatus::Presented);
        REQUIRE(after.gbuffer.size() == 3);
    } else {
        // Clear-only presentation fills the rebuilt swapchain uniformly with the clear color.
        CHECK(after.rgba[center + 3u] == 255u);
        CHECK(after.rgba[center] == after.rgba[0]);
    }

    // Change the iconic style directly so the test window remains hidden and never activates.
    const LONG_PTR normalStyle = GetWindowLongPtrW(window, GWL_STYLE);
    REQUIRE(SetWindowLongPtrW(window, GWL_STYLE, normalStyle | WS_MINIMIZE) != 0);
    REQUIRE(IsIconic(window));
    CHECK_FALSE(IsWindowVisible(window));
    CHECK(present() == runtime::FrameStatus::Paused);
    REQUIRE(SetWindowLongPtrW(window, GWL_STYLE, normalStyle) != 0);
    REQUIRE_FALSE(IsIconic(window));
    CHECK_FALSE(IsWindowVisible(window));
    REQUIRE(present() == runtime::FrameStatus::Presented);

    REQUIRE(PostMessageW(window, WM_CLOSE, 0, 0));
    REQUIRE(present() == runtime::FrameStatus::Closed);
    const auto closed = (*session)->close();
    REQUIRE(closed.result == core::ResultKind::Success);
    REQUIRE(closed.resourcesReleased);
    CHECK_FALSE(IsWindow(window));
    std::ifstream events(config.diagnostics.outputRoot / config.diagnostics.runId / "events.jsonl");
    REQUIRE(events);
    std::size_t starts = 0;
    bool graphClear = false;
    for (std::string line; std::getline(events, line);) {
        const auto id = Json::parse(line).at("event_id").get<std::string>();
        CHECK(id != "rhi.validation.error");
        starts += id == "rhi.query.start";
        graphClear |= id == "runtime.renderer.graph-clear";
    }
    CHECK(starts == 1);
    if (!graph) {
        CHECK(graphClear);
    }
}

TEST_CASE(
    "Camera view updates re-render without re-uploading static scene resources",
    "[sample-camera-view-update]") {
    bool indirect = false;
    std::string runSuffix;
    SECTION("indirect") {
        indirect = true;
        runSuffix = "indirect";
    }
    SECTION("direct") {
        indirect = false;
        runSuffix = "direct";
    }

    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::string runId = "sample-camera-view-update-" + runSuffix;
    const std::filesystem::path runRoot = freshRunDirectory(runId);
    const std::filesystem::path assetRoot = runRoot / "assets";
    const std::filesystem::path modelsDir = assetRoot / "models";
    std::filesystem::create_directories(modelsDir);

    // Deterministic [-1, 1] x [-1, 1] XY quad at z = 0 facing +Z with 2x1 red/blue PNG.
    const std::array<float, 12> positions{
        -1.F, -1.F, 0.F, 1.F, -1.F, 0.F, 1.F, 1.F, 0.F, -1.F, 1.F, 0.F};
    const std::array<float, 8> uvs{0.F, 0.F, 1.F, 0.F, 1.F, 1.F, 0.F, 1.F};
    const std::array<std::uint16_t, 6> indices{0, 1, 2, 0, 2, 3};
    const std::array<float, 12> normals{0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F};
    constexpr std::array<unsigned char, 71> png{
        137, 80,  78, 71,  13,  10,  26,  10, 0,   0,   0,   13,  73, 72,  68,  82, 0,   0,
        0,   2,   0,  0,   0,   1,   8,   6,  0,   0,   0,   244, 34, 127, 138, 0,  0,   0,
        14,  73,  68, 65,  84,  120, 156, 99, 248, 207, 192, 0,   66, 255, 1,   15, 249, 3,
        253, 133, 17, 153, 118, 0,   0,   0,  0,   73,  69,  78,  68, 174, 66,  96, 130};
    {
        std::ofstream bin(modelsDir / "quad.bin", std::ios::binary);
        bin.write(
            reinterpret_cast<const char*>(positions.data()),
            static_cast<std::streamsize>(sizeof(positions)));
        bin.write(
            reinterpret_cast<const char*>(uvs.data()), static_cast<std::streamsize>(sizeof(uvs)));
        bin.write(
            reinterpret_cast<const char*>(indices.data()),
            static_cast<std::streamsize>(sizeof(indices)));
        bin.write(
            reinterpret_cast<const char*>(normals.data()),
            static_cast<std::streamsize>(sizeof(normals)));
        REQUIRE(bin.good());
    }
    {
        std::ofstream image(modelsDir / "colors.png", std::ios::binary);
        image.write(
            reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(sizeof(png)));
        REQUIRE(image.good());
    }
    {
        std::ofstream gltf(modelsDir / "quad.gltf", std::ios::binary);
        gltf << R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)"
             << R"("nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":)"
             << R"({"POSITION":0,"TEXCOORD_0":1,"NORMAL":3},"indices":2,"material":0,"mode":4}]}],)"
             << R"("buffers":[{"uri":"quad.bin","byteLength":140}],)"
             << R"("bufferViews":[{"buffer":0,"byteLength":48},)"
             << R"({"buffer":0,"byteOffset":48,"byteLength":32},)"
             << R"({"buffer":0,"byteOffset":80,"byteLength":12},)"
             << R"({"buffer":0,"byteOffset":92,"byteLength":48}],)"
             << R"("accessors":[{"bufferView":0,"byteOffset":0,"componentType":5126,"count":4,)"
             << R"("type":"VEC3","min":[-1,-1,0],"max":[1,1,0]},)"
             << R"({"bufferView":1,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC2"},)"
             << R"({"bufferView":2,"byteOffset":0,"componentType":5123,"count":6,"type":"SCALAR"},)"
             << R"({"bufferView":3,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC3"}],)"
             << R"("materials":[{"pbrMetallicRoughness":{"baseColorFactor":[1,1,1,1],)"
             << R"("baseColorTexture":{"index":0},"metallicFactor":0.2,"roughnessFactor":0.6}}],)"
             << R"("textures":[{"source":0}],"images":[{"uri":"colors.png"}]})";
        REQUIRE(gltf.good());
    }
    const std::filesystem::path scenePath = runRoot / "scene.json";
    const ar::render::StaticCamera initialCamera{
        {0.F, 0.F, 3.F}, {0.F, 0.F, 0.F, 1.F}, std::numbers::pi_v<float> * 0.5F, 0.1F, 100.F};
    {
        std::ofstream scene(scenePath, std::ios::binary);
        scene << Json{
            {"version", 1},
            {"camera",
             {{"position", {0.0, 0.0, 3.0}},
              {"orientation", {0.0, 0.0, 0.0, 1.0}},
              {"fov_y", std::numbers::pi_v<double> * 0.5},
              {"near", 0.1},
              {"far", 100.0}}},
            {"objects",
             {{{"id", 1},
               {"asset", "models/quad.gltf"},
               {"position", {0.0, 0.0, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 1.0, 1.0}}}}}};
        REQUIRE(scene.good());
    }

    runtime::RuntimeConfig config;
    config.mode = runtime::QueryMode::Development;
    config.query.requestedApi = rhi::makeApiVersion(1, 3);
    config.query.createGraphicsDevice = true;
    config.query.enableScreenshot = true;
    config.query.enableSetBinding = true;
    config.query.enableGBuffer = true;
    config.staticAssetRoot = assetRoot;
    config.query.triangleShaders =
        runtime::TriangleShaders{shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    config.query.deferredLighting = runtime::DeferredLighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_direct.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        false};
    if (indirect) {
        config.query.staticIndirect = runtime::StaticIndirectShaders{
            {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
            shader("static_indirect.comp.spv"),
            UINT32_MAX};
    }
    config.window.emplace();
    config.window->width = 320;
    config.window->height = 180;
    config.window->visible = false;
    config.window->title =
        "AR camera view test " + runSuffix + " " + std::to_string(GetCurrentProcessId());
    config.diagnostics.runId = runId;
    config.diagnostics.outputRoot = runRoot;

    auto session = runtime::RuntimeSession::start(config);
    REQUIRE(session);
    CHECK((*session)->staticSceneUploadCount() == 0);
    REQUIRE((*session)->openStaticScene(scenePath));
    CHECK((*session)->staticSceneUploadCount() == 1);

    const auto presentCapture = [&](render::FrameScreenshot& out) {
        auto status = (*session)->presentFrame(&out);
        REQUIRE(status);
        REQUIRE(*status == runtime::FrameStatus::Presented);
        REQUIRE(out.gbuffer.size() == 3);
    };

    // Frame 1: initial camera at (0, 0, 3) looking down -Z.
    render::FrameScreenshot frame1;
    presentCapture(frame1);
    const float expectedDepth1 = 0.1F * (100.F - 3.F) / (3.F * (100.F - 0.1F));
    CHECK(frame1.gbuffer[0].depth == Catch::Approx(expectedDepth1).margin(1e-4F));
    CHECK(frame1.gbuffer[0].viewPosition[2] == Catch::Approx(-3.F).margin(0.01F));
    CHECK(frame1.gbuffer[0].normal[0] == Catch::Approx(0.F).margin(0.01F));
    CHECK(frame1.gbuffer[0].normal[1] == Catch::Approx(0.F).margin(0.01F));
    CHECK(frame1.gbuffer[0].normal[2] == Catch::Approx(1.F).margin(0.01F));
    CHECK(frame1.gbuffer[2].depth == 0.F);
    REQUIRE(frame1.gbuffer[0].hdrColor.has_value());
    CHECK((*frame1.gbuffer[0].hdrColor)[0] + (*frame1.gbuffer[0].hdrColor)[2] > 0.F);
    if (indirect) {
        REQUIRE(frame1.indirect.has_value());
        CHECK(frame1.indirect->visible == 1);
        CHECK(frame1.indirect->drawnIds == std::vector<std::uint64_t>{1});
    }

    // Invalid camera is rejected without mutating upload count or active view.
    ar::render::StaticCamera invalidCamera = initialCamera;
    invalidCamera.orientation = {0.F, 0.F, 0.F, 0.F};
    const auto rejectedQuat = (*session)->setCamera(invalidCamera);
    REQUIRE_FALSE(rejectedQuat);
    CHECK(rejectedQuat.error().category == core::ErrorCategory::InvalidArguments);
    invalidCamera = initialCamera;
    invalidCamera.nearPlane = 0.F;
    const auto rejectedNear = (*session)->setCamera(invalidCamera);
    REQUIRE_FALSE(rejectedNear);
    CHECK(rejectedNear.error().category == core::ErrorCategory::InvalidArguments);
    CHECK((*session)->staticSceneUploadCount() == 1);

    // Frame 2: turn 180 deg around +Y (looking away from the quad).
    ar::render::StaticCamera turnedAway = initialCamera;
    turnedAway.orientation = {0.F, 1.F, 0.F, 0.F};
    REQUIRE((*session)->setCamera(turnedAway));
    CHECK((*session)->staticSceneUploadCount() == 1);
    render::FrameScreenshot frame2;
    presentCapture(frame2);
    CHECK(frame2.gbuffer[0].depth == 0.F);
    if (indirect) {
        REQUIRE(frame2.indirect.has_value());
        CHECK(frame2.indirect->visible == 0);
        CHECK(frame2.indirect->drawnIds.empty());
    }

    // Frame 3 & 4: orbit +30 deg around +Y at radius 2.0 (exercises both double-buffered slots).
    const float halfAngle = std::numbers::pi_v<float> / 12.F;
    const ar::render::StaticCamera orbitedCloser{
        {1.F, 0.F, std::sqrt(3.F)},
        {0.F, std::sin(halfAngle), 0.F, std::cos(halfAngle)},
        initialCamera.verticalFovRadians,
        initialCamera.nearPlane,
        initialCamera.farPlane};
    REQUIRE((*session)->setCamera(orbitedCloser));
    CHECK((*session)->staticSceneUploadCount() == 1);
    render::FrameScreenshot frame3;
    render::FrameScreenshot frame4;
    presentCapture(frame3);
    presentCapture(frame4);
    CHECK(frame3.gbuffer[0].depth > frame1.gbuffer[0].depth);
    CHECK(frame3.gbuffer[0].viewPosition[2] > frame1.gbuffer[0].viewPosition[2]);
    CHECK(frame3.gbuffer[0].viewPosition[2] == Catch::Approx(-2.F).margin(0.05F));
    CHECK(frame3.gbuffer[0].normal[0] == Catch::Approx(-0.5F).margin(0.015F));
    CHECK(frame3.gbuffer[0].normal[1] == Catch::Approx(0.F).margin(0.015F));
    CHECK(frame3.gbuffer[0].normal[2] == Catch::Approx(std::sqrt(3.F) * 0.5F).margin(0.015F));
    CHECK(frame4.rgba == frame3.rgba);
    if (indirect) {
        REQUIRE(frame3.indirect.has_value());
        CHECK(frame3.indirect->visible == 1);
        CHECK(frame3.indirect->drawnIds == std::vector<std::uint64_t>{1});
        REQUIRE(frame4.indirect.has_value());
        CHECK(frame4.indirect->visible == 1);
        CHECK(frame4.indirect->drawnIds == std::vector<std::uint64_t>{1});
    }

    // Frame 5: restore initial camera and verify exact pixel & probe parity with Frame 1.
    REQUIRE((*session)->setCamera(initialCamera));
    CHECK((*session)->staticSceneUploadCount() == 1);
    render::FrameScreenshot frame5;
    presentCapture(frame5);
    CHECK(frame5.rgba == frame1.rgba);
    CHECK(frame5.gbuffer[0].depth == Catch::Approx(frame1.gbuffer[0].depth).margin(1e-5F));
    CHECK(
        frame5.gbuffer[0].viewPosition[2] ==
        Catch::Approx(frame1.gbuffer[0].viewPosition[2]).margin(1e-3F));
    if (indirect) {
        REQUIRE(frame5.indirect.has_value());
        CHECK(frame5.indirect->visible == 1);
        CHECK(frame5.indirect->drawnIds == std::vector<std::uint64_t>{1});
    }

    const auto closed = (*session)->close();
    REQUIRE(closed.result == core::ResultKind::Success);
    REQUIRE(closed.resourcesReleased);
    CHECK((*session)->staticSceneUploadCount() == 1);

    std::ifstream events(runRoot / runId / "events.jsonl");
    REQUIRE(events);
    bool sawValidationEnabled = false;
    for (std::string line; std::getline(events, line);) {
        const auto id = Json::parse(line).at("event_id").get<std::string>();
        CHECK(id != "rhi.validation.error");
        sawValidationEnabled |= (id == "rhi.validation.enabled");
    }
#ifdef _DEBUG
    CHECK(sawValidationEnabled);
#else
    (void)sawValidationEnabled;
#endif
}

TEST_CASE(
    "Descriptor Heap scene layout and RequireProduct window failure mapping",
    "[rhi-descriptor-heap-scene-layout]") {
    using namespace rhi::detail;

    // Scene Heap slot partitions match design.md:
    // 256 scene + 12 per-frame attachments + 4 IBL/skybox + 2 shadow depth + 65 overlay (1 font + 2
    // per-frame viewport + 62 user textures) = 339 images, 8 indirect + 2 LightingFrame UBO = 10
    // buffers, 4 samplers.
    STATIC_REQUIRE(kHeapSceneImageLimit == 256u);
    STATIC_REQUIRE(kHeapExternalImageBase == 256u);
    STATIC_REQUIRE(kHeapAttachmentSlotsPerFrame == 6u);
    STATIC_REQUIRE(kHeapFrameSlotCount == 2u);
    STATIC_REQUIRE(kHeapEnvironmentImageBase == 268u);
    STATIC_REQUIRE(kHeapEnvironmentImageCount == 4u);
    STATIC_REQUIRE(kHeapShadowImageBase == 272u);
    STATIC_REQUIRE(kHeapShadowImageCount == 2u);
    STATIC_REQUIRE(kHeapOverlayImageBase == 274u);
    STATIC_REQUIRE(kHeapOverlayFontImage == 274u);
    STATIC_REQUIRE(kHeapOverlayViewportImageBase == 275u);
    STATIC_REQUIRE(kHeapOverlayViewportImageCount == 2u);
    STATIC_REQUIRE(kHeapOverlayUserImageBase == 277u);
    STATIC_REQUIRE(kHeapOverlayUserImageCount == 62u);
    STATIC_REQUIRE(kHeapOverlayImageCount == 65u);
    STATIC_REQUIRE(kHeapTotalSceneImages == 339u);
    STATIC_REQUIRE(kHeapIndirectBufferCount == 8u);
    STATIC_REQUIRE(kHeapLightingBufferBase == 8u);
    STATIC_REQUIRE(kHeapLightingBufferCount == 2u);
    STATIC_REQUIRE(kHeapSceneBufferCount == 10u);
    STATIC_REQUIRE(kHeapSceneSamplerCount == 4u);

    // Shadow indirect batching respects small maxDrawIndirectCount limits without truncation.
    CHECK(planShadowIndirectBatches(0u, 2u).empty());
    CHECK(planShadowIndirectBatches(5u, 0u).empty());
    CHECK(
        planShadowIndirectBatches(5u, 2u) ==
        std::vector<ShadowIndirectBatch>{{0u, 2u}, {2u, 2u}, {4u, 1u}});
    CHECK(
        planShadowIndirectBatches(4u, 2u) == std::vector<ShadowIndirectBatch>{{0u, 2u}, {2u, 2u}});
    CHECK(planShadowIndirectBatches(3u, 10u) == std::vector<ShadowIndirectBatch>{{0u, 3u}});
    CHECK(planShadowIndirectBatches(1u, 1u) == std::vector<ShadowIndirectBatch>{{0u, 1u}});

    rhi::DescriptorHeapLimits limits{};
    limits.samplerHeapAlignment = 128;
    limits.resourceHeapAlignment = 256;
    limits.maxSamplerHeapSize = 65536;
    limits.maxResourceHeapSize = 1048576;
    limits.minSamplerHeapReservedRange = 256;
    limits.minResourceHeapReservedRange = 512;
    limits.samplerDescriptorSize = 20;
    limits.samplerDescriptorAlignment = 32;
    limits.imageDescriptorSize = 48;
    limits.imageDescriptorAlignment = 32;
    limits.bufferDescriptorSize = 24;
    limits.bufferDescriptorAlignment = 16;
    limits.maxPushDataSize = 128;

    const DescriptorHeapCapacity sceneCapacity{
        kHeapTotalSceneImages, kHeapSceneBufferCount, kHeapSceneSamplerCount};
    const auto plan = planDescriptorHeaps(limits, sceneCapacity);
    REQUIRE(plan.has_value());
    CHECK(plan->imageStride == 64u);
    CHECK(plan->imageRegionSize == 339u * 64u);
    CHECK(plan->bufferStride == 32u);
    CHECK(plan->bufferBaseOffset >= plan->imageRegionSize);
    CHECK((plan->bufferBaseOffset % limits.bufferDescriptorAlignment) == 0u);
    CHECK(plan->bufferRegionSize == 10u * 32u);
    CHECK(
        (kHeapShadowImageBase + kHeapShadowImageCount) * plan->imageStride <=
        plan->bufferBaseOffset);
    CHECK(plan->resourceReservedOffset >= plan->bufferBaseOffset + plan->bufferRegionSize);
    CHECK((plan->resourceReservedOffset % limits.resourceHeapAlignment) == 0u);
    CHECK(
        plan->resourceHeapSize ==
        plan->resourceReservedOffset + limits.minResourceHeapReservedRange);
    CHECK(plan->resourceHeapSize <= limits.maxResourceHeapSize);
    CHECK(plan->samplerStride == 32u);
    CHECK(plan->samplerRegionSize == 4u * 32u);
    CHECK(plan->samplerReservedOffset >= plan->samplerRegionSize);
    CHECK((plan->samplerReservedOffset % limits.samplerHeapAlignment) == 0u);
    CHECK(
        plan->samplerHeapSize == plan->samplerReservedOffset + limits.minSamplerHeapReservedRange);
    CHECK(plan->samplerHeapSize <= limits.maxSamplerHeapSize);

    // Reject tight heap budgets, overflow, and invalid limits/capacities.
    {
        auto tight = limits;
        tight.maxResourceHeapSize = plan->resourceHeapSize - 1u;
        const auto rejected = planDescriptorHeaps(tight, sceneCapacity);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::ResourceHeapExceeded);
    }
    {
        auto tight = limits;
        tight.maxSamplerHeapSize = plan->samplerHeapSize - 1u;
        const auto rejected = planDescriptorHeaps(tight, sceneCapacity);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::SamplerHeapExceeded);
    }
    {
        auto overflow = limits;
        overflow.bufferDescriptorSize = (std::numeric_limits<std::uint64_t>::max)() / 4u;
        overflow.bufferDescriptorAlignment = 1;
        overflow.maxResourceHeapSize = (std::numeric_limits<std::uint64_t>::max)();
        const auto rejected = planDescriptorHeaps(overflow, sceneCapacity);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::Overflow);
    }
    {
        auto badLimits = limits;
        badLimits.maxPushDataSize = 0;
        const auto rejected = planDescriptorHeaps(badLimits, sceneCapacity);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidLimits);
    }
    {
        const auto rejected = planDescriptorHeaps(limits, {0u, kHeapSceneBufferCount, 4u});
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error() == DescriptorHeapLayoutError::InvalidCapacity);
    }

    // RHI request validation for Heap scene presentation (T44 scope).
    const std::vector<std::uint32_t> dummySpirv{0x07230203u, 0u, 0u, 0u, 0u};
    {
        const std::string runId = "rhi-descriptor-heap-scene-validation";
        const auto runRoot = freshRunDirectory(runId);
        const core::BuildInfo& build = core::buildInfo();
        core::RunSummaryIdentity identity{
            build.buildId, build.inputHash, build.configuration, build.source};
        auto diagnostics = core::DiagnosticSession::create({runRoot, runId}, identity);
        REQUIRE(diagnostics.has_value());

        const auto makeBase = [&]() {
            runtime::QueryConfig query;
            query.loader = rhi::ExplicitLoaderPath{fixtureModule()};
            query.requestedApi = rhi::kApiVersion1_4;
            query.createGraphicsDevice = true;
            query.enableDescriptorHeap = true;
            query.enableStaticScene = true;
            query.enableGBuffer = true;
            query.presentation = runtime::Win32Presentation{
                reinterpret_cast<void*>(static_cast<std::uintptr_t>(1)),
                {"VK_KHR_surface", "VK_KHR_win32_surface"},
                320u,
                180u};
            query.triangleShaders = runtime::TriangleShaders{dummySpirv, dummySpirv};
            query.presentationSpec = ar::render::buildDeferredPresentationSpec(0.F);
            return query;
        };

        const runtime::RuntimeConfig dummyRuntime{};
        auto bothModes = makeBase();
        bothModes.enableSetBinding = true;
        auto opened =
            runtime::detail::RuntimeRenderer::open(dummyRuntime, bothModes, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        auto oldApi = makeBase();
        oldApi.requestedApi = rhi::makeApiVersion(1, 3);
        opened = runtime::detail::RuntimeRenderer::open(dummyRuntime, oldApi, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        auto noGBuffer = makeBase();
        noGBuffer.enableGBuffer = false;
        noGBuffer.presentationSpec.reset();
        opened = runtime::detail::RuntimeRenderer::open(dummyRuntime, noGBuffer, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        auto noStaticScene = makeBase();
        noStaticScene.enableStaticScene = false;
        noStaticScene.enableGBuffer = false;
        noStaticScene.presentationSpec.reset();
        opened = runtime::detail::RuntimeRenderer::open(dummyRuntime, noStaticScene, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        // T45: Heap accepts deferredLighting + staticIndirect when GBuffer and shaders are valid;
        // invalid shader / oversized display push / missing GBuffer are still rejected.
        auto badIndirectShader = makeBase();
        badIndirectShader.staticIndirect =
            runtime::StaticIndirectShaders{{dummySpirv, {0x12345678u}}, dummySpirv, UINT32_MAX};
        opened =
            runtime::detail::RuntimeRenderer::open(dummyRuntime, badIndirectShader, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        auto badDeferredNoGBuffer = makeBase();
        badDeferredNoGBuffer.enableGBuffer = false;
        badDeferredNoGBuffer.deferredLighting =
            runtime::DeferredLighting{dummySpirv, dummySpirv, dummySpirv, 0.F, false};
        opened = runtime::detail::RuntimeRenderer::open(
            dummyRuntime, badDeferredNoGBuffer, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        auto oversizedHeapDisplayPush = makeBase();
        oversizedHeapDisplayPush.deferredLighting =
            runtime::DeferredLighting{dummySpirv, dummySpirv, dummySpirv, 0.F, false};
        oversizedHeapDisplayPush.presentationSpec->buildDisplayPush =
            [](const render::DisplayPushParams&) noexcept {
                render::DisplayPushData data{};
                data.size = 24u;
                return data;
            };
        opened = runtime::detail::RuntimeRenderer::open(
            dummyRuntime, oversizedHeapDisplayPush, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        // T52: Shadow map config request validation (resolution bounds, SPIR-V, biases).
        auto badShadowRes = makeBase();
        badShadowRes.deferredLighting = runtime::DeferredLighting{
            dummySpirv,
            dummySpirv,
            dummySpirv,
            0.F,
            false,
            runtime::ShadowMapConfig{dummySpirv, {}, 32u}};
        opened = runtime::detail::RuntimeRenderer::open(dummyRuntime, badShadowRes, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        auto badShadowIndirectMissing = makeBase();
        badShadowIndirectMissing.staticIndirect =
            runtime::StaticIndirectShaders{{dummySpirv, dummySpirv}, dummySpirv, UINT32_MAX};
        badShadowIndirectMissing.deferredLighting = runtime::DeferredLighting{
            dummySpirv,
            dummySpirv,
            dummySpirv,
            0.F,
            false,
            runtime::ShadowMapConfig{dummySpirv, {}, 1024u}};
        opened = runtime::detail::RuntimeRenderer::open(
            dummyRuntime, badShadowIndirectMissing, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        auto badShadowBias = makeBase();
        badShadowBias.deferredLighting = runtime::DeferredLighting{
            dummySpirv,
            dummySpirv,
            dummySpirv,
            0.F,
            false,
            runtime::ShadowMapConfig{dummySpirv, {}, 1024u, -0.01F}};
        opened = runtime::detail::RuntimeRenderer::open(dummyRuntime, badShadowBias, **diagnostics);
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().error.category == core::ErrorCategory::InvalidArguments);

        core::RunSummaryInput summary;
        summary.runId = runId;
        summary.identity = identity;
        summary.primaryResult = core::ResultKind::Success;
        summary.resourcesReleased = true;
        CHECK((*diagnostics)->finish(summary).diagnosticsComplete);
    }

    // Runtime mode validation: Inspect + window and RequireProduct + window without device fail
    // before touching the Vulkan loader.
    {
        runtime::RuntimeConfig noDevice =
            fixtureConfig("rhi-heap-window-no-device", "devices=1;device=1.4");
        noDevice.mode = runtime::QueryMode::RequireProduct;
        noDevice.query.requestedApi = rhi::kApiVersion1_4;
        noDevice.query.createGraphicsDevice = false;
        noDevice.window.emplace();
        noDevice.window->visible = false;
        rhi::detail::resetProcessCounters();
        auto started = runtime::RuntimeSession::start(noDevice);
        REQUIRE_FALSE(started.has_value());
        CHECK(started.error().endResult.result == core::ResultKind::InvalidArguments);
        CHECK(rhi::detail::processCounters().loadCalls == 0);

        runtime::RuntimeConfig inspectWindow =
            fixtureConfig("rhi-heap-window-inspect", "devices=1;device=1.4");
        inspectWindow.mode = runtime::QueryMode::Inspect;
        inspectWindow.query.requestedApi = rhi::kApiVersion1_4;
        inspectWindow.query.createGraphicsDevice = true;
        inspectWindow.window.emplace();
        inspectWindow.window->visible = false;
        rhi::detail::resetProcessCounters();
        started = runtime::RuntimeSession::start(inspectWindow);
        REQUIRE_FALSE(started.has_value());
        CHECK(started.error().endResult.result == core::ResultKind::InvalidArguments);
        CHECK(rhi::detail::processCounters().loadCalls == 0);
    }

    const auto makeHeapWindowConfig = [&](const std::string& runId, const char* fixtureSpec) {
        runtime::RuntimeConfig config = fixtureConfig(runId, fixtureSpec);
        config.mode = runtime::QueryMode::RequireProduct;
        config.query.requestedApi = rhi::kApiVersion1_4;
        config.query.createGraphicsDevice = true;
        config.query.enableDescriptorHeap = true;
        config.query.enableStaticScene = true;
        config.query.enableGBuffer = true;
        config.query.triangleShaders = runtime::TriangleShaders{dummySpirv, dummySpirv};
        config.window.emplace();
        config.window->width = 320;
        config.window->height = 180;
        config.window->visible = false;
        config.window->title = "AR heap failure " + runId;
        return config;
    };

    const auto verifyWindowCanReopen = [](const char* title) {
        ar::platform::WindowConfig checkWindow;
        checkWindow.width = 160;
        checkWindow.height = 90;
        checkWindow.visible = false;
        checkWindow.title = title;
        auto reopened = ar::platform::Window::open(checkWindow);
        INFO((reopened ? "" : reopened.error().message));
        REQUIRE(reopened.has_value());
        reopened->reset();
    };

    // Failure mapping 1: RequireProduct window on Vulkan 1.3 device -> ApiVersionUnsupported
    // (also confirms deferredLighting + staticIndirect passes T45 Heap request validation).
    {
        auto config = makeHeapWindowConfig(
            "rhi-heap-window-api13", "loader=1.4;device=1.3;devices=1;surface=ok");
        config.query.deferredLighting = runtime::DeferredLighting{
            dummySpirv,
            dummySpirv,
            dummySpirv,
            0.F,
            true,
            runtime::ShadowMapConfig{dummySpirv, dummySpirv, 1024u}};
        config.query.staticIndirect =
            runtime::StaticIndirectShaders{{dummySpirv, dummySpirv}, dummySpirv, UINT32_MAX};
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        const auto& failure = started.error();
        CHECK(failure.endResult.result == core::ResultKind::Unsupported);
        REQUIRE(failure.endResult.primaryError.has_value());
        CHECK(
            failure.endResult.primaryError->category == core::ErrorCategory::ApiVersionUnsupported);
        CHECK(failure.endResult.resourcesReleased);
        CHECK(failure.endResult.residualResources.empty());
        CHECK(failure.endResult.cleanupErrors.empty());
        verifyWindowCanReopen("AR window release after api13");
    }

    // Failure mapping 2: Vulkan 1.4 device missing VK_EXT_descriptor_heap -> preserve QueryFailed.
    {
        const auto config = makeHeapWindowConfig(
            "rhi-heap-window-no-heap", "loader=1.4;device=1.4;devices=1;surface=ok;heap=absent");
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        const auto& failure = started.error();
        CHECK(failure.endResult.result == core::ResultKind::InitializationFailed);
        REQUIRE(failure.endResult.primaryError.has_value());
        CHECK(failure.endResult.primaryError->category == core::ErrorCategory::QueryFailed);
        CHECK(
            failure.endResult.primaryError->message.find("VK_EXT_descriptor_heap") !=
            std::string::npos);
        CHECK(failure.endResult.resourcesReleased);
        CHECK(failure.endResult.residualResources.empty());
        CHECK(failure.endResult.cleanupErrors.empty());
        verifyWindowCanReopen("AR window release after missing heap");
    }

    // Failure mapping 3: Vulkan 1.4 device with invalid Heap limits or missing entry point.
    {
        const auto config = makeHeapWindowConfig(
            "rhi-heap-window-zero-limits",
            "loader=1.4;device=1.4;devices=1;surface=ok;heap=present;heap-limits=zero");
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        const auto& failure = started.error();
        CHECK(failure.endResult.result == core::ResultKind::InitializationFailed);
        REQUIRE(failure.endResult.primaryError.has_value());
        CHECK(failure.endResult.primaryError->category == core::ErrorCategory::QueryFailed);
        CHECK(failure.endResult.resourcesReleased);
        CHECK(failure.endResult.residualResources.empty());
        verifyWindowCanReopen("AR window release after zero limits");
    }
    {
        const auto config = makeHeapWindowConfig(
            "rhi-heap-window-missing-entry",
            "loader=1.4;device=1.4;devices=1;surface=ok;heap=present;heap-entry=missing-push-data");
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        const auto& failure = started.error();
        CHECK(failure.endResult.result == core::ResultKind::InitializationFailed);
        REQUIRE(failure.endResult.primaryError.has_value());
        CHECK(failure.endResult.primaryError->category == core::ErrorCategory::LoaderSymbolMissing);
        CHECK(failure.endResult.resourcesReleased);
        CHECK(failure.endResult.residualResources.empty());
        verifyWindowCanReopen("AR window release after missing entry");
    }

    // Failure mapping 4: Post-open RequireProduct rejection when API is 1.4 but required
    // capability extension is absent -> QueryFailed (not ApiVersionUnsupported).
    {
        runtime::RuntimeConfig config = fixtureConfig(
            "rhi-heap-require-product-capability", "loader=1.4;device=1.4;devices=1;heap=absent");
        config.mode = runtime::QueryMode::RequireProduct;
        config.query.requestedApi = rhi::kApiVersion1_4;
        config.query.requiredDeviceExtensions = {"VK_EXT_descriptor_heap"};
        auto started = runtime::RuntimeSession::start(config);
        REQUIRE_FALSE(started.has_value());
        const auto& failure = started.error();
        CHECK(failure.endResult.result == core::ResultKind::InitializationFailed);
        REQUIRE(failure.endResult.primaryError.has_value());
        CHECK(failure.endResult.primaryError->category == core::ErrorCategory::QueryFailed);
        CHECK(failure.report.judgments.apiVersionSupported);
        CHECK_FALSE(failure.report.judgments.requiredCapabilitiesSupported);
        CHECK(failure.endResult.resourcesReleased);
        CHECK(failure.endResult.residualResources.empty());
    }
}

TEST_CASE(
    "Direct bindless GBuffer Descriptor Heap path matches Descriptor Set baseline",
    "[sample-static-scene-heap-gbuffer]") {
    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::string baseRunId = "sample-static-scene-heap-gbuffer";
    const std::filesystem::path runRoot = freshRunDirectory(baseRunId);
    const std::filesystem::path assetRoot = runRoot / "assets";
    const std::filesystem::path modelsDir = assetRoot / "models";
    std::filesystem::create_directories(modelsDir);

    // Probe real GPU Vulkan 1.4 + VK_EXT_descriptor_heap capability before running the comparison.
    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    // Two distinct textured meshes placed over Probe 0 (0.5, 0.38) and Probe 1 (0.5, 0.76) while
    // leaving Probe 2 (0.05, 0.05) on clear background, exercising multi-slot bindless indexing.
    const std::array<float, 12> positions{
        -1.F, -1.F, 0.F, 1.F, -1.F, 0.F, 1.F, 1.F, 0.F, -1.F, 1.F, 0.F};
    const std::array<float, 8> uvs{0.F, 0.F, 1.F, 0.F, 1.F, 1.F, 0.F, 1.F};
    const std::array<std::uint16_t, 6> indices{0, 1, 2, 0, 2, 3};
    const std::array<float, 12> normals{0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F};
    constexpr std::array<unsigned char, 71> redBluePng{
        137, 80,  78, 71,  13,  10,  26,  10, 0,   0,   0,   13,  73, 72,  68,  82, 0,   0,
        0,   2,   0,  0,   0,   1,   8,   6,  0,   0,   0,   244, 34, 127, 138, 0,  0,   0,
        14,  73,  68, 65,  84,  120, 156, 99, 248, 207, 192, 0,   66, 255, 1,   15, 249, 3,
        253, 133, 17, 153, 118, 0,   0,   0,  0,   73,  69,  78,  68, 174, 66,  96, 130};
    constexpr std::array<unsigned char, 70> greenPng{
        137, 80,  78, 71,  13, 10,  26,  10, 0,  0,   0,   13,  73,  72,  68,  82, 0, 0,
        0,   1,   0,  0,   0,  1,   8,   6,  0,  0,   0,   31,  21,  196, 137, 0,  0, 0,
        13,  73,  68, 65,  84, 120, 156, 99, 96, 248, 207, 240, 31,  0,   4,   1,  1, 255,
        113, 235, 71, 229, 0,  0,   0,   0,  73, 69,  78,  68,  174, 66,  96,  130};

    {
        std::ofstream bin(modelsDir / "quad.bin", std::ios::binary);
        bin.write(
            reinterpret_cast<const char*>(positions.data()),
            static_cast<std::streamsize>(sizeof(positions)));
        bin.write(
            reinterpret_cast<const char*>(uvs.data()), static_cast<std::streamsize>(sizeof(uvs)));
        bin.write(
            reinterpret_cast<const char*>(indices.data()),
            static_cast<std::streamsize>(sizeof(indices)));
        bin.write(
            reinterpret_cast<const char*>(normals.data()),
            static_cast<std::streamsize>(sizeof(normals)));
        REQUIRE(bin.good());
    }
    {
        std::ofstream img(modelsDir / "red_blue.png", std::ios::binary);
        img.write(
            reinterpret_cast<const char*>(redBluePng.data()),
            static_cast<std::streamsize>(sizeof(redBluePng)));
        REQUIRE(img.good());
    }
    {
        std::ofstream img(modelsDir / "green.png", std::ios::binary);
        img.write(
            reinterpret_cast<const char*>(greenPng.data()),
            static_cast<std::streamsize>(sizeof(greenPng)));
        REQUIRE(img.good());
    }
    const auto writeGltf = [&](const char* fileName,
                               const char* imageName,
                               const char* metallic,
                               const char* roughness) {
        std::ofstream gltf(modelsDir / fileName, std::ios::binary);
        gltf << R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)"
             << R"("nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":)"
             << R"({"POSITION":0,"TEXCOORD_0":1,"NORMAL":3},"indices":2,"material":0,"mode":4}]}],)"
             << R"("buffers":[{"uri":"quad.bin","byteLength":140}],)"
             << R"("bufferViews":[{"buffer":0,"byteLength":48},)"
             << R"({"buffer":0,"byteOffset":48,"byteLength":32},)"
             << R"({"buffer":0,"byteOffset":80,"byteLength":12},)"
             << R"({"buffer":0,"byteOffset":92,"byteLength":48}],)"
             << R"("accessors":[{"bufferView":0,"byteOffset":0,"componentType":5126,"count":4,)"
             << R"("type":"VEC3","min":[-1,-1,0],"max":[1,1,0]},)"
             << R"({"bufferView":1,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC2"},)"
             << R"({"bufferView":2,"byteOffset":0,"componentType":5123,"count":6,"type":"SCALAR"},)"
             << R"({"bufferView":3,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC3"}],)"
             << R"("materials":[{"pbrMetallicRoughness":{"baseColorFactor":[1,1,1,1],)"
             << R"("baseColorTexture":{"index":0},"metallicFactor":)" << metallic
             << R"(,"roughnessFactor":)" << roughness << R"(}}],)"
             << R"("textures":[{"source":0}],"images":[{"uri":")" << imageName << R"("}]})";
        REQUIRE(gltf.good());
    };
    writeGltf("upper.gltf", "red_blue.png", "0.25", "0.75");
    writeGltf("lower.gltf", "green.png", "0.85", "0.35");

    const std::filesystem::path scenePath = runRoot / "scene.json";
    const ar::render::StaticCamera initialCamera{
        {0.F, 0.F, 3.F}, {0.F, 0.F, 0.F, 1.F}, std::numbers::pi_v<float> * 0.5F, 0.1F, 100.F};
    const float halfAngle = std::numbers::pi_v<float> / 18.F;
    const ar::render::StaticCamera orbitedCamera{
        {0.6F, 0.F, 2.6F},
        {0.F, std::sin(halfAngle), 0.F, std::cos(halfAngle)},
        initialCamera.verticalFovRadians,
        initialCamera.nearPlane,
        initialCamera.farPlane};
    {
        std::ofstream scene(scenePath, std::ios::binary);
        scene << Json{
            {"version", 1},
            {"camera",
             {{"position", {0.0, 0.0, 3.0}},
              {"orientation", {0.0, 0.0, 0.0, 1.0}},
              {"fov_y", std::numbers::pi_v<double> * 0.5},
              {"near", 0.1},
              {"far", 100.0}}},
            {"objects",
             {{{"id", 1},
               {"asset", "models/upper.gltf"},
               {"position", {0.0, 0.72, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 0.5, 1.0}}},
              {{"id", 2},
               {"asset", "models/lower.gltf"},
               {"position", {0.0, -2.08, -1.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.2, 0.7, 1.0}}}}}};
        REQUIRE(scene.good());
    }

    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};

    struct RunResult {
        render::FrameScreenshot initial;
        render::FrameScreenshot orbited1;
        render::FrameScreenshot orbited2;
        render::FrameScreenshot restored;
    };

    const auto makeConfig = [&](bool heapMode, const std::string& runId) {
        runtime::RuntimeConfig config;
        config.mode =
            heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableScreenshot = true;
        config.query.enableSetBinding = !heapMode;
        config.query.enableDescriptorHeap = heapMode;
        config.query.enableGBuffer = true;
        config.staticAssetRoot = assetRoot;
        config.query.triangleShaders = directShaders;
        config.window.emplace();
        config.window->width = 320;
        config.window->height = 180;
        config.window->visible = false;
        config.window->title =
            "AR heap gbuffer " + runId + " " + std::to_string(GetCurrentProcessId());
        config.diagnostics.runId = runId;
        config.diagnostics.outputRoot = runRoot;
        return config;
    };

    const auto runPath = [&](bool heapMode, const std::string& runId) -> RunResult {
        const auto config = makeConfig(heapMode, runId);
        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        CHECK((*session)->staticSceneUploadCount() == 0);
        REQUIRE((*session)->openStaticScene(scenePath));
        CHECK((*session)->staticSceneUploadCount() == 1);

        const auto capture = [&](render::FrameScreenshot& out) {
            auto status = (*session)->presentFrame(&out);
            INFO((status ? "" : status.error().message));
            REQUIRE(status.has_value());
            REQUIRE(*status == runtime::FrameStatus::Presented);
            REQUIRE(out.gbuffer.size() == 3);
        };

        RunResult result;
        capture(result.initial);
        REQUIRE((*session)->setCamera(orbitedCamera));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(result.orbited1);
        capture(result.orbited2);
        REQUIRE((*session)->setCamera(initialCamera));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(result.restored);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
        CHECK((*session)->staticSceneUploadCount() == 1);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        bool sawValidationEnabled = false;
        bool sawHeapReady = false;
        bool sawSetReady = false;
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
            sawValidationEnabled |= (id == "rhi.validation.enabled");
            sawHeapReady |= (id == "rhi.binding.heap.ready");
            sawSetReady |= (id == "rhi.binding.set.ready");
        }
#ifdef _DEBUG
        CHECK(sawValidationEnabled);
#else
        (void)sawValidationEnabled;
#endif
        CHECK(sawHeapReady == heapMode);
        CHECK(sawSetReady == !heapMode);
        return result;
    };

    if (!supportsHeap) {
        auto rejected = runtime::RuntimeSession::start(makeConfig(true, "heap-unsupported"));
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().endResult.resourcesReleased);
        CHECK(rejected.error().endResult.residualResources.empty());
        return;
    }

    const RunResult setResult = runPath(false, "set-gbuffer");
    const RunResult heapResult = runPath(true, "heap-gbuffer");

    // Sanity-check concrete physical GBuffer probe values on both materials and background.
    const float expectedDepthUpper = 0.1F * (100.F - 3.F) / (3.F * (100.F - 0.1F));
    const float expectedDepthLower = 0.1F * (100.F - 4.F) / (4.F * (100.F - 0.1F));
    CHECK(setResult.initial.gbuffer[0].depth == Catch::Approx(expectedDepthUpper).margin(1e-4F));
    CHECK(setResult.initial.gbuffer[1].depth == Catch::Approx(expectedDepthLower).margin(1e-4F));
    CHECK(setResult.initial.gbuffer[0].depth > setResult.initial.gbuffer[1].depth);
    CHECK(setResult.initial.gbuffer[2].depth == 0.F);
    CHECK(setResult.initial.gbuffer[0].material[0] == Catch::Approx(0.25F).margin(0.02F));
    CHECK(setResult.initial.gbuffer[0].material[1] == Catch::Approx(0.75F).margin(0.02F));
    CHECK(setResult.initial.gbuffer[1].material[0] == Catch::Approx(0.85F).margin(0.02F));
    CHECK(setResult.initial.gbuffer[1].material[1] == Catch::Approx(0.35F).margin(0.02F));
    CHECK(setResult.initial.gbuffer[1].baseColor[1] > 0.9F);
    CHECK(setResult.initial.gbuffer[1].baseColor[0] < 0.05F);
    CHECK(setResult.initial.gbuffer[1].baseColor[2] < 0.05F);
    CHECK(setResult.orbited1.rgba != setResult.initial.rgba);
    CHECK(setResult.orbited2.rgba == setResult.orbited1.rgba);
    CHECK(setResult.restored.rgba == setResult.initial.rgba);

    const auto checkParity = [](const render::FrameScreenshot& expected,
                                const render::FrameScreenshot& actual) {
        CHECK(actual.width == expected.width);
        CHECK(actual.height == expected.height);
        CHECK(actual.rgba == expected.rgba);
        REQUIRE(actual.gbuffer.size() == expected.gbuffer.size());
        for (std::size_t i = 0; i < expected.gbuffer.size(); ++i) {
            const auto& lhs = expected.gbuffer[i];
            const auto& rhs = actual.gbuffer[i];
            CHECK(rhs.pixel == lhs.pixel);
            CHECK(rhs.depth == Catch::Approx(lhs.depth).margin(1e-5F));
            for (std::size_t c = 0; c < 4; ++c) {
                CHECK(rhs.baseColor[c] == Catch::Approx(lhs.baseColor[c]).margin(2.F / 255.F));
            }
            for (std::size_t c = 0; c < 3; ++c) {
                CHECK(rhs.normal[c] == Catch::Approx(lhs.normal[c]).margin(1e-4F));
                CHECK(rhs.viewPosition[c] == Catch::Approx(lhs.viewPosition[c]).margin(1e-3F));
            }
            for (std::size_t c = 0; c < 2; ++c) {
                CHECK(rhs.material[c] == Catch::Approx(lhs.material[c]).margin(2.F / 255.F));
            }
        }
    };

    checkParity(setResult.initial, heapResult.initial);
    checkParity(setResult.orbited1, heapResult.orbited1);
    checkParity(setResult.orbited2, heapResult.orbited2);
    checkParity(setResult.restored, heapResult.restored);
}

TEST_CASE(
    "GPU-driven indirect draw and deferred IBL/Display Descriptor Heap path matches Set baseline",
    "[sample-static-scene-heap-gpu-driven]") {
    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::string baseRunId = "sample-static-scene-heap-gpu-driven";
    const std::filesystem::path runRoot = freshRunDirectory(baseRunId);
    const std::filesystem::path assetRoot = runRoot / "assets";
    const std::filesystem::path modelsDir = assetRoot / "models";
    std::filesystem::create_directories(modelsDir);

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const std::array<float, 12> positions{
        -1.F, -1.F, 0.F, 1.F, -1.F, 0.F, 1.F, 1.F, 0.F, -1.F, 1.F, 0.F};
    const std::array<float, 8> uvs{0.F, 0.F, 1.F, 0.F, 1.F, 1.F, 0.F, 1.F};
    const std::array<std::uint16_t, 6> indices{0, 1, 2, 0, 2, 3};
    const std::array<float, 12> normals{0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F};
    constexpr std::array<unsigned char, 71> redBluePng{
        137, 80,  78, 71,  13,  10,  26,  10, 0,   0,   0,   13,  73, 72,  68,  82, 0,   0,
        0,   2,   0,  0,   0,   1,   8,   6,  0,   0,   0,   244, 34, 127, 138, 0,  0,   0,
        14,  73,  68, 65,  84,  120, 156, 99, 248, 207, 192, 0,   66, 255, 1,   15, 249, 3,
        253, 133, 17, 153, 118, 0,   0,   0,  0,   73,  69,  78,  68, 174, 66,  96, 130};
    constexpr std::array<unsigned char, 70> greenPng{
        137, 80,  78, 71,  13, 10,  26,  10, 0,  0,   0,   13,  73,  72,  68,  82, 0, 0,
        0,   1,   0,  0,   0,  1,   8,   6,  0,  0,   0,   31,  21,  196, 137, 0,  0, 0,
        13,  73,  68, 65,  84, 120, 156, 99, 96, 248, 207, 240, 31,  0,   4,   1,  1, 255,
        113, 235, 71, 229, 0,  0,   0,   0,  73, 69,  78,  68,  174, 66,  96,  130};

    {
        std::ofstream bin(modelsDir / "quad.bin", std::ios::binary);
        bin.write(
            reinterpret_cast<const char*>(positions.data()),
            static_cast<std::streamsize>(sizeof(positions)));
        bin.write(
            reinterpret_cast<const char*>(uvs.data()), static_cast<std::streamsize>(sizeof(uvs)));
        bin.write(
            reinterpret_cast<const char*>(indices.data()),
            static_cast<std::streamsize>(sizeof(indices)));
        bin.write(
            reinterpret_cast<const char*>(normals.data()),
            static_cast<std::streamsize>(sizeof(normals)));
        REQUIRE(bin.good());
    }
    {
        std::ofstream img(modelsDir / "red_blue.png", std::ios::binary);
        img.write(
            reinterpret_cast<const char*>(redBluePng.data()),
            static_cast<std::streamsize>(sizeof(redBluePng)));
        REQUIRE(img.good());
    }
    {
        std::ofstream img(modelsDir / "green.png", std::ios::binary);
        img.write(
            reinterpret_cast<const char*>(greenPng.data()),
            static_cast<std::streamsize>(sizeof(greenPng)));
        REQUIRE(img.good());
    }
    const auto writeGltf = [&](const char* fileName,
                               const char* imageName,
                               const char* metallic,
                               const char* roughness) {
        std::ofstream gltf(modelsDir / fileName, std::ios::binary);
        gltf << R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)"
             << R"("nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":)"
             << R"({"POSITION":0,"TEXCOORD_0":1,"NORMAL":3},"indices":2,"material":0,"mode":4}]}],)"
             << R"("buffers":[{"uri":"quad.bin","byteLength":140}],)"
             << R"("bufferViews":[{"buffer":0,"byteLength":48},)"
             << R"({"buffer":0,"byteOffset":48,"byteLength":32},)"
             << R"({"buffer":0,"byteOffset":80,"byteLength":12},)"
             << R"({"buffer":0,"byteOffset":92,"byteLength":48}],)"
             << R"("accessors":[{"bufferView":0,"byteOffset":0,"componentType":5126,"count":4,)"
             << R"("type":"VEC3","min":[-1,-1,0],"max":[1,1,0]},)"
             << R"({"bufferView":1,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC2"},)"
             << R"({"bufferView":2,"byteOffset":0,"componentType":5123,"count":6,"type":"SCALAR"},)"
             << R"({"bufferView":3,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC3"}],)"
             << R"("materials":[{"pbrMetallicRoughness":{"baseColorFactor":[1,1,1,1],)"
             << R"("baseColorTexture":{"index":0},"metallicFactor":)" << metallic
             << R"(,"roughnessFactor":)" << roughness << R"(}}],)"
             << R"("textures":[{"source":0}],"images":[{"uri":")" << imageName << R"("}]})";
        REQUIRE(gltf.good());
    };
    // Dielectric upper quad + smooth metallic lower quad make Constant vs. Directional IBL
    // distinct.
    writeGltf("upper.gltf", "red_blue.png", "0.15", "0.65");
    writeGltf("lower.gltf", "green.png", "0.95", "0.15");

    const ar::render::StaticCamera initialCamera{
        {0.F, 0.F, 3.F}, {0.F, 0.F, 0.F, 1.F}, std::numbers::pi_v<float> * 0.5F, 0.1F, 100.F};
    ar::render::StaticCamera turnedAway = initialCamera;
    turnedAway.orientation = {0.F, 1.F, 0.F, 0.F};

    // Scene A (non-overflow): 3 visible objects (IDs 1, 2, 3) + 1 off-frustum culled object (ID 4).
    const std::filesystem::path mainScenePath = runRoot / "main_scene.json";
    {
        std::ofstream scene(mainScenePath, std::ios::binary);
        scene << Json{
            {"version", 1},
            {"camera",
             {{"position", {0.0, 0.0, 3.0}},
              {"orientation", {0.0, 0.0, 0.0, 1.0}},
              {"fov_y", std::numbers::pi_v<double> * 0.5},
              {"near", 0.1},
              {"far", 100.0}}},
            {"objects",
             {{{"id", 1},
               {"asset", "models/upper.gltf"},
               {"position", {0.0, 0.72, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 0.5, 1.0}}},
              {{"id", 2},
               {"asset", "models/lower.gltf"},
               {"position", {0.0, -2.08, -1.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.2, 0.7, 1.0}}},
              {{"id", 3},
               {"asset", "models/upper.gltf"},
               {"position", {1.8, 0.0, -0.5}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {0.4, 0.4, 1.0}}},
              {{"id", 4},
               {"asset", "models/lower.gltf"},
               {"position", {0.0, 200.0, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 1.0, 1.0}}}}}};
        REQUIRE(scene.good());
    }

    // Scene B (capacity overflow): 4 visible objects (IDs 1..4) + 1 culled object (ID 5).
    const std::filesystem::path overflowScenePath = runRoot / "overflow_scene.json";
    {
        std::ofstream scene(overflowScenePath, std::ios::binary);
        scene << Json{
            {"version", 1},
            {"camera",
             {{"position", {0.0, 0.0, 3.0}},
              {"orientation", {0.0, 0.0, 0.0, 1.0}},
              {"fov_y", std::numbers::pi_v<double> * 0.5},
              {"near", 0.1},
              {"far", 100.0}}},
            {"objects",
             {{{"id", 1},
               {"asset", "models/upper.gltf"},
               {"position", {-1.2, 0.6, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {0.4, 0.4, 1.0}}},
              {{"id", 2},
               {"asset", "models/lower.gltf"},
               {"position", {1.2, 0.6, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {0.4, 0.4, 1.0}}},
              {{"id", 3},
               {"asset", "models/upper.gltf"},
               {"position", {-1.2, -0.6, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {0.4, 0.4, 1.0}}},
              {{"id", 4},
               {"asset", "models/lower.gltf"},
               {"position", {1.2, -0.6, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {0.4, 0.4, 1.0}}},
              {{"id", 5},
               {"asset", "models/upper.gltf"},
               {"position", {0.0, 0.0, 15.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 1.0, 1.0}}}}}};
        REQUIRE(scene.good());
    }

    const auto constantPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Constant));
    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload constantEnv{
        constantPacked.diffuse, constantPacked.specular, constantPacked.brdf};
    const render::EnvironmentUpload directionalEnv{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};

    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShadersBase{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::DeferredLighting iblLighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true};
    const runtime::DeferredLighting directLighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_direct.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        false};

    const auto makeConfig =
        [&](bool heapMode, const std::string& runId, bool useIbl, std::uint32_t capacity) {
            runtime::RuntimeConfig config;
            config.mode =
                heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
            config.query.loader = rhi::SystemLoader{};
            config.query.device = rhi::ExplicitDeviceIndex{0};
            config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
            config.query.createGraphicsDevice = true;
            config.query.enableScreenshot = true;
            config.query.enableSetBinding = !heapMode;
            config.query.enableDescriptorHeap = heapMode;
            config.query.enableGBuffer = true;
            config.staticAssetRoot = assetRoot;
            config.query.triangleShaders = directShaders;
            config.query.deferredLighting = useIbl ? iblLighting : directLighting;
            config.query.staticIndirect = indirectShadersBase;
            config.query.staticIndirect->capacity = capacity;
            config.window.emplace();
            config.window->width = 320;
            config.window->height = 180;
            config.window->visible = false;
            config.window->title =
                "AR heap gpu-driven " + runId + " " + std::to_string(GetCurrentProcessId());
            config.diagnostics.runId = runId;
            config.diagnostics.outputRoot = runRoot;
            return config;
        };

    if (!supportsHeap) {
        auto rejected =
            runtime::RuntimeSession::start(makeConfig(true, "heap-unsupported", true, UINT32_MAX));
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().endResult.resourcesReleased);
        CHECK(rejected.error().endResult.residualResources.empty());
        return;
    }

    const auto verifyEvents = [&](const std::string& runId, bool heapMode, bool expectRollback) {
        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        bool sawValidationEnabled = false;
        bool sawHeapReady = false;
        bool sawSetReady = false;
        std::size_t envReady = 0;
        std::size_t envRollback = 0;
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
            sawValidationEnabled |= (id == "rhi.validation.enabled");
            sawHeapReady |= (id == "rhi.binding.heap.ready");
            sawSetReady |= (id == "rhi.binding.set.ready");
            envReady += (id == "rhi.environment.ready");
            envRollback += (id == "rhi.environment.rollback");
        }
#ifdef _DEBUG
        CHECK(sawValidationEnabled);
#else
        (void)sawValidationEnabled;
#endif
        CHECK(sawHeapReady == heapMode);
        CHECK(sawSetReady == !heapMode);
        if (expectRollback) {
            CHECK(envReady == 2u);
            CHECK(envRollback == 1u);
        }
    };

    struct MainRun {
        render::FrameScreenshot constantInitial;
        render::FrameScreenshot turnedAway;
        render::FrameScreenshot restoredConstant;
        render::FrameScreenshot afterRollbackConstant;
        render::FrameScreenshot directional1;
        render::FrameScreenshot directional2;
        render::FrameScreenshot resized1;
        render::FrameScreenshot resized2;
    };

    const auto runMain = [&](bool heapMode, const std::string& runId) -> MainRun {
        const auto config = makeConfig(heapMode, runId, true, UINT32_MAX);
        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(mainScenePath));
        CHECK((*session)->staticSceneUploadCount() == 1);
        REQUIRE((*session)->replaceEnvironment(constantEnv, false));

        const std::wstring title(config.window->title.begin(), config.window->title.end());
        const HWND window = FindWindowW(nullptr, title.c_str());
        REQUIRE(window != nullptr);

        const auto capture = [&](render::FrameScreenshot& out) {
            auto status = (*session)->presentFrame(&out);
            INFO((status ? "" : status.error().message));
            REQUIRE(status.has_value());
            REQUIRE(*status == runtime::FrameStatus::Presented);
            REQUIRE(out.gbuffer.size() == 3);
            REQUIRE(out.gbuffer[0].hdrColor.has_value());
            REQUIRE(out.gbuffer[1].hdrColor.has_value());
            REQUIRE(out.gbuffer[2].hdrColor.has_value());
            REQUIRE(out.indirect.has_value());
        };

        MainRun out;
        capture(out.constantInitial);

        // Turn 180 deg away: zero visible objects, zero re-uploads.
        REQUIRE((*session)->setCamera(turnedAway));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.turnedAway);

        // Restore initial camera: identical to initial capture.
        REQUIRE((*session)->setCamera(initialCamera));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.restoredConstant);

        // Live environment rollback must preserve active Constant environment.
        const auto rolledBack = (*session)->replaceEnvironment(directionalEnv, true);
        REQUIRE_FALSE(rolledBack.has_value());
        capture(out.afterRollbackConstant);

        // Live environment replacement Constant -> Directional across both frame slots.
        REQUIRE((*session)->replaceEnvironment(directionalEnv, false));
        capture(out.directional1);
        capture(out.directional2);

        // Window Resize exercises external attachment slot safe-update protocol across both slots.
        REQUIRE(SetWindowPos(
            window, nullptr, 0, 0, 460, 280, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        RECT client{};
        REQUIRE(GetClientRect(window, &client));
        capture(out.resized1);
        capture(out.resized2);
        CHECK(out.resized1.width == static_cast<std::uint32_t>(client.right));
        CHECK(out.resized1.height == static_cast<std::uint32_t>(client.bottom));
        CHECK(out.resized1.width != out.directional1.width);
        CHECK(out.resized1.height != out.directional1.height);
        CHECK(out.resized2.width == out.resized1.width);
        CHECK(out.resized2.height == out.resized1.height);
        CHECK(out.resized2.rgba == out.resized1.rgba);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
        CHECK((*session)->staticSceneUploadCount() == 1);
        verifyEvents(runId, heapMode, true);
        return out;
    };

    const MainRun setMain = runMain(false, "set-main");
    const MainRun heapMain = runMain(true, "heap-main");

    // Verify scene & environment physics on baseline before asserting Set/Heap parity.
    const std::vector<std::uint64_t> expectedVisibleIds{1u, 2u, 3u};
    CHECK(setMain.constantInitial.indirect->visible == 3u);
    CHECK(setMain.constantInitial.indirect->drawnIds == expectedVisibleIds);
    CHECK(setMain.turnedAway.indirect->visible == 0u);
    CHECK(setMain.turnedAway.indirect->drawnIds.empty());
    CHECK(setMain.turnedAway.gbuffer[0].depth == 0.F);
    CHECK((*setMain.turnedAway.gbuffer[0].hdrColor)[0] == 0.F);
    CHECK(setMain.restoredConstant.rgba == setMain.constantInitial.rgba);
    CHECK(setMain.afterRollbackConstant.rgba == setMain.constantInitial.rgba);
    CHECK(setMain.directional2.rgba == setMain.directional1.rgba);
    // Constant vs. Directional must change metallic lower quad HDR color noticeably.
    const auto hdrDiff = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]);
    };
    CHECK(
        hdrDiff(
            *setMain.constantInitial.gbuffer[1].hdrColor,
            *setMain.directional1.gbuffer[1].hdrColor) > 0.02F);
    CHECK((*setMain.directional1.gbuffer[2].hdrColor)[0] == 0.F);
    CHECK((*setMain.directional1.gbuffer[2].hdrColor)[1] == 0.F);
    CHECK((*setMain.directional1.gbuffer[2].hdrColor)[2] == 0.F);

    const auto checkParity = [](const render::FrameScreenshot& expected,
                                const render::FrameScreenshot& actual) {
        CHECK(actual.width == expected.width);
        CHECK(actual.height == expected.height);
        CHECK(actual.rgba == expected.rgba);
        REQUIRE(actual.indirect.has_value());
        REQUIRE(expected.indirect.has_value());
        CHECK(actual.indirect->visible == expected.indirect->visible);
        CHECK(actual.indirect->drawnIds == expected.indirect->drawnIds);
        REQUIRE(actual.gbuffer.size() == expected.gbuffer.size());
        for (std::size_t i = 0; i < expected.gbuffer.size(); ++i) {
            const auto& lhs = expected.gbuffer[i];
            const auto& rhs = actual.gbuffer[i];
            CHECK(rhs.pixel == lhs.pixel);
            CHECK(rhs.depth == Catch::Approx(lhs.depth).margin(1e-5F));
            for (std::size_t c = 0; c < 4; ++c) {
                CHECK(rhs.baseColor[c] == Catch::Approx(lhs.baseColor[c]).margin(2.F / 255.F));
            }
            for (std::size_t c = 0; c < 3; ++c) {
                CHECK(rhs.normal[c] == Catch::Approx(lhs.normal[c]).margin(1e-4F));
                CHECK(rhs.viewPosition[c] == Catch::Approx(lhs.viewPosition[c]).margin(1e-3F));
            }
            for (std::size_t c = 0; c < 2; ++c) {
                CHECK(rhs.material[c] == Catch::Approx(lhs.material[c]).margin(2.F / 255.F));
            }
            REQUIRE(lhs.hdrColor.has_value());
            REQUIRE(rhs.hdrColor.has_value());
            for (std::size_t c = 0; c < 3; ++c) {
                CHECK((*rhs.hdrColor)[c] == Catch::Approx((*lhs.hdrColor)[c]).margin(2e-3F));
            }
        }
    };

    checkParity(setMain.constantInitial, heapMain.constantInitial);
    checkParity(setMain.turnedAway, heapMain.turnedAway);
    checkParity(setMain.restoredConstant, heapMain.restoredConstant);
    checkParity(setMain.afterRollbackConstant, heapMain.afterRollbackConstant);
    checkParity(setMain.directional1, heapMain.directional1);
    checkParity(setMain.directional2, heapMain.directional2);
    checkParity(setMain.resized1, heapMain.resized1);
    checkParity(setMain.resized2, heapMain.resized2);

    // Overflow scenario (visible = 4 > capacity = 2) on direct deferred lighting (no IBL):
    // validate Set and Heap independently per design.md without demanding identical subsets/pixels.
    const auto runOverflow = [&](bool heapMode, const std::string& runId) {
        const auto config = makeConfig(heapMode, runId, false, 2u);
        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(overflowScenePath));
        render::FrameScreenshot frame;
        auto status = (*session)->presentFrame(&frame);
        INFO((status ? "" : status.error().message));
        REQUIRE(status.has_value());
        REQUIRE(*status == runtime::FrameStatus::Presented);
        REQUIRE(frame.indirect.has_value());
        CHECK(frame.indirect->visible == 4u);
        REQUIRE(frame.indirect->drawnIds.size() == 2u);
        CHECK(
            std::ranges::adjacent_find(frame.indirect->drawnIds) == frame.indirect->drawnIds.end());
        for (const std::uint64_t id : frame.indirect->drawnIds) {
            CHECK(id >= 1u);
            CHECK(id <= 4u);
        }
        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
        verifyEvents(runId, heapMode, false);
    };

    runOverflow(false, "set-overflow");
    runOverflow(true, "heap-overflow");
}

TEST_CASE(
    "Directional shadow depth pass and LightingFrame UBO match across Direct/Indirect and Set/Heap",
    "[sample-directional-shadow-parity]") {
    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::string baseRunId = "sample-directional-shadow-parity";
    const std::filesystem::path runRoot = freshRunDirectory(baseRunId);
    const std::filesystem::path assetRoot = runRoot / "assets";
    const std::filesystem::path modelsDir = assetRoot / "models";
    std::filesystem::create_directories(modelsDir);

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    // Horizontal XZ unit quad (y = 0, +Y normal) used for both the floor receiver and occluders.
    const std::array<float, 12> positions{
        -1.F, 0.F, -1.F, 1.F, 0.F, -1.F, 1.F, 0.F, 1.F, -1.F, 0.F, 1.F};
    const std::array<float, 8> uvs{0.F, 0.F, 1.F, 0.F, 1.F, 1.F, 0.F, 1.F};
    const std::array<std::uint16_t, 6> indices{0, 3, 2, 0, 2, 1};
    const std::array<float, 12> normals{0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F};
    constexpr std::array<unsigned char, 68> whitePng{
        137, 80,  78, 71,  13, 10, 26, 10,  0,   0,  0,   13, 73, 72,  68,  82,  0,
        0,   0,   1,  0,   0,  0,  1,  8,   6,   0,  0,   0,  31, 21,  196, 137, 0,
        0,   0,   11, 73,  68, 65, 84, 120, 156, 99, 248, 15, 4,  0,   9,   251, 3,
        253, 251, 94, 107, 43, 0,  0,  0,   0,   73, 69,  78, 68, 174, 66,  96,  130};

    {
        std::ofstream bin(modelsDir / "quad_xz.bin", std::ios::binary);
        bin.write(
            reinterpret_cast<const char*>(positions.data()),
            static_cast<std::streamsize>(sizeof(positions)));
        bin.write(
            reinterpret_cast<const char*>(uvs.data()), static_cast<std::streamsize>(sizeof(uvs)));
        bin.write(
            reinterpret_cast<const char*>(indices.data()),
            static_cast<std::streamsize>(sizeof(indices)));
        bin.write(
            reinterpret_cast<const char*>(normals.data()),
            static_cast<std::streamsize>(sizeof(normals)));
        REQUIRE(bin.good());
    }
    {
        std::ofstream img(modelsDir / "white.png", std::ios::binary);
        img.write(
            reinterpret_cast<const char*>(whitePng.data()),
            static_cast<std::streamsize>(sizeof(whitePng)));
        REQUIRE(img.good());
    }
    const auto writeGltf = [&](const char* fileName, const char* baseColorJson) {
        std::ofstream gltf(modelsDir / fileName, std::ios::binary);
        gltf << R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)"
             << R"("nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":)"
             << R"({"POSITION":0,"TEXCOORD_0":1,"NORMAL":3},"indices":2,"material":0,"mode":4}]}],)"
             << R"("buffers":[{"uri":"quad_xz.bin","byteLength":140}],)"
             << R"("bufferViews":[{"buffer":0,"byteLength":48},)"
             << R"({"buffer":0,"byteOffset":48,"byteLength":32},)"
             << R"({"buffer":0,"byteOffset":80,"byteLength":12},)"
             << R"({"buffer":0,"byteOffset":92,"byteLength":48}],)"
             << R"("accessors":[{"bufferView":0,"byteOffset":0,"componentType":5126,"count":4,)"
             << R"("type":"VEC3","min":[-1,0,-1],"max":[1,0,1]},)"
             << R"({"bufferView":1,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC2"},)"
             << R"({"bufferView":2,"byteOffset":0,"componentType":5123,"count":6,"type":"SCALAR"},)"
             << R"({"bufferView":3,"byteOffset":0,"componentType":5126,"count":4,"type":"VEC3"}],)"
             << R"("materials":[{"pbrMetallicRoughness":{"baseColorFactor":)" << baseColorJson
             << R"(,"baseColorTexture":{"index":0},"metallicFactor":0.0,"roughnessFactor":0.9}}],)"
             << R"("textures":[{"source":0}],"images":[{"uri":"white.png"}]})";
        REQUIRE(gltf.good());
    };
    writeGltf("floor.gltf", "[0.85,0.85,0.85,1.0]");
    writeGltf("occluder.gltf", "[0.25,0.45,0.85,1.0]");

    // Deterministic top-down scene:
    // - Camera at (0, 6, 0) looking straight down (-Y), fov_y = 90 deg.
    // - All 4 probes sit at u = 0.5 (x = 0) so they hit the exact same floor points across resize:
    //   Probe 0 (0.5, 0.46) -> (0, 0, -0.48): lit under D1, shadowed by obj 2 under D2.
    //   Probe 1 (0.5, 0.29) -> (0, 0, -2.52): shadowed by visible obj 2 under D1, lit under D2.
    //   Probe 2 (0.5, 0.71) -> (0, 0, +2.52): shadowed by culled obj 3 under D1, lit under D2.
    //   Probe 3 (0.5, 0.12) -> (0, 0, -4.56): always lit under both D1 and D2.
    const std::filesystem::path scenePath = runRoot / "shadow_scene.json";
    const double invSqrt2 = std::sqrt(0.5);
    const ar::render::DirectionalLight lightD1{{-1.F, -1.F, 0.F}, {1.F, 1.F, 1.F}, 6.0F, true};
    const ar::render::DirectionalLight lightD2{{-1.F, -1.F, 1.F}, {1.F, 1.F, 1.F}, 6.0F, true};
    const ar::render::DirectionalLight lightD1NoShadow{
        {-1.F, -1.F, 0.F}, {1.F, 1.F, 1.F}, 6.0F, false};
    {
        std::ofstream scene(scenePath, std::ios::binary);
        scene << Json{
            {"version", 1},
            {"camera",
             {{"position", {0.0, 6.0, 0.0}},
              {"orientation", {-invSqrt2, 0.0, 0.0, invSqrt2}},
              {"fov_y", std::numbers::pi_v<double> * 0.5},
              {"near", 0.1},
              {"far", 50.0}}},
            {"directional_light",
             {{"direction", {-1.0, -1.0, 0.0}},
              {"color", {1.0, 1.0, 1.0}},
              {"intensity", 6.0},
              {"cast_shadows", true}}},
            {"objects",
             {{{"id", 1},
               {"asset", "models/floor.gltf"},
               {"position", {0.0, 0.0, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {12.0, 1.0, 8.0}}},
              {{"id", 2},
               {"asset", "models/occluder.gltf"},
               {"position", {2.0, 2.0, -2.5}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 1.0, 1.0}}},
              {{"id", 3},
               {"asset", "models/occluder.gltf"},
               {"position", {5.0, 5.0, 2.5}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.2, 1.0, 1.2}}}}}};
        REQUIRE(scene.good());
    }
    // v2 variant: in-frustum occluder ID 2 disables cast_shadows while off-frustum ID 3 keeps it.
    const std::filesystem::path sceneNoCastPath = runRoot / "shadow_scene_v2_nocast.json";
    {
        std::ofstream scene(sceneNoCastPath, std::ios::binary);
        scene << Json{
            {"version", 2},
            {"camera",
             {{"position", {0.0, 6.0, 0.0}},
              {"orientation", {-invSqrt2, 0.0, 0.0, invSqrt2}},
              {"fov_y", std::numbers::pi_v<double> * 0.5},
              {"near", 0.1},
              {"far", 50.0}}},
            {"directional_light",
             {{"direction", {-1.0, -1.0, 0.0}},
              {"color", {1.0, 1.0, 1.0}},
              {"intensity", 6.0},
              {"cast_shadows", true}}},
            {"objects",
             {{{"id", 1},
               {"asset", "models/floor.gltf"},
               {"position", {0.0, 0.0, 0.0}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {12.0, 1.0, 8.0}},
               {"visible", true},
               {"cast_shadows", true}},
              {{"id", 2},
               {"asset", "models/occluder.gltf"},
               {"position", {2.0, 2.0, -2.5}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.0, 1.0, 1.0}},
               {"visible", true},
               {"cast_shadows", false}},
              {{"id", 3},
               {"asset", "models/occluder.gltf"},
               {"position", {5.0, 5.0, 2.5}},
               {"rotation", {0.0, 0.0, 0.0, 1.0}},
               {"scale", {1.2, 1.0, 1.2}},
               {"visible", true},
               {"cast_shadows", true}}}}};
        REQUIRE(scene.good());
    }

    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting shadowLighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        false,
        shadowCfg};
    const runtime::DeferredLighting noShadowLighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_direct.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        false,
        std::nullopt};

    auto shadowSpec = ar::render::buildDeferredPresentationSpec(0.F);
    shadowSpec.probes.normalizedCoords = {
        {0.5F, 0.46F}, {0.5F, 0.29F}, {0.5F, 0.71F}, {0.5F, 0.12F}};

    const auto makeConfig =
        [&](bool heapMode, bool indirectMode, bool enableShadows, const std::string& runId) {
            runtime::RuntimeConfig config;
            config.mode =
                heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
            config.query.loader = rhi::SystemLoader{};
            config.query.device = rhi::ExplicitDeviceIndex{0};
            config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
            config.query.createGraphicsDevice = true;
            config.query.enableScreenshot = true;
            config.query.enableSetBinding = !heapMode;
            config.query.enableDescriptorHeap = heapMode;
            config.query.enableGBuffer = true;
            config.staticAssetRoot = assetRoot;
            config.query.triangleShaders = directShaders;
            config.query.presentationSpec = shadowSpec;
            config.query.deferredLighting = enableShadows ? shadowLighting : noShadowLighting;
            if (indirectMode) {
                config.query.staticIndirect = indirectShaders;
            }
            config.window.emplace();
            config.window->width = 320;
            config.window->height = 180;
            config.window->visible = false;
            config.window->title =
                "AR shadow parity " + runId + " " + std::to_string(GetCurrentProcessId());
            config.diagnostics.runId = runId;
            config.diagnostics.outputRoot = runRoot;
            return config;
        };

    const auto hdrLum = [](const render::GBufferProbe& probe) {
        REQUIRE(probe.hdrColor.has_value());
        return ((*probe.hdrColor)[0] + (*probe.hdrColor)[1] + (*probe.hdrColor)[2]) / 3.F;
    };

    const auto verifyEvents = [&](const std::string& runId, bool heapMode) {
        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        bool sawValidationEnabled = false;
        bool sawHeapReady = false;
        bool sawSetReady = false;
        bool sawDirectionalLog = false;
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
            sawValidationEnabled |= (id == "rhi.validation.enabled");
            sawHeapReady |= (id == "rhi.binding.heap.ready");
            sawSetReady |= (id == "rhi.binding.set.ready");
            sawDirectionalLog |= (id == "rhi.lighting.directional");
        }
#ifdef _DEBUG
        CHECK(sawValidationEnabled);
#else
        (void)sawValidationEnabled;
#endif
        CHECK(sawHeapReady == heapMode);
        CHECK(sawSetReady == !heapMode);
        CHECK(sawDirectionalLog);
    };

    // 1. No-shadow pipeline baseline: rejects castShadows == true (InvalidState), allows false.
    render::FrameScreenshot noShadowReference;
    {
        const auto config = makeConfig(false, false, false, "set-no-shadow-ref");
        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());

        // Pre-open lighting preview succeeds without claiming persistent scene content change.
        CHECK_FALSE((*session)->hasActiveStaticScene());
        CHECK((*session)->sceneContentRevision() == 0u);
        REQUIRE((*session)->setDirectionalLight(lightD1NoShadow));
        CHECK((*session)->sceneContentRevision() == 0u);

        REQUIRE((*session)->openStaticScene(scenePath));
        CHECK((*session)->hasActiveStaticScene());
        CHECK((*session)->sceneContentRevision() == 1u);
        CHECK((*session)->staticSceneUploadCount() == 1);

        const auto rejectedCast = (*session)->setDirectionalLight(lightD1);
        REQUIRE_FALSE(rejectedCast.has_value());
        CHECK(rejectedCast.error().category == core::ErrorCategory::InvalidState);

        const auto rejectedZeroDir =
            (*session)->setDirectionalLight({{0.F, 0.F, 0.F}, {1.F, 1.F, 1.F}, 6.0F, false});
        REQUIRE_FALSE(rejectedZeroDir.has_value());
        CHECK(rejectedZeroDir.error().category == core::ErrorCategory::InvalidArguments);

        REQUIRE((*session)->setDirectionalLight(lightD1NoShadow));
        CHECK((*session)->staticSceneUploadCount() == 1);

        auto status = (*session)->presentFrame(&noShadowReference);
        INFO((status ? "" : status.error().message));
        REQUIRE(status.has_value());
        REQUIRE(*status == runtime::FrameStatus::Presented);
        REQUIRE(noShadowReference.gbuffer.size() == 4);
        for (const auto& probe : noShadowReference.gbuffer) {
            CHECK(hdrLum(probe) > 0.6F);
        }

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
        verifyEvents("set-no-shadow-ref", false);
    }

    struct ShadowRun {
        render::FrameScreenshot d1Slot0;
        render::FrameScreenshot d1Slot1;
        render::FrameScreenshot d2Shifted;
        render::FrameScreenshot d1Disabled;
        render::FrameScreenshot resized1;
        render::FrameScreenshot resized2;
        render::FrameScreenshot instanceNoShadow;
    };

    const auto runShadowPath =
        [&](bool heapMode, bool indirectMode, const std::string& runId) -> ShadowRun {
        const auto config = makeConfig(heapMode, indirectMode, true, runId);
        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        CHECK((*session)->staticSceneUploadCount() == 1);

        const std::wstring title(config.window->title.begin(), config.window->title.end());
        const HWND window = FindWindowW(nullptr, title.c_str());
        REQUIRE(window != nullptr);

        const auto capture = [&](render::FrameScreenshot& out) {
            auto status = (*session)->presentFrame(&out);
            INFO((status ? "" : status.error().message));
            REQUIRE(status.has_value());
            REQUIRE(*status == runtime::FrameStatus::Presented);
            REQUIRE(out.gbuffer.size() == 4);
            for (const auto& probe : out.gbuffer) {
                REQUIRE(probe.hdrColor.has_value());
            }
            if (indirectMode) {
                REQUIRE(out.indirect.has_value());
            }
        };

        ShadowRun out;
        // Initial D1 light (shadows ON) across both frame slots.
        capture(out.d1Slot0);
        capture(out.d1Slot1);
        CHECK(out.d1Slot1.rgba == out.d1Slot0.rgba);
        CHECK(hdrLum(out.d1Slot0.gbuffer[0]) > 0.6F);
        CHECK(hdrLum(out.d1Slot0.gbuffer[1]) < 0.05F); // In-frustum occluder (ID 2) shadow
        CHECK(hdrLum(out.d1Slot0.gbuffer[2]) < 0.05F); // Off-frustum occluder (ID 3) shadow
        CHECK(hdrLum(out.d1Slot0.gbuffer[3]) > 0.6F);
        if (indirectMode) {
            // Off-frustum object 3 is culled from main view yet still casts shadow onto Probe 2.
            CHECK(out.d1Slot0.indirect->visible == 2u);
            CHECK(out.d1Slot0.indirect->drawnIds == std::vector<std::uint64_t>{1u, 2u});
        }

        // Runtime light shift D1 -> D2 (zero scene re-upload): Probe 0 enters shadow; 1 & 2 lit.
        REQUIRE((*session)->setDirectionalLight(lightD2));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.d2Shifted);
        CHECK(hdrLum(out.d2Shifted.gbuffer[0]) < 0.05F);
        CHECK(hdrLum(out.d2Shifted.gbuffer[1]) > 0.5F);
        CHECK(hdrLum(out.d2Shifted.gbuffer[2]) > 0.5F);
        CHECK(hdrLum(out.d2Shifted.gbuffer[3]) > 0.5F);

        // Runtime disable shadows (castShadows = false): all 4 probes lit, matches no-shadow ref.
        REQUIRE((*session)->setDirectionalLight(lightD1NoShadow));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.d1Disabled);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(hdrLum(out.d1Disabled.gbuffer[i]) > 0.6F);
            for (std::size_t c = 0; c < 3; ++c) {
                CHECK(
                    (*out.d1Disabled.gbuffer[i].hdrColor)[c] ==
                    Catch::Approx((*noShadowReference.gbuffer[i].hdrColor)[c]).margin(2e-3F));
            }
        }

        // Re-enable D1 shadows and resize swapchain: shadows stay stable across both frame slots.
        REQUIRE((*session)->setDirectionalLight(lightD1));
        CHECK((*session)->staticSceneUploadCount() == 1);
        REQUIRE(SetWindowPos(
            window, nullptr, 0, 0, 460, 280, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        RECT client{};
        REQUIRE(GetClientRect(window, &client));
        capture(out.resized1);
        capture(out.resized2);
        CHECK(out.resized1.width == static_cast<std::uint32_t>(client.right));
        CHECK(out.resized1.height == static_cast<std::uint32_t>(client.bottom));
        CHECK(out.resized1.width != out.d1Slot0.width);
        CHECK(out.resized1.height != out.d1Slot0.height);
        CHECK(out.resized2.rgba == out.resized1.rgba);
        CHECK(hdrLum(out.resized1.gbuffer[0]) > 0.6F);
        CHECK(hdrLum(out.resized1.gbuffer[1]) < 0.05F);
        CHECK(hdrLum(out.resized1.gbuffer[2]) < 0.05F);
        CHECK(hdrLum(out.resized1.gbuffer[3]) > 0.6F);
        CHECK((*session)->staticSceneUploadCount() == 1);

        // Per-instance cast_shadows=false on ID 2: ID 2 stays rendered in the main GBuffer pass
        // while its shadow disappears on Probe 1, and ID 3 still casts shadow on Probe 2.
        REQUIRE((*session)->openStaticScene(sceneNoCastPath));
        CHECK((*session)->staticSceneUploadCount() == 2);
        capture(out.instanceNoShadow);
        CHECK(hdrLum(out.instanceNoShadow.gbuffer[0]) > 0.6F);
        CHECK(hdrLum(out.instanceNoShadow.gbuffer[1]) > 0.6F);
        for (std::size_t c = 0; c < 3; ++c) {
            CHECK(
                (*out.instanceNoShadow.gbuffer[1].hdrColor)[c] ==
                Catch::Approx((*noShadowReference.gbuffer[1].hdrColor)[c]).margin(2e-3F));
        }
        CHECK(hdrLum(out.instanceNoShadow.gbuffer[2]) < 0.05F);
        CHECK(hdrLum(out.instanceNoShadow.gbuffer[3]) > 0.6F);
        if (indirectMode) {
            CHECK(out.instanceNoShadow.indirect->visible == 2u);
            CHECK(out.instanceNoShadow.indirect->drawnIds == std::vector<std::uint64_t>{1u, 2u});
        }

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
        CHECK((*session)->staticSceneUploadCount() == 2);
        verifyEvents(runId, heapMode);
        return out;
    };

    const auto checkExactParity = [](const render::FrameScreenshot& expected,
                                     const render::FrameScreenshot& actual) {
        CHECK(actual.width == expected.width);
        CHECK(actual.height == expected.height);
        CHECK(actual.rgba == expected.rgba);
        REQUIRE(actual.gbuffer.size() == expected.gbuffer.size());
        for (std::size_t i = 0; i < expected.gbuffer.size(); ++i) {
            REQUIRE(expected.gbuffer[i].hdrColor.has_value());
            REQUIRE(actual.gbuffer[i].hdrColor.has_value());
            for (std::size_t c = 0; c < 3; ++c) {
                CHECK(
                    (*actual.gbuffer[i].hdrColor)[c] ==
                    Catch::Approx((*expected.gbuffer[i].hdrColor)[c]).margin(2e-3F));
            }
        }
        if (expected.indirect.has_value() && actual.indirect.has_value()) {
            CHECK(actual.indirect->visible == expected.indirect->visible);
            CHECK(actual.indirect->drawnIds == expected.indirect->drawnIds);
        }
    };

    const auto checkNearParity = [](const render::FrameScreenshot& expected,
                                    const render::FrameScreenshot& actual) {
        CHECK(actual.width == expected.width);
        CHECK(actual.height == expected.height);
        REQUIRE(actual.rgba.size() == expected.rgba.size());
        int maxDiff = 0;
        for (std::size_t i = 0; i < expected.rgba.size(); ++i) {
            const int diff =
                std::abs(static_cast<int>(actual.rgba[i]) - static_cast<int>(expected.rgba[i]));
            maxDiff = (std::max)(maxDiff, diff);
        }
        CHECK(maxDiff <= 1);
        REQUIRE(actual.gbuffer.size() == expected.gbuffer.size());
        for (std::size_t i = 0; i < expected.gbuffer.size(); ++i) {
            for (std::size_t c = 0; c < 3; ++c) {
                CHECK(
                    (*actual.gbuffer[i].hdrColor)[c] ==
                    Catch::Approx((*expected.gbuffer[i].hdrColor)[c]).margin(2e-3F));
            }
        }
    };

    const ShadowRun directSet = runShadowPath(false, false, "set-direct");
    const ShadowRun indirectSet = runShadowPath(false, true, "set-indirect");
    checkNearParity(directSet.d1Slot0, indirectSet.d1Slot0);
    checkNearParity(directSet.d2Shifted, indirectSet.d2Shifted);
    checkNearParity(directSet.d1Disabled, indirectSet.d1Disabled);
    checkNearParity(directSet.resized1, indirectSet.resized1);
    checkNearParity(directSet.instanceNoShadow, indirectSet.instanceNoShadow);

    if (supportsHeap) {
        const ShadowRun directHeap = runShadowPath(true, false, "heap-direct");
        const ShadowRun indirectHeap = runShadowPath(true, true, "heap-indirect");
        checkExactParity(directSet.d1Slot0, directHeap.d1Slot0);
        checkExactParity(directSet.d1Slot1, directHeap.d1Slot1);
        checkExactParity(directSet.d2Shifted, directHeap.d2Shifted);
        checkExactParity(directSet.d1Disabled, directHeap.d1Disabled);
        checkExactParity(directSet.resized1, directHeap.resized1);
        checkExactParity(directSet.resized2, directHeap.resized2);
        checkExactParity(directSet.instanceNoShadow, directHeap.instanceNoShadow);
        checkExactParity(indirectSet.d1Slot0, indirectHeap.d1Slot0);
        checkExactParity(indirectSet.d1Slot1, indirectHeap.d1Slot1);
        checkExactParity(indirectSet.d2Shifted, indirectHeap.d2Shifted);
        checkExactParity(indirectSet.d1Disabled, indirectHeap.d1Disabled);
        checkExactParity(indirectSet.resized1, indirectHeap.resized1);
        checkExactParity(indirectSet.resized2, indirectHeap.resized2);
        checkExactParity(indirectSet.instanceNoShadow, indirectHeap.instanceNoShadow);
    }
}

TEST_CASE(
    "Free camera showroom roaming preserves off-frustum shadows, Set/Heap parity and CLI rules",
    "[sample-free-camera-shadows]") {
    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::string baseRunId = "sample-free-camera-shadows";
    const std::filesystem::path runRoot = freshRunDirectory(baseRunId);
    const std::filesystem::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const std::filesystem::path scenePath = showroomDir / "scene.json";
    const std::filesystem::path assetRoot = showroomDir / "assets";
    const std::filesystem::path triangleExe(AR_TRIANGLE_EXECUTABLE);
    REQUIRE(std::filesystem::is_regular_file(scenePath));
    REQUIRE(std::filesystem::is_directory(assetRoot));
    REQUIRE(std::filesystem::is_regular_file(triangleExe));

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload directionalEnv{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};

    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting lighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};

    const auto projectWorldToScreenUv = [](const ar::render::StaticCamera& camera,
                                           const std::array<float, 3>& worldPoint,
                                           std::uint32_t width,
                                           std::uint32_t height) -> std::array<float, 2> {
        const auto view = ar::render::buildFrameView(camera, true);
        REQUIRE(view.has_value());
        const float inverseAspect = static_cast<float>(height) / static_cast<float>(width);
        auto clipFromWorld = view->clipFromWorld;
        for (std::size_t col = 0; col < 4; ++col) {
            clipFromWorld[col * 4] *= inverseAspect;
        }
        const float px = worldPoint[0];
        const float py = worldPoint[1];
        const float pz = worldPoint[2];
        const float cx = clipFromWorld[0] * px + clipFromWorld[4] * py + clipFromWorld[8] * pz +
                         clipFromWorld[12];
        const float cy = clipFromWorld[1] * px + clipFromWorld[5] * py + clipFromWorld[9] * pz +
                         clipFromWorld[13];
        const float cw = clipFromWorld[3] * px + clipFromWorld[7] * py + clipFromWorld[11] * pz +
                         clipFromWorld[15];
        REQUIRE(cw > 1e-4F);
        const float ndcX = cx / cw;
        const float ndcY = cy / cw;
        return {0.5F + 0.5F * ndcX, 0.5F - 0.5F * ndcY};
    };

    const auto samplePatchLuma = [](const render::FrameScreenshot& frame,
                                    const std::array<float, 2>& uv,
                                    int radius) -> float {
        REQUIRE(uv[0] > 0.02F);
        REQUIRE(uv[0] < 0.98F);
        REQUIRE(uv[1] > 0.02F);
        REQUIRE(uv[1] < 0.98F);
        const int width = static_cast<int>(frame.width);
        const int height = static_cast<int>(frame.height);
        const int cx = std::clamp(
            static_cast<int>(std::lround(uv[0] * static_cast<float>(width))),
            radius,
            width - 1 - radius);
        const int cy = std::clamp(
            static_cast<int>(std::lround(uv[1] * static_cast<float>(height))),
            radius,
            height - 1 - radius);
        double total = 0.0;
        int count = 0;
        for (int dy = -radius; dy <= radius; ++dy) {
            for (int dx = -radius; dx <= radius; ++dx) {
                const std::size_t offset = (static_cast<std::size_t>(cy + dy) * frame.width +
                                            static_cast<std::size_t>(cx + dx)) *
                                           4u;
                total += (static_cast<double>(frame.rgba[offset]) +
                          static_cast<double>(frame.rgba[offset + 1]) +
                          static_cast<double>(frame.rgba[offset + 2])) /
                         3.0;
                ++count;
            }
        }
        return static_cast<float>(total / static_cast<double>(count));
    };

    struct RoamingRun {
        ar::render::StaticCamera pose1Camera{};
        ar::render::StaticCamera pose2Camera{};
        render::FrameScreenshot pose0Initial;
        render::FrameScreenshot pose1NearPillar;
        render::FrameScreenshot pose2CulledPillar;
        render::FrameScreenshot pose2NoShadow;
        render::FrameScreenshot pose3Reset;
    };

    const auto runShowroomRoaming = [&](bool heapMode, const std::string& runId) -> RoamingRun {
        runtime::RuntimeConfig config;
        config.mode =
            heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableScreenshot = true;
        config.query.enableSetBinding = !heapMode;
        config.query.enableDescriptorHeap = heapMode;
        config.query.enableGBuffer = true;
        config.staticAssetRoot = assetRoot;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = indirectShaders;
        config.query.deferredLighting = lighting;
        config.window.emplace();
        config.window->width = 320;
        config.window->height = 180;
        config.window->visible = false;
        config.window->title =
            "AR free camera shadows " + runId + " " + std::to_string(GetCurrentProcessId());
        config.diagnostics.runId = runId;
        config.diagnostics.outputRoot = runRoot;

        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        CHECK((*session)->staticSceneUploadCount() == 1);
        REQUIRE((*session)->replaceEnvironment(directionalEnv, false));

        // Verify RuntimeSession input & cursor-mode bridge on hidden window.
        const auto sampledInput = (*session)->sampleWindowInput();
        REQUIRE(sampledInput.has_value());
        (*session)->finishFrameWithoutPresent();
        REQUIRE((*session)->setCursorMode(ar::platform::CursorMode::Normal));
        CHECK((*session)->cursorMode() == ar::platform::CursorMode::Normal);
        const auto rejectedDisabled = (*session)->setCursorMode(ar::platform::CursorMode::Disabled);
        REQUIRE_FALSE(rejectedDisabled.has_value());
        CHECK(rejectedDisabled.error().category == core::ErrorCategory::InvalidState);

        const auto initialCamera = (*session)->activeCamera();
        REQUIRE(initialCamera.has_value());
        auto controller = ar::render::FreeCameraController::create(*initialCamera);
        REQUIRE(controller.has_value());

        const auto capture = [&](render::FrameScreenshot& out) {
            auto status = (*session)->presentFrame(&out);
            INFO((status ? "" : status.error().message));
            REQUIRE(status.has_value());
            REQUIRE(*status == runtime::FrameStatus::Presented);
            REQUIRE(out.indirect.has_value());
            REQUIRE(out.gbuffer.size() == 3);
        };

        RoamingRun out;
        // Pose 0: showroom overview using controller's leveled initial camera so reset() returns
        // the exact bit-for-bit camera state.
        REQUIRE((*session)->setCamera(controller->camera()));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.pose0Initial);
        CHECK(out.pose0Initial.indirect->visible == 14u);

        // Pose 1: drive FreeCameraController beside left pillar (ID 3) looking down at floor
        // shadow.
        const auto stepMove = [&](const ar::render::FreeCameraInput& input, int steps) {
            ar::render::StaticCamera cam = controller->camera();
            for (int i = 0; i < steps; ++i) {
                cam = controller->update(input, 0.1F);
            }
            return cam;
        };
        ar::render::FreeCameraInput moveLeft{};
        moveLeft.moveLeft = true;
        moveLeft.sprint = true;
        (void)stepMove(moveLeft, 4);
        ar::render::FreeCameraInput moveFwd{};
        moveFwd.moveForward = true;
        moveFwd.sprint = true;
        (void)stepMove(moveFwd, 7);
        ar::render::FreeCameraInput moveUp{};
        moveUp.moveUp = true;
        (void)stepMove(moveUp, 3);
        ar::render::FreeCameraInput look1{};
        look1.lookActive = true;
        look1.lookDeltaX = -80.F;
        look1.lookDeltaY = 280.F;
        out.pose1Camera = controller->update(look1, 0.1F);
        REQUIRE((*session)->setCamera(out.pose1Camera));
        REQUIRE((*session)->activeCamera() == out.pose1Camera);
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.pose1NearPillar);

        // Pose 2: advance & yaw further left so left pillar (ID 3) leaves main camera frustum while
        // its shadow on the showroom floor remains visible.
        ar::render::FreeCameraInput stepFwd2{};
        stepFwd2.moveForward = true;
        (void)stepMove(stepFwd2, 2);
        (void)stepMove(moveUp, 2);
        ar::render::FreeCameraInput look2{};
        look2.lookActive = true;
        look2.lookDeltaX = -40.F;
        look2.lookDeltaY = 40.F;
        out.pose2Camera = controller->update(look2, 0.1F);
        REQUIRE((*session)->setCamera(out.pose2Camera));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.pose2CulledPillar);
        CHECK(
            std::ranges::find(out.pose2CulledPillar.indirect->drawnIds, 3u) ==
            out.pose2CulledPillar.indirect->drawnIds.end());

        // Compare same culled-pillar pose with shadows toggled off (zero re-upload).
        auto noShadowLight = ar::render::defaultDirectionalLight();
        noShadowLight.castShadows = false;
        REQUIRE((*session)->setDirectionalLight(noShadowLight));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.pose2NoShadow);

        // Re-enable shadows and reset FreeCameraController back to initial pose.
        REQUIRE((*session)->setDirectionalLight(ar::render::defaultDirectionalLight()));
        REQUIRE(controller->reset(*initialCamera));
        REQUIRE((*session)->setCamera(controller->camera()));
        CHECK((*session)->staticSceneUploadCount() == 1);
        capture(out.pose3Reset);
        const bool resetMatchesInitial = (out.pose3Reset.rgba == out.pose0Initial.rgba);
        CHECK(resetMatchesInitial);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
        CHECK((*session)->staticSceneUploadCount() == 1);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        bool sawValidationEnabled = false;
        bool sawHeapReady = false;
        bool sawSetReady = false;
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
            sawValidationEnabled |= (id == "rhi.validation.enabled");
            sawHeapReady |= (id == "rhi.binding.heap.ready");
            sawSetReady |= (id == "rhi.binding.set.ready");
        }
#ifdef _DEBUG
        CHECK(sawValidationEnabled);
#else
        (void)sawValidationEnabled;
#endif
        CHECK(sawHeapReady == heapMode);
        CHECK(sawSetReady == !heapMode);
        return out;
    };

    const RoamingRun setRun = runShowroomRoaming(false, "roam-set");
    const bool pose1Changed = (setRun.pose1NearPillar.rgba != setRun.pose0Initial.rgba);
    const bool pose2Changed = (setRun.pose2CulledPillar.rgba != setRun.pose1NearPillar.rgba);
    CHECK(pose1Changed);
    CHECK(pose2Changed);

    // Fixed world points on showroom floor (y = 0):
    // - pShadow (-3.42, 0, -2.07) lies inside left pillar ID 3's cast shadow.
    // - pLit    (-3.42, 0, -3.50) lies on open sunlit floor nearby.
    const std::array<float, 3> pShadow{-3.42F, 0.F, -2.07F};
    const std::array<float, 3> pLit{-3.42F, 0.F, -3.50F};

    const auto pose1ShadowUv = projectWorldToScreenUv(
        setRun.pose1Camera, pShadow, setRun.pose1NearPillar.width, setRun.pose1NearPillar.height);
    const auto pose1LitUv = projectWorldToScreenUv(
        setRun.pose1Camera, pLit, setRun.pose1NearPillar.width, setRun.pose1NearPillar.height);
    const auto pose2ShadowUv = projectWorldToScreenUv(
        setRun.pose2Camera,
        pShadow,
        setRun.pose2CulledPillar.width,
        setRun.pose2CulledPillar.height);
    const auto pose2LitUv = projectWorldToScreenUv(
        setRun.pose2Camera, pLit, setRun.pose2CulledPillar.width, setRun.pose2CulledPillar.height);

    const float pose1ShadowLuma = samplePatchLuma(setRun.pose1NearPillar, pose1ShadowUv, 2);
    const float pose1LitLuma = samplePatchLuma(setRun.pose1NearPillar, pose1LitUv, 2);
    const float pose2ShadowLuma = samplePatchLuma(setRun.pose2CulledPillar, pose2ShadowUv, 2);
    const float pose2LitLuma = samplePatchLuma(setRun.pose2CulledPillar, pose2LitUv, 2);
    const float pose2ShadowOffLuma = samplePatchLuma(setRun.pose2NoShadow, pose2ShadowUv, 2);
    const float pose2LitOffLuma = samplePatchLuma(setRun.pose2NoShadow, pose2LitUv, 2);

    // Shadow stays clearly visible even after left pillar ID 3 is culled in Pose 2, and the
    // sunlit world point stays consistent across viewpoints and shadow toggling.
    CHECK(pose1LitLuma > pose1ShadowLuma + 20.F);
    CHECK(pose2LitLuma > pose2ShadowLuma + 20.F);
    CHECK(pose2ShadowOffLuma > pose2ShadowLuma + 20.F);
    CHECK(std::abs(pose2LitOffLuma - pose2LitLuma) < 6.F);
    CHECK(std::abs(pose2LitLuma - pose1LitLuma) < 16.F);

    if (supportsHeap) {
        const RoamingRun heapRun = runShowroomRoaming(true, "roam-heap");
        const auto checkFrameParity = [](const render::FrameScreenshot& expected,
                                         const render::FrameScreenshot& actual) {
            CHECK(actual.width == expected.width);
            CHECK(actual.height == expected.height);
            const bool rgbaEqual = (actual.rgba == expected.rgba);
            CHECK(rgbaEqual);
            REQUIRE(expected.indirect.has_value());
            REQUIRE(actual.indirect.has_value());
            CHECK(actual.indirect->visible == expected.indirect->visible);
            CHECK(actual.indirect->drawnIds == expected.indirect->drawnIds);
        };
        checkFrameParity(setRun.pose0Initial, heapRun.pose0Initial);
        checkFrameParity(setRun.pose1NearPillar, heapRun.pose1NearPillar);
        checkFrameParity(setRun.pose2CulledPillar, heapRun.pose2CulledPillar);
        checkFrameParity(setRun.pose2NoShadow, heapRun.pose2NoShadow);
        checkFrameParity(setRun.pose3Reset, heapRun.pose3Reset);
    }

    // End-to-end ar_engine verification: zero mode flags render shadowed showroom (Set vs Heap),
    // and removed legacy/invalid flags return exit code 2 without creating diagnostics.
    const auto runEngineCli = [&](const std::wstring& args) -> DWORD {
        std::wstring cmdLine = L"\"" + triangleExe.wstring() + L"\" " + args;
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION proc{};
        REQUIRE(CreateProcessW(
            triangleExe.c_str(),
            cmdLine.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &startup,
            &proc));
        const DWORD waited = WaitForSingleObject(proc.hProcess, 45000);
        DWORD exitCode = 999;
        if (waited == WAIT_OBJECT_0) {
            REQUIRE(GetExitCodeProcess(proc.hProcess, &exitCode));
        } else {
            TerminateProcess(proc.hProcess, 1);
        }
        CloseHandle(proc.hThread);
        CloseHandle(proc.hProcess);
        REQUIRE(waited == WAIT_OBJECT_0);
        return exitCode;
    };

    const auto readFileBytes = [](const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        REQUIRE(input.good());
        return std::vector<char>(
            std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };

    const std::filesystem::path cliSetLogs = runRoot / "cli-set-logs";
    const std::filesystem::path cliSetPng = runRoot / "cli-set.png";
    CHECK(
        runEngineCli(
            L"--hidden --frames 2 --output \"" + cliSetLogs.wstring() + L"\" --screenshot \"" +
            cliSetPng.wstring() + L"\"") == 0u);
    const auto cliSetBytes = readFileBytes(cliSetPng);
    CHECK_FALSE(cliSetBytes.empty());

    if (supportsHeap) {
        const std::filesystem::path cliHeapLogs = runRoot / "cli-heap-logs";
        const std::filesystem::path cliHeapPng = runRoot / "cli-heap.png";
        CHECK(
            runEngineCli(
                L"--descriptor-heap --hidden --frames 2 --output \"" + cliHeapLogs.wstring() +
                L"\" --screenshot \"" + cliHeapPng.wstring() + L"\"") == 0u);
        const bool cliPngEqual = (readFileBytes(cliHeapPng) == cliSetBytes);
        CHECK(cliPngEqual);
    }

    // Legacy/invalid CLI combinations must return exit code 2 without creating diagnostics.
    const std::filesystem::path cliInvalidLogs = runRoot / "cli-invalid-logs";
    CHECK(
        runEngineCli(
            L"--showroom --hidden --frames 2 --output \"" + cliInvalidLogs.wstring() + L"\"") ==
        2u);
    CHECK(
        runEngineCli(
            L"--shadows --hidden --frames 2 --output \"" + cliInvalidLogs.wstring() + L"\"") == 2u);
    CHECK(runEngineCli(L"--hidden --output \"" + cliInvalidLogs.wstring() + L"\"") == 2u);
    CHECK_FALSE(std::filesystem::exists(cliInvalidLogs));
}

TEST_CASE(
    "6 debug display views, runtime exposure, Set/Heap OverlayDraw, observation presets, and GPU "
    "timestamps maintain parity and zero validation errors",
    "[sample-debug-views-and-overlay]") {
    using namespace ar;
    using Json = nlohmann::json;

    const auto shader = [](std::string_view name) {
        const auto path = std::filesystem::path(AR_TEST_SHADER_DIR) / name;
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        REQUIRE(size >= 20);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::filesystem::path runRoot = freshRunDirectory("sample-debug-views-and-overlay");
    const std::filesystem::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const std::filesystem::path scenePath = showroomDir / "scene.json";
    const std::filesystem::path assetRoot = showroomDir / "assets";
    REQUIRE(std::filesystem::is_regular_file(scenePath));
    REQUIRE(std::filesystem::is_directory(assetRoot));

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload directionalEnv{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};

    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting lighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};
    const render::OverlayShaders overlayShaders{
        shader("overlay.vert.spv"), shader("overlay.frag.spv")};

    // Build a deterministic 4x4 RGBA8 test font atlas (opaque white) and a green overlay quad in
    // the top-left corner [10..70, 10..40] with scissor [10..70, 10..40].
    render::OverlayFontAtlas fontAtlas{};
    fontAtlas.width = 4u;
    fontAtlas.height = 4u;
    fontAtlas.rgba.assign(4u * 4u * 4u, 255u);

    const auto makeOverlayQuad = [](float width, float height) -> render::OverlayDrawList {
        render::OverlayDrawList list{};
        list.displayWidth = width;
        list.displayHeight = height;
        // ABGR8 = 0xFF20E040 -> R=0x40, G=0xE0, B=0x20, A=0xFF (opaque bright green)
        constexpr std::uint32_t kGreenAbgr = 0xFF20E040u;
        list.vertices = {
            {10.F, 10.F, 0.F, 0.F, kGreenAbgr},
            {70.F, 10.F, 1.F, 0.F, kGreenAbgr},
            {70.F, 40.F, 1.F, 1.F, kGreenAbgr},
            {10.F, 40.F, 0.F, 1.F, kGreenAbgr},
        };
        list.indices = {0u, 1u, 2u, 0u, 2u, 3u};
        list.commands = {{0u, 6u, 0, 10, 10, 60u, 30u}};
        return list;
    };

    const auto sampleRgb = [](const render::FrameScreenshot& frame, float u, float v) {
        const auto x = std::clamp(
            static_cast<std::uint32_t>(u * static_cast<float>(frame.width)), 0u, frame.width - 1u);
        const auto y = std::clamp(
            static_cast<std::uint32_t>(v * static_cast<float>(frame.height)),
            0u,
            frame.height - 1u);
        const std::size_t idx = (static_cast<std::size_t>(y) * frame.width + x) * 4u;
        return std::array<float, 3>{
            static_cast<float>(frame.rgba[idx]),
            static_cast<float>(frame.rgba[idx + 1u]),
            static_cast<float>(frame.rgba[idx + 2u])};
    };

    struct DebugRun {
        std::array<render::FrameScreenshot, render::kDebugViewModeCount> views;
        render::FrameScreenshot brightFinal;
        render::FrameScreenshot withOverlay;
        render::FrameScreenshot afterPresetRestore;
        std::vector<render::GpuFrameTimings> timings;
    };

    const auto execute = [&](bool heapMode, const std::string& runId) -> DebugRun {
        runtime::RuntimeConfig config;
        config.mode =
            heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableScreenshot = true;
        config.query.enableSetBinding = !heapMode;
        config.query.enableDescriptorHeap = heapMode;
        config.query.enableGBuffer = true;
        config.staticAssetRoot = assetRoot;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = indirectShaders;
        config.query.deferredLighting = lighting;
        config.query.overlayShaders = overlayShaders;
        config.window.emplace();
        config.window->width = 320;
        config.window->height = 180;
        config.window->visible = false;
        config.window->title = "AR debug views " + runId;
        config.diagnostics.runId = runId;
        config.diagnostics.outputRoot = runRoot;

        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        REQUIRE((*session)->replaceEnvironment(directionalEnv, false));
        REQUIRE((*session)->uploadOverlayFont(fontAtlas));
        CHECK((*session)->activeInstanceCount() == 14u);
        CHECK((*session)->staticSceneUploadCount() == 1u);

        const auto present = [&](render::FrameScreenshot& dst,
                                 const render::OverlayDrawList* overlay = nullptr) {
            auto st = (*session)->presentFrame(&dst, overlay);
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };

        DebugRun out{};
        for (std::uint32_t m = 0u; m < render::kDebugViewModeCount; ++m) {
            const auto mode = static_cast<render::DebugViewMode>(m);
            REQUIRE((*session)->setDebugView(mode));
            CHECK((*session)->activeDebugView() == mode);
            present(out.views[m]);
        }

        // Runtime exposure EV update (+2.0 EV brightens Final view without re-uploading scene).
        REQUIRE((*session)->setDebugView(render::DebugViewMode::Final));
        REQUIRE((*session)->setExposureEV(2.0F));
        CHECK((*session)->activeExposureEV() == Catch::Approx(2.0F));
        present(out.brightFinal);

        // Save observation preset at (+2.0 EV, Final), mutate to BaseColor + -2.0 EV, then reload
        // preset and confirm exact pixel match with brightFinal.
        const auto presetPath = runRoot / (runId + "_preset.json");
        auto captured =
            (*session)->captureObservationSettings("bright-check", "showroom/scene.json");
        REQUIRE(captured.has_value());
        REQUIRE(runtime::saveObservationSettings(presetPath, *captured));

        REQUIRE((*session)->setExposureEV(-2.0F));
        REQUIRE((*session)->setDebugView(render::DebugViewMode::BaseColor));
        const auto reloaded = runtime::loadObservationSettings(presetPath, "showroom/scene.json");
        REQUIRE(reloaded.has_value());
        // Inject source-write failure on applyObservationSettings: camera, exposure, light, and
        // debug view must remain intact before retry succeeds.
        {
            const auto prevCam = (*session)->activeCamera();
            const auto prevLight = (*session)->activeDirectionalLight();
            const float prevEv = (*session)->activeExposureEV();
            const auto prevView = (*session)->activeDebugView();
            const std::uint64_t prevRev = (*session)->sceneContentRevision();
            runtime::detail::failNextDirectionalLightWriteForTesting(
                "injected preset light write failure");
            const auto failedPreset = (*session)->applyObservationSettings(*reloaded);
            REQUIRE_FALSE(failedPreset.has_value());
            CHECK(failedPreset.error().category == core::ErrorCategory::OutputFailed);
            CHECK(failedPreset.error().stage == core::ErrorStage::Output);
            CHECK((*session)->activeExposureEV() == Catch::Approx(prevEv));
            CHECK((*session)->activeDebugView() == prevView);
            CHECK((*session)->sceneContentRevision() == prevRev);
            REQUIRE(prevCam.has_value());
            REQUIRE((*session)->activeCamera().has_value());
            CHECK((*session)->activeCamera()->position == prevCam->position);
            REQUIRE(prevLight.has_value());
            REQUIRE((*session)->activeDirectionalLight().has_value());
            CHECK(
                (*session)->activeDirectionalLight()->intensity ==
                Catch::Approx(prevLight->intensity));
        }

        REQUIRE((*session)->applyObservationSettings(*reloaded));
        present(out.afterPresetRestore);
        const bool presetRestoredExact = (out.afterPresetRestore.rgba == out.brightFinal.rgba);
        CHECK(presetRestoredExact);

        // Reset exposure to 0 and render Overlay quad over Final view.
        REQUIRE((*session)->setExposureEV(0.F));
        const auto quad = makeOverlayQuad(320.F, 180.F);
        present(out.withOverlay, &quad);

        // Disabling shadows under injected source-write failure must NOT switch ShadowDepth view,
        // mutate activeDirectionalLight, bump contentRevision, or emit a success log; retry then
        // succeeds and falls back to Final.
        REQUIRE((*session)->setDebugView(render::DebugViewMode::ShadowDepth));
        auto noShadow = ar::render::defaultDirectionalLight();
        noShadow.castShadows = false;
        {
            const auto lightBefore = (*session)->activeDirectionalLight();
            const std::uint64_t revBefore = (*session)->sceneContentRevision();
            runtime::detail::failNextDirectionalLightWriteForTesting(
                "injected directional light write failure");
            const auto failedLight = (*session)->setDirectionalLight(noShadow);
            REQUIRE_FALSE(failedLight.has_value());
            CHECK(failedLight.error().category == core::ErrorCategory::OutputFailed);
            CHECK(failedLight.error().stage == core::ErrorStage::Output);
            CHECK((*session)->activeDebugView() == render::DebugViewMode::ShadowDepth);
            CHECK((*session)->sceneContentRevision() == revBefore);
            REQUIRE(lightBefore.has_value());
            REQUIRE((*session)->activeDirectionalLight().has_value());
            CHECK((*session)->activeDirectionalLight()->castShadows == lightBefore->castShadows);
        }
        const std::uint64_t revBeforeNoShadow = (*session)->sceneContentRevision();
        REQUIRE((*session)->setDirectionalLight(noShadow));
        CHECK((*session)->sceneContentRevision() == revBeforeNoShadow + 1u);
        // Repeating identical directional light must not bump contentRevision.
        REQUIRE((*session)->setDirectionalLight(noShadow));
        CHECK((*session)->sceneContentRevision() == revBeforeNoShadow + 1u);
        CHECK((*session)->activeDebugView() == render::DebugViewMode::Final);
        CHECK_FALSE((*session)->setDebugView(render::DebugViewMode::ShadowDepth).has_value());
        render::FrameScreenshot afterNoShadow;
        present(afterNoShadow);
        CHECK(afterNoShadow.width == 320u);
        CHECK((*session)->staticSceneUploadCount() == 1u);

        // Drain and harvest all completed GPU timestamp samples.
        auto timings = (*session)->drainCompletedGpuTimings();
        REQUIRE(timings.has_value());
        out.timings = std::move(*timings);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        std::size_t directionalLightLogCount = 0u;
        for (std::string line; std::getline(events, line);) {
            const auto entry = Json::parse(line);
            const auto id = entry.at("event_id").get<std::string>();
            INFO(entry.value("message", std::string{}));
            CHECK(id != "rhi.validation.error");
            if (id == "rhi.lighting.directional") {
                ++directionalLightLogCount;
            }
        }
        // 1 initial log from openStaticScene + 2 successful setDirectionalLight calls = 3;
        // the injected failure must not emit a success log.
        CHECK(directionalLightLogCount == 3u);
        return out;
    };

    const DebugRun setRun = execute(false, "debug-set");

    // 1. All 6 views produce distinct outputs.
    for (std::uint32_t a = 0u; a < render::kDebugViewModeCount; ++a) {
        for (std::uint32_t b = a + 1u; b < render::kDebugViewModeCount; ++b) {
            const bool distinct = (setRun.views[a].rgba != setRun.views[b].rgba);
            CHECK(distinct);
        }
    }

    // 2. Semantic spot checks on each view channel:
    // BaseColor: background corner black; copper sphere warm (R > B); pillar cool (B > R).
    const auto& baseImg = setRun.views[static_cast<std::size_t>(render::DebugViewMode::BaseColor)];
    const auto bgBase = sampleRgb(baseImg, 0.02F, 0.03F);
    CHECK(bgBase[0] == 0.F);
    CHECK(bgBase[1] == 0.F);
    CHECK(bgBase[2] == 0.F);
    const auto copperBase = sampleRgb(baseImg, 0.286F, 0.710F);
    const auto pillarBase = sampleRgb(baseImg, 0.251F, 0.382F);
    CHECK(copperBase[0] > copperBase[2] + 30.F);
    CHECK(pillarBase[2] > pillarBase[0] + 10.F);

    // MetallicRoughness: m=1.0 copper sphere has much higher R than m=0.0; r=0.90 sphere has higher
    // G than r=0.10.
    const auto& mrImg =
        setRun.views[static_cast<std::size_t>(render::DebugViewMode::MetallicRoughness)];
    const auto dielectricMr = sampleRgb(mrImg, 0.286F, 0.710F);
    const auto metallicMr = sampleRgb(mrImg, 0.714F, 0.710F);
    const auto smoothMr = sampleRgb(mrImg, 0.341F, 0.593F);
    const auto roughMr = sampleRgb(mrImg, 0.659F, 0.593F);
    CHECK(metallicMr[0] > dielectricMr[0] + 150.F);
    CHECK(roughMr[1] > smoothMr[1] + 80.F);

    // MainDepth (linearized Reverse-Z): near sphere is brighter than far back wall; background 0.
    const auto& depthImg = setRun.views[static_cast<std::size_t>(render::DebugViewMode::MainDepth)];
    const auto bgDepth = sampleRgb(depthImg, 0.02F, 0.03F);
    const auto wallDepth = sampleRgb(depthImg, 0.50F, 0.22F);
    const auto frontSphereDepth = sampleRgb(depthImg, 0.50F, 0.710F);
    CHECK(bgDepth[0] == 0.F);
    CHECK(frontSphereDepth[0] > wallDepth[0] + 10.F);

    // ShadowDepth (1:1 centered): center contains geometry values distinct from dark letterbox.
    const auto& shadowImg =
        setRun.views[static_cast<std::size_t>(render::DebugViewMode::ShadowDepth)];
    const auto letterbox = sampleRgb(shadowImg, 0.02F, 0.50F);
    const auto shadowCenter = sampleRgb(shadowImg, 0.50F, 0.50F);
    CHECK(shadowCenter[0] > letterbox[0] + 20.F);

    // Exposure +2 EV makes Final brighter than 0 EV on lit center sphere.
    const auto finalCenter = sampleRgb(
        setRun.views[static_cast<std::size_t>(render::DebugViewMode::Final)], 0.50F, 0.593F);
    const auto brightCenter = sampleRgb(setRun.brightFinal, 0.50F, 0.593F);
    CHECK(
        brightCenter[0] + brightCenter[1] + brightCenter[2] >
        finalCenter[0] + finalCenter[1] + finalCenter[2] + 30.F);

    // Overlay green quad visibly modifies [10..70, 10..40] while leaving bottom-right untouched.
    const auto overlayPixel = sampleRgb(setRun.withOverlay, 40.F / 320.F, 25.F / 180.F);
    const auto baseAtQuad = sampleRgb(
        setRun.views[static_cast<std::size_t>(render::DebugViewMode::Final)],
        40.F / 320.F,
        25.F / 180.F);
    CHECK(overlayPixel[1] > baseAtQuad[1] + 120.F);
    const auto overlayOutside = sampleRgb(setRun.withOverlay, 0.75F, 0.75F);
    const auto baseOutside = sampleRgb(
        setRun.views[static_cast<std::size_t>(render::DebugViewMode::Final)], 0.75F, 0.75F);
    CHECK(overlayOutside == baseOutside);

    // GPU Timestamps harvested for every submitted frame with monotonic frame numbers.
    REQUIRE(setRun.timings.size() >= 8u);
    for (std::size_t i = 0; i < setRun.timings.size(); ++i) {
        if (i > 0) {
            CHECK(setRun.timings[i].frameNumber > setRun.timings[i - 1].frameNumber);
        }
        if (setRun.timings[i].available) {
            REQUIRE(setRun.timings[i].totalGpuMs.has_value());
            CHECK(*setRun.timings[i].totalGpuMs >= 0.0);
            CHECK(setRun.timings[i].geometryMs.has_value());
            CHECK(setRun.timings[i].lightingMs.has_value());
            CHECK(setRun.timings[i].displayMs.has_value());
        } else {
            CHECK_FALSE(setRun.timings[i].unavailableReason.empty());
        }
    }

    // 3. Full Set vs Heap parity across all 6 debug views AND OverlayDraw!
    if (supportsHeap) {
        const DebugRun heapRun = execute(true, "debug-heap");
        for (std::uint32_t m = 0u; m < render::kDebugViewModeCount; ++m) {
            const bool viewEqual = (heapRun.views[m].rgba == setRun.views[m].rgba);
            CHECK(viewEqual);
        }
        const bool overlayEqual = (heapRun.withOverlay.rgba == setRun.withOverlay.rgba);
        CHECK(overlayEqual);
        const bool brightEqual = (heapRun.brightFinal.rgba == setRun.brightFinal.rgba);
        CHECK(brightEqual);
        CHECK(heapRun.timings.size() == setRun.timings.size());
    }
}

TEST_CASE(
    "four benchmark configurations (Set/Heap x CPU/GPU cull) produce identical visibility, "
    "zero-visible draws, overflow semantics, pixels, and frame-joined timings",
    "[sample-four-config-benchmark-parity]") {
    using namespace ar;
    using Json = nlohmann::json;

    const auto shader = [](std::string_view name) {
        const auto path = std::filesystem::path(AR_TEST_SHADER_DIR) / name;
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        REQUIRE(size >= 20);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::filesystem::path runRoot = freshRunDirectory("sample-four-config-benchmark-parity");
    const std::filesystem::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const std::filesystem::path scenePath = showroomDir / "scene.json";
    const std::filesystem::path assetRoot = showroomDir / "assets";
    REQUIRE(std::filesystem::is_regular_file(scenePath));
    REQUIRE(std::filesystem::is_directory(assetRoot));

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload directionalEnv{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};

    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::TriangleShaders indirectGraphics{
        shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")};
    const std::vector<std::uint32_t> indirectCompute = shader("static_indirect.comp.spv");
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting lighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};

    struct ParityRun {
        render::FrameScreenshot fullView;
        render::FrameScreenshot partialView;
        render::FrameScreenshot zeroView;
        std::vector<render::CpuFrameTimings> cpuSamples;
        std::vector<render::GpuFrameTimings> gpuSamples;
        rhi::PresentMode actualPresentMode = rhi::PresentMode::Fifo;
    };

    const auto executeConfig = [&](bool useHeap,
                                   render::StaticCullMode cullMode,
                                   std::uint32_t capacity,
                                   std::string runId) -> ParityRun {
        runtime::RuntimeConfig config;
        config.mode =
            useHeap ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.requestedApi = useHeap ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.createGraphicsDevice = true;
        config.query.enableDescriptorHeap = useHeap;
        config.query.enableSetBinding = !useHeap;
        config.query.enableGBuffer = true;
        config.query.enableScreenshot = true;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = runtime::StaticIndirectShaders{
            indirectGraphics,
            cullMode == render::StaticCullMode::GpuCompute ? indirectCompute
                                                           : std::vector<std::uint32_t>{},
            capacity,
            cullMode,
            nullptr,
            true};
        config.query.deferredLighting = lighting;
        config.staticAssetRoot = assetRoot;
        config.presentMode = rhi::PresentMode::Immediate;
        config.window.emplace();
        config.window->title = "AR Four-Config Parity";
        config.window->width = 320;
        config.window->height = 180;
        config.window->visible = false;
        config.diagnostics.outputRoot = runRoot;
        config.diagnostics.runId = runId;

        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        REQUIRE((*session)->replaceEnvironment(directionalEnv, false));

        ParityRun out{};
        out.actualPresentMode = (*session)->activePresentMode();

        const auto presentFrame = [&](render::FrameScreenshot* shot) {
            for (int attempt = 0; attempt < 8; ++attempt) {
                auto status = (*session)->presentFrame(shot);
                REQUIRE(status.has_value());
                if (*status == runtime::FrameStatus::Presented) {
                    out.cpuSamples.push_back((*session)->lastCpuTimings());
                    auto harvested = (*session)->takeCompletedGpuTimings();
                    out.gpuSamples.insert(out.gpuSamples.end(), harvested.begin(), harvested.end());
                    return;
                }
            }
            FAIL("frame did not present");
        };

        // 1. Initial Showroom camera: all 14 objects visible.
        const auto initialCamera = (*session)->activeCamera();
        REQUIRE(initialCamera.has_value());
        presentFrame(&out.fullView);

        // 2. Partial view: pan camera right so left pillar & spheres leave frustum.
        render::StaticCamera partialCam = *initialCamera;
        partialCam.position = {3.2F, 1.8F, 2.0F};
        // Rotate yaw -35 deg around Y (looking right).
        constexpr float partialYaw = -0.610865F;
        partialCam.orientation = {
            0.F, std::sin(partialYaw * 0.5F), 0.F, std::cos(partialYaw * 0.5F)};
        REQUIRE((*session)->setCamera(partialCam));
        presentFrame(&out.partialView);

        // 3. Zero-visible view: turn 180 degrees away from all Showroom geometry.
        render::StaticCamera zeroCam = *initialCamera;
        zeroCam.position = {0.F, 2.2F, 8.0F};
        zeroCam.orientation = {0.F, 1.F, 0.F, 0.F}; // 180 deg around Y (looking +Z)
        REQUIRE((*session)->setCamera(zeroCam));
        presentFrame(&out.zeroView);

        // 4. Non-capture timing frames (verifies async count readback + frameNumber join).
        REQUIRE((*session)->setCamera(*initialCamera));
        for (int i = 0; i < 3; ++i) {
            presentFrame(nullptr);
        }

        auto drained = (*session)->drainCompletedGpuTimings();
        REQUIRE(drained.has_value());
        out.gpuSamples.insert(out.gpuSamples.end(), drained->begin(), drained->end());

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        for (std::string line; std::getline(events, line);) {
            const auto entry = Json::parse(line);
            const auto id = entry.at("event_id").get<std::string>();
            INFO(entry.value("message", std::string{}));
            CHECK(id != "rhi.validation.error");
        }
        return out;
    };

    const ParityRun setCpu =
        executeConfig(false, render::StaticCullMode::CpuFrustum, UINT32_MAX, "set-cpu");
    const ParityRun setGpu =
        executeConfig(false, render::StaticCullMode::GpuCompute, UINT32_MAX, "set-gpu");

    const auto checkRunBasics = [](const ParityRun& run, render::StaticCullMode mode) {
        REQUIRE(run.fullView.indirect.has_value());
        REQUIRE(run.partialView.indirect.has_value());
        REQUIRE(run.zeroView.indirect.has_value());
        CHECK(run.fullView.indirect->visible == 14u);
        CHECK(run.fullView.indirect->drawnIds.size() == 14u);
        CHECK(run.partialView.indirect->visible > 0u);
        CHECK(run.partialView.indirect->visible < 14u);
        CHECK(run.partialView.indirect->drawnIds.size() == run.partialView.indirect->visible);
        CHECK(run.zeroView.indirect->visible == 0u);
        CHECK(run.zeroView.indirect->drawnIds.empty());

        REQUIRE(run.cpuSamples.size() == 6u);
        REQUIRE(run.gpuSamples.size() == 6u);
        for (std::size_t i = 0; i < 6u; ++i) {
            CHECK(run.cpuSamples[i].frameNumber == i + 1u);
            CHECK(run.gpuSamples[i].frameNumber == i + 1u);
            CHECK(run.cpuSamples[i].recordSubmitMs >= 0.0);
            CHECK(run.cpuSamples[i].totalCpuMs >= run.cpuSamples[i].recordSubmitMs);
            if (mode == render::StaticCullMode::CpuFrustum) {
                REQUIRE(run.cpuSamples[i].cullMs.has_value());
                CHECK(*run.cpuSamples[i].cullMs >= 0.0);
                CHECK(run.cpuSamples[i].visibleCount.has_value());
                CHECK_FALSE(run.gpuSamples[i].cullMs.has_value());
            } else {
                CHECK_FALSE(run.cpuSamples[i].cullMs.has_value());
                REQUIRE(run.gpuSamples[i].visibleCount.has_value());
                if (run.gpuSamples[i].available) {
                    REQUIRE(run.gpuSamples[i].cullMs.has_value());
                    CHECK(*run.gpuSamples[i].cullMs >= 0.0);
                }
            }
        }
        // Frame 3 was zero-visible; verify reported count matches 0!
        if (mode == render::StaticCullMode::CpuFrustum) {
            CHECK(run.cpuSamples[2].visibleCount == 0u);
            CHECK(run.cpuSamples[2].drawCount == 0u);
            CHECK(run.cpuSamples[0].visibleCount == 14u);
        } else {
            CHECK(run.gpuSamples[2].visibleCount == 0u);
            CHECK(run.gpuSamples[2].drawCount == 0u);
            CHECK(run.gpuSamples[0].visibleCount == 14u);
        }
    };

    checkRunBasics(setCpu, render::StaticCullMode::CpuFrustum);
    checkRunBasics(setGpu, render::StaticCullMode::GpuCompute);

    // Exact Set+CPU vs Set+GPU parity (visibility + pixel-for-pixel identical output).
    CHECK(setCpu.fullView.indirect->drawnIds == setGpu.fullView.indirect->drawnIds);
    CHECK(setCpu.partialView.indirect->drawnIds == setGpu.partialView.indirect->drawnIds);
    CHECK(setCpu.zeroView.indirect->drawnIds == setGpu.zeroView.indirect->drawnIds);
    CHECK(setCpu.fullView.rgba == setGpu.fullView.rgba);
    CHECK(setCpu.partialView.rgba == setGpu.partialView.rgba);
    CHECK(setCpu.zeroView.rgba == setGpu.zeroView.rgba);

    // Capacity overflow parity: both CPU and GPU report visible=14, drawCount=5, overflowed=true.
    const ParityRun capCpu =
        executeConfig(false, render::StaticCullMode::CpuFrustum, 5u, "cap-set-cpu");
    const ParityRun capGpu =
        executeConfig(false, render::StaticCullMode::GpuCompute, 5u, "cap-set-gpu");
    REQUIRE(capCpu.fullView.indirect.has_value());
    REQUIRE(capGpu.fullView.indirect.has_value());
    CHECK(capCpu.fullView.indirect->visible == 14u);
    CHECK(capCpu.fullView.indirect->drawnIds.size() == 5u);
    CHECK(capCpu.cpuSamples[0].overflowed);
    CHECK(capGpu.fullView.indirect->visible == 14u);
    CHECK(capGpu.fullView.indirect->drawnIds.size() == 5u);
    CHECK(capGpu.gpuSamples[0].overflowed);

    if (supportsHeap) {
        const ParityRun heapCpu =
            executeConfig(true, render::StaticCullMode::CpuFrustum, UINT32_MAX, "heap-cpu");
        const ParityRun heapGpu =
            executeConfig(true, render::StaticCullMode::GpuCompute, UINT32_MAX, "heap-gpu");
        checkRunBasics(heapCpu, render::StaticCullMode::CpuFrustum);
        checkRunBasics(heapGpu, render::StaticCullMode::GpuCompute);

        CHECK(heapCpu.fullView.indirect->drawnIds == setGpu.fullView.indirect->drawnIds);
        CHECK(heapCpu.partialView.indirect->drawnIds == setGpu.partialView.indirect->drawnIds);
        CHECK(heapCpu.zeroView.indirect->drawnIds == setGpu.zeroView.indirect->drawnIds);
        CHECK(heapGpu.fullView.indirect->drawnIds == setGpu.fullView.indirect->drawnIds);
        CHECK(heapGpu.partialView.indirect->drawnIds == setGpu.partialView.indirect->drawnIds);
        CHECK(heapGpu.zeroView.indirect->drawnIds == setGpu.zeroView.indirect->drawnIds);

        CHECK(heapCpu.fullView.rgba == setGpu.fullView.rgba);
        CHECK(heapCpu.partialView.rgba == setGpu.partialView.rgba);
        CHECK(heapCpu.zeroView.rgba == setGpu.zeroView.rgba);
        CHECK(heapGpu.fullView.rgba == setGpu.fullView.rgba);
        CHECK(heapGpu.partialView.rgba == setGpu.partialView.rgba);
        CHECK(heapGpu.zeroView.rgba == setGpu.zeroView.rgba);
    }
}

TEST_CASE(
    "Overlay texture registry handles capacity, generations, 3-size mapping, and ViewportColor "
    "PresentationGraph",
    "[rhi-overlay-texture-registry]") {
    using namespace render;
    using render::test_support::OverlayTextureRegistry;

    // 1. Symmetric 64-bit OverlayTextureId packing/unpacking.
    constexpr OverlayTextureId sampleId{42u, 0x12345678u};
    STATIC_REQUIRE(sampleId.valid());
    STATIC_REQUIRE(unpackOverlayTextureId(packOverlayTextureId(sampleId)) == sampleId);
    STATIC_REQUIRE(!OverlayTextureId{}.valid());

    // 2. Registry capacity (64 logical: 0=font, 1=viewport x2 slots, 2..63=62 user textures).
    OverlayTextureRegistry registry{};
    CHECK_FALSE(registry.resolve(kFontOverlayTextureId, 0u).has_value());
    registry.setFontReady(true);
    const auto fontResolved = registry.resolve(kFontOverlayTextureId, 0u);
    REQUIRE(fontResolved.has_value());
    CHECK(fontResolved->physicalSlot == OverlayTextureRegistry::kPhysicalFontSlot);
    CHECK(fontResolved->decodeTexelSrgb);
    CHECK_FALSE(registry.resolve(OverlayTextureId{0u, 2u}, 0u).has_value());

    // Viewport generation & frame-slot physical mapping + sRGB hardware decode flag.
    CHECK_FALSE(registry.viewportTextureId().valid());
    registry.setViewportState(7u, true, true);
    const OverlayTextureId vpId = registry.viewportTextureId();
    REQUIRE(vpId == OverlayTextureId{kOverlayViewportTextureIndex, 7u});
    const auto vpSlot0 = registry.resolve(vpId, 0u);
    const auto vpSlot1 = registry.resolve(vpId, 1u);
    REQUIRE(vpSlot0.has_value());
    REQUIRE(vpSlot1.has_value());
    CHECK(vpSlot0->physicalSlot == OverlayTextureRegistry::kPhysicalViewportSlotBase);
    CHECK(vpSlot1->physicalSlot == OverlayTextureRegistry::kPhysicalViewportSlotBase + 1u);
    CHECK_FALSE(vpSlot0->decodeTexelSrgb); // Hardware sRGB attachment already decodes on sample.
    CHECK_FALSE(
        registry.resolve(OverlayTextureId{kOverlayViewportTextureIndex, 6u}, 0u).has_value());
    registry.setViewportState(8u, true, false); // UNORM fallback needs shader sRGB decode.
    const auto vpUnorm = registry.resolve(registry.viewportTextureId(), 0u);
    REQUIRE(vpUnorm.has_value());
    CHECK(vpUnorm->decodeTexelSrgb);
    CHECK_FALSE(registry.resolve(vpId, 0u).has_value()); // Previous generation now stale.

    // Fill all 62 user slots, verify 63rd rejects cleanly, release & reallocate bumps generation.
    std::vector<OverlayTextureId> allocated;
    allocated.reserve(kOverlayUserTextureCapacity);
    for (std::uint32_t i = 0u; i < kOverlayUserTextureCapacity; ++i) {
        auto id = registry.allocateUser((i % 2u) == 0u);
        REQUIRE(id.has_value());
        allocated.push_back(*id);
    }
    CHECK(registry.activeUserCount() == kOverlayUserTextureCapacity);
    const auto overCap = registry.allocateUser(true);
    REQUIRE_FALSE(overCap.has_value());
    CHECK(overCap.error().category == core::ErrorCategory::InvalidState);

    const OverlayTextureId oldFirst = allocated[0];
    REQUIRE(registry.releaseUser(oldFirst).has_value());
    CHECK_FALSE(registry.resolve(oldFirst, 0u).has_value());
    CHECK_FALSE(registry.releaseUser(oldFirst).has_value());

    const auto reused = registry.allocateUser(false);
    REQUIRE(reused.has_value());
    CHECK(reused->index == oldFirst.index);
    CHECK(reused->generation == oldFirst.generation + 1u);
    const auto reusedResolved = registry.resolve(*reused, 0u);
    REQUIRE(reusedResolved.has_value());
    CHECK_FALSE(reusedResolved->decodeTexelSrgb);
    CHECK_FALSE(registry.resolve(oldFirst, 0u).has_value());

    // 3. Three-size viewport coordinate mapping (logical panel -> pixel render extent -> pick).
    const ViewportRect panel{120.F, 40.F, 640.F, 360.F};
    const ViewportRequest extent150 = computeViewportRenderExtent(panel, 1.5F, 1.5F);
    CHECK(extent150 == ViewportRequest{960u, 540u});
    CHECK(computeViewportRenderExtent({0.F, 0.F, 0.F, 360.F}, 1.F, 1.F) == ViewportRequest{0u, 0u});
    CHECK(
        computeViewportRenderExtent({0.F, 0.F, -10.F, 100.F}, 1.F, 1.F) == ViewportRequest{0u, 0u});
    CHECK(
        computeViewportRenderExtent({0.F, 0.F, 10000.F, 5000.F}, 2.F, 2.F, 4096u) ==
        ViewportRequest{4096u, 4096u});

    const auto centerPx = mapPanelPointToViewportPixel(440.F, 220.F, panel, extent150);
    REQUIRE(centerPx.has_value());
    CHECK((*centerPx)[0] == Catch::Approx(480.F));
    CHECK((*centerPx)[1] == Catch::Approx(270.F));
    CHECK_FALSE(mapPanelPointToViewportPixel(119.F, 220.F, panel, extent150).has_value());
    CHECK_FALSE(mapPanelPointToViewportPixel(760.F, 220.F, panel, extent150).has_value());
    CHECK_FALSE(mapPanelPointToViewportPixel(440.F, 220.F, panel, {0u, 0u}).has_value());
}

TEST_CASE(
    "Offscreen ViewportResources, multi-texture OverlayDraw, and in-flight retirement match across "
    "Set and Heap",
    "[sample-offscreen-viewport-parity]") {
    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::string baseRunId = "sample-offscreen-viewport-parity";
    const std::filesystem::path runRoot = freshRunDirectory(baseRunId);
    const std::filesystem::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const std::filesystem::path scenePath = showroomDir / "scene.json";
    const std::filesystem::path assetRoot = showroomDir / "assets";

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload env{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};
    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting lighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};
    const render::OverlayShaders overlayShaders{
        shader("overlay.vert.spv"), shader("overlay.frag.spv")};

    render::OverlayFontAtlas fontAtlas{};
    fontAtlas.width = 4u;
    fontAtlas.height = 4u;
    fontAtlas.rgba.assign(4u * 4u * 4u, 255u);

    const auto makeSolidTex = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        render::OverlayTextureDesc desc{};
        desc.width = 4u;
        desc.height = 4u;
        desc.srgb = true;
        desc.rgba.resize(4u * 4u * 4u);
        for (std::size_t i = 0u; i < desc.rgba.size(); i += 4u) {
            desc.rgba[i] = r;
            desc.rgba[i + 1u] = g;
            desc.rgba[i + 2u] = b;
            desc.rgba[i + 3u] = 255u;
        }
        return desc;
    };

    const auto addQuad = [](render::OverlayDrawList& list,
                            float x0,
                            float y0,
                            float x1,
                            float y1,
                            std::uint32_t abgr,
                            render::OverlayTextureId tex) {
        const auto baseV = static_cast<std::int32_t>(list.vertices.size());
        const auto baseI = static_cast<std::uint32_t>(list.indices.size());
        list.vertices.push_back({x0, y0, 0.F, 0.F, abgr});
        list.vertices.push_back({x1, y0, 1.F, 0.F, abgr});
        list.vertices.push_back({x1, y1, 1.F, 1.F, abgr});
        list.vertices.push_back({x0, y1, 0.F, 1.F, abgr});
        list.indices.push_back(0u);
        list.indices.push_back(1u);
        list.indices.push_back(2u);
        list.indices.push_back(0u);
        list.indices.push_back(2u);
        list.indices.push_back(3u);
        render::OverlayDrawCommand cmd{};
        cmd.indexOffset = baseI;
        cmd.indexCount = 6u;
        cmd.vertexOffset = baseV;
        cmd.clipX = static_cast<std::int32_t>(x0);
        cmd.clipY = static_cast<std::int32_t>(y0);
        cmd.clipWidth = static_cast<std::uint32_t>(x1 - x0);
        cmd.clipHeight = static_cast<std::uint32_t>(y1 - y0);
        cmd.texture = tex;
        list.commands.push_back(cmd);
    };

    const auto pixelAt =
        [](const render::FrameScreenshot& frame, std::uint32_t x, std::uint32_t y) {
            const std::size_t idx = (static_cast<std::size_t>(y) * frame.width + x) * 4u;
            return std::array<int, 3>{
                static_cast<int>(frame.rgba[idx]),
                static_cast<int>(frame.rgba[idx + 1u]),
                static_cast<int>(frame.rgba[idx + 2u])};
        };

    struct OffscreenRun {
        render::FrameScreenshot directBase;
        render::FrameScreenshot offscreenSameSize;
        render::FrameScreenshot multiTexFrame;
        render::FrameScreenshot collapsedFrame;
        render::FrameScreenshot restoredFrame;
        render::FrameScreenshot f11Direct;
    };

    const auto runPath = [&](bool heapMode, const std::string& runId) -> OffscreenRun {
        runtime::RuntimeConfig config;
        config.mode =
            heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableScreenshot = true;
        config.query.enableSetBinding = !heapMode;
        config.query.enableDescriptorHeap = heapMode;
        config.query.enableGBuffer = true;
        config.staticAssetRoot = assetRoot;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = indirectShaders;
        config.query.deferredLighting = lighting;
        config.query.overlayShaders = overlayShaders;
        config.window.emplace();
        config.window->width = 320;
        config.window->height = 180;
        config.window->visible = false;
        config.window->title =
            "AR offscreen viewport " + runId + " " + std::to_string(GetCurrentProcessId());
        config.diagnostics.runId = runId;
        config.diagnostics.outputRoot = runRoot;

        auto session = runtime::RuntimeSession::start(config);
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        REQUIRE((*session)->replaceEnvironment(env, false));
        REQUIRE((*session)->uploadOverlayFont(fontAtlas));

        const auto presentCap = [&](render::FrameScreenshot& dst,
                                    const render::OverlayDrawList* overlay = nullptr) {
            auto st = (*session)->presentFrame(&dst, overlay);
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };
        const auto presentNoWait = [&](const render::OverlayDrawList* overlay = nullptr) {
            auto st = (*session)->presentFrame(nullptr, overlay);
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };

        OffscreenRun out{};
        // 1. Direct mode baseline at 320x180.
        presentCap(out.directBase);

        // 2. Switch to EditorViewport at identical 320x180: full-screen Scene View quad must match
        //    Direct baseline within <= 1/255 per channel (proving zero double gamma / tone map).
        REQUIRE((*session)->setSceneOutputMode(render::SceneOutputMode::EditorViewport));
        auto vpSnap = (*session)->configureViewport({320u, 180u});
        REQUIRE(vpSnap.has_value());
        REQUIRE(vpSnap->available);
        REQUIRE(vpSnap->texture.valid());

        render::OverlayDrawList fullViewportQuad{320.F, 180.F, {}, {}, {}};
        addQuad(fullViewportQuad, 0.F, 0.F, 320.F, 180.F, 0xFFFFFFFFu, vpSnap->texture);
        presentCap(out.offscreenSameSize, &fullViewportQuad);

        REQUIRE(out.offscreenSameSize.rgba.size() == out.directBase.rgba.size());
        int maxColorDiff = 0;
        for (std::size_t i = 0u; i < out.directBase.rgba.size(); ++i) {
            const int d = std::abs(
                static_cast<int>(out.offscreenSameSize.rgba[i]) -
                static_cast<int>(out.directBase.rgba[i]));
            maxColorDiff = (std::max)(maxColorDiff, d);
        }
        CHECK(maxColorDiff <= 1);
        REQUIRE(out.offscreenSameSize.gbuffer.size() == out.directBase.gbuffer.size());

        // 3. Multi-texture OverlayDraw: register red + green user textures, draw alongside viewport
        //    and font quad; verify distinct sampled colors, stale ID rejection, and capacity cap.
        auto redTex = (*session)->registerOverlayTexture(makeSolidTex(230u, 30u, 20u));
        auto greenTex = (*session)->registerOverlayTexture(makeSolidTex(25u, 220u, 45u));
        REQUIRE(redTex.has_value());
        REQUIRE(greenTex.has_value());

        render::OverlayDrawList multiList{320.F, 180.F, {}, {}, {}};
        addQuad(multiList, 0.F, 0.F, 320.F, 180.F, 0xFFFFFFFFu, vpSnap->texture);
        addQuad(multiList, 8.F, 8.F, 56.F, 56.F, 0xFFFFFFFFu, *redTex);
        addQuad(multiList, 64.F, 8.F, 112.F, 56.F, 0xFFFFFFFFu, *greenTex);
        addQuad(multiList, 120.F, 8.F, 168.F, 56.F, 0xFFE0A020u, render::kFontOverlayTextureId);
        presentCap(out.multiTexFrame, &multiList);

        const auto redPx = pixelAt(out.multiTexFrame, 32u, 32u);
        const auto greenPx = pixelAt(out.multiTexFrame, 88u, 32u);
        const auto blueFontPx = pixelAt(out.multiTexFrame, 144u, 32u);
        CHECK(redPx[0] > 210);
        CHECK(redPx[1] < 50);
        CHECK(greenPx[1] > 200);
        CHECK(greenPx[0] < 45);
        CHECK(blueFontPx[2] > 200);

        // Unregister redTex -> drawing with stale redTex ID is cleanly rejected without failing
        // subsequent valid frames.
        REQUIRE((*session)->unregisterOverlayTexture(*redTex));
        render::OverlayDrawList staleList{320.F, 180.F, {}, {}, {}};
        addQuad(staleList, 8.F, 8.F, 56.F, 56.F, 0xFFFFFFFFu, *redTex);
        const auto staleStatus = (*session)->presentFrame(nullptr, &staleList);
        REQUIRE_FALSE(staleStatus.has_value());
        CHECK(staleStatus.error().category == core::ErrorCategory::InvalidArguments);

        // Fill remaining user texture capacity and verify over-capacity registration fails cleanly.
        std::vector<render::OverlayTextureId> filler;
        for (std::uint32_t i = 0u; i < render::kOverlayUserTextureCapacity - 1u; ++i) {
            auto id = (*session)->registerOverlayTexture(makeSolidTex(100u, 100u, 100u));
            REQUIRE(id.has_value());
            filler.push_back(*id);
        }
        const auto overCap = (*session)->registerOverlayTexture(makeSolidTex(100u, 100u, 100u));
        REQUIRE_FALSE(overCap.has_value());
        for (const auto id : filler) {
            REQUIRE((*session)->unregisterOverlayTexture(id));
        }
        REQUIRE((*session)->unregisterOverlayTexture(*greenTex));

        // 4. In-flight continuous drag-resize (no screenshot stall between frames!), collapse to
        //    0x0, restore, F11 Direct toggle, back to EditorViewport, and window resize.
        presentNoWait(&fullViewportQuad); // Frame slot A in-flight with 320x180
        for (const auto [w, h] : std::array<std::pair<std::uint32_t, std::uint32_t>, 3>{
                 {{448u, 252u}, {256u, 144u}, {384u, 216u}}}) {
            auto nextSnap = (*session)->configureViewport({w, h});
            REQUIRE(nextSnap.has_value());
            REQUIRE(nextSnap->available);
            CHECK(nextSnap->generation > vpSnap->generation);
            vpSnap = nextSnap;
            render::OverlayDrawList dragQuad{320.F, 180.F, {}, {}, {}};
            addQuad(dragQuad, 16.F, 16.F, 304.F, 164.F, 0xFFFFFFFFu, vpSnap->texture);
            presentNoWait(&dragQuad);
        }

        // Collapse to 0x0 while previous viewport frame is still in-flight!
        auto collapsedSnap = (*session)->configureViewport({0u, 0u});
        REQUIRE(collapsedSnap.has_value());
        CHECK_FALSE(collapsedSnap->available);
        CHECK_FALSE(collapsedSnap->texture.valid());
        render::OverlayDrawList fontOnlyList{320.F, 180.F, {}, {}, {}};
        addQuad(fontOnlyList, 20.F, 20.F, 80.F, 60.F, 0xFF30D040u, render::kFontOverlayTextureId);
        presentCap(out.collapsedFrame, &fontOnlyList);
        const auto collapsedQuadPx = pixelAt(out.collapsedFrame, 50u, 40u);
        CHECK(collapsedQuadPx[1] > 180);

        // Restore to 320x180 and draw Scene View again.
        auto restoredSnap = (*session)->configureViewport({320u, 180u});
        REQUIRE(restoredSnap.has_value());
        REQUIRE(restoredSnap->available);
        render::OverlayDrawList restoredQuad{320.F, 180.F, {}, {}, {}};
        addQuad(restoredQuad, 0.F, 0.F, 320.F, 180.F, 0xFFFFFFFFu, restoredSnap->texture);
        presentCap(out.restoredFrame, &restoredQuad);
        CHECK(out.restoredFrame.rgba == out.offscreenSameSize.rgba);

        // F11 toggle to Direct while previous EditorViewport frame is in-flight, then back.
        presentNoWait(&restoredQuad);
        REQUIRE((*session)->setSceneOutputMode(render::SceneOutputMode::Direct));
        presentCap(out.f11Direct);
        CHECK(out.f11Direct.rgba == out.directBase.rgba);

        // Toggle back to EditorViewport and resize the outer swapchain window.
        REQUIRE((*session)->setSceneOutputMode(render::SceneOutputMode::EditorViewport));
        const std::wstring title(config.window->title.begin(), config.window->title.end());
        const HWND window = FindWindowW(nullptr, title.c_str());
        REQUIRE(window != nullptr);
        REQUIRE(SetWindowPos(
            window, nullptr, 0, 0, 440, 260, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        render::OverlayDrawList resizedUi{440.F, 260.F, {}, {}, {}};
        addQuad(resizedUi, 10.F, 10.F, 330.F, 190.F, 0xFFFFFFFFu, restoredSnap->texture);
        presentNoWait(&resizedUi);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
        }
        return out;
    };

    const OffscreenRun setRun = runPath(false, "set");
    if (supportsHeap) {
        const OffscreenRun heapRun = runPath(true, "heap");
        CHECK(heapRun.directBase.rgba == setRun.directBase.rgba);
        CHECK(heapRun.offscreenSameSize.rgba == setRun.offscreenSameSize.rgba);
        CHECK(heapRun.multiTexFrame.rgba == setRun.multiTexFrame.rgba);
        CHECK(heapRun.collapsedFrame.rgba == setRun.collapsedFrame.rgba);
        CHECK(heapRun.restoredFrame.rgba == setRun.restoredFrame.rgba);
        CHECK(heapRun.f11Direct.rgba == setRun.f11Direct.rgba);
    }
}

TEST_CASE(
    "Clear-only presentation produces identical pixels across consecutive frames",
    "[sample-resize]") {
    runtime::RuntimeConfig config;
    config.mode = runtime::QueryMode::Development;
    config.query.requestedApi = rhi::makeApiVersion(1, 3);
    config.query.createGraphicsDevice = true;
    config.query.enableScreenshot = true;
    config.shaderDirectory = std::filesystem::path(AR_TEST_SHADER_DIR);
    config.window = ar::platform::WindowConfig{128, 80, "AR clear frame consistency", false};
    const auto& build = core::buildInfo();
    const auto root = freshRunDirectory("clear-frame-consistency");
    auto diagnostics = core::DiagnosticSession::create(
        {root, "clear-frame-consistency"},
        {build.buildId, build.inputHash, build.configuration, build.source});
    REQUIRE(diagnostics);
    runtime::detail::FrameCoordinator window;
    REQUIRE(window.openWindow(config, config.query));
    std::vector<std::uint8_t> firstFramePixels;
    {
        auto modern = runtime::detail::RuntimeRenderer::open(config, config.query, **diagnostics);
        REQUIRE(modern);
        for (int frame = 0; frame < 4; ++frame) {
            render::FrameScreenshot image;
            runtime::detail::FrameParams params;
            params.width = 128;
            params.height = 80;
            params.screenshot = &image;
            REQUIRE((*modern)->presentFrame(params));
            if (frame == 0) {
                firstFramePixels = image.rgba;
            } else {
                CHECK(std::ranges::equal(image.rgba, firstFramePixels));
            }
        }
        REQUIRE((*modern)->close().resourcesReleased);
    }
    REQUIRE(firstFramePixels.size() == 128u * 80u * 4u);
    CHECK(firstFramePixels[(40u * 128u + 64u) * 4u + 3u] == 255u);
    CHECK(firstFramePixels[(40u * 128u + 64u) * 4u] == firstFramePixels[0]);
    window.closeWindow({});
    diagnostics->reset();
    std::ifstream events(root / "clear-frame-consistency" / "events.jsonl");
    REQUIRE(events);
    for (std::string line; std::getline(events, line);) {
        CHECK(Json::parse(line).at("event_id") != "rhi.validation.error");
    }
}

TEST_CASE(
    "Post-submit present OutOfDate and fatal errors retire submitted capture safely without "
    "pre-submit rollback or leaks",
    "[sample-resize]") {
    runtime::RuntimeConfig config;
    config.mode = runtime::QueryMode::Development;
    config.query.requestedApi = rhi::makeApiVersion(1, 3);
    config.query.createGraphicsDevice = true;
    config.query.enableScreenshot = true;
    config.shaderDirectory = std::filesystem::path(AR_TEST_SHADER_DIR);
    config.window = ar::platform::WindowConfig{128, 80, "AR post-submit present faults", false};
    const auto& build = core::buildInfo();
    const auto root = freshRunDirectory("post-submit-present-faults");
    auto diagnostics = core::DiagnosticSession::create(
        {root, "post-submit-present-faults"},
        {build.buildId, build.inputHash, build.configuration, build.source});
    REQUIRE(diagnostics);
    runtime::detail::FrameCoordinator window;
    REQUIRE(window.openWindow(config, config.query));
    {
        auto modern = runtime::detail::RuntimeRenderer::open(config, config.query, **diagnostics);
        REQUIRE(modern);

        runtime::detail::FrameParams params;
        params.width = 128;
        params.height = 80;

        // Baseline presented frame with screenshot capture.
        render::FrameScreenshot baseline;
        params.screenshot = &baseline;
        auto baseStatus = (*modern)->presentFrame(params);
        REQUIRE(baseStatus.has_value());
        CHECK(*baseStatus == render::PresentStatus::Presented);
        REQUIRE(baseline.rgba.size() == 128u * 80u * 4u);

        // 1. Post-submit recoverable OutOfDate with an active CaptureTicket:
        //    must return Retry (never mark swapchainUnrecoverable), retire the submitted capture
        //    buffer safely via RetireQueue, and recover across subsequent frames and captures.
        render::FrameScreenshot skippedShot;
        params.screenshot = &skippedShot;
        runtime::detail::injectNextPresentFaultForTesting(
            runtime::detail::PresentFaultInjection::PostSubmitOutOfDate);
        auto retryStatus = (*modern)->presentFrame(params);
        REQUIRE(retryStatus.has_value());
        CHECK(*retryStatus == render::PresentStatus::Retry);
        CHECK(skippedShot.rgba.empty());

        params.screenshot = nullptr;
        for (int i = 0; i < 4; ++i) {
            auto recovered = (*modern)->presentFrame(params);
            REQUIRE(recovered.has_value());
            CHECK(*recovered == render::PresentStatus::Presented);
        }
        render::FrameScreenshot recoveredShot;
        params.screenshot = &recoveredShot;
        auto recoveredWithShot = (*modern)->presentFrame(params);
        REQUIRE(recoveredWithShot.has_value());
        CHECK(*recoveredWithShot == render::PresentStatus::Presented);
        REQUIRE(recoveredShot.rgba.size() == baseline.rgba.size());
        CHECK(std::ranges::equal(recoveredShot.rgba, baseline.rgba));

        // 2. Post-submit fatal present error with an active CaptureTicket:
        //    must return OutputFailed, retire submitted capture safely without calling pre-submit
        //    rollback, latch unrecoverable state for subsequent calls, and close idempotently.
        render::FrameScreenshot fatalShot;
        params.screenshot = &fatalShot;
        runtime::detail::injectNextPresentFaultForTesting(
            runtime::detail::PresentFaultInjection::PostSubmitFatalError);
        auto fatalStatus = (*modern)->presentFrame(params);
        REQUIRE_FALSE(fatalStatus.has_value());
        CHECK(fatalStatus.error().category == core::ErrorCategory::OutputFailed);
        CHECK(fatalShot.rgba.empty());

        params.screenshot = nullptr;
        auto latched = (*modern)->presentFrame(params);
        REQUIRE_FALSE(latched.has_value());
        CHECK(latched.error().category == core::ErrorCategory::OutputFailed);

        const auto firstClose = (*modern)->close();
        REQUIRE(firstClose.errors.empty());
        REQUIRE(firstClose.resourcesReleased);
        const auto secondClose = (*modern)->close();
        REQUIRE(secondClose.errors.empty());
        REQUIRE(secondClose.resourcesReleased);
    }
    window.closeWindow({});
    diagnostics->reset();
    std::ifstream events(root / "post-submit-present-faults" / "events.jsonl");
    REQUIRE(events);
    for (std::string line; std::getline(events, line);) {
        CHECK(Json::parse(line).at("event_id") != "rhi.validation.error");
    }
}

TEST_CASE(
    "N2 single-poll window input contract enforces pollFrameInput, sampleWindowInput, "
    "AlreadyPolled, pause/minimize, and skipped present",
    "[sample-resize]") {
    const std::string titleUtf8 =
        "AR N2 single poll contract " + std::to_string(GetCurrentProcessId());
    const std::wstring title(titleUtf8.begin(), titleUtf8.end());
    runtime::RuntimeConfig config;
    config.mode = runtime::QueryMode::Development;
    config.query.requestedApi = rhi::makeApiVersion(1, 3);
    config.query.createGraphicsDevice = true;
    config.shaderDirectory = std::filesystem::path(AR_TEST_SHADER_DIR);
    config.window = ar::platform::WindowConfig{160, 96, titleUtf8, false};
    config.diagnostics.outputRoot = freshRunDirectory("n2-single-poll");
    config.diagnostics.runId = "n2-single-poll";

    auto session = runtime::RuntimeSession::start(config);
    REQUIRE(session.has_value());
    const HWND window = FindWindowW(nullptr, title.c_str());
    REQUIRE(window != nullptr);

    const auto presentWith = [&](runtime::EventPollPolicy policy) {
        return (*session)->presentFrame(
            runtime::PresentFrameRequest{
                .screenshot = nullptr,
                .overlay = nullptr,
                .pollPolicy = policy,
            });
    };

    // 1. pollFrameInput rejects duplicate pollFrameInput and sampleWindowInput, allows
    //    sampleCameraInput, rejects PollAtEntry without clearing the slot, and accepts
    //    AlreadyPolled.
    REQUIRE((*session)->pollFrameInput().has_value());
    {
        const auto dupPoll = (*session)->pollFrameInput();
        REQUIRE_FALSE(dupPoll.has_value());
        CHECK(dupPoll.error().category == core::ErrorCategory::InvalidState);

        const auto dupSample = (*session)->sampleWindowInput();
        REQUIRE_FALSE(dupSample.has_value());
        CHECK(dupSample.error().category == core::ErrorCategory::InvalidState);

        CHECK((*session)->sampleCameraInput().has_value());

        const auto dupPresent = presentWith(runtime::EventPollPolicy::PollAtEntry);
        REQUIRE_FALSE(dupPresent.has_value());
        CHECK(dupPresent.error().category == core::ErrorCategory::InvalidState);
    }
    const auto presentedAfterPoll = presentWith(runtime::EventPollPolicy::AlreadyPolled);
    REQUIRE(presentedAfterPoll.has_value());
    CHECK(*presentedAfterPoll == runtime::FrameStatus::Presented);

    // 2. Standalone tool path: sampleWindowInput occupies the same poll slot, blocks duplicate
    //    polling and PollAtEntry, allows read-only sampleCameraInput, and completes via
    //    AlreadyPolled.
    REQUIRE((*session)->sampleWindowInput().has_value());
    CHECK_FALSE((*session)->sampleWindowInput().has_value());
    CHECK_FALSE((*session)->pollFrameInput().has_value());
    CHECK_FALSE(presentWith(runtime::EventPollPolicy::PollAtEntry).has_value());
    CHECK((*session)->sampleCameraInput().has_value());
    const auto presentedAfterSample = presentWith(runtime::EventPollPolicy::AlreadyPolled);
    REQUIRE(presentedAfterSample.has_value());
    CHECK(*presentedAfterSample == runtime::FrameStatus::Presented);

    // 3. Skipped present: finishFrameWithoutPresent() releases the poll slot so standalone tools
    //    or early-exit interactive frames can poll again on the next iteration.
    REQUIRE((*session)->sampleWindowInput().has_value());
    (*session)->finishFrameWithoutPresent();
    REQUIRE((*session)->sampleWindowInput().has_value());
    (*session)->finishFrameWithoutPresent();
    REQUIRE((*session)->pollFrameInput().has_value());
    (*session)->finishFrameWithoutPresent();
    const auto normalPollAtEntry = presentWith(runtime::EventPollPolicy::PollAtEntry);
    REQUIRE(normalPollAtEntry.has_value());
    CHECK(*normalPollAtEntry == runtime::FrameStatus::Presented);

    // 4. Minimize / pause resets the poll slot so the next frame can poll and recover cleanly.
    const LONG_PTR normalStyle = GetWindowLongPtrW(window, GWL_STYLE);
    REQUIRE(SetWindowLongPtrW(window, GWL_STYLE, normalStyle | WS_MINIMIZE) != 0);
    REQUIRE(IsIconic(window));
    REQUIRE((*session)->pollFrameInput().has_value());
    const auto paused = presentWith(runtime::EventPollPolicy::AlreadyPolled);
    REQUIRE(paused.has_value());
    CHECK(*paused == runtime::FrameStatus::Paused);
    REQUIRE(SetWindowLongPtrW(window, GWL_STYLE, normalStyle) != 0);
    REQUIRE_FALSE(IsIconic(window));
    REQUIRE((*session)->pollFrameInput().has_value());
    const auto restored = presentWith(runtime::EventPollPolicy::AlreadyPolled);
    REQUIRE(restored.has_value());
    CHECK(*restored == runtime::FrameStatus::Presented);

    // 5. F3 RAII InputFrameScope: early scope exit auto-releases poll slot; move preserves single
    //    ownership; present() consumes the slot via AlreadyPolled and rejects double present.
    {
        auto earlyExit = (*session)->beginInputFrame();
        REQUIRE(earlyExit.has_value());
        CHECK(earlyExit->active());
        CHECK(earlyExit->input().framebufferSize.width > 0);
        CHECK_FALSE((*session)->beginInputFrame().has_value());
        CHECK_FALSE((*session)->sampleWindowInput().has_value());
    }
    // Scope destructor released the poll slot automatically.
    {
        runtime::InputFrameScope movedScope{};
        {
            auto scopeA = (*session)->beginInputFrame();
            REQUIRE(scopeA.has_value());
            movedScope = std::move(*scopeA);
            CHECK_FALSE(scopeA->active());
            CHECK(movedScope.active());
        }
        // Moved-from scope destruction must not release the active poll slot.
        CHECK_FALSE((*session)->pollFrameInput().has_value());

        const auto presentedScope = movedScope.present();
        REQUIRE(presentedScope.has_value());
        CHECK(*presentedScope == runtime::FrameStatus::Presented);
        CHECK_FALSE(movedScope.active());

        // Double present on a consumed scope is rejected cleanly.
        const auto secondPresent = movedScope.present();
        REQUIRE_FALSE(secondPresent.has_value());
        CHECK(secondPresent.error().category == core::ErrorCategory::InvalidState);
    }
    // Next frame can immediately begin a fresh input frame or PollAtEntry present.
    const auto afterScopePresent = presentWith(runtime::EventPollPolicy::PollAtEntry);
    REQUIRE(afterScopePresent.has_value());
    CHECK(*afterScopePresent == runtime::FrameStatus::Presented);

    // 6. Stale InputFrameScope mixed with manual finishFrameWithoutPresent() / presentFrame(),
    //    move assignment over a stale scope, and safe destruction after session close().
    {
        auto scope1 = (*session)->beginInputFrame();
        REQUIRE(scope1.has_value());
        CHECK(scope1->active());

        // Manually finish cycle 1 while scope1 is still alive; cycle 2 then begins.
        (*session)->finishFrameWithoutPresent();
        CHECK_FALSE(scope1->active());

        auto scope2 = (*session)->beginInputFrame();
        REQUIRE(scope2.has_value());
        CHECK(scope2->active());

        // Presenting stale scope1 fails cleanly and does NOT disturb active scope2.
        const auto stalePresent = scope1->present();
        REQUIRE_FALSE(stalePresent.has_value());
        CHECK(stalePresent.error().category == core::ErrorCategory::InvalidState);
        CHECK(scope2->active());
        CHECK_FALSE((*session)->beginInputFrame().has_value());

        const auto scope2Present = scope2->present();
        REQUIRE(scope2Present.has_value());
        CHECK(*scope2Present == runtime::FrameStatus::Presented);
    }
    {
        auto staleScope = (*session)->beginInputFrame();
        REQUIRE(staleScope.has_value());
        const auto manualPresent = presentWith(runtime::EventPollPolicy::AlreadyPolled);
        REQUIRE(manualPresent.has_value());
        CHECK(*manualPresent == runtime::FrameStatus::Presented);
        CHECK_FALSE(staleScope->active());

        auto freshScope = (*session)->beginInputFrame();
        REQUIRE(freshScope.has_value());
        CHECK(freshScope->active());

        // Move-assigning freshScope into staleScope must NOT release freshScope's active cycle.
        *staleScope = std::move(*freshScope);
        CHECK_FALSE(freshScope->active());
        CHECK(staleScope->active());
        CHECK_FALSE((*session)->pollFrameInput().has_value());

        // Self move-assignment preserves the active cycle.
        auto& alias = *staleScope;
        *staleScope = std::move(alias);
        CHECK(staleScope->active());

        const auto movedPresent = staleScope->present();
        REQUIRE(movedPresent.has_value());
        CHECK(*movedPresent == runtime::FrameStatus::Presented);
    }
    {
        // Stale scope whose cycle ended via manual finishFrameWithoutPresent() is destroyed
        // while a new scope is active: destructor must be a no-op for the newer cycle.
        auto outerScope = (*session)->beginInputFrame();
        REQUIRE(outerScope.has_value());
        (*session)->finishFrameWithoutPresent();
        {
            auto innerScope = (*session)->beginInputFrame();
            REQUIRE(innerScope.has_value());
            outerScope->finishWithoutPresent();
            CHECK(innerScope->active());
            CHECK_FALSE((*session)->pollFrameInput().has_value());
            REQUIRE(innerScope->present().has_value());
        }
    }

    // Scope held across session->close() becomes inactive, rejects present(), and destroys safely
    // while RuntimeSession still outlives it.
    {
        auto scopeAcrossClose = (*session)->beginInputFrame();
        REQUIRE(scopeAcrossClose.has_value());
        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
        CHECK_FALSE(scopeAcrossClose->active());
        const auto postClosePresent = scopeAcrossClose->present();
        REQUIRE_FALSE(postClosePresent.has_value());
        CHECK(postClosePresent.error().category == core::ErrorCategory::InvalidState);
    }
}

TEST_CASE(
    "RuntimeSession switches SortedAlpha and WeightedBlendedOIT across viewport resizes without "
    "losing camera/materials, records CPU/GPU transparent timings, rejects unsupported OIT while "
    "preserving prior mode, and matches Set/Heap parity",
    "[sample-transparency-mode-switch-parity]") {
    const auto shader = [](const char* name) {
        std::ifstream input(
            std::filesystem::path(AR_TEST_SHADER_DIR) / name, std::ios::binary | std::ios::ate);
        const auto size = static_cast<std::streamoff>(input.tellg());
        REQUIRE(size > 0);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::string baseRunId = "sample-transparency-mode-switch-parity";
    const std::filesystem::path runRoot = freshRunDirectory(baseRunId);
    const std::filesystem::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const std::filesystem::path scenePath = showroomDir / "scene.json";
    const std::filesystem::path assetRoot = showroomDir / "assets";

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload env{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};
    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting lighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};
    const render::OverlayShaders overlayShaders{
        shader("overlay.vert.spv"), shader("overlay.frag.spv")};

    struct SwitchRun {
        render::FrameScreenshot sortedFrame;
        render::FrameScreenshot oitFrame;
        render::FrameScreenshot sortedAfterCycles;
    };

    const auto makeConfig = [&](bool heapMode, const std::string& runId) {
        runtime::RuntimeConfig config;
        config.mode =
            heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableScreenshot = true;
        config.query.enableSetBinding = !heapMode;
        config.query.enableDescriptorHeap = heapMode;
        config.query.enableGBuffer = true;
        config.shaderDirectory = std::filesystem::path(AR_TEST_SHADER_DIR);
        config.staticAssetRoot = assetRoot;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = indirectShaders;
        config.query.deferredLighting = lighting;
        config.query.overlayShaders = overlayShaders;
        config.window.emplace();
        config.window->width = 256;
        config.window->height = 160;
        config.window->visible = false;
        config.window->title =
            "AR transparency switch " + runId + " " + std::to_string(GetCurrentProcessId());
        config.diagnostics.runId = runId;
        config.diagnostics.outputRoot = runRoot;
        return config;
    };

    const auto runBackend = [&](bool heapMode, const std::string& runId) -> SwitchRun {
        auto session = runtime::RuntimeSession::start(makeConfig(heapMode, runId));
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        REQUIRE((*session)->replaceEnvironment(env, false));
        REQUIRE((*session)->oitSupport().supported);
        CHECK((*session)->activeTransparencyMode() == ar::render::TransparencyMode::SortedAlpha);

        // Convert two visible scene meshes into semi-transparent Blend materials.
        std::vector<std::uint64_t> blendNodeIds;
        for (const auto& node : (*session)->sceneOutline().nodes) {
            if (const auto mat = (*session)->findNodeMaterial(node.id); mat.has_value()) {
                runtime::MaterialEditRequest req{};
                req.sceneGeneration = mat->sceneGeneration;
                req.objectId = node.id;
                req.scope = runtime::MaterialEditScope::InstanceOverride;
                req.parameters = mat->parameters;
                req.parameters.alphaMode = ar::scene::AlphaMode::Blend;
                req.parameters.baseColorFactor[3] = 0.45F;
                REQUIRE((*session)->updateNodeMaterial(req).has_value());
                blendNodeIds.push_back(node.id);
                if (blendNodeIds.size() == 2u) {
                    break;
                }
            }
        }
        REQUIRE(blendNodeIds.size() == 2u);

        const auto savedCamera = (*session)->activeCamera();
        REQUIRE(savedCamera.has_value());
        const auto savedOutlineCount = (*session)->sceneOutline().nodes.size();
        const auto savedMat0 = (*session)->findNodeMaterial(blendNodeIds[0])->parameters;
        const auto savedMat1 = (*session)->findNodeMaterial(blendNodeIds[1])->parameters;

        REQUIRE((*session)->setSceneOutputMode(render::SceneOutputMode::EditorViewport));
        REQUIRE((*session)->configureViewport(render::ViewportRequest{160u, 120u}));

        const auto presentCap = [&](render::FrameScreenshot& dst) {
            auto st = (*session)->presentFrame(&dst);
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };
        const auto presentOne = [&]() {
            auto st = (*session)->presentFrame();
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };

        SwitchRun out{};

        // 1. SortedAlpha baseline at 160x120.
        presentOne();
        presentCap(out.sortedFrame);
        const auto cpuSorted = (*session)->lastCpuTimings();
        CHECK(cpuSorted.transparentInstanceCount == 2u);
        CHECK(cpuSorted.transparentCullMs.has_value());
        CHECK(cpuSorted.transparentSortMs.has_value());
        const auto gpuSorted = (*session)->drainCompletedGpuTimings();
        REQUIRE(gpuSorted.has_value());
        bool sawSortedGpu = false;
        for (const auto& t : *gpuSorted) {
            if (t.available && t.transparentMs.has_value()) {
                sawSortedGpu = true;
                CHECK_FALSE(t.oitAccumMs.has_value());
                CHECK_FALSE(t.oitCompositeMs.has_value());
            }
        }
        CHECK(sawSortedGpu);

        // 2. Switch to WeightedBlendedOIT at 160x120.
        REQUIRE((*session)->setTransparencyMode(ar::render::TransparencyMode::WeightedBlendedOIT));
        CHECK(
            (*session)->activeTransparencyMode() ==
            ar::render::TransparencyMode::WeightedBlendedOIT);
        presentOne();
        presentCap(out.oitFrame);
        const auto cpuOit = (*session)->lastCpuTimings();
        CHECK(cpuOit.transparentInstanceCount == 2u);
        CHECK(cpuOit.transparentCullMs.has_value());
        CHECK_FALSE(cpuOit.transparentSortMs.has_value());
        const auto gpuOit = (*session)->drainCompletedGpuTimings();
        REQUIRE(gpuOit.has_value());
        bool sawOitGpu = false;
        for (const auto& t : *gpuOit) {
            if (t.available && t.transparentMs.has_value() && t.oitAccumMs.has_value() &&
                t.oitCompositeMs.has_value()) {
                sawOitGpu = true;
            }
        }
        CHECK(sawOitGpu);

        // 3. Repeatedly toggle algorithms while resizing offscreen viewport.
        REQUIRE((*session)->configureViewport(render::ViewportRequest{224u, 160u}));
        presentOne();
        REQUIRE((*session)->setTransparencyMode(ar::render::TransparencyMode::SortedAlpha));
        presentOne();
        REQUIRE((*session)->configureViewport(render::ViewportRequest{128u, 96u}));
        presentOne();
        REQUIRE((*session)->setTransparencyMode(ar::render::TransparencyMode::WeightedBlendedOIT));
        presentOne();
        REQUIRE((*session)->configureViewport(render::ViewportRequest{160u, 120u}));
        REQUIRE((*session)->setTransparencyMode(ar::render::TransparencyMode::SortedAlpha));
        presentOne();
        presentCap(out.sortedAfterCycles);

        // Verify exact recovery and untouched camera, scene outline, and Blend materials.
        CHECK(out.sortedAfterCycles.rgba == out.sortedFrame.rgba);
        const auto afterCamera = (*session)->activeCamera();
        REQUIRE(afterCamera.has_value());
        CHECK(afterCamera->position == savedCamera->position);
        CHECK(afterCamera->orientation == savedCamera->orientation);
        CHECK((*session)->sceneOutline().nodes.size() == savedOutlineCount);
        CHECK((*session)->findNodeMaterial(blendNodeIds[0])->parameters == savedMat0);
        CHECK((*session)->findNodeMaterial(blendNodeIds[1])->parameters == savedMat1);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
        }
        return out;
    };

    const SwitchRun setRun = runBackend(false, "set");
    if (supportsHeap) {
        const SwitchRun heapRun = runBackend(true, "heap");
        CHECK(heapRun.sortedFrame.rgba == setRun.sortedFrame.rgba);
        CHECK(heapRun.oitFrame.rgba == setRun.oitFrame.rgba);
        CHECK(heapRun.sortedAfterCycles.rgba == setRun.sortedAfterCycles.rgba);
    }

    // 4. Capability-insufficient device: OIT rejected with explicit reason, prior mode preserved.
    {
        ar::render::detail::forceNextOitUnsupportedForTesting(
            "mock: device lacks independentBlend");
        auto limited = runtime::RuntimeSession::start(makeConfig(false, "oit-unsupported"));
        INFO(describeStart(limited));
        REQUIRE(limited.has_value());
        REQUIRE((*limited)->openStaticScene(scenePath));
        CHECK_FALSE((*limited)->oitSupport().supported);
        CHECK((*limited)->oitSupport().reason.find("independentBlend") != std::string::npos);
        CHECK((*limited)->activeTransparencyMode() == ar::render::TransparencyMode::SortedAlpha);

        const auto rejected =
            (*limited)->setTransparencyMode(ar::render::TransparencyMode::WeightedBlendedOIT);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().stage == core::ErrorStage::Capability);
        CHECK((*limited)->activeTransparencyMode() == ar::render::TransparencyMode::SortedAlpha);

        auto st = (*limited)->presentFrame();
        INFO((st ? "" : st.error().message));
        REQUIRE(st.has_value());
        REQUIRE(*st == runtime::FrameStatus::Presented);

        const auto closed = (*limited)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);
    }
}

TEST_CASE(
    "RuntimeSession temporal history integration: sceneGeneration separation, dynamic object "
    "motion without reset, material/light/visibility/spawn edits, failed scene candidate, real "
    "scene switch reset, post-submit present retry, and disabled-path zero CPU work",
    "[sample-runtime-temporal-history]") {
    using namespace ar;
    using Json = nlohmann::json;

    const auto shader = [](std::string_view name) {
        const auto path = std::filesystem::path(AR_TEST_SHADER_DIR) / name;
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        REQUIRE(size >= 20);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };

    const std::filesystem::path runRoot = freshRunDirectory("sample-runtime-temporal-history");
    const std::filesystem::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const std::filesystem::path scenePath = showroomDir / "scene.json";
    const std::filesystem::path assetRoot = showroomDir / "assets";
    REQUIRE(std::filesystem::is_regular_file(scenePath));

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = runRoot;
        probe.diagnostics.runId = "probe";
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload env{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};
    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting lighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};
    const render::OverlayShaders overlayShaders{
        shader("overlay.vert.spv"), shader("overlay.frag.spv")};

    const auto makeConfig = [&](bool heapMode, const std::string& runId) {
        runtime::RuntimeConfig config;
        config.mode =
            heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableScreenshot = true;
        config.query.enableSetBinding = !heapMode;
        config.query.enableDescriptorHeap = heapMode;
        config.query.enableGBuffer = true;
        config.shaderDirectory = std::filesystem::path(AR_TEST_SHADER_DIR);
        config.staticAssetRoot = assetRoot;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = indirectShaders;
        config.query.deferredLighting = lighting;
        config.query.overlayShaders = overlayShaders;
        config.window.emplace();
        config.window->width = 256;
        config.window->height = 160;
        config.window->visible = false;
        config.window->title =
            "AR temporal history " + runId + " " + std::to_string(GetCurrentProcessId());
        config.diagnostics.runId = runId;
        config.diagnostics.outputRoot = runRoot;
        return config;
    };

    const auto runSuite = [&](bool heapMode, const std::string& runId) {
        auto session = runtime::RuntimeSession::start(makeConfig(heapMode, runId));
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        REQUIRE((*session)->replaceEnvironment(env, false));

        const auto presentOne = [&]() {
            auto st = (*session)->presentFrame();
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };
        const auto presentCap = [&](render::FrameScreenshot& dst) {
            auto st = (*session)->presentFrame(&dst);
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };

        // 1. Default FXAA (temporal disabled): ZERO history entries, ZERO object copies, 0 VRAM.
        for (int i = 0; i < 3; ++i) {
            presentOne();
        }
        const auto offStats = (*session)->mainViewHistoryStats();
        CHECK_FALSE(offStats.exists);
        CHECK(offStats.totalObjectHistoryCopies == 0u);
        CHECK(offStats.estimatedVramBytes == 0u);

        // 2. Enable temporal motion + history capture + MotionMagnitude diagnostic.
        render::PostProcessSettings pp = (*session)->activePostProcess();
        pp.temporal.enabled = true;
        pp.temporal.jitterEnabled = false;
        pp.temporal.captureHistory = true;
        pp.temporal.debugView = render::TemporalDebugView::MotionMagnitude;
        REQUIRE((*session)->setPostProcess(pp));

        presentOne(); // FirstFrame
        const auto st1 = (*session)->mainViewHistoryStats();
        CHECK(st1.exists);
        CHECK(st1.hasPreviousCamera);
        CHECK(st1.hasPreviousObjectTransforms);
        CHECK(st1.hasReadableColorHistory);
        CHECK(st1.hasReadableDepthHistory);
        CHECK(st1.historyAge == 1u);
        CHECK(st1.lastResetReason == render::HistoryResetReason::FirstFrame);

        render::FrameScreenshot staticMagShot;
        presentCap(staticMagShot); // Frame 2: static -> zero velocity
        const auto st2 = (*session)->mainViewHistoryStats();
        CHECK(st2.historyAge == 2u);
        CHECK(st2.lastResetReason == render::HistoryResetReason::None);

        // Locate a visible renderable mesh node to edit.
        std::uint64_t targetNodeId = 0u;
        std::filesystem::path targetMeshAsset{};
        for (const auto& node : (*session)->sceneOutline().nodes) {
            const auto details = (*session)->findSceneNode(node.id);
            if (details.has_value() && details->visible && details->hasMesh &&
                !details->meshAsset.empty() && (*session)->findNodeMaterial(node.id).has_value()) {
                targetNodeId = node.id;
                targetMeshAsset = details->meshAsset;
                break;
            }
        }
        REQUIRE(targetNodeId != 0u);

        // 3. Move the object via RuntimeSession::updateNodeTransform:
        //    staticSceneUploadCount() advances, but temporal history MUST NOT reset to
        //    SceneChanged, and MotionMagnitude screenshot MUST show real non-zero velocity pixels!
        const std::uint64_t uploadsBeforeMove = (*session)->staticSceneUploadCount();
        const auto nodeBefore = (*session)->findSceneNode(targetNodeId);
        REQUIRE(nodeBefore.has_value());
        runtime::TransformEditRequest moveReq{};
        moveReq.sceneGeneration = nodeBefore->sceneGeneration;
        moveReq.objectId = targetNodeId;
        moveReq.position = nodeBefore->position;
        moveReq.rotation = nodeBefore->rotation;
        moveReq.scale = nodeBefore->scale;
        moveReq.position[0] += 0.35F;
        REQUIRE((*session)->updateNodeTransform(moveReq).has_value());
        CHECK((*session)->staticSceneUploadCount() > uploadsBeforeMove);

        render::FrameScreenshot movedMagShot;
        presentCap(movedMagShot);
        const auto stAfterMove = (*session)->mainViewHistoryStats();
        CHECK(stAfterMove.lastResetReason == render::HistoryResetReason::None);
        CHECK(stAfterMove.historyAge == 3u);
        CHECK(movedMagShot.rgba != staticMagShot.rgba);

        // 4. Material edit & directional light adjustment MUST NOT reset temporal history.
        const auto matBefore = (*session)->findNodeMaterial(targetNodeId);
        REQUIRE(matBefore.has_value());
        runtime::MaterialEditRequest matReq{};
        matReq.sceneGeneration = matBefore->sceneGeneration;
        matReq.objectId = targetNodeId;
        matReq.scope = runtime::MaterialEditScope::InstanceOverride;
        matReq.parameters = matBefore->parameters;
        matReq.parameters.roughnessFactor = 0.25F;
        REQUIRE((*session)->updateNodeMaterial(matReq).has_value());
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);
        CHECK((*session)->mainViewHistoryStats().historyAge == 4u);

        auto dlOpt = (*session)->activeDirectionalLight();
        REQUIRE(dlOpt.has_value());
        render::DirectionalLight dl = *dlOpt;
        dl.intensity += 0.5F;
        REQUIRE((*session)->setDirectionalLight(dl).has_value());
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);
        CHECK((*session)->mainViewHistoryStats().historyAge == 5u);

        // 5. Spawn new mesh, hide -> restore visibility, and remove spawned node:
        //    whole-view temporal history stays continuous (per-object invalidation only).
        scene::Transform spawnXform{nodeBefore->position, nodeBefore->rotation, nodeBefore->scale};
        spawnXform.position[0] -= 0.5F;
        auto spawned = (*session)->spawnMeshNode(targetMeshAsset, "TemporalSpawnTest", spawnXform);
        REQUIRE(spawned.has_value());
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);
        CHECK((*session)->mainViewHistoryStats().historyAge == 6u);

        REQUIRE((*session)->setNodeVisibility(spawned->id, false, true).has_value());
        presentOne();
        REQUIRE((*session)->setNodeVisibility(spawned->id, true, true).has_value());
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);
        CHECK((*session)->mainViewHistoryStats().historyAge == 8u);

        REQUIRE((*session)->removeNode(spawned->id).has_value());
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);
        CHECK((*session)->mainViewHistoryStats().historyAge == 9u);

        // 6. Regression D: Post-submit present OutOfDate returns Paused (Retry), yet GPU submission
        //    already recorded its real SyncPoint and subsequent frames recover cleanly.
#ifdef AR_ENABLE_TEST_HOOKS
        runtime::detail::injectNextPresentFaultForTesting(
            runtime::detail::PresentFaultInjection::PostSubmitOutOfDate);
        auto retryStatus = (*session)->presentFrame();
        REQUIRE(retryStatus.has_value());
        CHECK(*retryStatus == runtime::FrameStatus::Paused);
        // The GPU submission itself succeeded before present returned OutOfDate, so history age
        // advanced with its real SyncPoint tracked.
        CHECK((*session)->mainViewHistoryStats().historyAge == 10u);
        presentOne();
        CHECK((*session)->mainViewHistoryStats().historyAge == 11u);
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);

        // A cut belongs to the submitted view, even if presentation requests a retry.
        (*session)->notifyCameraCut();
        runtime::detail::injectNextPresentFaultForTesting(
            runtime::detail::PresentFaultInjection::PostSubmitOutOfDate);
        auto cutRetry = (*session)->presentFrame();
        REQUIRE(cutRetry.has_value());
        REQUIRE(*cutRetry == runtime::FrameStatus::Paused);
        CHECK((*session)->mainViewHistoryStats().historyAge == 1u);
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason ==
            render::HistoryResetReason::CameraCut);
        presentOne();
        CHECK((*session)->mainViewHistoryStats().historyAge == 2u);
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);
#endif

        // 7. Failed candidate scene open MUST NOT alter active sceneGeneration or reset history.
        const std::uint64_t ageBeforeBadOpen = (*session)->mainViewHistoryStats().historyAge;
        auto badOpen = (*session)->openStaticScene(runRoot / "nonexistent_scene_candidate.json");
        CHECK_FALSE(badOpen.has_value());
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason == render::HistoryResetReason::None);
        CHECK((*session)->mainViewHistoryStats().historyAge == ageBeforeBadOpen + 1u);

        // 8. Real scene switch (openStaticScene succeeds) increments true sceneGeneration ->
        //    next frame MUST reset temporal history with HistoryResetReason::SceneChanged!
        REQUIRE((*session)->openStaticScene(scenePath).has_value());
        presentOne();
        const auto stAfterSwitch = (*session)->mainViewHistoryStats();
        CHECK(stAfterSwitch.lastResetReason == render::HistoryResetReason::SceneChanged);
        CHECK(stAfterSwitch.historyAge == 1u);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
        }
    };

    runSuite(false, "temporal-runtime-set");
    if (supportsHeap) {
        runSuite(true, "temporal-runtime-heap");
    }
}

TEST_CASE(
    "TA-08 Runtime TAA integration: Camera Cut vs WASD continuity, AA mode mutual exclusion, "
    "Sorted/OIT transparency with TAA, GPU taaMs timing, and Set/Heap parity",
    "[sample-runtime-taa-parity]") {
    const auto runRoot = freshRunDirectory("sample-runtime-taa-parity");
    const std::filesystem::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const auto scenePath = showroomDir / "scene.json";
    const auto assetRoot = showroomDir / "assets";
    const auto shader = [](std::string_view name) {
        const auto path = std::filesystem::path(AR_TEST_SHADER_DIR) / name;
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        REQUIRE(size >= 20);
        REQUIRE(size % 4 == 0);
        std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
        REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
        return words;
    };
    REQUIRE(std::filesystem::exists(scenePath));

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.runId = "taa-probe";
        probe.diagnostics.outputRoot = runRoot;
        auto probed = runtime::RuntimeSession::start(probe);
        INFO(describeStart(probed));
        REQUIRE(probed.has_value());
        const auto& report = (*probed)->report();
        supportsHeap = report.loaderApi >= rhi::kApiVersion1_4 &&
                       report.deviceApi >= rhi::kApiVersion1_4 &&
                       report.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const auto directionalPacked = ar::render::packEnvironmentLighting(
        ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
    const render::EnvironmentUpload env{
        directionalPacked.diffuse, directionalPacked.specular, directionalPacked.brdf};
    const runtime::TriangleShaders directShaders{
        shader("gbuffer.vert.spv"), shader("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {shader("static_indirect.vert.spv"), shader("static_indirect.frag.spv")},
        shader("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        shader("shadow_direct.vert.spv"), shader("shadow_indirect.vert.spv"), 1024u};
    const runtime::DeferredLighting lighting{
        shader("fullscreen.vert.spv"),
        shader("deferred_ibl_shadow.frag.spv"),
        shader("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg};
    const render::OverlayShaders overlayShaders{
        shader("overlay.vert.spv"), shader("overlay.frag.spv")};

    const auto makeConfig = [&](bool heapMode, const std::string& runId) {
        runtime::RuntimeConfig config;
        config.mode =
            heapMode ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
        config.query.loader = rhi::SystemLoader{};
        config.query.device = rhi::ExplicitDeviceIndex{0};
        config.query.requestedApi = heapMode ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
        config.query.createGraphicsDevice = true;
        config.query.enableScreenshot = true;
        config.query.enableSetBinding = !heapMode;
        config.query.enableDescriptorHeap = heapMode;
        config.query.enableGBuffer = true;
        config.shaderDirectory = std::filesystem::path(AR_TEST_SHADER_DIR);
        config.staticAssetRoot = assetRoot;
        config.query.triangleShaders = directShaders;
        config.query.staticIndirect = indirectShaders;
        config.query.deferredLighting = lighting;
        config.query.overlayShaders = overlayShaders;
        config.window.emplace();
        config.window->width = 256;
        config.window->height = 160;
        config.window->visible = false;
        config.window->title =
            "AR runtime TAA " + runId + " " + std::to_string(GetCurrentProcessId());
        config.diagnostics.runId = runId;
        config.diagnostics.outputRoot = runRoot;
        return config;
    };

    render::FrameScreenshot setSteadyShot{};
    render::FrameScreenshot heapSteadyShot{};

    const auto runSuite = [&](bool heapMode,
                              const std::string& runId,
                              render::FrameScreenshot& outShot) {
        auto session = runtime::RuntimeSession::start(makeConfig(heapMode, runId));
        INFO(describeStart(session));
        REQUIRE(session.has_value());
        REQUIRE((*session)->openStaticScene(scenePath));
        REQUIRE((*session)->replaceEnvironment(env, false));
        REQUIRE((*session)->taaSupport().supported);

        const auto presentOne = [&]() {
            auto st = (*session)->presentFrame();
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };
        const auto presentCap = [&](render::FrameScreenshot& dst) {
            auto st = (*session)->presentFrame(&dst);
            INFO((st ? "" : st.error().message));
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
        };

        // 1. Enable Native TAA (mutually exclusive with FXAA).
        render::PostProcessSettings pp = (*session)->activePostProcess();
        pp.aaMode = render::AntiAliasingMode::Taa;
        pp.fxaa.enabled = false;
        pp.taa = render::TaaSettings{};
        REQUIRE((*session)->setPostProcess(pp));

        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason ==
            render::HistoryResetReason::FirstFrame);
        CHECK((*session)->mainViewHistoryStats().historyAge == 1u);

        // 2. Continuous WASD camera movement MUST preserve history (lastResetReason == None).
        const auto camOpt = (*session)->activeCamera();
        REQUIRE(camOpt.has_value());
        render::StaticCamera cam = *camOpt;
        for (int f = 0; f < 4; ++f) {
            cam.position[0] += 0.04F;
            REQUIRE((*session)->setCamera(cam)); // cameraCut defaults to false
            presentOne();
            CHECK(
                (*session)->mainViewHistoryStats().lastResetReason ==
                render::HistoryResetReason::None);
        }
        CHECK((*session)->mainViewHistoryStats().historyAge == 5u);

        // Capture steady-state TAA output and confirm GPU taaMs timing is collected.
        presentCap(outShot);
        CHECK(outShot.width == 256u);
        CHECK(outShot.height == 160u);
        bool sawTaaTiming = false;
        for (int f = 0; f < 4; ++f) {
            presentOne();
            if ((*session)->latestGpuTimings().taaMs.has_value()) {
                sawTaaTiming = true;
            }
        }
        if ((*session)->latestGpuTimings().available) {
            CHECK(sawTaaTiming);
        }

        // 3. Explicit Camera Cut (Reset/Focus/Teleport) resets history cleanly to CameraCut.
        REQUIRE((*session)->setCamera(cam, true));
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason ==
            render::HistoryResetReason::CameraCut);
        CHECK((*session)->mainViewHistoryStats().historyAge == 1u);

        // notifyCameraCut() also triggers CameraCut on the next presented frame.
        presentOne();
        CHECK((*session)->mainViewHistoryStats().historyAge == 2u);
        (*session)->notifyCameraCut();
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason ==
            render::HistoryResetReason::CameraCut);
        CHECK((*session)->mainViewHistoryStats().historyAge == 1u);

        // applyObservationSettings() (Load Preset) automatically triggers CameraCut.
        presentOne();
        CHECK((*session)->mainViewHistoryStats().historyAge == 2u);
        runtime::ObservationSettings obs{};
        obs.name = "taa-preset";
        obs.sceneRef = "showroom/scene.json";
        obs.camera = cam;
        obs.exposureEV = 0.0F;
        if (const auto dl = (*session)->activeDirectionalLight(); dl.has_value()) {
            obs.directionalLight = *dl;
        }
        obs.viewMode = render::DebugViewMode::Final;
        REQUIRE((*session)->applyObservationSettings(obs).has_value());
        presentOne();
        CHECK(
            (*session)->mainViewHistoryStats().lastResetReason ==
            render::HistoryResetReason::CameraCut);
        CHECK((*session)->mainViewHistoryStats().historyAge == 1u);

        // 4. Transparency mode switch (Sorted <-> OIT) under TAA runs cleanly.
        if ((*session)->oitSupport().supported) {
            REQUIRE((*session)->setTransparencyMode(render::TransparencyMode::WeightedBlendedOIT));
            presentOne();
            presentOne();
            REQUIRE((*session)->setTransparencyMode(render::TransparencyMode::SortedAlpha));
            presentOne();
        }

        // 5. Switch TAA -> FXAA -> Off -> TAA verifies mutual exclusion and clean history release.
        pp.aaMode = render::AntiAliasingMode::Fxaa;
        pp.fxaa.enabled = true;
        REQUIRE((*session)->setPostProcess(pp));
        presentOne();
        const auto fxaaStats = (*session)->mainViewHistoryStats();
        CHECK_FALSE(fxaaStats.hasValidHistory);
        CHECK_FALSE(fxaaStats.hasReadableColorHistory);
        CHECK(fxaaStats.estimatedVramBytes == 0u);
        CHECK(fxaaStats.lastResetReason == render::HistoryResetReason::Disabled);

        pp.aaMode = render::AntiAliasingMode::Off;
        pp.fxaa.enabled = false;
        REQUIRE((*session)->setPostProcess(pp));
        presentOne();
        const auto offStats = (*session)->mainViewHistoryStats();
        CHECK_FALSE(offStats.hasValidHistory);
        CHECK_FALSE(offStats.hasReadableColorHistory);
        CHECK(offStats.estimatedVramBytes == 0u);

        pp.aaMode = render::AntiAliasingMode::Taa;
        REQUIRE((*session)->setPostProcess(pp));
        presentOne();
        const auto reenabledStats = (*session)->mainViewHistoryStats();
        CHECK(reenabledStats.exists);
        CHECK(reenabledStats.hasReadableColorHistory);
        CHECK(reenabledStats.historyAge == 1u);
        CHECK(reenabledStats.lastResetReason == render::HistoryResetReason::Disabled);

        // 6. TA-09 Adaptive Sharpen + TA-10 Temporal GTAO runtime integration & independent VRAM.
        REQUIRE((*session)->sharpenSupport().supported);
        REQUIRE((*session)->gtaoTemporalSupport().supported);
        pp.sharpen.mode = render::SharpenMode::Cas;
        pp.sharpen.strength = 0.5F;
        pp.gtao.enabled = true;
        pp.gtao.temporalEnabled = true;
        REQUIRE((*session)->setPostProcess(pp));
        presentOne();
        presentOne();
        const auto bothHist = (*session)->mainViewHistoryStats();
        CHECK(bothHist.hasReadableColorHistory);
        CHECK(bothHist.hasReadableDepthHistory);
        CHECK(bothHist.hasReadableAoHistory);
        CHECK(bothHist.colorHistoryVramBytes > 0u);
        CHECK(bothHist.depthHistoryVramBytes > 0u);
        CHECK(bothHist.aoHistoryVramBytes > 0u);
        const auto drainedBoth = (*session)->drainCompletedGpuTimings();
        REQUIRE(drainedBoth.has_value());
        bool sawSharpenTiming = false;
        bool sawGtaoTemporalTiming = false;
        for (const auto& t : *drainedBoth) {
            if (t.sharpenMs.has_value()) {
                sawSharpenTiming = true;
            }
            if (t.gtaoTemporalMs.has_value()) {
                sawGtaoTemporalTiming = true;
            }
        }
        if ((*session)->latestGpuTimings().available) {
            CHECK(sawSharpenTiming);
            CHECK(sawGtaoTemporalTiming);
        }

        // Disable TAA while keeping Temporal GTAO on -> Color History drops to 0 B, AO stays alive.
        pp.aaMode = render::AntiAliasingMode::Off;
        pp.sharpen.mode = render::SharpenMode::Off;
        REQUIRE((*session)->setPostProcess(pp));
        presentOne();
        const auto aoOnlyHist = (*session)->mainViewHistoryStats();
        CHECK(aoOnlyHist.colorHistoryVramBytes == 0u);
        CHECK(aoOnlyHist.depthHistoryVramBytes > 0u);
        CHECK(aoOnlyHist.aoHistoryVramBytes > 0u);
        CHECK(aoOnlyHist.hasReadableAoHistory);

        const auto closed = (*session)->close();
        REQUIRE(closed.result == core::ResultKind::Success);
        REQUIRE(closed.resourcesReleased);

        std::ifstream events(runRoot / runId / "events.jsonl");
        REQUIRE(events);
        for (std::string line; std::getline(events, line);) {
            const auto id = Json::parse(line).at("event_id").get<std::string>();
            CHECK(id != "rhi.validation.error");
        }
    };

    runSuite(false, "taa-runtime-set", setSteadyShot);
    if (supportsHeap) {
        runSuite(true, "taa-runtime-heap", heapSteadyShot);
        REQUIRE(setSteadyShot.rgba.size() == heapSteadyShot.rgba.size());
        int maxDiff = 0;
        for (std::size_t i = 0u; i < setSteadyShot.rgba.size(); ++i) {
            maxDiff = std::max(
                maxDiff,
                std::abs(
                    static_cast<int>(setSteadyShot.rgba[i]) -
                    static_cast<int>(heapSteadyShot.rgba[i])));
        }
        INFO("Runtime TAA Heap vs Set max channel diff=" << maxDiff);
        CHECK(maxDiff <= 2);
    }
}
