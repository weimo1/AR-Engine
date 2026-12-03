#include "EnvironmentLoader.h"

#include <algorithm>
#include <chrono>
#include <list>
#include <map>
#include <utility>
#include "assets/AssetRequests.h"
#include "core/JobSystem.h"
#include "core/ThreadAffinity.h"

namespace ar::runtime::detail {
namespace {
core::Error failure(std::string message) {
    return {
        core::ErrorCategory::InitializationFailed,
        core::ErrorStage::Validation,
        std::move(message),
        std::nullopt};
}
bool within(const std::filesystem::path& file, const std::filesystem::path& root) {
    const auto relative = file.lexically_relative(root);
    return !relative.empty() && !relative.is_absolute() &&
           std::ranges::none_of(relative, [](const auto& part) { return part == ".."; });
}
} // namespace
struct EnvironmentLoader::Impl {
    struct Operation {
        PreparedEnvironment result;
        EnvironmentRequest request;
        assets::AssetRequests* service = nullptr;
        assets::AssetRequestHandle asset;
        core::CancelSource cancel;
        core::TaskHandle<render::PackedBakedEnvironment> bake;
        // Worker-only writer, owner reads after bake.done() acquire publication.
        std::shared_ptr<double> bakeMs = std::make_shared<double>(0);
    };
    core::ThreadOwnerGuard thread;
    core::JobSystem& jobs;
    std::optional<std::filesystem::path> root;
    std::map<std::filesystem::path, std::unique_ptr<assets::AssetRequests>> services;
    std::list<Operation> operations;
    Operation* active = nullptr;

    Impl(core::JobSystem& pool, std::optional<std::filesystem::path> assetRoot)
        : jobs(pool), root(std::move(assetRoot)) {}
    void cancel(Operation& op) {
        op.cancel.cancel();
        if (op.asset.valid()) {
            op.service->release(op.asset);
            op.asset = {};
        }
    }
    void collect() {
        operations.remove_if([&](const Operation& op) {
            return &op != active && (!op.bake.token().valid() || op.bake.done());
        });
    }
    std::expected<void, core::Error> schedule(Operation& op) {
        core::JobSubmitDesc desc;
        desc.cancel = op.cancel.token();
        desc.debugName = "environment bake";
        auto task = jobs.submitTask<render::PackedBakedEnvironment>(
            desc,
            [source = op.result.sourceVersion, request = op.request, timing = op.bakeMs](
                const core::CancelToken& token)
                -> std::expected<render::PackedBakedEnvironment, core::Error> {
                const auto start = std::chrono::steady_clock::now();
                auto baked =
                    source
                        ? render::bakeEnvironment(source->asset->image, request.bakeSettings, token)
                        : render::bakePresetEnvironment(
                              request.preset, request.bakeSettings, token);
                *timing = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - start)
                              .count();
                if (!baked) {
                    return std::unexpected(baked.error());
                }
                if (token.cancelled()) {
                    return std::unexpected(failure("environment bake cancelled"));
                }
                return render::packBakedEnvironment(*baked);
            });
        if (!task) {
            return std::unexpected(task.error());
        }
        op.bake = std::move(*task);
        return {};
    }
    std::expected<assets::AssetRequests*, core::Error>
    service(const std::filesystem::path& file, std::filesystem::path& relative) {
        std::error_code ec;
        const auto canonical = std::filesystem::weakly_canonical(file, ec);
        if (ec) {
            return std::unexpected(failure("cannot resolve HDR path: " + ec.message()));
        }
        auto scope = canonical.parent_path();
        if (root) {
            auto configured = std::filesystem::weakly_canonical(*root, ec);
            if (ec) {
                return std::unexpected(failure("cannot resolve HDR asset root: " + ec.message()));
            }
            if (within(canonical, configured)) {
                scope = std::move(configured);
            }
        }
        relative = canonical.lexically_relative(scope);
        if (auto found = services.find(scope); found != services.end()) {
            return found->second.get();
        }
        if (services.size() >= 16) {
            return std::unexpected(failure("environment asset root capacity exhausted (16)"));
        }
        assets::AssetRequestsConfig config;
        config.root = scope;
        auto created = assets::AssetRequests::create(jobs, std::move(config));
        if (!created) {
            return std::unexpected(failure(created.error().message));
        }
        return services.emplace(std::move(scope), std::move(*created)).first->second.get();
    }
};
EnvironmentLoader::EnvironmentLoader(
    core::JobSystem& jobs, std::optional<std::filesystem::path> assetRoot)
    : m_impl(std::make_unique<Impl>(jobs, std::move(assetRoot))) {}
EnvironmentLoader::~EnvironmentLoader() {
    cancel();
    // Stop all decoders and bakes before waiting on the shared pool.
    for (auto& op : m_impl->operations) {
        m_impl->cancel(op);
    }
    m_impl->services.clear();
    for (auto& op : m_impl->operations) {
        if (op.bake.token().valid()) {
            op.bake.token().waitBlocking();
        }
    }
}
void EnvironmentLoader::cancel() {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (p.active) {
        p.cancel(*p.active);
        p.active = nullptr;
    }
    p.collect();
}
std::expected<void, core::Error> EnvironmentLoader::begin(
    EnvironmentRequestId id,
    std::uint64_t sceneGeneration,
    const EnvironmentRequest& request,
    const std::filesystem::path& resolvedHdr,
    std::string label) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    p.collect();
    if (p.operations.size() >= 64) {
        return std::unexpected(failure("environment bake capacity exhausted (64)"));
    }
    auto candidate = p.operations.emplace(p.operations.end());
    auto& op = *candidate;
    // Input copies and tracking storage precede accepting work. Never erase a candidate inside
    // this try block: an error-string allocation must not leave the handler with a dangling op.
    std::expected<void, core::Error> accepted;
    try {
        op.request = request;
        op.result.requestId = id;
        op.result.sceneGeneration = sceneGeneration;
        op.result.sourceLabel = std::move(label);
        op.result.applySkySettings = request.applySkySettings;
        op.result.verifyUploadRollback = request.verifyUploadRollback;
        if (request.kind == EnvironmentSourceKind::HdrFile) {
            std::filesystem::path relative;
            auto service = p.service(resolvedHdr, relative);
            if (!service) {
                accepted = std::unexpected(service.error());
            } else {
                op.service = *service;
                auto loaded =
                    op.service->requestEnvironment(relative, {}, assets::AssetLoadPolicy::Reload);
                if (loaded) {
                    op.asset = *loaded;
                } else {
                    accepted = std::unexpected(failure(loaded.error().message));
                }
            }
        } else {
            accepted = p.schedule(op);
        }
    } catch (...) {
        p.cancel(op);
        p.operations.erase(candidate);
        throw;
    }
    if (!accepted) {
        p.operations.erase(candidate);
        return accepted;
    }
    if (p.active) {
        p.cancel(*p.active);
    }
    p.active = &op;
    p.collect();
    return {};
}
std::optional<PreparedEnvironment> EnvironmentLoader::takeReady() {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    for (auto& [root, service] : p.services) {
        static_cast<void>(root);
        service->pump();
    }
    p.collect();
    if (!p.active) {
        return std::nullopt;
    }
    auto& op = *p.active;
    if (op.asset.valid()) {
        auto value = op.service->snapshot(op.asset);
        if (value && value->state == assets::AssetRequestState::Pending) {
            return std::nullopt;
        }
        if (value && value->state == assets::AssetRequestState::CpuReady &&
            value->environmentVersion) {
            op.result.sourceVersion = std::move(value->environmentVersion);
            op.result.decodeMs = value->importMs;
            const auto& image = op.result.sourceVersion->asset->image;
            op.result.sourceWidth = image.sourceWidth;
            op.result.sourceHeight = image.sourceHeight;
            op.result.downscaled = image.downscaled;
        } else {
            op.result.errorStage = "decode";
            op.result.errorMessage =
                value && value->error ? value->error->message : "HDR request cancelled or stale";
            if (value) {
                op.result.decodeMs = value->importMs;
            }
        }
        op.service->release(op.asset);
        op.asset = {};
        if (op.result.sourceVersion) {
            // The bake and active GPU publication retain their own immutable version lease.
            // Do not retain every decoded HDR in the CPU store during an editing session.
            op.service->unload(op.result.sourceVersion->asset->id);
            auto scheduled = p.schedule(op);
            if (!scheduled) {
                op.result.errorStage = "schedule";
                op.result.errorMessage = scheduled.error().message;
            }
        }
    }
    if (op.result.errorStage.empty()) {
        if (!op.bake.done()) {
            return std::nullopt;
        }
        auto outcome = op.bake.tryTake();
        op.result.bakeMs = *op.bakeMs;
        if (outcome && outcome->result) {
            op.result.packed = std::move(*outcome->result);
        } else {
            op.result.errorStage = "bake";
            op.result.errorMessage =
                outcome ? outcome->result.error().message : outcome.error().message;
        }
    }
    auto result = std::move(op.result);
    p.active = nullptr;
    p.collect();
    return result;
}
} // namespace ar::runtime::detail
