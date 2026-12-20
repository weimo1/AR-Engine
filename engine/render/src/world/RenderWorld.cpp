#include "render/RenderWorld.h"
#include "world/InstanceTable.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include "RenderTestHooks.h"
#include "StaticMeshGeometry.h"
#include "assets/StaticAssetCache.h"
#include "world/MaterialPool.h"
#include "world/MeshPool.h"
#include "world/GpuRecordSlots.h"
namespace ar::render {
namespace {
#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<bool> gFailWorld{false}, gFailScene{false};
#endif
using MatKey = std::tuple<core::Uuid, std::uint32_t, bool, std::uint64_t>;
MatKey makeMatKey(const core::Uuid& assetId, const StaticDraw& draw) noexcept {
    return MatKey{
        assetId,
        draw.materialId,
        draw.materialOverride.has_value(),
        draw.materialOverride && draw.materialId == 0u ? draw.objectId : 0u};
}
bool sameGeometry(const assets::StaticMesh& a, const assets::StaticMesh& b) {
    return a.vertices == b.vertices && a.indices == b.indices && a.normals == b.normals &&
           a.tangents == b.tangents;
}
std::uint32_t capacityFor(std::size_t count, std::uint32_t prior, std::uint32_t limit) {
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
        limit, std::max<std::uint64_t>({1, std::uint64_t(count) * 2, std::uint64_t(prior) * 2})));
}
gpu::InstanceGpu packWorldInstance(
    const std::array<float, 16>& model,
    const std::array<float, 12>& normal,
    const StaticMeshRange& range,
    std::uint32_t materialIndex) {
    gpu::InstanceGpu value{};
    std::memcpy(&value.modelMatrix, model.data(), 64);
    std::memcpy(&value.normalColumn0, normal.data(), 48);
    value.boundsMin = {range.minimum[0], range.minimum[1], range.minimum[2], 0};
    value.boundsMax = {range.maximum[0], range.maximum[1], range.maximum[2], 0};
    value.firstIndex = range.firstIndex;
    value.indexCount = range.indexCount;
    value.vertexOffset = range.vertexOffset;
    value.materialIndex = materialIndex;
    return value;
}
struct LightPool {
    std::unique_ptr<detail::GpuRecordSlots> gpu;
    std::vector<PackedLightGpu> values;
    std::vector<bool> initialized;
};
struct EnvironmentPool {
    std::shared_ptr<const EnvironmentResources> active;
    std::expected<void, core::Error> replace(rhi::Device& device, const EnvironmentUpload& upload) {
        auto candidate = EnvironmentResources::create(device, upload);
        if (!candidate) {
            return std::unexpected(candidate.error());
        }
        active = std::move(*candidate);
        return {};
    }
};
struct GpuWorld {
    rhi::Device& device;
    std::unique_ptr<detail::GpuRecordSlots> main, casters, maskCasters, transparent, materials,
        localLights;
    LightPool lights;
    EnvironmentPool environments;
    std::unique_ptr<rhi::CommandContext> command;
    std::vector<WorldFrame> published;
    core::Uuid activeOwner{};
    std::uint32_t activeSlot = 0;
    std::uint64_t submissionRevision = 0;
    explicit GpuWorld(rhi::Device& d) : device(d) {}
};
} // namespace
#ifdef AR_ENABLE_TEST_HOOKS
namespace detail {
void failNextSceneUploadForTesting() noexcept {
    gFailScene.store(true);
}
void failNextWorldAfterMaterialForTesting() noexcept {
    gFailWorld.store(true);
}
} // namespace detail
#endif
namespace {
// A delta owns only modified streams. Reads see earlier edits in this transaction.
// No live table changes until all candidate snapshots and material edits have succeeded.
class InstanceEdits {
public:
    explicit InstanceEdits(std::unique_ptr<InstanceTable>& owner) : m_owner(owner) {}

    std::optional<gpu::InstanceGpu> find(std::uint64_t id) const {
        const auto& table = current();
        if (auto handle = table.find(id)) {
            return table.read(*handle);
        }
        return std::nullopt;
    }

    std::expected<void, core::Error> put(std::uint64_t id, const gpu::InstanceGpu& value) {
        if (auto old = find(id); old && std::memcmp(&*old, &value, sizeof(value)) == 0) {
            return {};
        }
        auto result = writable().upsert(id, value);
        if (!result) {
            return std::unexpected(result.error());
        }
        return {};
    }

    std::expected<void, core::Error> remove(std::uint64_t id) {
        if (auto handle = current().find(id)) {
            // fork preserves the handles of all live rows.
            if (auto removed = writable().erase(*handle); !removed) {
                return std::unexpected(removed.error());
            }
        }
        return {};
    }

    std::shared_ptr<const FrozenInstances>
    freeze(const std::shared_ptr<const FrozenInstances>& prior) const {
        return m_candidate ? m_candidate->freeze() : prior;
    }

    [[nodiscard]] bool forked() const noexcept {
        return m_candidate != nullptr;
    }
    [[nodiscard]] std::uint64_t forkedCopyBytes() const noexcept {
        return m_forkedCopyBytes;
    }

    void publish() noexcept {
        if (m_candidate) {
            m_owner.swap(m_candidate);
        }
    }

private:
    const InstanceTable& current() const noexcept {
        return m_candidate ? *m_candidate : *m_owner;
    }
    InstanceTable& writable() {
        if (!m_candidate) {
            m_forkedCopyBytes = m_owner->estimatedMemoryBytes();
            m_candidate = m_owner->fork();
        }
        return *m_candidate;
    }
    std::unique_ptr<InstanceTable>& m_owner;
    std::unique_ptr<InstanceTable> m_candidate;
    std::uint64_t m_forkedCopyBytes = 0u;
};
} // namespace

struct WorldSceneSnapshot::Impl {
    core::Uuid version = core::Uuid::generate();
    std::shared_ptr<const FrozenInstances> main, casters, maskCasters, transparent;
    std::vector<gpu::LocalLightGpu> localLights;
    std::uint64_t localLightsRevision = 0u;
    std::shared_ptr<const MaterialSnapshot> materials;
    std::shared_ptr<const MeshPool> meshes;
};
WorldSceneSnapshot::WorldSceneSnapshot(std::shared_ptr<Impl> p) : m_impl(std::move(p)) {}
WorldSceneSnapshot::~WorldSceneSnapshot() = default;
std::span<const gpu::InstanceGpu> WorldSceneSnapshot::instances(bool shadow) const noexcept {
    return (shadow ? m_impl->casters : m_impl->main)->records;
}
std::span<const gpu::InstanceGpu> WorldSceneSnapshot::maskShadowInstances() const noexcept {
    return m_impl->maskCasters->records;
}
std::span<const gpu::InstanceGpu> WorldSceneSnapshot::transparentInstances() const noexcept {
    return m_impl->transparent->records;
}
std::span<const gpu::MaterialGpu> WorldSceneSnapshot::materials() const noexcept {
    return m_impl->materials ? m_impl->materials->rows() : std::span<const gpu::MaterialGpu>{};
}
std::span<const gpu::LocalLightGpu> WorldSceneSnapshot::localLights() const noexcept {
    return m_impl->localLights;
}
std::span<const std::uint64_t> WorldSceneSnapshot::objectIds() const noexcept {
    return m_impl->main->ids;
}
std::span<const std::uint64_t> WorldSceneSnapshot::transparentObjectIds() const noexcept {
    return m_impl->transparent->ids;
}
struct RenderWorld::Impl {
    struct Asset {
        std::shared_ptr<const assets::StaticMesh> original, frozen;
        core::Uuid id = core::Uuid::generate();
        std::uint64_t geometryVersion = 1;
        std::shared_ptr<const MeshAllocation> lease;
    };
    struct Binding {
        StaticDraw draw;
        std::uint32_t materialIndex = 0;
    };
    std::map<std::uint64_t, Binding> bindings;
    rhi::Device& device;
    core::ThreadOwnerGuard thread;
    std::shared_ptr<GpuWorld> gpu;
    std::unique_ptr<InstanceTable> main, casters, maskCasters, transparent;
    std::shared_ptr<MeshPool> meshes;
    std::unique_ptr<MaterialPool> materials;
    std::map<const assets::StaticMesh*, Asset, std::less<>> assets;
    std::map<MatKey, std::uint64_t> materialIds;
    std::map<MatKey, std::optional<MaterialOverride>> materialOverrides;
    std::uint64_t nextMaterialId = 1;
    std::uint64_t localLightsRevision = 0;
    std::shared_ptr<const WorldSceneSnapshot> snapshot;
    std::vector<core::Uuid> acknowledged;
    WorldUploadStats candidate;
    WorldEditCostStats lastEditCost{};
    bool hasScene = false;
    explicit Impl(rhi::Device& d) : device(d) {}
};
RenderWorld::RenderWorld(std::unique_ptr<Impl> p) : m_impl(std::move(p)) {}
RenderWorld::~RenderWorld() {
    cancelFrame();
}
std::expected<std::shared_ptr<RenderWorld>, core::Error> RenderWorld::create(rhi::Device& device) {
    if (device.isClosed()) {
        return detail::GpuRecordSlots::error("RenderWorld requires a live Device");
    }
    const auto count = device.frameClock().maxFramesInFlight();
    auto p = std::make_unique<Impl>(device);
    p->gpu = std::make_shared<GpuWorld>(device);
    for (auto* slot :
         {&p->gpu->main,
          &p->gpu->casters,
          &p->gpu->maskCasters,
          &p->gpu->transparent,
          &p->gpu->materials,
          &p->gpu->localLights,
          &p->gpu->lights.gpu}) {
        const std::uint32_t stride =
            (slot == &p->gpu->main || slot == &p->gpu->casters || slot == &p->gpu->maskCasters ||
             slot == &p->gpu->transparent)
                ? sizeof(gpu::InstanceGpu)
                : (slot == &p->gpu->localLights ? sizeof(gpu::LocalLightGpu) : 128u);
        auto made = detail::GpuRecordSlots::create(device, count, stride);
        if (!made) {
            return std::unexpected(made.error());
        }
        *slot = std::move(*made);
    }
    auto cmd = device.createCommandContext();
    if (!cmd) {
        return std::unexpected(cmd.error());
    }
    p->gpu->command = std::move(*cmd);
    p->gpu->published.resize(count);
    p->gpu->lights.values.resize(count);
    p->gpu->lights.initialized.resize(count, false);
    auto main = InstanceTable::create(count), casters = InstanceTable::create(count),
         maskCasters = InstanceTable::create(count), transparent = InstanceTable::create(count);
    if (!main) {
        return std::unexpected(main.error());
    }
    if (!casters) {
        return std::unexpected(casters.error());
    }
    if (!maskCasters) {
        return std::unexpected(maskCasters.error());
    }
    if (!transparent) {
        return std::unexpected(transparent.error());
    }
    p->main = std::move(*main);
    p->casters = std::move(*casters);
    p->maskCasters = std::move(*maskCasters);
    p->transparent = std::move(*transparent);
    p->acknowledged.resize(count);
    auto snap = std::make_shared<WorldSceneSnapshot::Impl>();
    snap->main = snap->casters = snap->maskCasters = snap->transparent =
        std::make_shared<FrozenInstances>();
    p->snapshot =
        std::shared_ptr<const WorldSceneSnapshot>(new WorldSceneSnapshot(std::move(snap)));
    return std::shared_ptr<RenderWorld>(new RenderWorld(std::move(p)));
}
std::expected<std::shared_ptr<RenderWorld>, core::Error> RenderWorld::create(
    rhi::Device& device,
    const StaticRenderInput& input,
    std::shared_ptr<const RenderWorld> previous) {
#ifdef AR_ENABLE_TEST_HOOKS
    const bool rejectCandidate = gFailScene.exchange(false);
#endif
    if (!previous) {
        auto empty = create(device);
        if (!empty) {
            return std::unexpected(empty.error());
        }
        previous = std::move(*empty);
    }
    const auto& old = *previous->m_impl;
    old.thread.assertOwnerThread();
    if (&old.device != &device || old.gpu->activeOwner.valid()) {
        return detail::GpuRecordSlots::error(
            "World candidate requires the same Device and no active frame");
    }
    auto packed = packStaticSceneDrawData(input);
    if (!packed) {
        return std::unexpected(packed.error());
    }
    auto packedLocalLights = packLocalLights(input.localLights);
    if (!packedLocalLights) {
        return std::unexpected(packedLocalLights.error());
    }
    auto p = std::make_unique<Impl>(device);
    p->gpu = old.gpu;
    p->main = old.main->fork();
    p->casters = old.casters->fork();
    p->maskCasters = old.maskCasters->fork();
    p->transparent = old.transparent->fork();
    p->acknowledged = old.acknowledged;
    p->nextMaterialId = old.nextMaterialId;
    p->localLightsRevision = old.localLightsRevision + 1u;
    std::vector<const assets::StaticMesh*> meshSources(packed->meshes.size());
    for (std::size_t i = 0; i < input.draws.size(); ++i) {
        meshSources[packed->instances[i].meshIndex] = input.draws[i].mesh.get();
    }
    for (const auto& draw : input.draws) {
        if (p->assets.contains(draw.mesh.get())) {
            continue;
        }
        Impl::Asset asset;
        asset.original = draw.mesh;
        if (auto prior = old.assets.find(draw.mesh.get()); prior != old.assets.end()) {
            asset = prior->second;
            if (*draw.mesh != *asset.frozen) {
                const bool geometryUnchanged = sameGeometry(*draw.mesh, *asset.frozen);
                asset.frozen = std::make_shared<const assets::StaticMesh>(*draw.mesh);
                if (!geometryUnchanged) {
                    if (asset.geometryVersion == UINT64_MAX) {
                        return detail::GpuRecordSlots::error("Geometry version exhausted");
                    }
                    ++asset.geometryVersion;
                    asset.lease.reset();
                }
            }
        } else {
            asset.frozen = std::make_shared<const assets::StaticMesh>(*draw.mesh);
        }
        p->assets.emplace(draw.mesh.get(), std::move(asset));
    }
    std::uint64_t neededV = 0, neededI = 0;
    for (std::size_t i = 0; i < meshSources.size(); ++i) {
        auto& a = p->assets.at(meshSources[i]);
        if (a.lease) {
            continue;
        }
        const auto next = i + 1 < packed->meshes.size()
                              ? std::size_t(packed->meshes[i + 1].vertexOffset)
                              : packed->vertices.size();
        neededV += next - std::size_t(packed->meshes[i].vertexOffset);
        neededI += packed->meshes[i].indexCount;
    }
    auto priorCapacity = old.meshes ? old.meshes->capacity() : MeshPoolCapacity{};
    const bool reusePool = old.meshes &&
                           neededV <= priorCapacity.vertices - priorCapacity.usedVertices &&
                           neededI <= priorCapacity.indices - priorCapacity.usedIndices;
    auto pool = reusePool
                    ? old.meshes->fork()
                    : MeshPool::create(
                          device,
                          capacityFor(packed->vertices.size(), priorCapacity.vertices, INT32_MAX),
                          capacityFor(packed->indices.size(), priorCapacity.indices, UINT32_MAX));
    if (!pool) {
        return std::unexpected(pool.error());
    }
    p->meshes = std::shared_ptr<MeshPool>(std::move(*pool));
    const auto geometryBefore = p->meshes->uploadedBytes();
    for (auto& [key, a] : p->assets) {
        static_cast<void>(key);
        if (!reusePool) {
            a.lease.reset();
        }
        if (!a.lease) {
            auto lease = p->meshes->acquire(a.id, a.geometryVersion, a.frozen);
            if (!lease) {
                return std::unexpected(lease.error());
            }
            a.lease = std::move(*lease);
        }
    }
    p->candidate.geometryBytes = p->meshes->uploadedBytes() - geometryBefore;
    std::vector<MatKey> keys(packed->materials.size());
    for (std::size_t i = 0; i < input.draws.size(); ++i) {
        const auto& draw = input.draws[i];
        keys[packed->instances[i].materialIndex] =
            makeMatKey(p->assets.at(draw.mesh.get()).id, draw);
    }
    bool keep = true;
    for (const auto& [key, id] : old.materialIds) {
        static_cast<void>(id);
        if (std::ranges::find(keys, key) == keys.end()) {
            keep = false;
            break;
        }
    }
    auto materials = old.materials ? old.materials->fork(keep)
                                   : MaterialPool::create(device, p->main->frameSlots());
    if (!materials) {
        return std::unexpected(materials.error());
    }
    p->materials = std::move(*materials);
    const auto textureBefore = p->materials->textureUploadBytes();
    std::vector<std::uint32_t> materialIndices(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        auto prior = old.materialIds.find(keys[i]);
        std::uint64_t id = 0;
        if (prior != old.materialIds.end()) {
            id = prior->second;
        } else {
            if (p->nextMaterialId == UINT64_MAX) {
                return detail::GpuRecordSlots::error("Material identity exhausted");
            }
            id = p->nextMaterialId++;
        }
        p->materialIds.emplace(keys[i], id);
        auto material = packed->materials[i];
        if (std::get<1>(keys[i]) == 0) {
            if (id > UINT32_MAX) {
                return detail::GpuRecordSlots::error("GPU material identity exhausted");
            }
            material.materialId = static_cast<std::uint32_t>(id);
        }
        material.source = p->assets.at(material.source.get()).frozen;
        auto row = p->materials->upsert(id, material);
        if (!row) {
            return std::unexpected(row.error());
        }
        materialIndices[i] = *row;
    }
    p->candidate.textureBytes = p->materials->textureUploadBytes() - textureBefore;
    std::set<std::uint64_t> allIds, mainIds, shadowIds, maskShadowIds, transparentIds;
    for (std::size_t i = 0; i < input.draws.size(); ++i) {
        const auto& draw = input.draws[i];
        const auto& source = packed->instances[i];
        if (!draw.objectId || !allIds.insert(draw.objectId).second) {
            return detail::GpuRecordSlots::error("World object IDs must be unique and nonzero");
        }
        const auto& asset = p->assets.at(draw.mesh.get());
        const auto range = asset.lease->range();
        auto value = packWorldInstance(
            source.modelMatrix, source.normalMatrix, range, materialIndices[source.materialIndex]);
        p->materialOverrides[makeMatKey(asset.id, draw)] = draw.materialOverride;
        p->bindings.emplace(draw.objectId, Impl::Binding{draw, value.materialIndex});
        const AlphaMode alphaMode = packed->materials[source.materialIndex].alphaMode;
        if (alphaMode == AlphaMode::Blend) {
            transparentIds.insert(draw.objectId);
            if (auto r = p->transparent->upsert(draw.objectId, value); !r) {
                return std::unexpected(r.error());
            }
            continue;
        }
        mainIds.insert(draw.objectId);
        if (auto r = p->main->upsert(draw.objectId, value); !r) {
            return std::unexpected(r.error());
        }
        if (draw.castShadows) {
            if (alphaMode == AlphaMode::Mask) {
                maskShadowIds.insert(draw.objectId);
                if (auto r = p->maskCasters->upsert(draw.objectId, value); !r) {
                    return std::unexpected(r.error());
                }
            } else {
                shadowIds.insert(draw.objectId);
                if (auto r = p->casters->upsert(draw.objectId, value); !r) {
                    return std::unexpected(r.error());
                }
            }
        }
    }
    for (auto id : old.snapshot->m_impl->main->ids) {
        if (!mainIds.contains(id)) {
            auto result = p->main->erase(*p->main->find(id));
            if (!result) {
                return std::unexpected(result.error());
            }
        }
    }
    for (auto id : old.snapshot->m_impl->casters->ids) {
        if (!shadowIds.contains(id)) {
            auto result = p->casters->erase(*p->casters->find(id));
            if (!result) {
                return std::unexpected(result.error());
            }
        }
    }
    for (auto id : old.snapshot->m_impl->maskCasters->ids) {
        if (!maskShadowIds.contains(id)) {
            auto result = p->maskCasters->erase(*p->maskCasters->find(id));
            if (!result) {
                return std::unexpected(result.error());
            }
        }
    }
    for (auto id : old.snapshot->m_impl->transparent->ids) {
        if (!transparentIds.contains(id)) {
            auto result = p->transparent->erase(*p->transparent->find(id));
            if (!result) {
                return std::unexpected(result.error());
            }
        }
    }
    auto snapshot = std::make_shared<WorldSceneSnapshot::Impl>();
    snapshot->main = p->main->freeze();
    snapshot->casters = p->casters->freeze();
    snapshot->maskCasters = p->maskCasters->freeze();
    snapshot->transparent = p->transparent->freeze();
    snapshot->localLights = std::move(*packedLocalLights);
    snapshot->localLightsRevision = p->localLightsRevision;
    snapshot->materials = p->materials->snapshot();
    snapshot->meshes = p->meshes;
    p->snapshot =
        std::shared_ptr<const WorldSceneSnapshot>(new WorldSceneSnapshot(std::move(snapshot)));
    p->hasScene = true;
#ifdef AR_ENABLE_TEST_HOOKS
    if (rejectCandidate) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "Injected candidate scene upload failure"});
    }
#endif
    return std::shared_ptr<RenderWorld>(new RenderWorld(std::move(p)));
}
bool RenderWorld::supportsDelta(const StaticSceneDelta& delta) const noexcept {
    const auto& p = *m_impl;
    if (!p.hasScene) {
        return false;
    }
    for (const auto& draw : delta.upserts) {
        const auto it = p.bindings.find(draw.objectId);
        if (it == p.bindings.end() || it->second.draw.mesh != draw.mesh) {
            return false;
        }
    }
    return std::ranges::all_of(delta.removed, [&](auto id) { return p.bindings.contains(id); });
}
std::expected<void, core::Error> RenderWorld::applyDelta(const StaticSceneDelta& delta) {
    const auto editStart = std::chrono::steady_clock::now();
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
#ifdef AR_ENABLE_TEST_HOOKS
    const bool rejectCandidate = gFailScene.exchange(false);
#endif
    if (p.gpu->activeOwner.valid() || !supportsDelta(delta)) {
        return detail::GpuRecordSlots::error(
            "World delta requires prepared resource identities and no active frame");
    }
    if (delta.upserts.empty() && delta.removed.empty() && !delta.localLights.has_value()) {
        p.candidate = {};
        p.lastEditCost = WorldEditCostStats{};
        p.lastEditCost.totalBindings = static_cast<std::uint32_t>(p.bindings.size());
        p.lastEditCost.applyCpuMicroseconds =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - editStart)
                .count();
        return {};
    }
    std::optional<std::vector<gpu::LocalLightGpu>> packedLocalLights;
    if (delta.localLights.has_value()) {
        auto packed = packLocalLights(*delta.localLights);
        if (!packed) {
            return std::unexpected(packed.error());
        }
        packedLocalLights = std::move(*packed);
    }
    std::set<std::uint64_t> changed;
    bool materialChanged = false;
    for (const auto& draw : delta.upserts) {
        if (!draw.objectId || !changed.insert(draw.objectId).second) {
            return detail::invalidStaticGeometry("duplicate world delta object ID");
        }
        const auto& previous = p.bindings.at(draw.objectId).draw;
        const auto& asset = p.assets.at(draw.mesh.get());
        const MatKey key = makeMatKey(asset.id, draw);
        const auto authIt = p.materialOverrides.find(key);
        const bool differsFromAuthoritative =
            (authIt == p.materialOverrides.end()) || (authIt->second != draw.materialOverride);
        materialChanged |= previous.materialId != draw.materialId ||
                           previous.materialOverride != draw.materialOverride ||
                           differsFromAuthoritative;
    }
    for (auto id : delta.removed) {
        if (!id || !changed.insert(id).second) {
            return detail::invalidStaticGeometry("conflicting world delta removal");
        }
    }
    std::unique_ptr<MaterialPool> materials;
    if (materialChanged) {
        auto candidate = p.materials->fork();
        if (!candidate) {
            return std::unexpected(candidate.error());
        }
        materials = std::move(*candidate);
    }
    auto materialIds = materialChanged ? p.materialIds : std::map<MatKey, std::uint64_t>{};
    auto materialOverrides =
        materialChanged ? p.materialOverrides : std::map<MatKey, std::optional<MaterialOverride>>{};
    auto nextMaterialId = p.nextMaterialId;
    std::map<MatKey, const StaticDraw*> editsByMaterial;
    InstanceEdits main(p.main);
    InstanceEdits casters(p.casters);
    InstanceEdits maskCasters(p.maskCasters);
    InstanceEdits transparent(p.transparent);
    std::vector<std::pair<std::uint64_t, Impl::Binding>> bindings;
    bindings.reserve(delta.upserts.size());
    const auto resolveRowAlphaMode = [](const MaterialSnapshot& matSnap,
                                        std::uint32_t row) noexcept -> AlphaMode {
        const auto rows = matSnap.rows();
        if (row >= rows.size()) {
            return AlphaMode::Opaque;
        }
        if (rows[row].flagsAndMeta.y == gpu::kAlphaModeBlend) {
            return AlphaMode::Blend;
        }
        if (rows[row].flagsAndMeta.y == gpu::kAlphaModeMask) {
            return AlphaMode::Mask;
        }
        return AlphaMode::Opaque;
    };
    const auto placeInBuckets = [&](std::uint64_t id,
                                    const gpu::InstanceGpu& inst,
                                    AlphaMode mode,
                                    bool castShadows) -> std::expected<void, core::Error> {
        if (mode == AlphaMode::Blend) {
            if (auto edited = transparent.put(id, inst); !edited) {
                return std::unexpected(edited.error());
            }
            if (auto r = main.remove(id); !r) {
                return r;
            }
            if (auto r = casters.remove(id); !r) {
                return r;
            }
            return maskCasters.remove(id);
        }
        if (auto edited = main.put(id, inst); !edited) {
            return std::unexpected(edited.error());
        }
        if (auto r = transparent.remove(id); !r) {
            return r;
        }
        if (castShadows) {
            if (mode == AlphaMode::Mask) {
                if (auto edited = maskCasters.put(id, inst); !edited) {
                    return std::unexpected(edited.error());
                }
                return casters.remove(id);
            }
            if (auto edited = casters.put(id, inst); !edited) {
                return std::unexpected(edited.error());
            }
            return maskCasters.remove(id);
        }
        if (auto r = casters.remove(id); !r) {
            return r;
        }
        return maskCasters.remove(id);
    };
    for (const auto& draw : delta.upserts) {
        const auto& asset = p.assets.at(draw.mesh.get());
        const MatKey key = makeMatKey(asset.id, draw);
        auto [shared, inserted] = editsByMaterial.emplace(key, &draw);
        if (!inserted && shared->second->materialOverride != draw.materialOverride) {
            return detail::invalidStaticGeometry("conflicting shared material delta values");
        }
        auto normal = detail::computeStaticNormalMatrix(draw.modelMatrix);
        if (!normal) {
            return std::unexpected(normal.error());
        }
        auto value = packWorldInstance(
            draw.modelMatrix,
            *normal,
            asset.lease->range(),
            p.bindings.at(draw.objectId).materialIndex);
        AlphaMode alphaMode =
            resolveRowAlphaMode(*p.snapshot->m_impl->materials, value.materialIndex);
        if (materialChanged) {
            auto it = materialIds.find(key);
            std::uint64_t id;
            if (it != materialIds.end()) {
                id = it->second;
            } else {
                if (nextMaterialId == UINT64_MAX) {
                    return detail::GpuRecordSlots::error("Material identity exhausted");
                }
                id = nextMaterialId++;
                materialIds.emplace(key, id);
            }
            if (!draw.materialId && id > UINT32_MAX) {
                return detail::GpuRecordSlots::error("GPU material identity exhausted");
            }
            auto frozenDraw = draw;
            frozenDraw.mesh = asset.frozen;
            auto material =
                detail::buildStaticDrawMaterial(frozenDraw, static_cast<std::uint32_t>(id));
            if (!material) {
                return std::unexpected(material.error());
            }
            auto row = materials->upsert(id, *material);
            if (!row) {
                return std::unexpected(row.error());
            }
            value.materialIndex = *row;
            alphaMode = material->alphaMode;
            materialOverrides[key] = draw.materialOverride;
        }
        if (auto placed = placeInBuckets(draw.objectId, value, alphaMode, draw.castShadows);
            !placed) {
            return placed;
        }
        bindings.emplace_back(draw.objectId, Impl::Binding{draw, value.materialIndex});
    }
    for (auto id : delta.removed) {
        if (auto r = main.remove(id); !r) {
            return r;
        }
        if (auto r = casters.remove(id); !r) {
            return r;
        }
        if (auto r = maskCasters.remove(id); !r) {
            return r;
        }
        if (auto r = transparent.remove(id); !r) {
            return r;
        }
    }
    auto nextMaterials = materials ? materials->snapshot() : p.snapshot->m_impl->materials;
    std::vector<std::pair<std::uint64_t, std::optional<MaterialOverride>>> syncedSiblingOverrides;
    if (materialChanged) {
        // Synchronize cached overrides on ALL siblings sharing an edited material (including hidden
        // siblings) and reclassify untouched visible siblings across Opaque / Mask / Blend.
        for (const auto& [id, binding] : p.bindings) {
            if (changed.contains(id)) {
                continue;
            }
            const auto& sibAsset = p.assets.at(binding.draw.mesh.get());
            const MatKey sibKey = makeMatKey(sibAsset.id, binding.draw);
            const auto editIt = editsByMaterial.find(sibKey);
            if (editIt == editsByMaterial.end()) {
                continue;
            }
            syncedSiblingOverrides.emplace_back(id, editIt->second->materialOverride);
            auto existingInst = main.find(id);
            if (!existingInst) {
                existingInst = transparent.find(id);
            }
            if (!existingInst) {
                continue;
            }
            const AlphaMode nextMode = resolveRowAlphaMode(*nextMaterials, binding.materialIndex);
            if (auto placed = placeInBuckets(id, *existingInst, nextMode, binding.draw.castShadows);
                !placed) {
                return placed;
            }
        }
    }
    auto snapshot = std::make_shared<WorldSceneSnapshot::Impl>();
    const auto& previous = *p.snapshot->m_impl;
    snapshot->main = main.freeze(previous.main);
    snapshot->casters = casters.freeze(previous.casters);
    snapshot->maskCasters = maskCasters.freeze(previous.maskCasters);
    snapshot->transparent = transparent.freeze(previous.transparent);
    const std::uint64_t nextLocalLightsRevision =
        packedLocalLights ? (p.localLightsRevision + 1u) : p.localLightsRevision;
    snapshot->localLights =
        packedLocalLights ? std::move(*packedLocalLights) : p.snapshot->m_impl->localLights;
    snapshot->localLightsRevision = nextLocalLightsRevision;
    snapshot->meshes = p.meshes;
    snapshot->materials = std::move(nextMaterials);
#ifdef AR_ENABLE_TEST_HOOKS
    if (rejectCandidate) {
        return detail::GpuRecordSlots::error("Injected world delta rejection before publication");
    }
#endif
    WorldUploadStats uploaded{};
    if (materials) {
        uploaded.textureBytes = materials->textureUploadBytes() - p.materials->textureUploadBytes();
    }
    const auto frozenBytes = [](const std::shared_ptr<const FrozenInstances>& f) noexcept {
        return f ? (f->records.size() * sizeof(gpu::InstanceGpu) +
                    f->ids.size() * sizeof(std::uint64_t))
                 : 0ull;
    };
    WorldEditCostStats editCost{};
    editCost.totalBindings = static_cast<std::uint32_t>(p.bindings.size());
    editCost.requestedUpserts = static_cast<std::uint32_t>(delta.upserts.size());
    editCost.requestedRemovals = static_cast<std::uint32_t>(delta.removed.size());
    editCost.syncedMaterialSiblings = static_cast<std::uint32_t>(syncedSiblingOverrides.size());
    editCost.forkedMain = main.forked();
    editCost.forkedCasters = casters.forked();
    editCost.forkedMaskCasters = maskCasters.forked();
    editCost.forkedTransparent = transparent.forked();
    editCost.forkedMaterials = (materials != nullptr);
    editCost.forkedStreamCount = static_cast<std::uint32_t>(editCost.forkedMain) +
                                 static_cast<std::uint32_t>(editCost.forkedCasters) +
                                 static_cast<std::uint32_t>(editCost.forkedMaskCasters) +
                                 static_cast<std::uint32_t>(editCost.forkedTransparent);
    editCost.candidateTableCopyBytes = main.forkedCopyBytes() + casters.forkedCopyBytes() +
                                       maskCasters.forkedCopyBytes() +
                                       transparent.forkedCopyBytes();
    if (editCost.forkedMain) {
        editCost.frozenSnapshotAllocatedBytes += frozenBytes(snapshot->main);
    }
    if (editCost.forkedCasters) {
        editCost.frozenSnapshotAllocatedBytes += frozenBytes(snapshot->casters);
    }
    if (editCost.forkedMaskCasters) {
        editCost.frozenSnapshotAllocatedBytes += frozenBytes(snapshot->maskCasters);
    }
    if (editCost.forkedTransparent) {
        editCost.frozenSnapshotAllocatedBytes += frozenBytes(snapshot->transparent);
    }
    auto frozen =
        std::shared_ptr<const WorldSceneSnapshot>(new WorldSceneSnapshot(std::move(snapshot)));
    main.publish();
    casters.publish();
    maskCasters.publish();
    transparent.publish();
    p.localLightsRevision = nextLocalLightsRevision;
    if (materials) {
        p.materials = std::move(materials);
        p.materialIds.swap(materialIds);
        p.materialOverrides.swap(materialOverrides);
        p.nextMaterialId = nextMaterialId;
    }
    for (auto& [id, binding] : bindings) {
        p.bindings.at(id) = std::move(binding);
    }
    for (auto& [id, syncedOverride] : syncedSiblingOverrides) {
        p.bindings.at(id).draw.materialOverride = std::move(syncedOverride);
    }
    p.snapshot = std::move(frozen);
    p.candidate = uploaded;
    editCost.applyCpuMicroseconds =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - editStart)
            .count();
    p.lastEditCost = editCost;
    return {};
}
bool RenderWorld::hasScene() const noexcept {
    return m_impl->hasScene;
}
std::shared_ptr<const WorldSceneSnapshot> RenderWorld::snapshot() const noexcept {
    return m_impl->snapshot;
}
std::span<const gpu::InstanceGpu> RenderWorld::instances(bool s) const noexcept {
    return m_impl->snapshot->instances(s);
}
std::span<const gpu::InstanceGpu> RenderWorld::maskShadowInstances() const noexcept {
    return m_impl->snapshot->maskShadowInstances();
}
std::span<const gpu::InstanceGpu> RenderWorld::transparentInstances() const noexcept {
    return m_impl->snapshot->transparentInstances();
}
std::span<const gpu::MaterialGpu> RenderWorld::materials() const noexcept {
    return m_impl->snapshot->materials();
}
std::span<const gpu::LocalLightGpu> RenderWorld::localLights() const noexcept {
    return m_impl->snapshot->localLights();
}
std::span<const std::uint64_t> RenderWorld::objectIds() const noexcept {
    return m_impl->snapshot->objectIds();
}
std::span<const std::uint64_t> RenderWorld::transparentObjectIds() const noexcept {
    return m_impl->snapshot->transparentObjectIds();
}
std::optional<RenderInstanceHandle> RenderWorld::findInstance(std::uint64_t id) const {
    return m_impl->main->find(id);
}
std::optional<RenderInstanceHandle> RenderWorld::findTransparentInstance(std::uint64_t id) const {
    return m_impl->transparent->find(id);
}
std::optional<WorldInstanceRef> RenderWorld::findAnyInstance(std::uint64_t id) const {
    if (auto h = m_impl->main->find(id)) {
        return WorldInstanceRef{RenderInstanceBucket::Main, *h};
    }
    if (auto h = m_impl->transparent->find(id)) {
        return WorldInstanceRef{RenderInstanceBucket::Transparent, *h};
    }
    return std::nullopt;
}
WorldUploadStats RenderWorld::candidateUploads() const noexcept {
    return m_impl->candidate;
}
WorldEditCostStats RenderWorld::lastEditCost() const noexcept {
    return m_impl->lastEditCost;
}
std::shared_ptr<const EnvironmentResources> RenderWorld::environment() const noexcept {
    return m_impl->gpu->environments.active;
}
std::expected<void, core::Error> RenderWorld::replaceEnvironment(const EnvironmentUpload& upload) {
    m_impl->thread.assertOwnerThread();
    if (m_impl->gpu->activeOwner.valid()) {
        return detail::GpuRecordSlots::error(
            "Cannot replace environment during a prepared world frame");
    }
    return m_impl->gpu->environments.replace(m_impl->device, upload);
}
std::expected<WorldFrame, core::Error> RenderWorld::publishedFrame(std::uint32_t slot) const {
    m_impl->thread.assertOwnerThread();
    if (slot >= m_impl->gpu->published.size() || !m_impl->gpu->published[slot].scene) {
        return detail::GpuRecordSlots::error("World frame slot has not been published");
    }
    return m_impl->gpu->published[slot];
}
void RenderWorld::cancelFrame() noexcept {
    if (m_impl->gpu->activeOwner == m_impl->snapshot->m_impl->version) {
        m_impl->gpu->activeOwner = {};
    }
}
std::expected<void, core::Error> RenderWorld::waitForSlot(std::uint32_t slot) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    auto& g = *p.gpu;
    if (slot >= g.published.size()) {
        return detail::GpuRecordSlots::error("World slot outside frame window");
    }
    rhi::SyncPointSet uses;
    for (auto* channel :
         {g.main.get(),
          g.casters.get(),
          g.maskCasters.get(),
          g.transparent.get(),
          g.materials.get(),
          g.localLights.get(),
          g.lights.gpu.get()}) {
        uses.merge(channel->lastUse(slot));
    }
    if (uses.isSatisfiedBy(p.device.queues().completedValues())) {
        return {};
    }
    return p.device.queues().waitAll(uses);
}
void RenderWorld::onSubmitted(rhi::SyncPoint point) noexcept {
    auto& g = *m_impl->gpu;
    if (g.activeOwner != m_impl->snapshot->m_impl->version) {
        return;
    }
    for (auto* slots :
         {g.main.get(),
          g.casters.get(),
          g.maskCasters.get(),
          g.transparent.get(),
          g.materials.get(),
          g.localLights.get(),
          g.lights.gpu.get()}) {
        static_cast<void>(slots->recordUse(g.activeSlot, point));
    }
    g.activeOwner = {};
}
SceneGeometryViews WorldFrame::import(
    RenderGraph& graph,
    rhi::Device& device,
    std::span<const SceneDrawCommand> draws,
    std::span<const SceneDrawCommand> shadowDraws,
    std::uint32_t capacity,
    std::span<const SceneDrawCommand> maskShadowDraws) const {
    const auto& s = *scene->m_impl;
    const RgBufferSyncState readable{rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
    SceneGeometryViews result{};
    auto& geometry = result.main;
    geometry.vertices =
        graph.importBuffer("WorldVertices", device.buffers(), s.meshes->vertices(), readable);
    geometry.indices =
        graph.importBuffer("WorldIndices", device.buffers(), s.meshes->indices(), readable);
    geometry.instances =
        graph.importBuffer("WorldInstances", device.buffers(), mainInstances, readable);
    geometry.materials =
        graph.importBuffer("WorldMaterials", device.buffers(), materials, readable);
    geometry.materialTextures =
        graph.importBindlessGroup("WorldMaterialImages", device.images(), s.materials->images());
    const auto size = s.meshes->capacity();
    geometry.vertexCount = size.usedVertices;
    geometry.indexCount = size.usedIndices;
    geometry.instanceCount = static_cast<std::uint32_t>(s.main->records.size());
    geometry.materialCount = static_cast<std::uint32_t>(s.materials->rows().size());
    geometry.directDraws = draws;
    geometry.capacity = capacity;
    result.casters = geometry;
    result.casters.instances =
        graph.importBuffer("WorldCasters", device.buffers(), shadowInstances, readable);
    result.casters.instanceCount = static_cast<std::uint32_t>(s.casters->records.size());
    result.casters.directDraws = shadowDraws;
    result.maskCasters = geometry;
    result.maskCasters.instances =
        graph.importBuffer("WorldMaskCasters", device.buffers(), maskShadowInstances, readable);
    result.maskCasters.instanceCount = static_cast<std::uint32_t>(s.maskCasters->records.size());
    result.maskCasters.directDraws = maskShadowDraws;
    result.transparent = geometry;
    result.transparent.instances =
        (transparentCount > 0u && transparentInstances.valid())
            ? graph.importBuffer(
                  "WorldTransparent", device.buffers(), transparentInstances, readable)
            : RgBuffer{};
    result.transparent.instanceCount = transparentCount;
    result.transparent.capacity = transparentCount;
    result.transparent.directDraws = {};
    return result;
}
std::expected<WorldFrame, core::Error> RenderWorld::prepareFrame(
    std::uint32_t slot,
    const PackedLightGpu& light,
    std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed) {
    auto& p = *m_impl;
    auto& g = *p.gpu;
    p.thread.assertOwnerThread();
    if (!p.hasScene || g.activeOwner.valid()) {
        return detail::GpuRecordSlots::error(
            "World requires a scene and no other active prepared frame");
    }
    for (auto* slots :
         {g.main.get(),
          g.casters.get(),
          g.maskCasters.get(),
          g.transparent.get(),
          g.materials.get(),
          g.localLights.get(),
          g.lights.gpu.get()}) {
        if (auto w = slots->writable(slot, completed); !w) {
            return std::unexpected(w.error());
        }
    }
    const auto& s = *p.snapshot->m_impl;
    auto& published = g.published[slot];
    const bool same = published.scene == p.snapshot;
    const bool branchMismatch =
        published.scene && p.acknowledged[slot] != published.scene->m_impl->version;
    std::optional<InstanceUploadPlan> main, casters, maskCasters, transparent;
    if (!same) {
        auto a = p.main->prepare(slot, branchMismatch || g.main->needsFull(slot, p.main->size()));
        if (!a) {
            return std::unexpected(a.error());
        }
        main.emplace(std::move(*a));
        auto b = p.casters->prepare(
            slot, branchMismatch || g.casters->needsFull(slot, p.casters->size()));
        if (!b) {
            return std::unexpected(b.error());
        }
        casters.emplace(std::move(*b));
        auto c = p.maskCasters->prepare(
            slot, branchMismatch || g.maskCasters->needsFull(slot, p.maskCasters->size()));
        if (!c) {
            return std::unexpected(c.error());
        }
        maskCasters.emplace(std::move(*c));
        auto t = p.transparent->prepare(
            slot, branchMismatch || g.transparent->needsFull(slot, p.transparent->size()));
        if (!t) {
            return std::unexpected(t.error());
        }
        transparent.emplace(std::move(*t));
    }
    if (main) {
        if (auto v = p.main->validate(*main); !v) {
            return std::unexpected(v.error());
        }
        if (auto v = p.casters->validate(*casters); !v) {
            return std::unexpected(v.error());
        }
        if (auto v = p.maskCasters->validate(*maskCasters); !v) {
            return std::unexpected(v.error());
        }
        if (auto v = p.transparent->validate(*transparent); !v) {
            return std::unexpected(v.error());
        }
    }
    const auto materialView = *g.materials->view(slot);
    const auto& mat = *s.materials;
    const bool fullMaterials =
        branchMismatch ||
        g.materials->needsFull(slot, static_cast<std::uint32_t>(mat.rows().size())) ||
        !published.scene || published.scene->m_impl->materials->lineage() != mat.lineage();
    const bool materialChanged = fullMaterials || materialView.revision != mat.revision();
    const auto localLightsView = *g.localLights->view(slot);
    const auto localLightCount = static_cast<std::uint32_t>(s.localLights.size());
    const bool fullLocalLights = branchMismatch ||
                                 g.localLights->needsFull(slot, localLightCount) ||
                                 localLightsView.count != localLightCount;
    const bool localLightsChanged =
        fullLocalLights || localLightsView.revision != s.localLightsRevision;
    const bool lightChanged =
        !g.lights.initialized[slot] || light.bytes != g.lights.values[slot].bytes;
    const bool hasCopies = (main && main->changed()) || (casters && casters->changed()) ||
                           (maskCasters && maskCasters->changed()) ||
                           (transparent && transparent->changed()) || materialChanged ||
                           localLightsChanged || lightChanged;
    WorldFrame frame{};
    frame.slot = slot;
    frame.scene = p.snapshot;
    frame.environment = g.environments.active;
    if (hasCopies) {
        if (auto begin = g.command->begin(); !begin) {
            return std::unexpected(begin.error());
        }
        struct Guard {
            rhi::CommandContext& cmd;
            ~Guard() {
                cmd.discard();
            }
        } guard{*g.command};
        std::vector<detail::GpuRecordSlots::Prepared> plans;
        plans.reserve(7);
        const auto stage = [&](detail::GpuRecordSlots& gpu,
                               InstanceUploadPlan& plan,
                               std::uint64_t& byteCount) -> std::expected<void, core::Error> {
            if (!plan.changed()) {
                return {};
            }
            std::vector<rhi::BufferCopyRegion> copies;
            copies.reserve(plan.ranges().size());
            for (const auto& r : plan.ranges()) {
                copies.push_back(
                    {std::uint64_t(r.packedOffset) * 160,
                     std::uint64_t(r.firstInstance) * 160,
                     std::uint64_t(r.count) * 160});
            }
            auto value = gpu.stage(
                *g.command,
                slot,
                plan.instanceCount(),
                plan.revision(),
                std::as_bytes(plan.records()),
                copies,
                branchMismatch || gpu.needsFull(slot, plan.instanceCount()),
                completed);
            if (!value) {
                return std::unexpected(value.error());
            }
            byteCount = value->bytes;
            plans.push_back(std::move(*value));
            return {};
        };
        if (main) {
            if (auto r = stage(*g.main, *main, frame.uploaded.mainInstanceBytes); !r) {
                return std::unexpected(r.error());
            }
            if (auto r = stage(*g.casters, *casters, frame.uploaded.shadowInstanceBytes); !r) {
                return std::unexpected(r.error());
            }
            std::uint64_t maskShadowBytes = 0u;
            if (auto r = stage(*g.maskCasters, *maskCasters, maskShadowBytes); !r) {
                return std::unexpected(r.error());
            }
            frame.uploaded.shadowInstanceBytes += maskShadowBytes;
            if (auto r =
                    stage(*g.transparent, *transparent, frame.uploaded.transparentInstanceBytes);
                !r) {
                return std::unexpected(r.error());
            }
        }
        if (materialChanged) {
            std::vector<gpu::MaterialGpu> records;
            std::vector<rhi::BufferCopyRegion> copies;
            for (std::size_t i = 0; i < mat.rows().size(); ++i) {
                if (fullMaterials || mat.rowRevisions()[i] > materialView.revision) {
                    const rhi::BufferCopyRegion copy{records.size() * 128, i * 128, 128};
                    if (!copies.empty() &&
                        copies.back().dstOffset + copies.back().size == copy.dstOffset) {
                        copies.back().size += 128;
                    } else {
                        copies.push_back(copy);
                    }
                    records.push_back(mat.rows()[i]);
                }
            }
            auto value = g.materials->stage(
                *g.command,
                slot,
                static_cast<std::uint32_t>(mat.rows().size()),
                mat.revision(),
                std::as_bytes(std::span(records)),
                copies,
                fullMaterials,
                completed);
            if (!value) {
                return std::unexpected(value.error());
            }
            frame.uploaded.materialBytes = value->bytes;
            plans.push_back(std::move(*value));
        }
        if (localLightsChanged) {
            const std::uint64_t copyBytes =
                static_cast<std::uint64_t>(localLightCount) * sizeof(gpu::LocalLightGpu);
            std::vector<rhi::BufferCopyRegion> copies;
            if (copyBytes > 0u) {
                copies.push_back(rhi::BufferCopyRegion{0u, 0u, copyBytes});
            }
            auto value = g.localLights->stage(
                *g.command,
                slot,
                localLightCount,
                s.localLightsRevision,
                std::as_bytes(std::span(s.localLights)),
                copies,
                fullLocalLights,
                completed);
            if (!value) {
                return std::unexpected(value.error());
            }
            frame.uploaded.lightBytes += value->bytes;
            plans.push_back(std::move(*value));
        }
#ifdef AR_ENABLE_TEST_HOOKS
        if (gFailWorld.exchange(false)) {
            g.command->discard();
            return detail::GpuRecordSlots::error(
                "Injected world rejection after material recording");
        }
#endif
        if (lightChanged) {
            const rhi::BufferCopyRegion copy{0, 0, 128};
            auto value = g.lights.gpu->stage(
                *g.command,
                slot,
                1,
                g.submissionRevision + 1,
                light.bytes,
                {&copy, 1},
                g.lights.gpu->needsFull(slot, 1),
                completed);
            if (!value) {
                return std::unexpected(value.error());
            }
            frame.uploaded.lightBytes += 128;
            plans.push_back(std::move(*value));
        }
        auto point = g.command->submit();
        if (!point) {
            return std::unexpected(point.error());
        }
        frame.ready = *point;
        for (auto& plan : plans) {
            plan.owner->commit(std::move(plan), *point);
        }
        if (main && main->changed()) {
            auto ack = p.main->commit(*main);
            AR_ASSERT(ack.has_value(), "Validated private world plan must commit");
            static_cast<void>(ack);
        }
        if (casters && casters->changed()) {
            auto ack = p.casters->commit(*casters);
            AR_ASSERT(ack.has_value(), "Validated private world plan must commit");
            static_cast<void>(ack);
        }
        if (maskCasters && maskCasters->changed()) {
            auto ack = p.maskCasters->commit(*maskCasters);
            AR_ASSERT(ack.has_value(), "Validated private world plan must commit");
            static_cast<void>(ack);
        }
        if (transparent && transparent->changed()) {
            auto ack = p.transparent->commit(*transparent);
            AR_ASSERT(ack.has_value(), "Validated private world plan must commit");
            static_cast<void>(ack);
        }
        if (lightChanged) {
            g.lights.values[slot] = light;
            g.lights.initialized[slot] = true;
        }
        ++g.submissionRevision;
    }
    frame.mainInstances = g.main->view(slot)->buffer;
    frame.shadowInstances = g.casters->view(slot)->buffer;
    frame.maskShadowInstances = g.maskCasters->view(slot)->buffer;
    frame.transparentCount = static_cast<std::uint32_t>(s.transparent->records.size());
    frame.transparentInstances =
        frame.transparentCount > 0u ? g.transparent->view(slot)->buffer : rhi::BufferHandle{};
    frame.materials = g.materials->view(slot)->buffer;
    frame.light = g.lights.gpu->view(slot)->buffer;
    frame.localLights =
        localLightCount > 0u ? g.localLights->view(slot)->buffer : rhi::BufferHandle{};
    frame.localLightCount = localLightCount;
    p.acknowledged[slot] = s.version;
    published = frame;
    g.activeOwner = s.version;
    g.activeSlot = slot;
    return frame;
}
} // namespace ar::render
