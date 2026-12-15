#include "core/JobSystem.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "core/Profile.h"
#include "JobSystemTestHooks.h"

namespace ar::core {

struct CancelToken::State {
    std::atomic<bool> cancelled{false};
};

CancelToken::CancelToken(std::shared_ptr<State> state) noexcept : m_state(std::move(state)) {}

bool CancelToken::cancelled() const noexcept {
    return m_state != nullptr && m_state->cancelled.load(std::memory_order_acquire);
}

CancelSource::CancelSource() : m_state(std::make_shared<CancelToken::State>()) {}

void CancelSource::cancel() noexcept {
    if (m_state != nullptr) {
        m_state->cancelled.store(true, std::memory_order_release);
    }
}

bool CancelSource::cancelled() const noexcept {
    return m_state != nullptr && m_state->cancelled.load(std::memory_order_acquire);
}

CancelToken CancelSource::token() const noexcept {
    return CancelToken(m_state);
}

namespace detail {

#if defined(AR_ENABLE_TEST_HOOKS)
static std::atomic<CompletionProbe> completionProbe{nullptr};
static std::atomic<bool> failNextDependentAttach{false};
static std::atomic<bool> failNextLaneEnqueue{false};
void setCompletionProbeForTesting(CompletionProbe probe) noexcept {
    completionProbe.store(probe, std::memory_order_release);
}
void failNextDependentAttachForTesting() noexcept {
    failNextDependentAttach.store(true, std::memory_order_release);
}
void failNextLaneEnqueueForTesting() noexcept {
    failNextLaneEnqueue.store(true, std::memory_order_release);
}
#endif

struct JobNode {
    std::atomic<JobStatus> status{JobStatus::Pending};
    std::atomic<std::uint32_t> unfinishedDeps{0u};
    std::atomic<bool> dependencyFailed{false};
    std::atomic<bool> dependencyCancelled{false};

    mutable std::mutex depMutex;
    bool completing = false;
    bool finalized = false;
    std::atomic<bool> resultTaken{false};
    std::optional<Error> error;
    std::optional<Error> upstreamError;
    std::vector<std::shared_ptr<JobNode>> dependents;

    JobLane lane = JobLane::Frame;
    DependencyFailurePolicy failurePolicy = DependencyFailurePolicy::PropagateFailure;
    CancelToken cancel;
    const char* debugName = nullptr;
    std::atomic<bool> holdsLaneSlot{false};
    std::move_only_function<std::expected<void, Error>(const CancelToken&)> body;
};

} // namespace detail

namespace {

bool isTerminal(JobStatus status) noexcept {
    return status == JobStatus::Succeeded || status == JobStatus::Cancelled ||
           status == JobStatus::Failed;
}

Error makeJobError(ErrorCategory category, ErrorStage stage, std::string message) {
    return Error{category, stage, std::move(message), std::nullopt};
}

} // namespace

bool JobToken::claimResult() const noexcept {
    return m_node != nullptr && !m_node->resultTaken.exchange(true, std::memory_order_acq_rel);
}

bool JobToken::done() const noexcept {
    if (m_node == nullptr) {
        return true;
    }
    return isTerminal(m_node->status.load(std::memory_order_acquire));
}

JobStatus JobToken::status() const noexcept {
    if (m_node == nullptr) {
        return JobStatus::Succeeded;
    }
    return m_node->status.load(std::memory_order_acquire);
}

JobLane JobToken::lane() const noexcept {
    return m_node != nullptr ? m_node->lane : JobLane::Frame;
}

std::optional<Error> JobToken::error() const {
    if (m_node == nullptr) {
        return std::nullopt;
    }
    std::scoped_lock lock(m_node->depMutex);
    return m_node->error;
}

void JobToken::waitBlocking() const {
    if (m_node == nullptr) {
        return;
    }
    JobStatus current = m_node->status.load(std::memory_order_acquire);
    while (!isTerminal(current)) {
        m_node->status.wait(current, std::memory_order_acquire);
        current = m_node->status.load(std::memory_order_acquire);
    }
}

void JobHandle::wait() const {
    m_token.waitBlocking();
}

bool JobHandle::done() const noexcept {
    return m_token.done();
}

bool JobHandle::cancelled() const noexcept {
    return m_token.status() == JobStatus::Cancelled;
}

JobStatus JobHandle::status() const noexcept {
    return m_token.status();
}

struct JobSystem::Impl {
    struct LaneQueue {
        mutable std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::shared_ptr<detail::JobNode>> queue;
        std::vector<std::thread> workers;
        std::size_t reservedPending = 0u;
        bool stopping = false;
    };

    JobSystemConfig config;
    std::size_t frameWorkers = 0u;
    std::size_t bgWorkers = 0u;
    std::atomic<bool> accepting{true};
    LaneQueue frameLane;
    LaneQueue bgLane;

    LaneQueue& laneFor(JobLane lane) noexcept {
        return lane == JobLane::Background ? bgLane : frameLane;
    }

    bool isLaneSync(JobLane lane) const noexcept {
        return lane == JobLane::Background ? (bgWorkers == 0u) : (frameWorkers == 0u);
    }

    void releaseLaneSlot(const std::shared_ptr<detail::JobNode>& node) noexcept {
        if (node == nullptr || !node->holdsLaneSlot.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        LaneQueue& target = laneFor(node->lane);
        std::scoped_lock lock(target.mutex);
        if (target.reservedPending > 0u) {
            --target.reservedPending;
        }
    }

    void completeNode(
        const std::shared_ptr<detail::JobNode>& node,
        JobStatus finalStatus,
        std::optional<Error> finalError) {
        std::vector<std::shared_ptr<detail::JobNode>> toNotify;
        std::optional<Error> errorSnapshot;
        {
            std::scoped_lock lock(node->depMutex);
            if (node->completing || node->finalized) {
                return;
            }
            if (finalStatus == JobStatus::Failed) {
                errorSnapshot = finalError;
            }
            node->completing = true;
        }
#if defined(AR_ENABLE_TEST_HOOKS)
        if (auto probe = detail::completionProbe.load(std::memory_order_acquire)) {
            probe(node->debugName);
        }
#endif
        // User capture destructors may register dependencies; release outside depMutex while
        // finalized is still false. Those dependencies join the final publication below.
        node->body = nullptr;
        {
            std::scoped_lock lock(node->depMutex);
            node->error = std::move(finalError);
            node->status.store(finalStatus, std::memory_order_release);
            node->finalized = true;
            toNotify.swap(node->dependents);
        }
        node->status.notify_all();

        for (auto& dep : toNotify) {
            if (finalStatus == JobStatus::Failed) {
                dep->dependencyFailed.store(true, std::memory_order_release);
                std::scoped_lock depLock(dep->depMutex);
                if (!dep->upstreamError.has_value()) {
                    dep->upstreamError = errorSnapshot;
                }
            } else if (finalStatus == JobStatus::Cancelled) {
                dep->dependencyCancelled.store(true, std::memory_order_release);
            }
            if (dep->unfinishedDeps.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                dispatchReadyNode(dep);
            }
        }
    }

    void executeNode(const std::shared_ptr<detail::JobNode>& node) {
        releaseLaneSlot(node);
        if (node->failurePolicy == DependencyFailurePolicy::PropagateFailure) {
            if (node->dependencyFailed.load(std::memory_order_acquire)) {
                std::optional<Error> propagated;
                {
                    std::scoped_lock lock(node->depMutex);
                    propagated = node->upstreamError;
                }
                if (!propagated.has_value()) {
                    propagated = makeJobError(
                        ErrorCategory::InvalidState,
                        ErrorStage::Validation,
                        "prerequisite job failed");
                }
                completeNode(node, JobStatus::Failed, std::move(propagated));
                return;
            }
            if (node->dependencyCancelled.load(std::memory_order_acquire) ||
                node->cancel.cancelled()) {
                completeNode(
                    node,
                    JobStatus::Cancelled,
                    makeJobError(
                        ErrorCategory::InvalidState,
                        ErrorStage::Validation,
                        "job cancelled before execution"));
                return;
            }
        }

        node->status.store(JobStatus::Running, std::memory_order_release);
        AR_PROFILE_SCOPE_N("JobSystem::executeNode");
        try {
            if (!node->body) {
                completeNode(node, JobStatus::Succeeded, std::nullopt);
                return;
            }
            std::expected<void, Error> res = node->body(node->cancel);
            if (!res.has_value()) {
                completeNode(node, JobStatus::Failed, std::move(res.error()));
            } else if (node->cancel.cancelled()) {
                completeNode(
                    node,
                    JobStatus::Cancelled,
                    makeJobError(
                        ErrorCategory::InvalidState,
                        ErrorStage::Validation,
                        "job cancelled during execution"));
            } else {
                completeNode(node, JobStatus::Succeeded, std::nullopt);
            }
        } catch (const std::exception& ex) {
            completeNode(
                node,
                JobStatus::Failed,
                makeJobError(
                    ErrorCategory::InternalError,
                    ErrorStage::Validation,
                    std::string("unhandled job exception: ") + ex.what()));
        } catch (...) {
            completeNode(
                node,
                JobStatus::Failed,
                makeJobError(
                    ErrorCategory::InternalError,
                    ErrorStage::Validation,
                    "unhandled non-std job exception"));
        }
    }

    void dispatchReadyNode(const std::shared_ptr<detail::JobNode>& node) {
        // Short-circuit failed/cancelled PropagateFailure nodes immediately without queueing
        // overhead.
        if (node->failurePolicy == DependencyFailurePolicy::PropagateFailure &&
            (node->dependencyFailed.load(std::memory_order_acquire) ||
             node->dependencyCancelled.load(std::memory_order_acquire) ||
             node->cancel.cancelled())) {
            executeNode(node);
            return;
        }

        if (isLaneSync(node->lane)) {
            executeNode(node);
            return;
        }

        LaneQueue& target = laneFor(node->lane);
        bool enqueued = false;
        bool enqueueFailed = false;
        {
            std::scoped_lock lock(target.mutex);
            if (!target.stopping) {
                try {
#if defined(AR_ENABLE_TEST_HOOKS)
                    if (detail::failNextLaneEnqueue.exchange(false, std::memory_order_acq_rel)) {
                        throw std::bad_alloc();
                    }
#endif
                    target.queue.push_back(node);
                    enqueued = true;
                } catch (...) {
                    enqueueFailed = true;
                }
            }
        }
        if (enqueued) {
            target.cv.notify_one();
        } else if (enqueueFailed) {
            releaseLaneSlot(node);
            completeNode(
                node,
                JobStatus::Failed,
                makeJobError(
                    ErrorCategory::OutputFailed,
                    ErrorStage::Validation,
                    "JobSystem failed to enqueue ready job"));
        } else {
            releaseLaneSlot(node);
            completeNode(
                node,
                JobStatus::Cancelled,
                makeJobError(
                    ErrorCategory::InvalidState,
                    ErrorStage::Validation,
                    "JobSystem shutting down"));
        }
    }

    bool tryRunOneFrameJob() {
        std::shared_ptr<detail::JobNode> node;
        {
            std::scoped_lock lock(frameLane.mutex);
            if (frameLane.queue.empty()) {
                return false;
            }
            node = std::move(frameLane.queue.front());
            frameLane.queue.pop_front();
        }
        executeNode(node);
        return true;
    }

    void workerLoop(LaneQueue& lane, std::string threadName) {
        AR_PROFILE_THREAD(threadName.c_str());
        for (;;) {
            std::shared_ptr<detail::JobNode> node;
            {
                std::unique_lock lock(lane.mutex);
                lane.cv.wait(lock, [&lane]() { return lane.stopping || !lane.queue.empty(); });
                if (lane.stopping) {
                    return;
                }
                node = std::move(lane.queue.front());
                lane.queue.pop_front();
            }
            executeNode(node);
        }
    }

    void shutdown() noexcept {
        accepting.store(false, std::memory_order_release);

        std::deque<std::shared_ptr<detail::JobNode>> unstartedFrame;
        std::deque<std::shared_ptr<detail::JobNode>> unstartedBg;
        std::vector<std::thread> frameThreads;
        std::vector<std::thread> bgThreads;
        {
            std::scoped_lock lock(frameLane.mutex);
            frameLane.stopping = true;
            unstartedFrame.swap(frameLane.queue);
            frameThreads.swap(frameLane.workers);
        }
        {
            std::scoped_lock lock(bgLane.mutex);
            bgLane.stopping = true;
            unstartedBg.swap(bgLane.queue);
            bgThreads.swap(bgLane.workers);
        }
        frameLane.cv.notify_all();
        bgLane.cv.notify_all();

        auto cancelUnstarted = [this](std::deque<std::shared_ptr<detail::JobNode>>& queue) {
            for (auto& node : queue) {
                releaseLaneSlot(node);
                try {
                    completeNode(
                        node,
                        JobStatus::Cancelled,
                        makeJobError(
                            ErrorCategory::InvalidState,
                            ErrorStage::Validation,
                            "JobSystem shut down before job started"));
                } catch (...) {
                    node->status.store(JobStatus::Cancelled, std::memory_order_release);
                    node->status.notify_all();
                }
            }
        };
        cancelUnstarted(unstartedFrame);
        cancelUnstarted(unstartedBg);

        for (auto& worker : frameThreads) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        for (auto& worker : bgThreads) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }
};

JobSystem::JobSystem(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

JobSystem::~JobSystem() {
    shutdown();
}

std::expected<std::unique_ptr<JobSystem>, Error> JobSystem::create(JobSystemConfig config) {
    if (config.maxQueuedJobs == 0u) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidArguments,
            ErrorStage::Validation,
            "JobSystem maxQueuedJobs must be greater than zero"));
    }
    if (config.threadNamePrefix.empty()) {
        config.threadNamePrefix = "ar-worker";
    }

    auto impl = std::make_unique<Impl>();
    impl->config = std::move(config);
    impl->frameWorkers = impl->config.workerCount;
    if (impl->config.backgroundWorkerCount > 0u) {
        impl->bgWorkers = impl->config.backgroundWorkerCount;
    } else if (impl->frameWorkers > 0u) {
        impl->bgWorkers = (std::max)(std::size_t{1u}, impl->frameWorkers / 2u);
    } else {
        impl->bgWorkers = 0u;
    }

    try {
        impl->frameLane.workers.reserve(impl->frameWorkers);
        for (std::size_t i = 0u; i < impl->frameWorkers; ++i) {
            std::string name = impl->config.threadNamePrefix + "-frame-" + std::to_string(i);
            impl->frameLane.workers.emplace_back(
                [raw = impl.get(), threadName = std::move(name)]() mutable {
                    raw->workerLoop(raw->frameLane, std::move(threadName));
                });
        }
        impl->bgLane.workers.reserve(impl->bgWorkers);
        for (std::size_t i = 0u; i < impl->bgWorkers; ++i) {
            std::string name = impl->config.threadNamePrefix + "-bg-" + std::to_string(i);
            impl->bgLane.workers.emplace_back(
                [raw = impl.get(), threadName = std::move(name)]() mutable {
                    raw->workerLoop(raw->bgLane, std::move(threadName));
                });
        }
    } catch (const std::exception& ex) {
        impl->shutdown();
        return std::unexpected(makeJobError(
            ErrorCategory::InitializationFailed,
            ErrorStage::Validation,
            std::string("failed to start JobSystem worker threads: ") + ex.what()));
    }

    return std::unique_ptr<JobSystem>(new JobSystem(std::move(impl)));
}

std::size_t JobSystem::workerCount() const noexcept {
    return m_impl != nullptr ? m_impl->frameWorkers : 0u;
}

std::size_t JobSystem::frameWorkerCount() const noexcept {
    return m_impl != nullptr ? m_impl->frameWorkers : 0u;
}

std::size_t JobSystem::backgroundWorkerCount() const noexcept {
    return m_impl != nullptr ? m_impl->bgWorkers : 0u;
}

bool JobSystem::accepting() const noexcept {
    return m_impl != nullptr && m_impl->accepting.load(std::memory_order_acquire);
}

std::expected<JobToken, Error> JobSystem::submitErased(
    const JobSubmitDesc& desc,
    std::move_only_function<std::expected<void, Error>(const CancelToken&)> body) {
    if (!body) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidArguments,
            ErrorStage::Validation,
            "JobSystem::submit requires a callable task"));
    }
    if (m_impl == nullptr || !m_impl->accepting.load(std::memory_order_acquire)) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidState,
            ErrorStage::Validation,
            "JobSystem is not accepting new jobs"));
    }

    // Atomically reserve a bounded pending slot on the target lane (including jobs with
    // prerequisites) with an RAII rollback guard so any allocation exception before node
    // ownership transfer cannot leak reservedPending.
    struct LaneSlotReservationGuard {
        Impl::LaneQueue* lane = nullptr;
        bool active = false;
        void releaseOwnership() noexcept {
            active = false;
        }
        ~LaneSlotReservationGuard() {
            if (active && lane != nullptr) {
                std::scoped_lock lock(lane->mutex);
                if (lane->reservedPending > 0u) {
                    --lane->reservedPending;
                }
            }
        }
    } slotGuard{};
    if (!m_impl->isLaneSync(desc.lane)) {
        Impl::LaneQueue& lane = m_impl->laneFor(desc.lane);
        std::scoped_lock lock(lane.mutex);
        if (lane.stopping || !m_impl->accepting.load(std::memory_order_acquire)) {
            return std::unexpected(makeJobError(
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "JobSystem is no longer accepting new jobs"));
        }
        if (lane.reservedPending >= m_impl->config.maxQueuedJobs) {
            return std::unexpected(makeJobError(
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "JobSystem pending queue capacity exhausted"));
        }
        ++lane.reservedPending;
        slotGuard.lane = &lane;
        slotGuard.active = true;
    }

    std::shared_ptr<detail::JobNode> node;
    try {
        node = std::make_shared<detail::JobNode>();
        node->lane = desc.lane;
        node->failurePolicy = desc.failurePolicy;
        node->cancel = desc.cancel;
        node->debugName = desc.debugName;
        node->body = std::move(body);

        // +1 guards the node from firing before all prerequisites finish attaching.
        node->unfinishedDeps.store(
            static_cast<std::uint32_t>(desc.prerequisites.size() + 1u), std::memory_order_release);

        std::vector<std::shared_ptr<detail::JobNode>> attachedPrereqs;
        attachedPrereqs.reserve(desc.prerequisites.size());
        try {
            for (const JobToken& prereqToken : desc.prerequisites) {
                if (!prereqToken.valid()) {
                    node->unfinishedDeps.fetch_sub(1u, std::memory_order_acq_rel);
                    continue;
                }
                const auto& prereq = prereqToken.m_node;
                bool alreadyDone = false;
                JobStatus prereqStatus = JobStatus::Pending;
                std::optional<Error> prereqErr;
                {
                    std::scoped_lock lock(prereq->depMutex);
                    if (!prereq->finalized) {
#if defined(AR_ENABLE_TEST_HOOKS)
                        if (detail::failNextDependentAttach.exchange(
                                false, std::memory_order_acq_rel)) {
                            throw std::bad_alloc();
                        }
#endif
                        prereq->dependents.push_back(node);
                        attachedPrereqs.push_back(prereq);
                    } else {
                        alreadyDone = true;
                        prereqStatus = prereq->status.load(std::memory_order_acquire);
                        prereqErr = prereq->error;
                    }
                }
                if (alreadyDone) {
                    if (prereqStatus == JobStatus::Failed) {
                        node->dependencyFailed.store(true, std::memory_order_release);
                        std::scoped_lock depLock(node->depMutex);
                        if (!node->upstreamError.has_value()) {
                            node->upstreamError = std::move(prereqErr);
                        }
                    } else if (prereqStatus == JobStatus::Cancelled) {
                        node->dependencyCancelled.store(true, std::memory_order_release);
                    }
                    node->unfinishedDeps.fetch_sub(1u, std::memory_order_acq_rel);
                }
            }
        } catch (...) {
            // Detach node from any prerequisites already wired so completing them cannot retain or
            // dispatch an aborted submission.
            for (const auto& prereq : attachedPrereqs) {
                std::scoped_lock lock(prereq->depMutex);
                if (!prereq->finalized) {
                    std::erase(prereq->dependents, node);
                }
            }
            node->body = nullptr;
            throw;
        }
    } catch (const std::exception& ex) {
        return std::unexpected(makeJobError(
            ErrorCategory::OutputFailed,
            ErrorStage::Validation,
            std::string("JobSystem failed to allocate job or attach dependencies: ") + ex.what()));
    } catch (...) {
        return std::unexpected(makeJobError(
            ErrorCategory::OutputFailed,
            ErrorStage::Validation,
            "JobSystem failed to allocate job or attach dependencies"));
    }

    // Transfer lane slot ownership only after all fallible setup/dependency attachment succeeded.
    if (slotGuard.active) {
        node->holdsLaneSlot.store(true, std::memory_order_release);
        slotGuard.releaseOwnership();
    }

    if (node->unfinishedDeps.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
        m_impl->dispatchReadyNode(node);
    }

    return JobToken(std::move(node));
}

std::expected<JobHandle, Error>
JobSystem::submit(std::function<void(const CancelToken&)> task, CancelToken cancel) {
    if (!task) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidArguments,
            ErrorStage::Validation,
            "JobSystem::submit requires a callable task"));
    }
    JobSubmitDesc desc{};
    desc.lane = JobLane::Frame;
    desc.cancel = std::move(cancel);
    auto tokenRes = submitErased(
        desc, [fn = std::move(task)](const CancelToken& tok) -> std::expected<void, Error> {
            fn(tok);
            return {};
        });
    if (!tokenRes.has_value()) {
        return std::unexpected(std::move(tokenRes.error()));
    }
    return JobHandle(std::move(*tokenRes));
}

void JobSystem::wait(const JobToken& token) {
    if (!token.valid() || m_impl == nullptr) {
        return;
    }
    if (token.lane() != JobLane::Frame || m_impl->isLaneSync(JobLane::Frame)) {
        token.waitBlocking();
        return;
    }
    // Frame-lane Help-While-Waiting: never starve or deadlock nested Frame waits/parallelFor.
    while (!token.done()) {
        if (!m_impl->tryRunOneFrameJob()) {
            std::this_thread::yield();
        }
    }
}

std::expected<void, Error> JobSystem::parallelFor(
    std::size_t count,
    std::size_t grainSize,
    const std::function<void(std::size_t begin, std::size_t end, const CancelToken&)>& fn,
    CancelToken cancel) {
    if (!fn || grainSize == 0u) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidArguments,
            ErrorStage::Validation,
            "JobSystem::parallelFor requires a callable and positive grainSize"));
    }
    if (m_impl == nullptr || !accepting()) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidState,
            ErrorStage::Validation,
            "JobSystem is not accepting work"));
    }
    if (count == 0u) {
        return {};
    }

    const std::size_t chunks = (count + grainSize - 1u) / grainSize;
    if (m_impl->frameWorkers == 0u || chunks <= 1u) {
        try {
            for (std::size_t chunk = 0u; chunk < chunks; ++chunk) {
                if (cancel.cancelled()) {
                    break;
                }
                const std::size_t begin = chunk * grainSize;
                const std::size_t end = (std::min)(begin + grainSize, count);
                fn(begin, end, cancel);
            }
        } catch (const std::exception& ex) {
            return std::unexpected(makeJobError(
                ErrorCategory::InternalError,
                ErrorStage::Validation,
                std::string("unhandled parallelFor exception: ") + ex.what()));
        } catch (...) {
            return std::unexpected(makeJobError(
                ErrorCategory::InternalError,
                ErrorStage::Validation,
                "unhandled non-std parallelFor exception"));
        }
        return {};
    }

    // WorkStealingRange: decouple queue slots from iteration chunks for optimal load balance.
    struct WorkStealingRange {
        std::atomic<std::size_t> next{0u};
        std::atomic<bool> failed{false};
        std::size_t count = 0u;
        std::size_t grain = 1u;
    };
    WorkStealingRange range{};
    range.count = count;
    range.grain = grainSize;

    auto drainRange = [&range, &fn](const CancelToken& tok) {
        for (;;) {
            if (tok.cancelled() || range.failed.load(std::memory_order_acquire)) {
                return;
            }
            const std::size_t begin = range.next.fetch_add(range.grain, std::memory_order_relaxed);
            if (begin >= range.count) {
                return;
            }
            const std::size_t end = (std::min)(begin + range.grain, range.count);
            fn(begin, end, tok);
        }
    };

    const std::size_t helperCount = (std::min)(chunks - 1u, m_impl->frameWorkers);
    std::vector<JobToken> helpers;
    helpers.reserve(helperCount);

    // Guarantee every submitted helper finishes before stack-local range/drainRange go out of
    // scope.
    struct HelperJoinGuard {
        JobSystem* self = nullptr;
        std::vector<JobToken>* tokens = nullptr;
        ~HelperJoinGuard() {
            if (self != nullptr && tokens != nullptr) {
                for (const JobToken& helper : *tokens) {
                    self->wait(helper);
                }
            }
        }
    } joinGuard{this, &helpers};

    JobSubmitDesc helperDesc{};
    helperDesc.lane = JobLane::Frame;
    helperDesc.cancel = cancel;
    for (std::size_t i = 0u; i < helperCount; ++i) {
        auto tok = submitErased(
            helperDesc, [&drainRange, &range](const CancelToken& t) -> std::expected<void, Error> {
                try {
                    drainRange(t);
                    return {};
                } catch (...) {
                    range.failed.store(true, std::memory_order_release);
                    throw;
                }
            });
        if (tok.has_value()) {
            helpers.push_back(std::move(*tok));
        }
    }

    std::optional<Error> callerError;
    try {
        drainRange(cancel);
    } catch (const std::exception& ex) {
        range.failed.store(true, std::memory_order_release);
        callerError = makeJobError(
            ErrorCategory::InternalError,
            ErrorStage::Validation,
            std::string("unhandled parallelFor exception: ") + ex.what());
    } catch (...) {
        range.failed.store(true, std::memory_order_release);
        callerError = makeJobError(
            ErrorCategory::InternalError,
            ErrorStage::Validation,
            "unhandled non-std parallelFor exception");
    }

    std::optional<Error> helperError;
    for (const JobToken& helper : helpers) {
        wait(helper);
        if (!helperError.has_value() && helper.status() == JobStatus::Failed) {
            helperError = helper.error().value_or(makeJobError(
                ErrorCategory::InternalError, ErrorStage::Validation, "parallelFor worker failed"));
        }
    }
    helpers.clear();

    if (callerError.has_value()) {
        return std::unexpected(std::move(*callerError));
    }
    if (helperError.has_value()) {
        return std::unexpected(std::move(*helperError));
    }
    return {};
}

void JobSystem::stopAccepting() noexcept {
    if (m_impl != nullptr) {
        m_impl->accepting.store(false, std::memory_order_release);
    }
}

void JobSystem::shutdown() noexcept {
    if (m_impl != nullptr) {
        m_impl->shutdown();
    }
}

} // namespace ar::core
