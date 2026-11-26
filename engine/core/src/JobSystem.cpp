#include "core/JobSystem.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "core/Profile.h"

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

struct JobHandle::State {
    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    bool done = false;
    bool cancelled = false;

    void markFinished(bool wasCancelled) noexcept {
        {
            std::scoped_lock lock(mutex);
            cancelled = wasCancelled;
            done = true;
        }
        cv.notify_all();
    }
};

JobHandle::JobHandle(std::shared_ptr<State> state) noexcept : m_state(std::move(state)) {}

void JobHandle::wait() const {
    if (m_state == nullptr) {
        return;
    }
    std::unique_lock lock(m_state->mutex);
    m_state->cv.wait(lock, [this]() { return m_state->done; });
}

bool JobHandle::done() const noexcept {
    if (m_state == nullptr) {
        return true;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->done;
}

bool JobHandle::cancelled() const noexcept {
    if (m_state == nullptr) {
        return false;
    }
    std::scoped_lock lock(m_state->mutex);
    return m_state->cancelled;
}

namespace {

Error makeJobError(ErrorCategory category, ErrorStage stage, std::string message) {
    return Error{category, stage, std::move(message), std::nullopt};
}

} // namespace

struct JobSystem::Impl {
    struct QueuedJob {
        std::function<void(const CancelToken&)> task;
        CancelToken cancel;
        std::shared_ptr<JobHandle::State> state;
    };

    static void executeJobSafe(
        const std::function<void(const CancelToken&)>& task,
        const CancelToken& cancel,
        const std::shared_ptr<JobHandle::State>& state) noexcept {
        if (cancel.cancelled()) {
            state->markFinished(true);
            return;
        }
        try {
            task(cancel);
        } catch (...) {}
        state->markFinished(cancel.cancelled());
    }

    JobSystemConfig config;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::deque<QueuedJob> queue;
    bool accepting = true;
    bool stopping = false;
    std::vector<std::thread> workers;

    void workerLoop(std::size_t index) {
        const std::string threadName = config.threadNamePrefix + "-" + std::to_string(index);
        AR_PROFILE_THREAD(threadName.c_str());
        for (;;) {
            QueuedJob job;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [this]() { return stopping || !queue.empty(); });
                if (stopping) {
                    return;
                }
                job = std::move(queue.front());
                queue.pop_front();
            }
            AR_PROFILE_SCOPE_N("JobSystem::workerTask");
            executeJobSafe(job.task, job.cancel, job.state);
        }
    }

    void shutdown() noexcept {
        std::deque<QueuedJob> unstarted;
        std::vector<std::thread> threadsToJoin;
        {
            std::scoped_lock lock(mutex);
            accepting = false;
            stopping = true;
            unstarted.swap(queue);
            threadsToJoin.swap(workers);
        }
        cv.notify_all();
        for (auto& job : unstarted) {
            job.state->markFinished(true);
        }
        for (auto& worker : threadsToJoin) {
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
    impl->workers.reserve(impl->config.workerCount);
    try {
        for (std::size_t i = 0; i < impl->config.workerCount; ++i) {
            impl->workers.emplace_back([raw = impl.get(), i]() { raw->workerLoop(i); });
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
    return m_impl != nullptr ? m_impl->config.workerCount : 0u;
}

bool JobSystem::accepting() const noexcept {
    if (m_impl == nullptr) {
        return false;
    }
    std::scoped_lock lock(m_impl->mutex);
    return m_impl->accepting;
}

std::expected<JobHandle, Error>
JobSystem::submit(std::function<void(const CancelToken&)> task, CancelToken cancel) {
    if (!task) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidArguments,
            ErrorStage::Validation,
            "JobSystem::submit requires a callable task"));
    }
    if (m_impl == nullptr) {
        return std::unexpected(makeJobError(
            ErrorCategory::InvalidState, ErrorStage::Validation, "JobSystem is not initialized"));
    }

    auto state = std::make_shared<JobHandle::State>();
    if (m_impl->config.workerCount == 0u) {
        {
            std::scoped_lock lock(m_impl->mutex);
            if (!m_impl->accepting) {
                return std::unexpected(makeJobError(
                    ErrorCategory::InvalidState,
                    ErrorStage::Validation,
                    "JobSystem is no longer accepting new jobs"));
            }
        }
        AR_PROFILE_SCOPE_N("JobSystem::syncTask");
        Impl::executeJobSafe(task, cancel, state);
        return JobHandle(std::move(state));
    }

    {
        std::scoped_lock lock(m_impl->mutex);
        if (!m_impl->accepting) {
            return std::unexpected(makeJobError(
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "JobSystem is no longer accepting new jobs"));
        }
        if (m_impl->queue.size() >= m_impl->config.maxQueuedJobs) {
            return std::unexpected(makeJobError(
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "JobSystem pending queue capacity exhausted"));
        }
        m_impl->queue.push_back(Impl::QueuedJob{std::move(task), std::move(cancel), state});
    }
    m_impl->cv.notify_one();
    return JobHandle(std::move(state));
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
    if (m_impl->config.workerCount == 0u || chunks <= 1u) {
        for (std::size_t chunk = 0; chunk < chunks; ++chunk) {
            if (cancel.cancelled()) {
                break;
            }
            const std::size_t begin = chunk * grainSize;
            const std::size_t end = std::min(begin + grainSize, count);
            fn(begin, end, cancel);
        }
        return {};
    }

    std::vector<JobHandle> handles;
    handles.reserve(chunks - 1u);
    for (std::size_t chunk = 0; chunk + 1u < chunks; ++chunk) {
        const std::size_t begin = chunk * grainSize;
        const std::size_t end = std::min(begin + grainSize, count);
        auto submitted =
            submit([&fn, begin, end](const CancelToken& token) { fn(begin, end, token); }, cancel);
        if (submitted.has_value()) {
            handles.push_back(std::move(*submitted));
        } else {
            // Queue full or shutting down: execute overflow chunk inline on the calling thread.
            if (!cancel.cancelled()) {
                fn(begin, end, cancel);
            }
        }
    }
    const std::size_t lastBegin = (chunks - 1u) * grainSize;
    if (!cancel.cancelled()) {
        fn(lastBegin, count, cancel);
    }
    for (const auto& handle : handles) {
        handle.wait();
    }
    return {};
}

void JobSystem::stopAccepting() noexcept {
    if (m_impl == nullptr) {
        return;
    }
    std::scoped_lock lock(m_impl->mutex);
    m_impl->accepting = false;
}

void JobSystem::shutdown() noexcept {
    if (m_impl != nullptr) {
        m_impl->shutdown();
    }
}

} // namespace ar::core
