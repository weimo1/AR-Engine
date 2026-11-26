#pragma once

#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <string>

#include "core/Error.h"

namespace ar::core {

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

// Handle to a submitted job. Calling wait() blocks until the job finishes or is cancelled.
class JobHandle {
public:
    JobHandle() = default;

    void wait() const;
    [[nodiscard]] bool done() const noexcept;
    [[nodiscard]] bool cancelled() const noexcept;

private:
    friend class JobSystem;
    struct State;
    explicit JobHandle(std::shared_ptr<State> state) noexcept;
    std::shared_ptr<State> m_state;
};

struct JobSystemConfig {
    // workerCount == 0 selects deterministic synchronous execution on the calling thread.
    std::size_t workerCount = 0;
    std::size_t maxQueuedJobs = 1024u;
    std::string threadNamePrefix = "ar-worker";
};

// Bounded fixed-size worker pool with explicit cancellation and ordered shutdown.
// Shutdown contract: stopAccepting() -> cancel tokens -> shutdown() joins all workers before
// owners tear down diagnostics or downstream sessions.
class JobSystem {
public:
    static std::expected<std::unique_ptr<JobSystem>, Error> create(JobSystemConfig config);

    ~JobSystem();

    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;
    JobSystem(JobSystem&&) = delete;
    JobSystem& operator=(JobSystem&&) = delete;

    [[nodiscard]] std::size_t workerCount() const noexcept;
    [[nodiscard]] bool accepting() const noexcept;

    [[nodiscard]] std::expected<JobHandle, Error>
    submit(std::function<void(const CancelToken&)> task, CancelToken cancel = {});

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
    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::core
