#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>

#include "core/Error.h"

namespace ar::core {

enum class JobLane : std::uint8_t {
    Frame = 0u,
    Background = 1u,
};

enum class JobStatus : std::uint8_t {
    Pending = 0u,
    Running,
    Succeeded, // Business result has_value() == true
    Cancelled, // Cancelled via CancelToken, shutdown, or cancelled prerequisite
    Failed,    // Business returned unexpected(Error), exception thrown, or failed prerequisite
};

enum class DependencyFailurePolicy : std::uint8_t {
    PropagateFailure =
        0u,         // Skip body and cascade Failed/Cancelled if any prerequisite is non-Succeeded
    RunAlways = 1u, // Always execute body regardless of prerequisite outcome (cleanup/join node)
};

// Lightweight, copyable cancellation observer passed into background jobs.
class CancelToken {
public:
    CancelToken() = default;

    [[nodiscard]] bool cancelled() const noexcept;

private:
    friend class CancelSource;
    struct State;
    explicit CancelToken(std::shared_ptr<State> state) noexcept;
    std::shared_ptr<State> m_state;
};

// Single-source cancellation trigger; cancelling wakes/notifies tasks polling any derived token.
class CancelSource {
public:
    CancelSource();
    ~CancelSource() = default;

    CancelSource(const CancelSource&) = delete;
    CancelSource& operator=(const CancelSource&) = delete;
    CancelSource(CancelSource&&) noexcept = default;
    CancelSource& operator=(CancelSource&&) noexcept = default;

    void cancel() noexcept;
    [[nodiscard]] bool cancelled() const noexcept;
    [[nodiscard]] CancelToken token() const noexcept;

private:
    std::shared_ptr<CancelToken::State> m_state;
};

namespace detail {
struct JobNode;
} // namespace detail

// Type-erased prerequisite token referencing a submitted job node.
class JobToken {
public:
    JobToken() = default;

    [[nodiscard]] bool valid() const noexcept {
        return m_node != nullptr;
    }
    [[nodiscard]] bool done() const noexcept;
    [[nodiscard]] JobStatus status() const noexcept;
    [[nodiscard]] JobLane lane() const noexcept;
    [[nodiscard]] std::optional<Error> error() const;
    void waitBlocking() const;

private:
    friend class JobSystem;
    friend class JobHandle;
    template <typename T> friend class TaskHandle;

    [[nodiscard]] bool claimResult() const noexcept;

    explicit JobToken(std::shared_ptr<detail::JobNode> node) noexcept : m_node(std::move(node)) {}
    std::shared_ptr<detail::JobNode> m_node;
};

// Legacy untyped job handle preserved for backward compatibility.
class JobHandle {
public:
    JobHandle() = default;

    void wait() const;
    [[nodiscard]] bool done() const noexcept;
    [[nodiscard]] bool cancelled() const noexcept;
    [[nodiscard]] JobStatus status() const noexcept;
    [[nodiscard]] JobToken token() const noexcept {
        return m_token;
    }

private:
    friend class JobSystem;
    explicit JobHandle(JobToken token) noexcept : m_token(std::move(token)) {}
    JobToken m_token;
};

template <typename T> struct TaskOutcome {
    JobStatus status = JobStatus::Pending;
    std::expected<T, Error> result = std::unexpected(
        Error{
            ErrorCategory::InvalidState,
            ErrorStage::Validation,
            "task not completed",
            std::nullopt});
};

template <> struct TaskOutcome<void> {
    JobStatus status = JobStatus::Pending;
    std::expected<void, Error> result = std::unexpected(
        Error{
            ErrorCategory::InvalidState,
            ErrorStage::Validation,
            "task not completed",
            std::nullopt});
};

struct JobSubmitDesc {
    JobLane lane = JobLane::Background;
    CancelToken cancel{};
    std::span<const JobToken> prerequisites{};
    DependencyFailurePolicy failurePolicy = DependencyFailurePolicy::PropagateFailure;
    const char* debugName = nullptr;
};

class JobSystem;

// Copies share completion and a single atomic result claim. JobToken supports multiple waiters.
// Terminal publication includes destruction of the callable's captures.
template <typename T> class TaskHandle {
public:
    TaskHandle() = default;

    [[nodiscard]] bool valid() const noexcept {
        return m_token.valid();
    }
    [[nodiscard]] bool done() const noexcept {
        return m_token.done();
    }
    [[nodiscard]] JobStatus status() const noexcept {
        return m_token.status();
    }
    [[nodiscard]] JobToken token() const noexcept {
        return m_token;
    }

    [[nodiscard]] std::expected<TaskOutcome<T>, Error> tryTake();
    [[nodiscard]] TaskOutcome<T> waitAndTake(JobSystem& jobs);

private:
    friend class JobSystem;
    struct ResultBox {
        std::optional<T> value;
    };

    TaskHandle(JobToken token, std::shared_ptr<ResultBox> box) noexcept
        : m_token(std::move(token)), m_box(std::move(box)) {}

    JobToken m_token;
    std::shared_ptr<ResultBox> m_box;
};

template <> class TaskHandle<void> {
public:
    TaskHandle() = default;

    [[nodiscard]] bool valid() const noexcept {
        return m_token.valid();
    }
    [[nodiscard]] bool done() const noexcept {
        return m_token.done();
    }
    [[nodiscard]] JobStatus status() const noexcept {
        return m_token.status();
    }
    [[nodiscard]] JobToken token() const noexcept {
        return m_token;
    }

    [[nodiscard]] std::expected<TaskOutcome<void>, Error> tryTake();
    [[nodiscard]] TaskOutcome<void> waitAndTake(JobSystem& jobs);

private:
    friend class JobSystem;
    explicit TaskHandle(JobToken token) noexcept : m_token(std::move(token)) {}
    JobToken m_token;
};

struct JobSystemConfig {
    // workerCount == 0 && backgroundWorkerCount == 0 selects deterministic synchronous execution.
    std::size_t workerCount = 0;
    std::size_t maxQueuedJobs = 1024u;
    std::string threadNamePrefix = "ar-worker";
    // When 0 and workerCount > 0, defaults to max(1, workerCount / 2) dedicated background workers.
    std::size_t backgroundWorkerCount = 0u;
};

// Bounded dual-lane (Frame + Background) worker pool with DAG dependencies, WorkStealingRange
// parallelFor, Frame-lane Help-While-Waiting anti-deadlock, and ordered shutdown.
class JobSystem {
public:
    static std::expected<std::unique_ptr<JobSystem>, Error> create(JobSystemConfig config);

    ~JobSystem();

    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;
    JobSystem(JobSystem&&) = delete;
    JobSystem& operator=(JobSystem&&) = delete;

    [[nodiscard]] std::size_t workerCount() const noexcept;
    [[nodiscard]] std::size_t frameWorkerCount() const noexcept;
    [[nodiscard]] std::size_t backgroundWorkerCount() const noexcept;
    [[nodiscard]] bool accepting() const noexcept;

    // Legacy untyped submit (runs on Frame lane, or synchronously when workerCount == 0).
    [[nodiscard]] std::expected<JobHandle, Error>
    submit(std::function<void(const CancelToken&)> task, CancelToken cancel = {});

    // Typed DAG task submission supporting move-only callables and explicit business Error results.
    template <typename T, typename Fn>
        requires(!std::is_void_v<T>)
    [[nodiscard]] std::expected<TaskHandle<T>, Error>
    submitTask(const JobSubmitDesc& desc, Fn&& fn) {
        auto box = std::make_shared<typename TaskHandle<T>::ResultBox>();
        std::move_only_function<std::expected<void, Error>(const CancelToken&)> wrapped =
            [func = std::forward<Fn>(fn),
             box](const CancelToken& cancel) mutable -> std::expected<void, Error> {
            std::expected<T, Error> res = func(cancel);
            if (!res.has_value()) {
                return std::unexpected(std::move(res.error()));
            }
            box->value.emplace(std::move(*res));
            return {};
        };
        auto tokenRes = submitErased(desc, std::move(wrapped));
        if (!tokenRes.has_value()) {
            return std::unexpected(std::move(tokenRes.error()));
        }
        return TaskHandle<T>(std::move(*tokenRes), std::move(box));
    }

    template <typename T, typename Fn>
        requires std::is_void_v<T>
    [[nodiscard]] std::expected<TaskHandle<void>, Error>
    submitTask(const JobSubmitDesc& desc, Fn&& fn) {
        std::move_only_function<std::expected<void, Error>(const CancelToken&)> wrapped =
            [func = std::forward<Fn>(fn)](
                const CancelToken& cancel) mutable -> std::expected<void, Error> {
            return func(cancel);
        };
        auto tokenRes = submitErased(desc, std::move(wrapped));
        if (!tokenRes.has_value()) {
            return std::unexpected(std::move(tokenRes.error()));
        }
        return TaskHandle<void>(std::move(*tokenRes));
    }

    // Waits until token completes; performs Frame-lane Help-While-Waiting to prevent nested
    // deadlock.
    void wait(const JobToken& token);

    [[nodiscard]] std::expected<void, Error> parallelFor(
        std::size_t count,
        std::size_t grainSize,
        const std::function<void(std::size_t begin, std::size_t end, const CancelToken&)>& fn,
        CancelToken cancel = {});

    void stopAccepting() noexcept;
    void shutdown() noexcept;

private:
    struct Impl;
    explicit JobSystem(std::unique_ptr<Impl> impl) noexcept;

    [[nodiscard]] std::expected<JobToken, Error> submitErased(
        const JobSubmitDesc& desc,
        std::move_only_function<std::expected<void, Error>(const CancelToken&)> body);

    std::unique_ptr<Impl> m_impl;
};

template <typename T> std::expected<TaskOutcome<T>, Error> TaskHandle<T>::tryTake() {
    if (!m_token.valid() || m_box == nullptr) {
        return std::unexpected(
            Error{
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "TaskHandle is empty",
                std::nullopt});
    }
    if (!m_token.done()) {
        return std::unexpected(
            Error{
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "TaskHandle has not completed yet",
                std::nullopt});
    }
    if (!m_token.claimResult()) {
        return std::unexpected(
            Error{
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "TaskHandle result already taken",
                std::nullopt});
    }
    const JobStatus st = m_token.status();
    if (st == JobStatus::Succeeded && m_box->value.has_value()) {
        return TaskOutcome<T>{JobStatus::Succeeded, std::move(*m_box->value)};
    }
    Error err = m_token.error().value_or(
        Error{
            ErrorCategory::InternalError,
            ErrorStage::Validation,
            st == JobStatus::Cancelled ? "task cancelled" : "task failed",
            std::nullopt});
    return TaskOutcome<T>{st, std::unexpected(std::move(err))};
}

template <typename T> TaskOutcome<T> TaskHandle<T>::waitAndTake(JobSystem& jobs) {
    jobs.wait(m_token);
    auto taken = tryTake();
    if (!taken.has_value()) {
        return TaskOutcome<T>{JobStatus::Failed, std::unexpected(std::move(taken.error()))};
    }
    return std::move(*taken);
}

inline std::expected<TaskOutcome<void>, Error> TaskHandle<void>::tryTake() {
    if (!m_token.valid()) {
        return std::unexpected(
            Error{
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "TaskHandle<void> is empty",
                std::nullopt});
    }
    if (!m_token.done()) {
        return std::unexpected(
            Error{
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "TaskHandle<void> has not completed yet",
                std::nullopt});
    }
    if (!m_token.claimResult()) {
        return std::unexpected(
            Error{
                ErrorCategory::InvalidState,
                ErrorStage::Validation,
                "TaskHandle<void> result already taken",
                std::nullopt});
    }
    const JobStatus st = m_token.status();
    if (st == JobStatus::Succeeded) {
        return TaskOutcome<void>{JobStatus::Succeeded, {}};
    }
    Error err = m_token.error().value_or(
        Error{
            ErrorCategory::InternalError,
            ErrorStage::Validation,
            st == JobStatus::Cancelled ? "task cancelled" : "task failed",
            std::nullopt});
    return TaskOutcome<void>{st, std::unexpected(std::move(err))};
}

inline TaskOutcome<void> TaskHandle<void>::waitAndTake(JobSystem& jobs) {
    jobs.wait(m_token);
    auto taken = tryTake();
    if (!taken.has_value()) {
        return TaskOutcome<void>{JobStatus::Failed, std::unexpected(std::move(taken.error()))};
    }
    return std::move(*taken);
}

enum class InboxPushStatus : std::uint8_t {
    Ok = 0u,
    Full,
    Closed,
};

// Bounded MPSC inbox for handing completed worker outputs to the main thread at frame boundaries.
// Shutdown contract: call close() BEFORE JobSystem::shutdown() so any blocked producers wake up
// immediately with InboxPushStatus::Closed; task terminal state remains stored in TaskHandle.
template <typename T> class MainThreadInbox {
public:
    explicit MainThreadInbox(std::size_t capacity = 256u) noexcept
        : m_capacity(capacity > 0u ? capacity : 1u) {}

    ~MainThreadInbox() {
        close();
    }

    MainThreadInbox(const MainThreadInbox&) = delete;
    MainThreadInbox& operator=(const MainThreadInbox&) = delete;
    MainThreadInbox(MainThreadInbox&&) = delete;
    MainThreadInbox& operator=(MainThreadInbox&&) = delete;

    [[nodiscard]] InboxPushStatus tryPush(T item, std::uint64_t requestGeneration = 0u) {
        std::scoped_lock lock(m_mutex);
        if (m_closed) {
            return InboxPushStatus::Closed;
        }
        if (m_queue.size() >= m_capacity) {
            return InboxPushStatus::Full;
        }
        m_queue.push_back(Entry{std::move(item), requestGeneration});
        return InboxPushStatus::Ok;
    }

    // Blocks only until capacity frees up or close() is called (never deadlocks shutdown).
    [[nodiscard]] InboxPushStatus pushBlocking(T item, std::uint64_t requestGeneration = 0u) {
        std::unique_lock lock(m_mutex);
        m_cvNotFull.wait(lock, [this]() { return m_closed || m_queue.size() < m_capacity; });
        if (m_closed) {
            return InboxPushStatus::Closed;
        }
        m_queue.push_back(Entry{std::move(item), requestGeneration});
        return InboxPushStatus::Ok;
    }

    // Consumes up to maxItems (0 = all currently queued) on the main thread.
    template <typename Fn> std::size_t drain(std::size_t maxItems, Fn&& handler) {
        std::deque<Entry> batch;
        {
            std::scoped_lock lock(m_mutex);
            const std::size_t count =
                (maxItems == 0u || maxItems >= m_queue.size()) ? m_queue.size() : maxItems;
            for (std::size_t i = 0u; i < count; ++i) {
                batch.push_back(std::move(m_queue.front()));
                m_queue.pop_front();
            }
        }
        if (!batch.empty()) {
            m_cvNotFull.notify_all();
        }
        const std::size_t consumed = batch.size();
        for (auto& entry : batch) {
            handler(std::move(entry.item), entry.requestGeneration);
        }
        return consumed;
    }

    // Marks inbox closed and immediately wakes all blocked producers.
    void close() noexcept {
        {
            std::scoped_lock lock(m_mutex);
            m_closed = true;
        }
        m_cvNotFull.notify_all();
    }

    void clear() noexcept {
        {
            std::scoped_lock lock(m_mutex);
            m_queue.clear();
        }
        m_cvNotFull.notify_all();
    }

    [[nodiscard]] bool closed() const noexcept {
        std::scoped_lock lock(m_mutex);
        return m_closed;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        std::scoped_lock lock(m_mutex);
        return m_queue.size();
    }

private:
    struct Entry {
        T item;
        std::uint64_t requestGeneration = 0u;
    };

    std::size_t m_capacity = 256u;
    mutable std::mutex m_mutex;
    std::condition_variable m_cvNotFull;
    std::deque<Entry> m_queue;
    bool m_closed = false;
};

} // namespace ar::core
