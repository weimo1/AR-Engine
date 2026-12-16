#include "SceneAssetLoader.h"
#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>
#include "assets/StaticAssetCache.h"

namespace ar::runtime::detail {
StaticSceneError sceneError(scene::FileError error) {
    StaticSceneStage stage = StaticSceneStage::Validate;
    switch (error.stage) {
    case scene::FileStage::Read:
        stage = StaticSceneStage::Read;
        break;
    case scene::FileStage::Parse:
        stage = StaticSceneStage::Parse;
        break;
    case scene::FileStage::Validate:
        break;
    case scene::FileStage::Save:
        stage = StaticSceneStage::Save;
        break;
    }
    return {stage, std::move(error.source), std::move(error.message)};
}
namespace {
// Transitional adapter for StaticRenderInput. It copies each immutable version once, preserving
// encoded bytes and all material semantics; no color conversion or GPU work happens here.
std::shared_ptr<const assets::StaticMesh> legacyMesh(const assets::MeshAssetBundle& b) {
    auto result = std::make_shared<assets::StaticMesh>();
    result->vertices = b.mesh->vertices;
    result->indices = b.mesh->indices;
    result->normals = b.mesh->normals;
    result->tangents = b.mesh->tangents;
    auto pixel = [&](const assets::MaterialTextureBinding& binding) {
        auto found = std::ranges::find_if(
            b.textures, [&](const auto& t) { return t->id == binding.texture; });
        // AssetStore already validated the complete dependency closure.
        const auto& texture = *found;
        return assets::TexturePixels{
            texture->width, texture->height, texture->rgba, b.root / texture->id.reference};
    };
    const auto& m = *b.material;
    if (m.baseColor) {
        auto base = pixel(*m.baseColor);
        result->width = base.width;
        result->height = base.height;
        result->rgba = std::move(base.rgba);
        result->baseColorSource = std::move(base.source);
    } else {
        result->width = result->height = 1;
        result->rgba = {255, 255, 255, 255};
    }
    auto& out = result->material;
    out.baseColorFactor = m.baseColorFactor;
    out.metallicFactor = m.metallicFactor;
    out.roughnessFactor = m.roughnessFactor;
    out.normalScale = m.normalScale;
    out.emissiveFactor = m.emissiveFactor;
    out.occlusionStrength = m.occlusionStrength;
    out.doubleSided = m.doubleSided;
    out.uvScaleOffset = m.uvScaleOffset;
    out.alphaMode = m.alphaMode;
    out.alphaCutoff = m.alphaCutoff;
    if (m.metallicRoughness) {
        out.metallicRoughness = pixel(*m.metallicRoughness);
    }
    if (m.normal) {
        out.normalTexture = pixel(*m.normal);
    }
    if (m.emissive) {
        out.emissiveTexture = pixel(*m.emissive);
    }
    if (m.occlusion) {
        out.occlusionTexture = pixel(*m.occlusion);
    }
    return result;
}
} // namespace

SceneAssetLoader::SceneAssetLoader(std::unique_ptr<assets::AssetRequests> requests)
    : m_requests(std::move(requests)) {}
SceneAssetLoader::~SceneAssetLoader() {
    cancel();
}
std::expected<std::unique_ptr<SceneAssetLoader>, StaticSceneError>
SceneAssetLoader::create(std::filesystem::path root, bool opaque, core::JobSystem& jobs) {
    assets::AssetRequestsConfig config;
    config.root = std::move(root);
    config.materialMode =
        opaque ? assets::StaticMaterialMode::Opaque : assets::StaticMaterialMode::BaseColorOnly;
    config.maxAssets = 10000; // Existing scene node limit; requests themselves use a small window.
    auto requests = assets::AssetRequests::create(jobs, std::move(config));
    if (!requests) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Asset, requests.error().source, requests.error().message});
    }
    return std::unique_ptr<SceneAssetLoader>(new SceneAssetLoader(std::move(*requests)));
}
void SceneAssetLoader::release(Pending& candidate) {
    for (auto& [key, resource] : candidate.resources) {
        (void)key;
        if (resource.handle) {
            m_requests->release(*resource.handle);
            resource.handle.reset();
        }
    }
}
void SceneAssetLoader::cancel() {
    if (m_pending) {
        release(*m_pending);
        m_pending.reset();
    }
    cancelAllMeshPrefetches();
}
std::expected<void, StaticSceneError> SceneAssetLoader::schedule(Pending& candidate) {
    std::size_t inFlight = 0;
    for (const auto& [key, resource] : candidate.resources) {
        (void)key;
        inFlight += resource.handle.has_value();
    }
    for (auto& [key, resource] : candidate.resources) {
        (void)key;
        if (inFlight >= 4) {
            break;
        }
        if (resource.handle || resource.version) {
            continue;
        }
        auto request = m_requests->requestMesh(resource.reference, {candidate.attempt, 0, 0});
        if (!request) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Asset,
                    request.error().source,
                    "object " + std::to_string(resource.firstNode) + ": " +
                        request.error().message});
        }
        resource.handle = *request;
        ++inFlight;
    }
    return {};
}
std::expected<std::uint64_t, StaticSceneError>
SceneAssetLoader::begin(const std::filesystem::path& source) {
    if (m_nextAttempt == std::numeric_limits<std::uint64_t>::max()) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, source, "scene request IDs exhausted"});
    }
    auto scene = scene::StaticScene::load(source);
    if (!scene) {
        return std::unexpected(sceneError(std::move(scene.error())));
    }
    auto candidate = std::make_unique<Pending>(
        std::move(*scene), source, m_nextAttempt, std::map<std::u8string, Resource>{});
    for (const auto& node : candidate->scene.nodes()) {
        if (node.mesh) {
            candidate->resources.try_emplace(
                node.mesh->asset.generic_u8string(), node.mesh->asset, node.id);
        }
    }
    try {
        if (auto queued = schedule(*candidate); !queued) {
            release(*candidate);
            return std::unexpected(queued.error());
        }
    } catch (...) {
        release(*candidate);
        throw;
    }
    // New subscribers exist before removing the old ones, so shared jobs keep their new waiter.
    cancel();
    m_pending = std::move(candidate);
    return m_nextAttempt++;
}
std::expected<std::optional<PreparedSceneAssets>, StaticSceneError> SceneAssetLoader::takeReady() {
    if (!m_pending) {
        return std::nullopt;
    }
    for (;;) {
        auto& pending = *m_pending;
        m_requests->pump({pending.attempt, {}});
        bool waiting = false;
        for (auto& [key, resource] : pending.resources) {
            (void)key;
            if (!resource.handle) {
                continue;
            }
            auto snapshot = m_requests->snapshot(*resource.handle);
            if (snapshot->state == assets::AssetRequestState::Pending) {
                waiting = true;
                continue;
            }
            if (snapshot->state != assets::AssetRequestState::CpuReady || !snapshot->meshVersion) {
                auto error = StaticSceneError{
                    StaticSceneStage::Asset,
                    snapshot->error ? snapshot->error->source : resource.reference,
                    "object " + std::to_string(resource.firstNode) + ": " +
                        (snapshot->error ? snapshot->error->message
                                         : "asset request cancelled or stale")};
                cancel();
                return std::unexpected(std::move(error));
            }
            resource.version = std::move(snapshot->meshVersion);
            m_requests->release(*resource.handle);
            resource.handle.reset();
        }
        if (waiting) {
            return std::nullopt;
        }
        const bool ready = std::ranges::all_of(
            pending.resources, [](const auto& entry) { return bool(entry.second.version); });
        if (ready) {
            std::erase_if(m_cache, [](const auto& entry) {
                return entry.second.version.expired() || entry.second.mesh.expired();
            });
            std::map<std::u8string, std::shared_ptr<const assets::StaticMesh>> meshes;
            std::map<std::u8string, std::shared_ptr<const assets::MeshAssetVersion>> versions;
            for (const auto& [key, resource] : pending.resources) {
                const auto& version = resource.version;
                auto& cached = m_cache[version->assets->mesh->id];
                auto mesh = cached.version.lock() == version ? cached.mesh.lock() : nullptr;
                if (!mesh) {
                    mesh = legacyMesh(*version->assets);
                    cached = Cached{version, mesh};
                }
                meshes.emplace(key, std::move(mesh));
                versions.emplace(key, version);
            }
            auto source = pending.source;
            PreparedSceneAssets result{
                std::move(pending.scene),
                std::move(source),
                std::move(meshes),
                std::move(versions)};
            m_pending.reset();
            return std::optional<PreparedSceneAssets>{std::move(result)};
        }
        if (auto queued = schedule(pending); !queued) {
            auto error = queued.error();
            cancel();
            return std::unexpected(std::move(error));
        }
    }
}

std::expected<SceneAssetLoader::LoadedMesh, StaticSceneError>
SceneAssetLoader::loadSingleMesh(const std::filesystem::path& reference) {
    if (reference.empty() || reference.is_absolute()) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Asset,
                reference,
                "mesh asset reference must be a relative path"});
    }
    // Use generation 0 so this scoped single-mesh request is never invalidated by an in-flight
    // scene open attempt, and pump with the pending open attempt so in-flight open requests are
    // never falsely marked Stale while waiting.
    auto handle = m_requests->requestMesh(reference, assets::AssetSubscriber{0u, {}});
    if (!handle) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Asset, handle.error().source, handle.error().message});
    }
    struct Guard {
        assets::AssetRequests& requests;
        assets::AssetRequestHandle h;
        bool active = true;
        ~Guard() {
            if (active) {
                requests.release(h);
            }
        }
    } guard{*m_requests, *handle, true};

    for (;;) {
        m_requests->pump({m_pending ? m_pending->attempt : 0u, {}});
        auto snapshot = m_requests->snapshot(*handle);
        if (!snapshot) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Asset, reference, "asset request snapshot unavailable"});
        }
        if (snapshot->state == assets::AssetRequestState::Pending) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (snapshot->state != assets::AssetRequestState::CpuReady || !snapshot->meshVersion) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Asset,
                    snapshot->error ? snapshot->error->source : reference,
                    snapshot->error ? snapshot->error->message : "mesh import failed"});
        }
        auto version = std::move(snapshot->meshVersion);
        guard.active = false;
        m_requests->release(*handle);
        auto& cached = m_cache[version->assets->mesh->id];
        auto mesh = cached.version.lock() == version ? cached.mesh.lock() : nullptr;
        if (!mesh) {
            mesh = legacyMesh(*version->assets);
            cached = Cached{version, mesh};
        }
        return LoadedMesh{std::move(mesh), std::move(version)};
    }
}

std::expected<std::uint64_t, StaticSceneError> SceneAssetLoader::beginMeshPrefetch(
    const std::filesystem::path& reference, std::uint64_t sceneGeneration) {
    if (reference.empty() || reference.is_absolute()) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Asset,
                reference,
                "mesh asset reference must be a relative path"});
    }
    if (m_nextPrefetchId == std::numeric_limits<std::uint64_t>::max()) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate, reference, "mesh prefetch request IDs exhausted"});
    }
    auto handle = m_requests->requestMesh(reference, assets::AssetSubscriber{0u, {}});
    if (!handle) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Asset, handle.error().source, handle.error().message});
    }
    const std::uint64_t id = m_nextPrefetchId++;
    m_prefetches.emplace(id, PendingPrefetch{reference, sceneGeneration, *handle});
    return id;
}

SceneAssetLoader::MeshPrefetchPoll SceneAssetLoader::pollMeshPrefetch(
    std::uint64_t requestId, std::uint64_t currentSceneGeneration) {
    const auto it = m_prefetches.find(requestId);
    if (it == m_prefetches.end()) {
        return MeshPrefetchPoll{MeshPrefetchState::Unknown, {}, std::nullopt, std::nullopt};
    }
    if (it->second.sceneGeneration != currentSceneGeneration) {
        auto ref = it->second.reference;
        m_requests->release(it->second.handle);
        m_prefetches.erase(it);
        return MeshPrefetchPoll{
            MeshPrefetchState::Stale,
            ref,
            std::nullopt,
            StaticSceneError{
                StaticSceneStage::Validate,
                ref,
                "mesh prefetch invalidated by scene generation change"}};
    }

    m_requests->pump({m_pending ? m_pending->attempt : 0u, {}});
    auto snapshot = m_requests->snapshot(it->second.handle);
    if (!snapshot) {
        auto ref = it->second.reference;
        m_requests->release(it->second.handle);
        m_prefetches.erase(it);
        return MeshPrefetchPoll{
            MeshPrefetchState::Failed,
            ref,
            std::nullopt,
            StaticSceneError{
                StaticSceneStage::Asset, ref, "mesh prefetch snapshot unavailable"}};
    }
    if (snapshot->state == assets::AssetRequestState::Pending) {
        return MeshPrefetchPoll{
            MeshPrefetchState::Pending, it->second.reference, std::nullopt, std::nullopt};
    }

    auto ref = it->second.reference;
    const auto handle = it->second.handle;
    m_prefetches.erase(it);
    m_requests->release(handle);

    if (snapshot->state != assets::AssetRequestState::CpuReady || !snapshot->meshVersion) {
        return MeshPrefetchPoll{
            MeshPrefetchState::Failed,
            ref,
            std::nullopt,
            StaticSceneError{
                StaticSceneStage::Asset,
                snapshot->error ? snapshot->error->source : ref,
                snapshot->error ? snapshot->error->message : "mesh import failed"}};
    }

    auto version = std::move(snapshot->meshVersion);
    auto& cached = m_cache[version->assets->mesh->id];
    auto mesh = cached.version.lock() == version ? cached.mesh.lock() : nullptr;
    if (!mesh) {
        mesh = legacyMesh(*version->assets);
        cached = Cached{version, mesh};
    }
    return MeshPrefetchPoll{
        MeshPrefetchState::Ready,
        std::move(ref),
        LoadedMesh{std::move(mesh), std::move(version)},
        std::nullopt};
}

void SceneAssetLoader::cancelMeshPrefetch(std::uint64_t requestId) {
    const auto it = m_prefetches.find(requestId);
    if (it == m_prefetches.end()) {
        return;
    }
    m_requests->release(it->second.handle);
    m_prefetches.erase(it);
}

void SceneAssetLoader::cancelAllMeshPrefetches() {
    for (const auto& [id, pending] : m_prefetches) {
        (void)id;
        m_requests->release(pending.handle);
    }
    m_prefetches.clear();
}
} // namespace ar::runtime::detail
