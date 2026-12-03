#include "assets/AssetRequests.h"
#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>
#include <variant>
#include <vector>
#include "AssetPath.h"
#include "core/JobSystem.h"
#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"

namespace ar::assets {
namespace {
using MeshCandidate = std::shared_ptr<const MeshAssetBundle>;
using EnvironmentCandidate = std::shared_ptr<const EnvironmentAsset>;
using Candidate = std::variant<MeshCandidate, EnvironmentCandidate>;
using Published = std::variant<
    std::monostate,
    std::shared_ptr<const MeshAssetVersion>,
    std::shared_ptr<const EnvironmentAssetVersion>>;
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

Published latest(const AssetStore& store, const AssetId& id) {
    if (id.kind == AssetKind::Mesh) {
        if (auto version = store.currentMesh(id)) {
            return version;
        }
    } else {
        if (auto version = store.currentEnvironment(id)) {
            return version;
        }
    }
    return {};
}
void deliver(AssetRequestSnapshot& value, const Published& version) {
    if (const auto* mesh = std::get_if<std::shared_ptr<const MeshAssetVersion>>(&version)) {
        value.meshVersion = *mesh;
        value.mesh = (*mesh)->assets->mesh;
    } else {
        value.environmentVersion =
            std::get<std::shared_ptr<const EnvironmentAssetVersion>>(version);
    }
    value.state = AssetRequestState::CpuReady;
}
} // namespace

struct AssetRequests::Impl {
    struct ImportInfo {
        std::optional<AssetError> error;
        double ms = 0;
    };
    struct Job {
        AssetId id;
        std::uint64_t number = 0;
        std::uint64_t baseRevision = 0;
        AssetLoadPolicy policy = AssetLoadPolicy::UsePublished;
        bool joinable = true;
        bool superseded = false;
        core::CancelSource cancel;
        core::TaskHandle<Candidate> task;
        // Single writer on worker; owner reads only after terminal acquire publication.
        std::shared_ptr<ImportInfo> info = std::make_shared<ImportInfo>();
        std::vector<AssetRequestHandle> subscribers;
    };
    struct Request {
        AssetRequestSnapshot value;
        std::shared_ptr<Job> job;
        Published cached;
    };
    core::ThreadOwnerGuard thread;
    core::JobSystem* jobs = nullptr;
    AssetRequestsConfig config;
    std::unique_ptr<AssetStore> store;
    core::SlotPool<Request, AssetRequestTag> requests;
    std::vector<std::shared_ptr<Job>> loads;
    std::vector<AssetRequestHandle> cachedDeliveries;
    std::uint64_t nextJob = 1;
    bool closed = false;
};
AssetRequests::AssetRequests(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
AssetRequests::~AssetRequests() {
    close();
}
std::expected<std::unique_ptr<AssetRequests>, AssetError>
AssetRequests::create(core::JobSystem& jobs, AssetRequestsConfig config) {
    auto importer = AssetImporter::create(config.root, config.materialMode);
    if (!importer) {
        return std::unexpected(importer.error());
    }
    if (config.maxRequests == 0 || config.maxJobs == 0) {
        return failure(config.root, "expected nonzero request/job limits");
    }
    config.root = importer->root();
    auto store = AssetStore::create(config.root, config.maxAssets);
    if (!store) {
        return std::unexpected(store.error());
    }
    auto impl = std::make_unique<Impl>();
    impl->jobs = &jobs;
    impl->config = std::move(config);
    impl->store = std::move(*store);
    return std::unique_ptr<AssetRequests>(new AssetRequests(std::move(impl)));
}
std::expected<AssetRequestHandle, AssetError> AssetRequests::requestMesh(
    const std::filesystem::path& reference, AssetSubscriber subscriber, AssetLoadPolicy policy) {
    return request(AssetKind::Mesh, reference, subscriber, policy);
}
std::expected<AssetRequestHandle, AssetError> AssetRequests::requestEnvironment(
    const std::filesystem::path& reference, AssetSubscriber subscriber, AssetLoadPolicy policy) {
    return request(AssetKind::Environment, reference, subscriber, policy);
}
std::expected<AssetRequestHandle, AssetError> AssetRequests::request(
    AssetKind kind,
    const std::filesystem::path& reference,
    AssetSubscriber subscriber,
    AssetLoadPolicy policy) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (p.closed || p.requests.size() >= p.config.maxRequests) {
        return failure(reference, "asset requests closed or request capacity exhausted");
    }
    auto path = detail::resolveAssetPath(
        p.config.root, reference, kind == AssetKind::Mesh ? ".gltf" : ".hdr");
    if (!path) {
        return std::unexpected(path.error());
    }
    const AssetId id{path->lexically_relative(p.config.root), kind};
    Published cached = policy == AssetLoadPolicy::UsePublished ? latest(*p.store, id) : Published{};
    std::shared_ptr<Impl::Job> job;
    if (cached.index() == 0 && policy == AssetLoadPolicy::UsePublished) {
        for (const auto& candidate : p.loads) {
            if (candidate->joinable && candidate->id == id) {
                // A completed job is never rejoined. Publication cache is a separate lifetime.
                if (candidate->task.done()) {
                    candidate->joinable = false;
                } else {
                    job = candidate;
                    break;
                }
            }
        }
    }
    const bool newJob = cached.index() == 0 && !job;
    if (newJob) {
        // Cancelled subscribers may leave no active candidate to drive pump(). Only reclaim
        // terminal, unobserved work here; subscribed results still need pump(context)'s verdict.
        std::erase_if(p.loads, [](const auto& load) {
            return load->subscribers.empty() && load->task.done();
        });
        if (p.loads.size() >= p.config.maxJobs ||
            p.nextJob == std::numeric_limits<std::uint64_t>::max()) {
            return failure(reference, "asset job capacity exhausted; pump completed jobs");
        }
        job = std::make_shared<Impl::Job>();
        job->id = id;
        job->number = p.nextJob++;
        job->baseRevision = p.store->revision(id);
        job->policy = policy;
    }
    AssetRequestSnapshot value;
    value.reference = id.reference;
    value.kind = kind;
    value.subscriber = subscriber;
    value.jobId = job ? job->number : 0;
    const auto handle = p.requests.create(Impl::Request{std::move(value), job, std::move(cached)});
    if (!handle.valid()) {
        return failure(reference, "asset request handle capacity exhausted");
    }
    try {
        if (!job) {
            p.cachedDeliveries.push_back(handle);
            return handle;
        }
        job->subscribers.push_back(handle);
        if (newJob) {
            p.loads.push_back(job);
            core::JobSubmitDesc desc;
            desc.cancel = job->cancel.token();
            desc.debugName = "asset import";
            auto task = p.jobs->submitTask<Candidate>(
                desc,
                [config = p.config, id, info = job->info](
                    const core::CancelToken& cancel) -> std::expected<Candidate, core::Error> {
                    struct Timer {
                        Impl::ImportInfo& info;
                        std::chrono::steady_clock::time_point start =
                            std::chrono::steady_clock::now();
                        ~Timer() {
                            info.ms = std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - start)
                                          .count();
                        }
                    } timer{*info};
                    if (cancel.cancelled()) {
                        return std::unexpected(workerError("asset import cancelled"));
                    }
                    auto importer = AssetImporter::create(config.root, config.materialMode);
                    if (!importer) {
                        info->error = importer.error();
                        return std::unexpected(workerError(importer.error().message));
                    }
                    auto load = [&]() -> std::expected<Candidate, AssetError> {
                        if (id.kind == AssetKind::Mesh) {
                            auto result = importer->loadMesh(id.reference);
                            if (!result) {
                                return std::unexpected(result.error());
                            }
                            return Candidate{*result};
                        }
                        auto result =
                            importer->loadEnvironment(id.reference, config.environmentLimits);
                        if (!result) {
                            return std::unexpected(result.error());
                        }
                        return Candidate{*result};
                    }();
                    if (!load) {
                        info->error = load.error();
                        return std::unexpected(workerError(load.error().message));
                    }
                    if (cancel.cancelled()) {
                        return std::unexpected(workerError("asset import cancelled"));
                    }
                    return std::move(*load);
                });
            if (!task) {
                std::erase(p.loads, job);
                p.requests.destroy(handle);
                return failure(reference, task.error().message);
            }
            job->task = std::move(*task);
            // Commit supersession only after submit was accepted. Failure leaves older work valid.
            if (policy == AssetLoadPolicy::Reload) {
                for (const auto& prior : p.loads) {
                    if (prior != job && prior->id == id) {
                        prior->joinable = false;
                        prior->superseded = true;
                        prior->cancel.cancel();
                    }
                }
            }
        }
    } catch (...) {
        if (job) {
            std::erase(job->subscribers, handle);
        }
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
    return request ? std::optional<AssetRequestSnapshot>{request->value} : std::nullopt;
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
    request->cached = {};
    auto job = std::move(request->job);
    if (!job) {
        std::erase(p.cachedDeliveries, handle);
        return true;
    }
    std::erase(job->subscribers, handle);
    if (job->subscribers.empty()) {
        job->joinable = false;
        job->cancel.cancel();
    }
    return true;
}
bool AssetRequests::release(AssetRequestHandle handle) {
    return cancel(handle) && m_impl->requests.destroy(handle);
}
std::shared_ptr<const MeshAssetVersion> AssetRequests::publishedMesh(const AssetId& id) const {
    m_impl->thread.assertOwnerThread();
    return m_impl->store ? m_impl->store->currentMesh(id) : nullptr;
}
std::shared_ptr<const EnvironmentAssetVersion>
AssetRequests::publishedEnvironment(const AssetId& id) const {
    m_impl->thread.assertOwnerThread();
    return m_impl->store ? m_impl->store->currentEnvironment(id) : nullptr;
}
bool AssetRequests::unload(const AssetId& id) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (p.closed) {
        return false;
    }
    bool changed = false;
    for (const auto& job : p.loads) {
        if (job->id != id) {
            continue;
        }
        job->superseded = true;
        while (!job->subscribers.empty()) {
            changed |= cancel(job->subscribers.back());
        }
    }
    for (std::size_t i = 0; i < p.cachedDeliveries.size();) {
        auto* request = p.requests.tryGet(p.cachedDeliveries[i]);
        if (request && AssetId{request->value.reference, request->value.kind} == id) {
            changed |= cancel(p.cachedDeliveries[i]);
        } else {
            ++i;
        }
    }
    return p.store->unload(id) || changed;
}
std::size_t AssetRequests::pump(AssetPublicationContext context) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    std::size_t terminal = 0;
    for (const auto handle : p.cachedDeliveries) {
        if (auto* request = p.requests.tryGet(handle);
            request && request->value.state == AssetRequestState::Pending) {
            if (current(request->value.subscriber, context)) {
                deliver(request->value, request->cached);
            } else {
                request->value.state = AssetRequestState::Stale;
            }
            request->cached = {};
            ++terminal;
        }
    }
    p.cachedDeliveries.clear();
    for (auto it = p.loads.begin(); it != p.loads.end();) {
        auto& job = **it;
        if (!job.task.done()) {
            ++it;
            continue;
        }
        job.joinable = false;
        auto outcome = job.task.tryTake();
        const bool eligible = std::ranges::any_of(job.subscribers, [&](auto handle) {
            const auto* r = p.requests.tryGet(handle);
            return r && r->value.state == AssetRequestState::Pending &&
                   current(r->value.subscriber, context);
        });
        bool stale = job.superseded;
        Published version;
        auto error = job.info->error;
        const bool cancelled =
            job.cancel.cancelled() || (outcome && outcome->status == core::JobStatus::Cancelled);
        if (eligible && !stale && !cancelled && outcome && outcome->result) {
            if (job.policy == AssetLoadPolicy::UsePublished) {
                version = latest(*p.store, job.id);
            }
            if (version.index() == 0) {
                stale = p.store->revision(job.id) != job.baseRevision;
                if (!stale) {
                    if (const auto* mesh = std::get_if<MeshCandidate>(&*outcome->result)) {
                        auto published = p.store->publishMesh(*mesh, job.baseRevision);
                        if (published) {
                            version = *published;
                        } else {
                            error = published.error();
                        }
                    } else {
                        auto published = p.store->publishEnvironment(
                            std::get<EnvironmentCandidate>(*outcome->result), job.baseRevision);
                        if (published) {
                            version = *published;
                        } else {
                            error = published.error();
                        }
                    }
                }
            }
        }
        for (const auto handle : job.subscribers) {
            auto* request = p.requests.tryGet(handle);
            if (!request || request->value.state != AssetRequestState::Pending) {
                continue;
            }
            auto& value = request->value;
            value.importMs = job.info->ms;
            if (!current(value.subscriber, context) || stale) {
                value.state = AssetRequestState::Stale;
            } else if (cancelled) {
                value.state = AssetRequestState::Cancelled;
            } else if (version.index() != 0) {
                deliver(value, version);
            } else {
                value.error = error;
                if (!value.error) {
                    value.error = AssetError{
                        AssetStage::Read,
                        job.id.reference,
                        outcome ? outcome->result.error().message : outcome.error().message};
                }
                value.state = AssetRequestState::Failed;
            }
            request->job.reset();
            ++terminal;
        }
        it = p.loads.erase(it);
    }
    return terminal;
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
    p.cachedDeliveries.clear();
    p.requests.clear();
    p.store.reset();
}
} // namespace ar::assets
