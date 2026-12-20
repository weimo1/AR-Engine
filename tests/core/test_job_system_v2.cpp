#include "core/JobSystem.h"

#include <array>
#include <barrier>
#include <semaphore>
#include <cstring>
#include "JobSystemTestHooks.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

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

#if defined(AR_ENABLE_TEST_HOOKS)
struct CompletionGate {
    std::binary_semaphore entered{0};
    std::binary_semaphore resume{0};
};
static std::atomic<CompletionGate*> activeCompletionGate{nullptr};
static void pauseCompletion(const char* name) {
    if (name && std::strcmp(name, "publish-window") == 0) {
        if (auto* gate = activeCompletionGate.load(std::memory_order_acquire)) {
            gate->entered.release();
            gate->resume.acquire();
        }
    }
}

TEST_CASE(
    "Dependency registered during completion observes the published failure",
    "[core-job-system-v2]") {
    using namespace ar::core;
    JobSystemConfig config{};
    config.workerCount = 1u;
    config.backgroundWorkerCount = 1u;
    auto created = JobSystem::create(config);
    REQUIRE(created.has_value());
    auto& jobs = **created;
    const bool cancelPredecessor = GENERATE(false, true);
    CancelSource cancellation;
    std::atomic<bool> ordinaryRan{false};
    std::atomic<bool> alwaysRan{false};
    CompletionGate gate;
    activeCompletionGate.store(&gate);
    detail::setCompletionProbeForTesting(&pauseCompletion);
    struct Cleanup {
        JobSystem& jobs;
        CompletionGate& gate;
        bool resumed = false;
        void resume() {
            if (!resumed) {
                gate.resume.release();
                resumed = true;
            }
        }
        ~Cleanup() {
            resume();
            jobs.shutdown();
            detail::setCompletionProbeForTesting(nullptr);
            activeCompletionGate.store(nullptr);
        }
    } cleanup{jobs, gate};
    JobSubmitDesc before{};
    before.lane = JobLane::Frame;
    before.debugName = "publish-window";
    before.cancel = cancellation.token();
    auto predecessor =
        jobs.submitTask<int>(before, [&](const CancelToken&) -> std::expected<int, Error> {
            if (cancelPredecessor) {
                cancellation.cancel();
                return 0;
            }
            return std::unexpected(
                Error{ErrorCategory::InvalidState, ErrorStage::Validation, "failed predecessor"});
        });
    REQUIRE(predecessor.has_value());
    REQUIRE(gate.entered.try_acquire_for(std::chrono::seconds(5)));
    const std::array prerequisites{predecessor->token()};
    JobSubmitDesc dependent{};
    dependent.lane = JobLane::Background;
    dependent.prerequisites = prerequisites;
    auto ordinary =
        jobs.submitTask<int>(dependent, [&](const CancelToken&) -> std::expected<int, Error> {
            ordinaryRan.store(true);
            return 1;
        });
    REQUIRE(ordinary.has_value());
    dependent.failurePolicy = DependencyFailurePolicy::RunAlways;
    auto always =
        jobs.submitTask<int>(dependent, [&](const CancelToken&) -> std::expected<int, Error> {
            alwaysRan.store(true);
            return 2;
        });
    REQUIRE(always.has_value());
    cleanup.resume();
    const auto expectedStatus = cancelPredecessor ? JobStatus::Cancelled : JobStatus::Failed;
    CHECK(ordinary->waitAndTake(jobs).status == expectedStatus);
    CHECK_FALSE(ordinaryRan.load());
    CHECK(always->waitAndTake(jobs).status == JobStatus::Succeeded);
    CHECK(alwaysRan.load());
    CHECK(predecessor->waitAndTake(jobs).status == expectedStatus);
}
#endif

TEST_CASE(
    "Terminal status is published after callable capture destruction", "[core-job-system-v2]") {
    using namespace ar::core;
    JobSystemConfig config{};
    config.workerCount = 1u;
    auto created = JobSystem::create(config);
    REQUIRE(created.has_value());
    auto& jobs = **created;
    std::binary_semaphore entered{0};
    std::binary_semaphore resume{0};
    struct Capture {
        std::binary_semaphore& entered;
        std::binary_semaphore& resume;
        ~Capture() {
            entered.release();
            resume.acquire();
        }
    };
    struct Cleanup {
        JobSystem& jobs;
        std::binary_semaphore& resume;
        bool resumed = false;
        void release() {
            if (!resumed) {
                resume.release();
                resumed = true;
            }
        }
        ~Cleanup() {
            release();
            jobs.shutdown();
        }
    } cleanup{jobs, resume};
    auto capture = std::unique_ptr<Capture>(new Capture{entered, resume});
    JobSubmitDesc desc{};
    desc.lane = JobLane::Frame;
    auto task = jobs.submitTask<int>(
        desc, [capture = std::move(capture)](const CancelToken&) -> std::expected<int, Error> {
            return 7;
        });
    REQUIRE(task.has_value());
    REQUIRE(entered.try_acquire_for(std::chrono::seconds(5)));
    CHECK_FALSE(task->done());

    // Registering a new dependent while the predecessor's callable capture is still being
    // destroyed (completing == true, finalized == false) must still observe the final publication
    // without blocking on self.
    std::atomic<bool> dependentRan{false};
    const std::array prereqs{task->token()};
    JobSubmitDesc depDesc{};
    depDesc.lane = JobLane::Frame;
    depDesc.prerequisites = prereqs;
    auto dependent =
        jobs.submitTask<int>(depDesc, [&](const CancelToken&) -> std::expected<int, Error> {
            dependentRan.store(true, std::memory_order_release);
            return 14;
        });
    REQUIRE(dependent.has_value());
    CHECK_FALSE(dependentRan.load(std::memory_order_acquire));

    cleanup.release();
    CHECK(*task->waitAndTake(jobs).result == 7);
    const auto depOutcome = dependent->waitAndTake(jobs);
    CHECK(depOutcome.status == JobStatus::Succeeded);
    REQUIRE(depOutcome.result.has_value());
    CHECK(*depOutcome.result == 14);
    CHECK(dependentRan.load(std::memory_order_acquire));
}

TEST_CASE("Copied task handles have one concurrent result claimant", "[core-job-system-v2]") {
    using namespace ar::core;
    auto created = JobSystem::create(JobSystemConfig{});
    REQUIRE(created.has_value());
    auto& jobs = **created;
    auto task = jobs.submitTask<std::unique_ptr<int>>(
        JobSubmitDesc{}, [](const CancelToken&) -> std::expected<std::unique_ptr<int>, Error> {
            return std::make_unique<int>(42);
        });
    REQUIRE(task.has_value());
    std::atomic<unsigned> claimed{0u};
    std::atomic<unsigned> value{0u};
    std::barrier start{9};
    std::vector<std::jthread> threads;
    for (unsigned i = 0u; i < 8u; ++i) {
        threads.emplace_back([handle = *task, &start, &claimed, &value]() mutable {
            start.arrive_and_wait();
            auto result = handle.tryTake();
            if (result && result->result && *result->result) {
                claimed.fetch_add(1u);
                value.store(static_cast<unsigned>(**result->result));
            }
        });
    }
    start.arrive_and_wait();
    threads.clear();
    CHECK(claimed.load() == 1u);
    CHECK(value.load() == 42u);
    CHECK_FALSE(task->tryTake().has_value());
}

TEST_CASE("Void task copies also share a single result claim", "[core-job-system-v2]") {
    using namespace ar::core;
    auto created = JobSystem::create(JobSystemConfig{});
    REQUIRE(created.has_value());
    auto task = (*created)->submitTask<void>(
        JobSubmitDesc{}, [](const CancelToken&) -> std::expected<void, Error> { return {}; });
    REQUIRE(task.has_value());
    auto copy = *task;
    REQUIRE(task->tryTake().has_value());
    CHECK_FALSE(copy.tryTake().has_value());
    CHECK(copy.token().done());
}

TEST_CASE(
    "JobSystem executes zero-worker Frame lane inline even with Background workers and enforces "
    "atomic capacity backpressure across threads and dependencies",
    "[core-job-system-v2]") {
    using namespace ar::core;

    // 1. Frame 0, Background 0 -> deterministic inline sync execution on both lanes.
    {
        JobSystemConfig cfg{};
        cfg.workerCount = 0u;
        cfg.backgroundWorkerCount = 0u;
        auto created = JobSystem::create(cfg);
        REQUIRE(created.has_value());
        auto& jobs = **created;
        int ran = 0;
        auto h = jobs.submit([&](const CancelToken&) { ran += 1; });
        REQUIRE(h.has_value());
        CHECK(h->done());
        CHECK(ran == 1);
    }

    // 2. Frame 0, Background 1 -> legacy submit() and prerequisite-gated Frame tasks never hang.
    {
        JobSystemConfig cfg{};
        cfg.workerCount = 0u;
        cfg.backgroundWorkerCount = 1u;
        auto created = JobSystem::create(cfg);
        REQUIRE(created.has_value());
        auto& jobs = **created;

        std::atomic<int> frameRan{0};
        auto legacy = jobs.submit([&](const CancelToken&) { frameRan.fetch_add(1); });
        REQUIRE(legacy.has_value());
        legacy->wait();
        CHECK(legacy->status() == JobStatus::Succeeded);
        CHECK(frameRan.load() == 1);

        // Background prerequisite -> Frame dependent executes inline when prerequisite finishes.
        JobSubmitDesc bgDesc{};
        bgDesc.lane = JobLane::Background;
        auto bgTask = jobs.submitTask<int>(
            bgDesc, [](const CancelToken&) -> std::expected<int, Error> { return 99; });
        REQUIRE(bgTask.has_value());

        const std::array prereqs{bgTask->token()};
        JobSubmitDesc frameDepDesc{};
        frameDepDesc.lane = JobLane::Frame;
        frameDepDesc.prerequisites = prereqs;
        auto frameDep = jobs.submitTask<int>(
            frameDepDesc, [&](const CancelToken&) -> std::expected<int, Error> {
                frameRan.fetch_add(10);
                return 100;
            });
        REQUIRE(frameDep.has_value());
        auto res = frameDep->waitAndTake(jobs);
        CHECK(res.status == JobStatus::Succeeded);
        REQUIRE(res.result.has_value());
        CHECK(*res.result == 100);
        CHECK(frameRan.load() == 11);
    }

    // 3. Multi-threaded concurrent submit strictly enforces maxQueuedJobs backpressure.
    {
        JobSystemConfig cfg{};
        cfg.workerCount = 1u;
        cfg.backgroundWorkerCount = 0u;
        cfg.maxQueuedJobs = 4u;
        auto created = JobSystem::create(cfg);
        REQUIRE(created.has_value());
        auto& jobs = **created;

        std::binary_semaphore workerEntered{0};
        std::binary_semaphore releaseWorker{0};
        auto blocker = jobs.submit([&](const CancelToken&) {
            workerEntered.release();
            releaseWorker.acquire();
        });
        REQUIRE(blocker.has_value());
        REQUIRE(workerEntered.try_acquire_for(std::chrono::seconds(5)));

        // Worker is blocked running `blocker` (its slot was released on dequeue), so up to
        // maxQueuedJobs (4) concurrent submissions may be accepted while the rest must be rejected.
        std::atomic<std::size_t> accepted{0u};
        std::atomic<std::size_t> rejected{0u};
        std::barrier start{4};
        std::vector<std::jthread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&]() {
                start.arrive_and_wait();
                for (int k = 0; k < 5; ++k) {
                    auto h = jobs.submit([](const CancelToken&) {});
                    if (h.has_value()) {
                        accepted.fetch_add(1u);
                    } else {
                        rejected.fetch_add(1u);
                    }
                }
            });
        }
        threads.clear();
        CHECK(accepted.load() == 4u);
        CHECK(rejected.load() == 16u);
        releaseWorker.release();
        jobs.shutdown();
    }

    // 4. Prerequisite-gated jobs also obey maxQueuedJobs and release slots cleanly after
    // completion.
    {
        JobSystemConfig cfg{};
        cfg.workerCount = 1u;
        cfg.backgroundWorkerCount = 1u;
        cfg.maxQueuedJobs = 3u;
        auto created = JobSystem::create(cfg);
        REQUIRE(created.has_value());
        auto& jobs = **created;

        std::binary_semaphore bgEntered{0};
        std::binary_semaphore bgRelease{0};
        JobSubmitDesc bgDesc{};
        bgDesc.lane = JobLane::Background;
        auto gate =
            jobs.submitTask<void>(bgDesc, [&](const CancelToken&) -> std::expected<void, Error> {
                bgEntered.release();
                bgRelease.acquire();
                return {};
            });
        REQUIRE(gate.has_value());
        REQUIRE(bgEntered.try_acquire_for(std::chrono::seconds(5)));

        const std::array prereqs{gate->token()};
        JobSubmitDesc depDesc{};
        depDesc.lane = JobLane::Frame;
        depDesc.prerequisites = prereqs;

        std::vector<TaskHandle<int>> acceptedDeps;
        std::size_t rejectedDeps = 0u;
        for (int i = 0; i < 6; ++i) {
            auto dep = jobs.submitTask<int>(
                depDesc, [i](const CancelToken&) -> std::expected<int, Error> { return i; });
            if (dep.has_value()) {
                acceptedDeps.push_back(std::move(*dep));
            } else {
                ++rejectedDeps;
            }
        }
        CHECK(acceptedDeps.size() == 3u);
        CHECK(rejectedDeps == 3u);

        bgRelease.release();
        for (auto& dep : acceptedDeps) {
            CHECK(dep.waitAndTake(jobs).status == JobStatus::Succeeded);
        }

        // After completion, reserved slots are fully released and new submissions succeed.
        auto after = jobs.submit([](const CancelToken&) {});
        REQUIRE(after.has_value());
        after->wait();
        CHECK(after->status() == JobStatus::Succeeded);
    }

#if defined(AR_ENABLE_TEST_HOOKS)
    // 5. Exception during prerequisite dependent attachment rolls back reservedPending and detaches
    // previously wired prerequisites without leaking capacity.
    {
        JobSystemConfig cfg{};
        cfg.workerCount = 1u;
        cfg.backgroundWorkerCount = 1u;
        cfg.maxQueuedJobs = 1u;
        auto created = JobSystem::create(cfg);
        REQUIRE(created.has_value());
        auto& jobs = **created;

        std::binary_semaphore bgEntered{0};
        std::binary_semaphore bgRelease{0};
        JobSubmitDesc bgDesc{};
        bgDesc.lane = JobLane::Background;
        auto gate =
            jobs.submitTask<void>(bgDesc, [&](const CancelToken&) -> std::expected<void, Error> {
                bgEntered.release();
                bgRelease.acquire();
                return {};
            });
        REQUIRE(gate.has_value());
        REQUIRE(bgEntered.try_acquire_for(std::chrono::seconds(5)));

        const std::array prereqs{gate->token()};
        JobSubmitDesc depDesc{};
        depDesc.lane = JobLane::Frame;
        depDesc.prerequisites = prereqs;

        detail::failNextDependentAttachForTesting();
        auto failedAttach = jobs.submitTask<int>(
            depDesc, [](const CancelToken&) -> std::expected<int, Error> { return 1; });
        REQUIRE_FALSE(failedAttach.has_value());
        CHECK(failedAttach.error().category == ErrorCategory::OutputFailed);

        // The single Frame lane slot (maxQueuedJobs == 1) must have been rolled back cleanly.
        auto retryDep = jobs.submitTask<int>(
            depDesc, [](const CancelToken&) -> std::expected<int, Error> { return 77; });
        REQUIRE(retryDep.has_value());

        bgRelease.release();
        auto res = retryDep->waitAndTake(jobs);
        CHECK(res.status == JobStatus::Succeeded);
        REQUIRE(res.result.has_value());
        CHECK(*res.result == 77);
    }

    // 6. Allocation failure during worker-thread dispatchReadyNode enqueue completes the job as
    // Failed without escaping the worker thread and releases the reserved lane slot.
    {
        JobSystemConfig cfg{};
        cfg.workerCount = 1u;
        cfg.backgroundWorkerCount = 1u;
        cfg.maxQueuedJobs = 1u;
        auto created = JobSystem::create(cfg);
        REQUIRE(created.has_value());
        auto& jobs = **created;

        std::binary_semaphore bgEntered{0};
        std::binary_semaphore bgRelease{0};
        JobSubmitDesc bgDesc{};
        bgDesc.lane = JobLane::Background;
        auto gate =
            jobs.submitTask<void>(bgDesc, [&](const CancelToken&) -> std::expected<void, Error> {
                bgEntered.release();
                bgRelease.acquire();
                return {};
            });
        REQUIRE(gate.has_value());
        REQUIRE(bgEntered.try_acquire_for(std::chrono::seconds(5)));

        const std::array prereqs{gate->token()};
        JobSubmitDesc depDesc{};
        depDesc.lane = JobLane::Frame;
        depDesc.prerequisites = prereqs;
        auto dep = jobs.submitTask<int>(
            depDesc, [](const CancelToken&) -> std::expected<int, Error> { return 1; });
        REQUIRE(dep.has_value());

        detail::failNextLaneEnqueueForTesting();
        bgRelease.release();
        auto failedRes = dep->waitAndTake(jobs);
        CHECK(failedRes.status == JobStatus::Failed);
        REQUIRE_FALSE(failedRes.result.has_value());
        CHECK(failedRes.result.error().category == ErrorCategory::OutputFailed);

        // Slot must be released so a full-capacity submission succeeds immediately afterward.
        auto next = jobs.submit([](const CancelToken&) {});
        REQUIRE(next.has_value());
        next->wait();
        CHECK(next->status() == JobStatus::Succeeded);
    }
#endif
}
