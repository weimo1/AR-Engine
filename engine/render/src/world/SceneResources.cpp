#include "render/SceneResources.h"
#include <array>
#include <cstring>
#include <map>
#include <utility>
#include "MaterialGpu.h"
#include "assets/StaticAssetCache.h"
#include "render/StaticSceneDrawData.h"
#include "world/GpuResources.h"
namespace ar::render {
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
    rhi::Device& device;
    StaticSceneDrawData cpu;
    std::shared_ptr<Geometry> geometry;
    std::shared_ptr<detail::GpuBuffer> main, shadow, materials;
    std::map<Key, std::shared_ptr<detail::GpuImage>> textures;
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
    std::shared_ptr<const SceneResources> previous,
    bool verifyRollback) {
#ifndef AR_ENABLE_TEST_HOOKS
    if (verifyRollback) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Scene rollback verification requires test hooks"});
    }
#endif
    auto packed = packStaticSceneDrawData(input);
    if (!packed) {
        return std::unexpected(packed.error());
    }
    auto state = std::make_unique<Impl>(device);
    state->cpu = std::move(*packed);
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
        auto vertices = detail::uploadBuffer(
            device,
            std::as_bytes(std::span{state->cpu.vertices}),
            rhi::BufferUsage::VertexBuffer,
            sizeof(PackedStaticVertex));
        if (!vertices) {
            return std::unexpected(vertices.error());
        }
        state->geometry->vertices = *vertices;
        auto indices = detail::uploadBuffer(
            device, std::as_bytes(std::span{state->cpu.indices}), rhi::BufferUsage::IndexBuffer, 4);
        if (!indices) {
            return std::unexpected(indices.error());
        }
        state->geometry->indices = *indices;
    }
    std::vector<gpu::MaterialGpu> gpuMaterials;
    for (const auto& material : state->cpu.materials) {
        std::array<std::uint32_t, 5> slots{};
        const auto* source = material.source.get();
        const auto& asset = *source;
        for (std::uint32_t role = 0; role < 5; ++role) {
            const assets::TexturePixels* pixels = nullptr;
            std::span<const std::uint8_t> bytes;
            std::uint32_t width = 0, height = 0;
            if (role == 0) {
                bytes = asset.rgba;
                width = asset.width;
                height = asset.height;
            } else {
                const auto& option = role == 1   ? asset.material.metallicRoughness
                                     : role == 2 ? asset.material.normalTexture
                                     : role == 3 ? asset.material.emissiveTexture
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
            Impl::Key key{source, role};
            auto found = state->textures.find(key);
            if (found == state->textures.end()) {
                std::shared_ptr<detail::GpuImage> texture;
                if (previous && &previous->m_impl->device == &device) {
                    auto prior = previous->m_impl->textures.find(key);
                    if (prior != previous->m_impl->textures.end()) {
                        texture = prior->second;
                    }
                }
                if (!texture) {
                    rhi::ImageDesc desc{};
                    desc.width = width;
                    desc.height = height;
                    desc.format =
                        role == 0 || role == 3 ? rhi::Format::Rgba8Srgb : rhi::Format::Rgba8Unorm;
                    desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
                    auto uploaded =
                        detail::uploadImage(device, desc, std::as_bytes(bytes), 4, true);
                    if (!uploaded) {
                        return std::unexpected(uploaded.error());
                    }
                    texture = *uploaded;
                }
                state->imageHandles.push_back(texture->handle);
                found = state->textures.emplace(key, std::move(texture)).first;
            }
            slots[role] = found->second->binding.shaderIndex;
        }
        const auto packedMaterial =
            packMaterialGpu(material, slots[0], slots[1], slots[2], slots[3], slots[4]);
        gpu::MaterialGpu value{};
        static_assert(sizeof(value) == sizeof(packedMaterial));
        static_assert(offsetof(MaterialGpu, flags) == offsetof(gpu::MaterialGpu, flagsAndMeta));
        std::memcpy(&value, &packedMaterial, sizeof(value));
        gpuMaterials.push_back(value);
    }
    for (const auto& instance : state->cpu.instances) {
        const auto& mesh = state->cpu.meshes[instance.meshIndex];
        gpu::InstanceGpu value{};
        std::memcpy(&value.modelMatrix, instance.modelMatrix.data(), 64);
        std::memcpy(&value.normalColumn0, instance.normalMatrix.data(), 48);
        value.boundsMin = {mesh.minimum[0], mesh.minimum[1], mesh.minimum[2], 0};
        value.boundsMax = {mesh.maximum[0], mesh.maximum[1], mesh.maximum[2], 0};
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
    auto main = detail::uploadBuffer(
        device,
        std::as_bytes(std::span{state->mainInstances}),
        rhi::BufferUsage::StorageBuffer,
        sizeof(gpu::InstanceGpu));
    if (!main) {
        return std::unexpected(main.error());
    }
    state->main = *main;
    auto shadow = detail::uploadBuffer(
        device,
        std::as_bytes(std::span{state->shadowInstances}),
        rhi::BufferUsage::StorageBuffer,
        sizeof(gpu::InstanceGpu));
    if (!shadow) {
        return std::unexpected(shadow.error());
    }
    state->shadow = *shadow;
    auto materials = detail::uploadBuffer(
        device,
        std::as_bytes(std::span{gpuMaterials}),
        rhi::BufferUsage::StorageBuffer,
        sizeof(gpu::MaterialGpu));
    if (!materials) {
        return std::unexpected(materials.error());
    }
    state->materials = *materials;
#ifdef AR_ENABLE_TEST_HOOKS
    if (verifyRollback) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "Injected candidate scene upload failure"});
    }
#endif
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
