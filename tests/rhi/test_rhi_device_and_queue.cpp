#include "core/Diagnostics.h"
#include "rhi/Device.h"
#include "rhi/Handles.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"
#include "vulkan/core/RetireQueueAccess.h"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

namespace core = ar::core;
namespace rhi = ar::rhi;
namespace fs = std::filesystem;

fs::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0u;
    if (::_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0 && buffer != nullptr) {
        fs::path root(buffer);
        std::free(buffer);
        return root;
    }
#if defined(AR_DEFAULT_TEST_OUTPUT_ROOT)
    return fs::path(AR_DEFAULT_TEST_OUTPUT_ROOT);
#else
    return fs::current_path() / "build" / "test-output";
#endif
}

fs::path freshRunDir(const std::string& runId) {
    const fs::path dir = testOutputRoot() / "rhi-v2" / runId;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

fs::path fixtureLoaderPath() {
#ifdef _WIN32
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (len > 0u) {
        return fs::path(exeBuf).parent_path() / "ar_rhi_fixture.dll";
    }
#endif
    return fs::path("ar_rhi_fixture.dll");
}

struct ScopedFixtureSpec {
    explicit ScopedFixtureSpec(const char* value) {
        ::_putenv_s("AR_RHI_FIXTURE_SPEC", value != nullptr ? value : "");
    }
    ~ScopedFixtureSpec() {
        ::_putenv_s("AR_RHI_FIXTURE_SPEC", "");
    }
    ScopedFixtureSpec(const ScopedFixtureSpec&) = delete;
    ScopedFixtureSpec& operator=(const ScopedFixtureSpec&) = delete;
};

std::unique_ptr<core::DiagnosticSession> makeDiag(const fs::path& dir, const std::string& runId) {
    core::DiagnosticConfig cfg;
    cfg.outputRoot = dir;
    cfg.runId = runId;
    cfg.minLevel = core::LogLevel::Info;

    core::RunSummaryIdentity id;
    id.buildId = "rhi-v2-test";
    id.inputHash = "rhi-v2-test";
    id.configuration = "Test";
    id.source.revision = "test";
    id.source.dirty = false;

    auto session = core::DiagnosticSession::create(std::move(cfg), std::move(id));
    REQUIRE(session);
    return std::move(*session);
}

void finishDiag(core::DiagnosticSession& diag, const std::string& runId) {
    core::RunSummaryInput input;
    input.runId = runId;
    input.identity.buildId = "rhi-v2-test";
    input.identity.inputHash = "rhi-v2-test";
    input.identity.configuration = "Test";
    input.identity.source.revision = "test";
    input.identity.source.dirty = false;
    const auto end = diag.finish(input);
    CHECK(end.diagnosticsComplete);
}

bool hasValidationError(const core::DiagnosticSession& diag) {
    const auto snapshot = diag.recentEntries(core::LogLevel::Error, 0u);
    for (const auto& entry : snapshot.entries) {
        if (entry.eventId == "rhi.validation.error") {
            return true;
        }
    }
    return false;
}

TEST_CASE(
    "P2a Device immutable DeviceCaps, 1.3 Set & 1.4 Heap, fixture rejections, and idempotent close",
    "[rhi-device-caps-immutable]") {
    const std::string runId = "rhi-device-caps-immutable";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);

    // 1. Invalid desc rejections before loading Vulkan
    {
        rhi::DeviceDesc badApi;
        badApi.requestedApi = rhi::makeApiVersion(1u, 2u);
        auto res = rhi::Device::create(badApi, *diag);
        REQUIRE_FALSE(res);
        CHECK(res.error().error.category == core::ErrorCategory::InvalidArguments);
        CHECK(res.error().residualResources.empty());

        rhi::DeviceDesc badHeapApi;
        badHeapApi.requestedApi = rhi::kApiVersion1_3;
        badHeapApi.bindingBackend = rhi::BindingBackendPreference::DescriptorHeap14;
        auto heapApiRes = rhi::Device::create(badHeapApi, *diag);
        REQUIRE_FALSE(heapApiRes);
        CHECK(heapApiRes.error().error.category == core::ErrorCategory::InvalidArguments);

        rhi::DeviceDesc badFrames;
        badFrames.maxFramesInFlight = 0u;
        auto frameRes = rhi::Device::create(badFrames, *diag);
        REQUIRE_FALSE(frameRes);
        CHECK(frameRes.error().error.category == core::ErrorCategory::InvalidArguments);
    }

    // 2. Missing explicit loader rejected cleanly
    {
        rhi::DeviceDesc missingLoader;
        missingLoader.loader = rhi::ExplicitLoaderPath{dir / "does_not_exist_loader.dll"};
        auto res = rhi::Device::create(missingLoader, *diag);
        REQUIRE_FALSE(res);
        CHECK(res.error().error.category == core::ErrorCategory::LoaderUnavailable);
        CHECK(res.error().residualResources.empty());
    }

    // 3. Fixture DLL negative paths (devices=0, dynamic=missing, heap=absent when Heap14 required)
    const fs::path fixture = fixtureLoaderPath();
    if (fs::exists(fixture)) {
        {
            ScopedFixtureSpec spec("devices=0");
            rhi::DeviceDesc desc;
            desc.loader = rhi::ExplicitLoaderPath{fixture};
            desc.requestedApi = rhi::kApiVersion1_3;
            desc.bindingBackend = rhi::BindingBackendPreference::DescriptorSet13;
            auto res = rhi::Device::create(desc, *diag);
            REQUIRE_FALSE(res);
            CHECK(res.error().error.category == core::ErrorCategory::DeviceNotFound);
            CHECK(res.error().residualResources.empty());
        }
        {
            ScopedFixtureSpec spec("dynamic=missing");
            rhi::DeviceDesc desc;
            desc.loader = rhi::ExplicitLoaderPath{fixture};
            desc.requestedApi = rhi::kApiVersion1_3;
            desc.bindingBackend = rhi::BindingBackendPreference::DescriptorSet13;
            auto res = rhi::Device::create(desc, *diag);
            REQUIRE_FALSE(res);
            CHECK(res.error().residualResources.empty());
        }
        {
            ScopedFixtureSpec spec("heap=absent");
            rhi::DeviceDesc desc;
            desc.loader = rhi::ExplicitLoaderPath{fixture};
            desc.requestedApi = rhi::kApiVersion1_4;
            desc.bindingBackend = rhi::BindingBackendPreference::DescriptorHeap14;
            auto res = rhi::Device::create(desc, *diag);
            REQUIRE_FALSE(res);
            CHECK(res.error().error.category == core::ErrorCategory::RequestedApiUnsupported);
            CHECK(res.error().residualResources.empty());
        }
    }

    // 4. Real Vulkan 1.3 DescriptorSet13 device
    rhi::DeviceDesc desc13;
    desc13.requestedApi = rhi::kApiVersion1_3;
    desc13.bindingBackend = rhi::BindingBackendPreference::DescriptorSet13;
    desc13.maxFramesInFlight = 2u;
    auto dev13Res = rhi::Device::create(desc13, *diag);
    INFO((dev13Res ? "" : dev13Res.error().error.message));
    REQUIRE(dev13Res);
    auto& dev13 = **dev13Res;

    const rhi::DeviceCaps& caps13 = dev13.caps();
    CHECK(caps13.apiVersion >= rhi::kApiVersion1_3);
    CHECK(caps13.bindingBackend == rhi::BindingBackend::DescriptorSet13);
    CHECK_FALSE(caps13.descriptorHeap.has_value());
    CHECK_FALSE(caps13.deviceName.empty());
    CHECK(caps13.graphicsQueueFamily != UINT32_MAX);
    CHECK(caps13.supportsTimelineSemaphore);
    CHECK(caps13.maxBufferSize > 0u);
    CHECK(caps13.minUniformBufferOffsetAlignment > 0u);
    CHECK(caps13.maxImageDimension2D >= 4096u);
#ifdef _DEBUG
    CHECK(caps13.validationEnabled);
#endif

    // 5. Real Vulkan 1.4 DescriptorHeap14 device concurrently alive alongside dev13
    rhi::DeviceDesc desc14;
    desc14.requestedApi = rhi::kApiVersion1_4;
    desc14.bindingBackend = rhi::BindingBackendPreference::DescriptorHeap14;
    desc14.maxFramesInFlight = 2u;
    auto dev14Res = rhi::Device::create(desc14, *diag);
    INFO((dev14Res ? "" : dev14Res.error().error.message));
    REQUIRE(dev14Res);
    auto& dev14 = **dev14Res;

    const rhi::DeviceCaps& caps14 = dev14.caps();
    CHECK(caps14.apiVersion >= rhi::kApiVersion1_4);
    CHECK(caps14.bindingBackend == rhi::BindingBackend::DescriptorHeap14);
    REQUIRE(caps14.descriptorHeap.has_value());
    CHECK(caps14.descriptorHeap->imageDescriptorSize > 0u);
    CHECK(caps14.descriptorHeap->bufferDescriptorSize > 0u);
    CHECK(caps14.descriptorHeap->samplerDescriptorSize > 0u);
    CHECK(caps14.descriptorHeap->maxPushDataSize >= 128u);
    CHECK(caps14.supportsBufferDeviceAddress);
    CHECK(caps14.supportsMaintenance5);

    // 6. Idempotent deterministic close & post-close rejection
    const auto close14First = dev14.close();
    CHECK(close14First.closed);
    CHECK(close14First.resourcesReleased);
    CHECK(close14First.errors.empty());
    CHECK(close14First.residualResources.empty());
    const auto close14Second = dev14.close();
    CHECK(close14Second.closed);
    CHECK(close14Second.resourcesReleased);
    CHECK_FALSE(dev14.beginFrame().has_value());

    const auto close13 = dev13.close();
    CHECK(close13.closed);
    CHECK(close13.resourcesReleased);
    CHECK(close13.errors.empty());

    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

TEST_CASE(
    "P2a QueueScheduler timeline SyncPoint, cross-queue wait, fallback transparency, and "
    "FrameClock",
    "[rhi-queue-timeline-sync-point]") {
    const std::string runId = "rhi-queue-timeline-sync-point";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);

    rhi::DeviceDesc desc;
    desc.requestedApi = rhi::kApiVersion1_4;
    desc.bindingBackend = rhi::BindingBackendPreference::Auto;
    desc.maxFramesInFlight = 2u;
    auto devRes = rhi::Device::create(desc, *diag);
    INFO((devRes ? "" : devRes.error().error.message));
    REQUIRE(devRes);
    auto& dev = **devRes;
    auto& queues = dev.queues();

    // Verify queue topology consistency & fallback invariants
    const auto gInfo = queues.queueInfo(rhi::QueueType::Graphics);
    const auto cInfo = queues.queueInfo(rhi::QueueType::AsyncCompute);
    const auto tInfo = queues.queueInfo(rhi::QueueType::AsyncTransfer);
    CHECK(gInfo.dedicated);
    CHECK(gInfo.physicalId == 0u);
    CHECK(gInfo.familyIndex == dev.caps().graphicsQueueFamily);
    CHECK(queues.physicalQueueCount() >= 1u);
    CHECK(queues.physicalQueueCount() <= rhi::kMaxPhysicalQueues);
    if (!cInfo.dedicated) {
        CHECK(cInfo.physicalId == gInfo.physicalId);
        CHECK(cInfo.familyIndex == gInfo.familyIndex);
    }
    if (!tInfo.dedicated) {
        CHECK(tInfo.physicalId == gInfo.physicalId);
        CHECK(tInfo.familyIndex == gInfo.familyIndex);
    }

    // Cross-queue timeline chain: Transfer -> AsyncCompute -> Graphics
    auto t1 = queues.submitEmptySignal(rhi::QueueType::AsyncTransfer);
    REQUIRE(t1);
    CHECK(t1->valid());
    CHECK(t1->queueId == tInfo.physicalId);

    const std::array<rhi::QueueWait, 1> waitT1{
        rhi::QueueWait{*t1, rhi::PipelineStage::ComputeShader}};
    auto c1 = queues.submitEmptySignal(rhi::QueueType::AsyncCompute, waitT1);
    REQUIRE(c1);
    CHECK(c1->valid());
    if (cInfo.physicalId == tInfo.physicalId) {
        CHECK(c1->value > t1->value);
    }

    const std::array<rhi::QueueWait, 1> waitC1{
        rhi::QueueWait{*c1, rhi::PipelineStage::AllGraphics}};
    auto g1 = queues.submitEmptySignal(rhi::QueueType::Graphics, waitC1);
    REQUIRE(g1);
    CHECK(g1->valid());

    REQUIRE(queues.wait(*g1));
    CHECK(queues.isComplete(*t1).value_or(false));
    CHECK(queues.isComplete(*c1).value_or(false));
    CHECK(queues.isComplete(*g1).value_or(false));

    // FrameClock 2-frame in-flight window + RetireQueue automatic reclamation at beginFrame()
    bool retiredCallbackRan = false;
    rhi::RetireRecordId tracked = dev.retireQueue().track(
        rhi::RetireResourceKind::Buffer, [&]() { retiredCallbackRan = true; });
    dev.retireQueue().pinForRecording(tracked);

    for (std::uint64_t expectedFrame = 1u; expectedFrame <= 6u; ++expectedFrame) {
        auto frame = dev.beginFrame();
        REQUIRE(frame);
        CHECK(*frame == expectedFrame);
        CHECK(dev.frameClock().cpuFrame() == expectedFrame);
        CHECK(
            dev.frameClock().currentFrameSlot() ==
            static_cast<std::uint32_t>((expectedFrame - 1u) % 2u));

        auto submitPt = queues.submitEmptySignal(rhi::QueueType::Graphics);
        REQUIRE(submitPt);

        if (expectedFrame == 1u) {
            dev.retireQueue().retire(tracked);
            dev.retireQueue().unpinAndRecordUse(tracked, *submitPt);
        }

        dev.endFrame(*submitPt);
    }

    REQUIRE(dev.waitIdle());
    auto finalFrame = dev.beginFrame();
    REQUIRE(finalFrame);
    CHECK(retiredCallbackRan);
    CHECK(dev.frameClock().completedFrame() >= 5u);

    const auto closed = dev.close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

TEST_CASE(
    "P2a RetireQueue recording-pin submit vs discard, cross-queue SyncPointSet, and dependency "
    "order",
    "[rhi-retire-queue-deferred-reclaim]") {
    rhi::RetireQueue rq;
    std::vector<std::string> destroyLog;

    // 1. Order A: Destroy between record and submit -> SUBMIT path
    {
        destroyLog.clear();
        const auto imgId =
            rq.track(rhi::RetireResourceKind::Image, [&]() { destroyLog.push_back("Image"); });
        const auto viewId = rq.track(
            rhi::RetireResourceKind::ImageView, [&]() { destroyLog.push_back("ImageView"); });
        const auto slotId = rq.track(
            rhi::RetireResourceKind::BindlessSlot, [&]() { destroyLog.push_back("BindlessSlot"); });

        rq.pinForRecording(imgId);
        rq.pinForRecording(viewId);
        rq.pinForRecording(slotId);

        // External handle destruction happens BEFORE submit
        rq.retire(imgId);
        rq.retire(viewId);
        rq.retire(slotId);

        CHECK(rq.isRetired(imgId));
        CHECK(rq.recordingBorrowCount(imgId) == 1u);

        // Even high GPU completion values MUST NOT reclaim while recording holds borrows!
        const std::array<std::uint64_t, rhi::kMaxPhysicalQueues> highDone{100u, 100u, 100u};
        CHECK(rq.reclaim(highDone) == 0u);
        CHECK(destroyLog.empty());

        // Submit succeeds at Graphics SyncPoint(0, 5)
        const rhi::SyncPoint sp{0u, 5u};
        rq.unpinAndRecordUse(imgId, sp);
        rq.unpinAndRecordUse(viewId, sp);
        rq.unpinAndRecordUse(slotId, sp);
        CHECK(rq.recordingBorrowCount(imgId) == 0u);

        // Still in flight at Graphics = 4 -> MUST NOT reclaim
        const std::array<std::uint64_t, rhi::kMaxPhysicalQueues> notYet{4u, 0u, 0u};
        CHECK(rq.reclaim(notYet) == 0u);
        CHECK(destroyLog.empty());

        // Reaches Graphics = 5 -> reclaimed in strict dependency reverse order
        const std::array<std::uint64_t, rhi::kMaxPhysicalQueues> done{5u, 0u, 0u};
        CHECK(rq.reclaim(done) == 3u);
        REQUIRE(destroyLog.size() == 3u);
        CHECK(destroyLog[0] == "BindlessSlot");
        CHECK(destroyLog[1] == "ImageView");
        CHECK(destroyLog[2] == "Image");
        CHECK(rq.trackedCount() == 0u);
    }

    // 2. Order B: Destroy between record and submit -> DISCARD path
    {
        destroyLog.clear();
        const auto bufId =
            rq.track(rhi::RetireResourceKind::Buffer, [&]() { destroyLog.push_back("Buffer"); });
        const auto imgId =
            rq.track(rhi::RetireResourceKind::Image, [&]() { destroyLog.push_back("Image"); });
        const auto slotId = rq.track(
            rhi::RetireResourceKind::BindlessSlot, [&]() { destroyLog.push_back("BindlessSlot"); });

        rq.pinForRecording(bufId);
        rq.pinForRecording(imgId);
        rq.pinForRecording(slotId);

        rq.retire(bufId);
        rq.retire(imgId);
        rq.retire(slotId);

        const std::array<std::uint64_t, rhi::kMaxPhysicalQueues> highDone{100u, 100u, 100u};
        CHECK(rq.reclaim(highDone) == 0u);

        // Discard recording: release borrows without adding any GPU SyncPoint
        rq.unpinWithoutSubmit(bufId);
        rq.unpinWithoutSubmit(imgId);
        rq.unpinWithoutSubmit(slotId);

        const std::array<std::uint64_t, rhi::kMaxPhysicalQueues> zeroDone{0u, 0u, 0u};
        CHECK(rq.reclaim(zeroDone) == 3u);
        REQUIRE(destroyLog.size() == 3u);
        CHECK(destroyLog[0] == "BindlessSlot");
        CHECK(destroyLog[1] == "Image");
        CHECK(destroyLog[2] == "Buffer");
    }

    // 3. Cross-queue SyncPointSet: Graphics done (3), Transfer still in flight (6 < 7)
    {
        destroyLog.clear();
        const auto imgId =
            rq.track(rhi::RetireResourceKind::Image, [&]() { destroyLog.push_back("Image"); });
        const auto slotId = rq.track(
            rhi::RetireResourceKind::BindlessSlot, [&]() { destroyLog.push_back("BindlessSlot"); });
        const auto pipeId = rq.track(
            rhi::RetireResourceKind::Pipeline, [&]() { destroyLog.push_back("Pipeline"); });
        const auto shaderId = rq.track(
            rhi::RetireResourceKind::ShaderModule, [&]() { destroyLog.push_back("ShaderModule"); });

        // Graphics used all 4 at value 3; AsyncTransfer (queue 2) also still uses img + slot at
        // value 7
        rq.recordUse(imgId, rhi::SyncPoint{0u, 3u});
        rq.recordUse(imgId, rhi::SyncPoint{2u, 7u});
        rq.recordUse(slotId, rhi::SyncPoint{0u, 3u});
        rq.recordUse(slotId, rhi::SyncPoint{2u, 7u});
        rq.recordUse(pipeId, rhi::SyncPoint{0u, 3u});
        rq.recordUse(shaderId, rhi::SyncPoint{0u, 3u});

        rq.retire(shaderId);
        rq.retire(pipeId);
        rq.retire(imgId);
        rq.retire(slotId);

        // Graphics=3 complete, Transfer=6 still pending (<7): image & slot MUST remain occupied!
        const std::array<std::uint64_t, rhi::kMaxPhysicalQueues> graphicsDoneOnly{3u, 0u, 6u};
        CHECK(rq.reclaim(graphicsDoneOnly) == 2u);
        CHECK(rq.isTracked(imgId));
        CHECK(rq.isTracked(slotId));
        REQUIRE(destroyLog.size() == 2u);
        CHECK(destroyLog[0] == "Pipeline");
        CHECK(destroyLog[1] == "ShaderModule");

        // Transfer reaches 7 -> image & slot now reclaim in dependency order
        destroyLog.clear();
        const std::array<std::uint64_t, rhi::kMaxPhysicalQueues> allDone{3u, 0u, 7u};
        CHECK(rq.reclaim(allDone) == 2u);
        CHECK_FALSE(rq.isTracked(imgId));
        CHECK_FALSE(rq.isTracked(slotId));
        REQUIRE(destroyLog.size() == 2u);
        CHECK(destroyLog[0] == "BindlessSlot");
        CHECK(destroyLog[1] == "Image");
    }

    // 4. Full dependency ordering across all resource kinds + shutdown + abandonAll
    {
        destroyLog.clear();
        const auto sId = rq.track(
            rhi::RetireResourceKind::ShaderModule, [&]() { destroyLog.push_back("Shader"); });
        const auto pId = rq.track(
            rhi::RetireResourceKind::Pipeline, [&]() { destroyLog.push_back("Pipeline"); });
        const auto sampId =
            rq.track(rhi::RetireResourceKind::Sampler, [&]() { destroyLog.push_back("Sampler"); });
        const auto bId =
            rq.track(rhi::RetireResourceKind::Buffer, [&]() { destroyLog.push_back("Buffer"); });
        const auto iId =
            rq.track(rhi::RetireResourceKind::Image, [&]() { destroyLog.push_back("Image"); });
        const auto vId =
            rq.track(rhi::RetireResourceKind::ImageView, [&]() { destroyLog.push_back("View"); });
        const auto blId = rq.track(
            rhi::RetireResourceKind::BindlessSlot, [&]() { destroyLog.push_back("Bindless"); });
        static_cast<void>(sId);
        static_cast<void>(pId);
        static_cast<void>(sampId);
        static_cast<void>(bId);
        static_cast<void>(iId);
        static_cast<void>(vId);
        static_cast<void>(blId);

        CHECK(rhi::detail::RetireQueueShutdownAccess::reclaimAllForShutdown(rq) == 7u);
        const std::vector<std::string> expected{
            "Bindless", "View", "Image", "Buffer", "Sampler", "Pipeline", "Shader"};
        CHECK(destroyLog == expected);
        CHECK(rq.trackedCount() == 0u);

        bool abandonedInvoked = false;
        static_cast<void>(
            rq.track(rhi::RetireResourceKind::Generic, [&]() { abandonedInvoked = true; }));
        rhi::detail::RetireQueueShutdownAccess::abandonAll(rq);
        CHECK_FALSE(abandonedInvoked);
        CHECK(rq.trackedCount() == 0u);
    }
}

} // namespace
