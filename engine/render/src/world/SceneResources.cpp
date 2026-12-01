#include "render/SceneResources.h"

#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <utility>

#include "MaterialGpu.h"
#include "RenderTestHooks.h"
#include "assets/StaticAssetCache.h"
#include "render/StaticSceneDrawData.h"
#include "world/GpuResources.h"

namespace ar::render {

namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<bool> gFailNextSceneUpload{false};
#endif

struct TextureFingerprint {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint64_t byteSize = 0u;
    std::uint64_t contentHash64 = 0u;

    bool operator==(const TextureFingerprint&) const = default;
};

[[nodiscard]] std::uint64_t hashBytesFnv1a64(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const std::uint8_t value : bytes) {
        hash ^= static_cast<std::uint64_t>(value);
        hash *= 1099511628211ull;
    }
    return hash;
}

[[nodiscard]] TextureFingerprint makeTextureFingerprint(
    std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes) noexcept {
    return TextureFingerprint{
        width, height, static_cast<std::uint64_t>(bytes.size()), hashBytesFnv1a64(bytes)};
}

} // namespace

#ifdef AR_ENABLE_TEST_HOOKS
namespace detail {
void failNextSceneUploadForTesting() noexcept {
    gFailNextSceneUpload.store(true, std::memory_order_relaxed);
}
} // namespace detail
#endif

struct SceneResources::Impl {
    struct Geometry {
        std::shared_ptr<detail::GpuBuffer> vertices, indices;
    };
    struct Key {
        const assets::StaticMesh* source;
        std::uint32_t role;
        bool operator<(const Key& other) const noexcept {
            if (source != other.source) {
                return std::less<const assets::StaticMesh*>{}(source, other.source);
            }
            return role < other.role;
        }
    };
    struct CachedTexture {
        TextureFingerprint fingerprint{};
        std::shared_ptr<detail::GpuImage> image;
    };

    rhi::Device& device;
    StaticSceneDrawData cpu;
    std::shared_ptr<Geometry> geometry;
    std::shared_ptr<detail::GpuBuffer> main, shadow, materials;
    std::map<Key, CachedTexture> textures;
    std::vector<rhi::ImageHandle> imageHandles;
    std::vector<gpu::InstanceGpu> mainInstances, shadowInstances;
    std::vector<std::uint64_t> ids;

    explicit Impl(rhi::Device& owner) : device(owner) {}
};

SceneResources::SceneResources(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}
SceneResources::~SceneResources() = default;

std::expected<std::shared_ptr<SceneResources>, core::Error> SceneResources::create(
    rhi::Device& device,
    const StaticRenderInput& input,
    std::shared_ptr<const SceneResources> previous) {
    auto packed = packStaticSceneDrawData(input);
    if (!packed) {
        return std::unexpected(packed.error());
    }
    auto state = std::make_unique<Impl>(device);
    state->cpu = std::move(*packed);

    detail::UploadBatch batch(device);

    const auto equalBytes = [](const auto& a, const auto& b) {
        return a.size() == b.size() &&
               (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0);
    };
    if (previous && &previous->m_impl->device == &device &&
        equalBytes(state->cpu.vertices, previous->m_impl->cpu.vertices) &&
        equalBytes(state->cpu.indices, previous->m_impl->cpu.indices)) {
        state->geometry = previous->m_impl->geometry;
    } else {
        state->geometry = std::make_shared<Impl::Geometry>();
        auto vertices = batch.stageBuffer(
            std::as_bytes(std::span{state->cpu.vertices}),
            rhi::BufferUsage::VertexBuffer,
            sizeof(PackedStaticVertex));
        if (!vertices) {
            return std::unexpected(vertices.error());
        }
        state->geometry->vertices = *vertices;
        auto indices = batch.stageBuffer(
            std::as_bytes(std::span{state->cpu.indices}), rhi::BufferUsage::IndexBuffer, 4u);
        if (!indices) {
            return std::unexpected(indices.error());
        }
        state->geometry->indices = *indices;
    }

    std::vector<gpu::MaterialGpu> gpuMaterials;
    gpuMaterials.reserve(state->cpu.materials.size());
    for (const auto& material : state->cpu.materials) {
        std::array<std::uint32_t, 5> slots{};
        const auto* source = material.source.get();
        const auto& asset = *source;
        for (std::uint32_t role = 0u; role < 5u; ++role) {
            const assets::TexturePixels* pixels = nullptr;
            std::span<const std::uint8_t> bytes;
            std::uint32_t width = 0u, height = 0u;
            if (role == 0u) {
                bytes = asset.rgba;
                width = asset.width;
                height = asset.height;
            } else {
                const auto& option = role == 1u   ? asset.material.metallicRoughness
                                     : role == 2u ? asset.material.normalTexture
                                     : role == 3u ? asset.material.emissiveTexture
                                                  : asset.material.occlusionTexture;
                if (option) {
                    pixels = &*option;
                }
                if (pixels) {
                    bytes = pixels->rgba;
                    width = pixels->width;
                    height = pixels->height;
                }
            }
            if (bytes.empty()) {
                continue;
            }
            const TextureFingerprint fingerprint = makeTextureFingerprint(width, height, bytes);
            const Impl::Key key{source, role};
            auto found = state->textures.find(key);
            if (found == state->textures.end()) {
                std::shared_ptr<detail::GpuImage> texture;
                if (previous && &previous->m_impl->device == &device) {
                    auto prior = previous->m_impl->textures.find(key);
                    if (prior != previous->m_impl->textures.end() &&
                        prior->second.fingerprint == fingerprint) {
                        texture = prior->second.image;
                    }
                }
                if (!texture) {
                    rhi::ImageDesc desc{};
                    desc.width = width;
                    desc.height = height;
                    desc.format =
                        role == 0u || role == 3u ? rhi::Format::Rgba8Srgb : rhi::Format::Rgba8Unorm;
                    desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
                    auto uploaded = batch.stageImage(desc, std::as_bytes(bytes), 4u, true);
                    if (!uploaded) {
                        return std::unexpected(uploaded.error());
                    }
                    texture = *uploaded;
                }
                state->imageHandles.push_back(texture->handle);
                found = state->textures
                            .emplace(key, Impl::CachedTexture{fingerprint, std::move(texture)})
                            .first;
            }
            slots[role] = found->second.image->binding.shaderIndex;
        }
        const auto packedMaterial =
            packMaterialGpu(material, slots[0], slots[1], slots[2], slots[3], slots[4]);
        gpu::MaterialGpu value{};
        static_assert(sizeof(value) == sizeof(packedMaterial));
        static_assert(offsetof(MaterialGpu, flags) == offsetof(gpu::MaterialGpu, flagsAndMeta));
        std::memcpy(&value, &packedMaterial, sizeof(value));
        gpuMaterials.push_back(value);
    }

    state->mainInstances.reserve(state->cpu.instances.size());
    state->ids.reserve(state->cpu.instances.size());
    for (const auto& instance : state->cpu.instances) {
        const auto& mesh = state->cpu.meshes[instance.meshIndex];
        gpu::InstanceGpu value{};
        std::memcpy(&value.modelMatrix, instance.modelMatrix.data(), 64u);
        std::memcpy(&value.normalColumn0, instance.normalMatrix.data(), 48u);
        value.boundsMin = {mesh.minimum[0], mesh.minimum[1], mesh.minimum[2], 0.F};
        value.boundsMax = {mesh.maximum[0], mesh.maximum[1], mesh.maximum[2], 0.F};
        value.firstIndex = mesh.firstIndex;
        value.indexCount = mesh.indexCount;
        value.vertexOffset = mesh.vertexOffset;
        value.materialIndex = instance.materialIndex;
        state->mainInstances.push_back(value);
        state->ids.push_back(instance.objectId);
        if (instance.castShadows) {
            state->shadowInstances.push_back(value);
        }
    }

    auto main = batch.stageBuffer(
        std::as_bytes(std::span{state->mainInstances}),
        rhi::BufferUsage::StorageBuffer,
        sizeof(gpu::InstanceGpu));
    if (!main) {
        return std::unexpected(main.error());
    }
    state->main = *main;

    auto shadow = batch.stageBuffer(
        std::as_bytes(std::span{state->shadowInstances}),
        rhi::BufferUsage::StorageBuffer,
        sizeof(gpu::InstanceGpu));
    if (!shadow) {
        return std::unexpected(shadow.error());
    }
    state->shadow = *shadow;

    auto materials = batch.stageBuffer(
        std::as_bytes(std::span{gpuMaterials}),
        rhi::BufferUsage::StorageBuffer,
        sizeof(gpu::MaterialGpu));
    if (!materials) {
        return std::unexpected(materials.error());
    }
    state->materials = *materials;

#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailNextSceneUpload.exchange(false, std::memory_order_relaxed)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "Injected candidate scene upload failure"});
    }
#endif

    if (auto committed = batch.commitAndWait(); !committed) {
        return std::unexpected(committed.error());
    }
    return std::shared_ptr<SceneResources>(new SceneResources(std::move(state)));
}

std::span<const gpu::InstanceGpu> SceneResources::instances(bool casters) const noexcept {
    return casters ? std::span<const gpu::InstanceGpu>{m_impl->shadowInstances}
                   : std::span<const gpu::InstanceGpu>{m_impl->mainInstances};
}

std::span<const std::uint64_t> SceneResources::objectIds() const noexcept {
    return m_impl->ids;
}

SceneGeometryViews SceneResources::import(
    RenderGraph& graph,
    std::span<const SceneDrawCommand> mainDraws,
    std::span<const SceneDrawCommand> shadowDraws,
    std::uint32_t capacity) const {
    const RgBufferSyncState ready{rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
    SceneGeometryViews result{};
    auto& geometry = result.main;
    geometry.vertices = graph.importBuffer(
        "SceneVertices", m_impl->device.buffers(), m_impl->geometry->vertices->handle, ready);
    geometry.indices = graph.importBuffer(
        "SceneIndices", m_impl->device.buffers(), m_impl->geometry->indices->handle, ready);
    geometry.instances =
        graph.importBuffer("SceneInstances", m_impl->device.buffers(), m_impl->main->handle, ready);
    geometry.materials = graph.importBuffer(
        "SceneMaterials", m_impl->device.buffers(), m_impl->materials->handle, ready);
    geometry.materialTextures = graph.importBindlessGroup(
        "SceneMaterialImages", m_impl->device.images(), m_impl->imageHandles);
    geometry.vertexCount = static_cast<std::uint32_t>(m_impl->cpu.vertices.size());
    geometry.indexCount = static_cast<std::uint32_t>(m_impl->cpu.indices.size());
    geometry.instanceCount = static_cast<std::uint32_t>(m_impl->mainInstances.size());
    geometry.materialCount = static_cast<std::uint32_t>(m_impl->cpu.materials.size());
    geometry.directDraws = mainDraws;
    geometry.capacity = capacity;
    result.casters = geometry;
    result.casters.instances = graph.importBuffer(
        "ShadowCasters", m_impl->device.buffers(), m_impl->shadow->handle, ready);
    result.casters.instanceCount = static_cast<std::uint32_t>(m_impl->shadowInstances.size());
    result.casters.directDraws = shadowDraws;
    return result;
}

} // namespace ar::render
