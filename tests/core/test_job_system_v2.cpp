#include "core/JobSystem.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

namespace {

TEST_CASE(
    "T63 Dual-lane isolation: saturated Background lane never blocks Frame lane",
    "[core-job-system-v2]") {
    using namespace ar::core;

    JobSystemConfig cfg{};
    cfg.workerCount = 2u;           // Frame lane
    cfg.backgroundWorkerCount = 1u; // Dedicated Background lane
    cfg.maxQueuedJobs = 64u;
    auto poolRes = JobSystem::create(cfg);
    REQUIRE(poolRes.has_value());
    auto& jobs = **poolRes;

    std::atomic<bool> releaseBg{false};
    std::atomic<bool> bgStarted{false};

    JobSubmitDesc bgDesc{};
    bgDesc.lane = JobLane::Background;
    auto bgHandle =
        jobs.submitTask<int>(bgDesc, [&](const CancelToken&) -> std::expected<int, Error> {
            bgStarted.store(true, std::memory_order_release);
            while (!releaseBg.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return 7;
        });
    REQUIRE(bgHandle.has_value());

    while (!bgStarted.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // While the single Background worker is completely occupied, Frame tasks must finish promptly.
    JobSubmitDesc frameDesc{};
    frameDesc.lane = JobLane::Frame;
    auto frameHandle = jobs.submitTask<int>(
        frameDesc, [](const CancelToken&) -> std::expected<int, Error> { return 42; });
    REQUIRE(frameHandle.has_value());
    const TaskOutcome<int> frameOutcome = frameHandle->waitAndTake(jobs);
    REQUIRE(frameOutcome.status == JobStatus::Succeeded);
    REQUIRE(frameOutcome.result.has_value());
    REQUIRE(*frameOutcome.result == 42);

    releaseBg.store(true, std::memory_order_release);
    const TaskOutcome<int> bgOutcome = bgHandle->waitAndTake(jobs);
    REQUIRE(bgOutcome.status == JobStatus::Succeeded);
    REQUIRE(*bgOutcome.result == 7);

    jobs.stopAccepting();
    jobs.shutdown();
}

TEST_CASE(
    "T63 Nested wait and nested parallelFor on 1 Frame worker never deadlock",
    "[core-job-system-v2]") {
    using namespace ar::core;

    // Worst case for deadlock: only 1 Frame worker thread!
    JobSystemConfig cfg{};
    cfg.workerCount = 1u;
    cfg.backgroundWorkerCount = 1u;
    cfg.maxQueuedJobs = 128u;
    auto poolRes = JobSystem::create(cfg);
    REQUIRE(poolRes.has_value());
    auto& jobs = **poolRes;

    std::atomic<std::size_t> total{0u};
    const auto outerRes = jobs.parallelFor(
        16u, 2u, [&](std::size_t begin, std::size_t end, const CancelToken& cancel) {
            for (std::size_t i = begin; i < end; ++i) {
                // Nested parallelFor inside worker!
                auto innerRes = jobs.parallelFor(
                    8u,
                    2u,
                    [&](std::size_t ib, std::size_t ie, const CancelToken&) {
                        total.fetch_add(ie - ib, std::memory_order_relaxed);
                    },
                    cancel);
                REQUIRE(innerRes.has_value());

                // Nested submitTask + wait inside worker!
                JobSubmitDesc childDesc{};
                childDesc.lane = JobLane::Frame;
                auto child = jobs.submitTask<int>(
                    childDesc, [](const CancelToken&) -> std::expected<int, Error> { return 1; });
                REQUIRE(child.has_value());
                const auto outcome = child->waitAndTake(jobs);
                REQUIRE(outcome.status == JobStatus::Succeeded);
                total.fetch_add(
                    static_cast<std::size_t>(*outcome.result), std::memory_order_relaxed);
            }
        });
    REQUIRE(outerRes.has_value());
    // 16 * (8 + 1) = 144
    REQUIRE(total.load() == 144u);

    jobs.stopAccepting();
    jobs.shutdown();
}

TEST_CASE(
    "T63 DAG business failure propagation, RunAlways cleanup, exception-to-Error, and sync mode",
    "[core-job-system-v2]") {
    using namespace ar::core;

    for (const std::size_t workers : {std::size_t{0u}, std::size_t{2u}}) {
        JobSystemConfig cfg{};
        cfg.workerCount = workers;
        cfg.backgroundWorkerCount = workers;
        cfg.maxQueuedJobs = 64u;
        auto poolRes = JobSystem::create(cfg);
        REQUIRE(poolRes.has_value());
        auto& jobs = **poolRes;

        // 1. Decode business failure -> Upload skipped (PropagateFailure) -> Cleanup runs
        // (RunAlways)
        std::atomic<bool> uploadRan{false};
        std::atomic<bool> cleanupRan{false};

        JobSubmitDesc decodeDesc{};
        decodeDesc.lane = JobLane::Background;
        auto decodeHandle = jobs.submitTask<std::unique_ptr<int>>(
            decodeDesc, [](const CancelToken&) -> std::expected<std::unique_ptr<int>, Error> {
                return std::unexpected(
                    Error{
                        ErrorCategory::InvalidArguments,
                        ErrorStage::Validation,
                        "corrupt PNG header",
                        std::nullopt});
            });
        REQUIRE(decodeHandle.has_value());

        const std::array<JobToken, 1> uploadPrereqs{decodeHandle->token()};
        JobSubmitDesc uploadDesc{};
        uploadDesc.lane = JobLane::Background;
        uploadDesc.prerequisites = uploadPrereqs;
        uploadDesc.failurePolicy = DependencyFailurePolicy::PropagateFailure;
        auto uploadHandle =
            jobs.submitTask<int>(uploadDesc, [&](const CancelToken&) -> std::expected<int, Error> {
                uploadRan.store(true, std::memory_order_release);
                return 1;
            });
        REQUIRE(uploadHandle.has_value());

        const std::array<JobToken, 1> cleanupPrereqs{uploadHandle->token()};
        JobSubmitDesc cleanupDesc{};
        cleanupDesc.lane = JobLane::Background;
        cleanupDesc.prerequisites = cleanupPrereqs;
        cleanupDesc.failurePolicy = DependencyFailurePolicy::RunAlways;
        auto cleanupHandle =
            jobs.submitTask<int>(cleanupDesc, [&](const CancelToken&) -> std::expected<int, Error> {
                cleanupRan.store(true, std::memory_order_release);
                return 99;
            });
        REQUIRE(cleanupHandle.has_value());

        const auto cleanupOutcome = cleanupHandle->waitAndTake(jobs);
        const auto uploadOutcome = uploadHandle->waitAndTake(jobs);
        const auto decodeOutcome = decodeHandle->waitAndTake(jobs);

        REQUIRE(decodeOutcome.status == JobStatus::Failed);
        REQUIRE_FALSE(decodeOutcome.result.has_value());
        REQUIRE(decodeOutcome.result.error().message == "corrupt PNG header");

        REQUIRE_FALSE(uploadRan.load());
        REQUIRE(uploadOutcome.status == JobStatus::Failed);
        REQUIRE_FALSE(uploadOutcome.result.has_value());
        REQUIRE(uploadOutcome.result.error().message == "corrupt PNG header");

        REQUIRE(cleanupRan.load());
        REQUIRE(cleanupOutcome.status == JobStatus::Succeeded);
        REQUIRE(*cleanupOutcome.result == 99);

        // 2. Unhandled exception converted to JobStatus::Failed + Error (never silently swallowed!)
        JobSubmitDesc exDesc{};
        exDesc.lane = JobLane::Background;
        auto exHandle =
            jobs.submitTask<int>(exDesc, [](const CancelToken&) -> std::expected<int, Error> {
                throw std::runtime_error("boom-from-worker");
            });
        REQUIRE(exHandle.has_value());
        const auto exOutcome = exHandle->waitAndTake(jobs);
        REQUIRE(exOutcome.status == JobStatus::Failed);
        REQUIRE_FALSE(exOutcome.result.has_value());
        REQUIRE(exOutcome.result.error().category == ErrorCategory::InternalError);
        REQUIRE(exOutcome.result.error().message.find("boom-from-worker") != std::string::npos);

        jobs.stopAccepting();
        jobs.shutdown();
    }
}

TEST_CASE(
    "T63 MainThreadInbox generation filtering and full-inbox close without deadlock",
    "[core-job-system-v2]") {
    using namespace ar::core;

    // 1. Capacity = 1, 1 unconsumed message already inside, 2nd worker completing during close()!
    MainThreadInbox<int> inbox(1u);
    REQUIRE(inbox.tryPush(100, /*requestGeneration=*/1u) == InboxPushStatus::Ok);
    REQUIRE(inbox.tryPush(200, /*requestGeneration=*/1u) == InboxPushStatus::Full);

    JobSystemConfig cfg{};
    cfg.workerCount = 1u;
    cfg.backgroundWorkerCount = 1u;
    auto poolRes = JobSystem::create(cfg);
    REQUIRE(poolRes.has_value());
    auto& jobs = **poolRes;

    std::atomic<bool> secondEnteredBlockingPush{false};
    std::atomic<InboxPushStatus> secondPushStatus{InboxPushStatus::Ok};

    JobSubmitDesc desc{};
    desc.lane = JobLane::Background;
    auto h2 = jobs.submitTask<int>(desc, [&](const CancelToken&) -> std::expected<int, Error> {
        secondEnteredBlockingPush.store(true, std::memory_order_release);
        const InboxPushStatus st = inbox.pushBlocking(200, 1u);
        secondPushStatus.store(st, std::memory_order_release);
        return 200;
    });
    REQUIRE(h2.has_value());

    while (!secondEnteredBlockingPush.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // Deterministic shutdown order: stopAccepting -> inbox.close() wakes producer -> shutdown/join
    jobs.stopAccepting();
    inbox.close();
    jobs.shutdown();

    REQUIRE(secondPushStatus.load() == InboxPushStatus::Closed);
    // Even though inbox notification failed/closed, TaskHandle independently holds terminal
    // outcome!
    const auto h2Outcome = h2->waitAndTake(jobs);
    REQUIRE(h2Outcome.status == JobStatus::Succeeded);
    REQUIRE(*h2Outcome.result == 200);

    // 2. Generation filtering on drain
    MainThreadInbox<std::string> genInbox(8u);
    REQUIRE(genInbox.tryPush("stale-scene-1", 1u) == InboxPushStatus::Ok);
    REQUIRE(genInbox.tryPush("active-scene-2-a", 2u) == InboxPushStatus::Ok);
    REQUIRE(genInbox.tryPush("active-scene-2-b", 2u) == InboxPushStatus::Ok);

    std::vector<std::string> delivered;
    const std::size_t drained = genInbox.drain(2u, [&](std::string&& item, std::uint64_t gen) {
        if (gen == 2u) {
            delivered.push_back(std::move(item));
        }
    });
    REQUIRE(drained == 2u);
    REQUIRE(delivered.size() == 1u);
    REQUIRE(delivered[0] == "active-scene-2-a");

    const std::size_t drainedRest = genInbox.drain(0u, [&](std::string&& item, std::uint64_t gen) {
        if (gen == 2u) {
            delivered.push_back(std::move(item));
        }
    });
    REQUIRE(drainedRest == 1u);
    REQUIRE(delivered.size() == 2u);
    REQUIRE(delivered[1] == "active-scene-2-b");
}

TEST_CASE(
    "T63 parallelFor converts exceptions to Error without use-after-free across modes",
    "[core-job-system-v2]") {
    using namespace ar::core;

    for (const std::size_t workers : {std::size_t{0u}, std::size_t{2u}}) {
        JobSystemConfig cfg{};
        cfg.workerCount = workers;
        cfg.backgroundWorkerCount = workers;
        cfg.maxQueuedJobs = 64u;
        auto poolRes = JobSystem::create(cfg);
        REQUIRE(poolRes.has_value());
        auto& jobs = **poolRes;

        const auto res =
            jobs.parallelFor(64u, 4u, [](std::size_t begin, std::size_t end, const CancelToken&) {
                if (begin <= 20u && end > 20u) {
                    throw std::runtime_error("parallelFor-chunk-boom");
                }
            });
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == ErrorCategory::InternalError);
        CHECK(res.error().message.find("parallelFor-chunk-boom") != std::string::npos);

        jobs.stopAccepting();
        jobs.shutdown();
    }
}

} // namespace
