#include "assets/AssetRequests.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

#include "AssetPath.h"
#include "core/JobSystem.h"
#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"

namespace ar::assets {
namespace {
using Mesh = std::shared_ptr<const StaticMesh>;
std::unexpected<AssetError> failure(const std::filesystem::path& path, std::string message) {
    return std::unexpected(AssetError{AssetStage::Resolve, path, std::move(message)});
}
core::Error workerError(std::string message) {
    return {
        core::ErrorCategory::InitializationFailed,
        core::ErrorStage::Validation,
        std::move(message),
        std::nullopt};
}
bool current(const AssetSubscriber& subscriber, AssetPublicationContext context) {
    if (subscriber.generation != 0 && subscriber.generation != context.generation) {
        return false;
    }
    if (subscriber.target == 0) {
        return true;
    }
    const auto found =
        std::ranges::find(context.targets, subscriber.target, &AssetTargetRevision::target);
    return found != context.targets.end() && found->editSequence == subscriber.editSequence;
}
} // namespace

struct AssetRequests::Impl {
    struct Job {
        std::filesystem::path reference;
        std::uint64_t id = 0;
        bool joinable = true;
        core::CancelSource cancel;
        core::TaskHandle<Mesh> task;
        // Worker writes once; owner reads only after task.done() acquire publication.
        std::shared_ptr<std::optional<AssetError>> failure =
            std::make_shared<std::optional<AssetError>>();
        std::vector<AssetRequestHandle> subscribers;
    };
    struct Request {
        AssetRequestSnapshot value;
        std::shared_ptr<Job> job;
    };
    core::ThreadOwnerGuard thread;
    core::JobSystem* jobs = nullptr;
    AssetRequestsConfig config;
    core::SlotPool<Request, AssetRequestTag> requests;
    std::vector<std::shared_ptr<Job>> loads;
    std::uint64_t nextJob = 1;
    bool closed = false;
};

AssetRequests::AssetRequests(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
AssetRequests::~AssetRequests() {
    close();
}

std::expected<std::unique_ptr<AssetRequests>, AssetError>
AssetRequests::create(core::JobSystem& jobs, AssetRequestsConfig config) {
    std::error_code error;
    auto root = std::filesystem::canonical(config.root, error);
    if (error || !std::filesystem::is_directory(root, error) || error || config.maxRequests == 0 ||
        config.maxJobs == 0) {
        return failure(
            config.root, "expected an accessible asset root and nonzero request/job limits");
    }
    auto impl = std::make_unique<Impl>();
    config.root = std::move(root);
    impl->jobs = &jobs;
    impl->config = std::move(config);
    return std::unique_ptr<AssetRequests>(new AssetRequests(std::move(impl)));
}

std::expected<AssetRequestHandle, AssetError>
AssetRequests::requestMesh(const std::filesystem::path& reference, AssetSubscriber subscriber) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (p.closed || p.requests.size() >= p.config.maxRequests) {
        return failure(reference, "asset requests closed or request capacity exhausted");
    }
    auto path = detail::resolveAssetPath(p.config.root, reference);
    if (!path) {
        return std::unexpected(path.error());
    }
    const auto normalized = path->lexically_relative(p.config.root);
    std::shared_ptr<Impl::Job> job;
    for (const auto& candidate : p.loads) {
        // Observing done=false is the subscription linearization point. Completion after this
        // observation may share the result; a job observed done/cancelling may never be rejoined.
        if (candidate->joinable && candidate->reference == normalized) {
            if (candidate->task.done()) {
                candidate->joinable = false;
            } else {
                job = candidate;
                break;
            }
        }
    }
    const bool newJob = !job;
    if (newJob) {
        if (p.loads.size() >= p.config.maxJobs ||
            p.nextJob == std::numeric_limits<std::uint64_t>::max()) {
            return failure(
                reference, "asset background job capacity exhausted; pump completed jobs");
        }
        job = std::make_shared<Impl::Job>();
        job->reference = normalized;
        job->id = p.nextJob++;
    }
    AssetRequestSnapshot value;
    value.reference = normalized;
    value.subscriber = subscriber;
    value.jobId = job->id;
    const auto handle = p.requests.create(Impl::Request{std::move(value), job});
    if (!handle.valid()) {
        return failure(reference, "asset request handle capacity exhausted");
    }
    // Register tracking before submitting: synchronous jobs may finish inside submitTask.
    try {
        job->subscribers.push_back(handle);
        if (newJob) {
            p.loads.push_back(job);
            core::JobSubmitDesc desc;
            desc.cancel = job->cancel.token();
            desc.debugName = "asset mesh decode";
            auto task = p.jobs->submitTask<Mesh>(
                desc,
                [root = p.config.root,
                 normalized,
                 mode = p.config.materialMode,
                 error = job->failure](
                    const core::CancelToken& cancel) -> std::expected<Mesh, core::Error> {
                    if (cancel.cancelled()) {
                        return std::unexpected(workerError("asset load cancelled"));
                    }
                    StaticAssetCache cache(root, mode);
                    auto loaded = cache.load(normalized);
                    if (!loaded) {
                        *error = loaded.error();
                        return std::unexpected(workerError(loaded.error().message));
                    }
                    if (cancel.cancelled()) {
                        return std::unexpected(workerError("asset load cancelled"));
                    }
                    return *loaded;
                });
            if (!task) {
                std::erase(p.loads, job);
                p.requests.destroy(handle);
                return failure(reference, task.error().message);
            }
            job->task = std::move(*task);
        }
    } catch (...) {
        std::erase(job->subscribers, handle);
        if (newJob) {
            std::erase(p.loads, job);
        }
        p.requests.destroy(handle);
        throw;
    }
    return handle;
}

std::optional<AssetRequestSnapshot> AssetRequests::snapshot(AssetRequestHandle handle) const {
    m_impl->thread.assertOwnerThread();
    const auto* request = m_impl->requests.tryGet(handle);
    if (!request) {
        return std::nullopt;
    }
    return request->value;
}

bool AssetRequests::cancel(AssetRequestHandle handle) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    auto* request = p.requests.tryGet(handle);
    if (!request) {
        return false;
    }
    if (request->value.state != AssetRequestState::Pending) {
        return true;
    }
    request->value.state = AssetRequestState::Cancelled;
    auto job = std::move(request->job);
    std::erase(job->subscribers, handle);
    if (job->subscribers.empty()) {
        job->joinable = false;
        job->cancel.cancel();
    }
    return true;
}

bool AssetRequests::release(AssetRequestHandle handle) {
    if (!cancel(handle)) {
        return false;
    }
    return m_impl->requests.destroy(handle);
}

std::size_t AssetRequests::pump(AssetPublicationContext context) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    std::size_t published = 0;
    for (auto it = p.loads.begin(); it != p.loads.end();) {
        auto& job = **it;
        if (!job.task.done()) {
            ++it;
            continue;
        }
        job.joinable = false;
        auto outcome = job.task.tryTake();
        // This is the sole result claimant. Preserve the outcome while subscribers copy ownership.
        for (const auto handle : job.subscribers) {
            auto* request = p.requests.tryGet(handle);
            if (!request || request->value.state != AssetRequestState::Pending) {
                continue;
            }
            auto& value = request->value;
            if (!current(value.subscriber, context)) {
                value.state = AssetRequestState::Stale;
            } else if (
                job.cancel.cancelled() ||
                (outcome && outcome->status == core::JobStatus::Cancelled)) {
                value.state = AssetRequestState::Cancelled;
            } else if (outcome && outcome->result) {
                value.mesh = *outcome->result;
                value.state = AssetRequestState::CpuReady;
            } else {
                value.error = *job.failure;
                if (!value.error) {
                    value.error = AssetError{
                        AssetStage::Read,
                        job.reference,
                        outcome ? outcome->result.error().message : outcome.error().message};
                }
                value.state = AssetRequestState::Failed;
            }
            request->job.reset();
            ++published;
        }
        it = p.loads.erase(it);
    }
    return published;
}

void AssetRequests::close() {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    p.closed = true;
    for (const auto& job : p.loads) {
        job->cancel.cancel();
    }
    for (const auto& job : p.loads) {
        p.jobs->wait(job->task.token());
    }
    p.loads.clear();
    p.requests.clear();
}
} // namespace ar::assets
