#pragma once
#include <cstdint>
#include <array>
#include <span>
#include <vector>
#include "InstanceGpu.h"
#include "render/EffectPass.h"
#include "render/FrameBlackboard.h"
#include "render/PassContext.h"
#include "render/RenderGraph.h"
#include "render/DirectionalShadow.h"
#include "core/Math.h"

namespace ar::render {

// Matches the standard 20-byte indexed-indirect command layout.
struct SceneDrawCommand {
    std::uint32_t indexCount = 0u;
    std::uint32_t instanceCount = 1u;
    std::uint32_t firstIndex = 0u;
    std::int32_t vertexOffset = 0;
    std::uint32_t firstInstance = 0u;
};
static_assert(sizeof(SceneDrawCommand) == 20u);

struct CpuCullResult {
    std::uint32_t visibleCount = 0u;
    std::vector<SceneDrawCommand> commands;
};

// Owner-thread reference. Preserves source instance indices, including when capacity truncates
// the visible set. Bounds are local-space AABBs and clipFromWorld uses Vulkan's [0,w] depth.
[[nodiscard]] CpuCullResult cpuCullReference(
    std::span<const gpu::InstanceGpu> instances,
    const glm::mat4& clipFromWorld,
    std::uint32_t capacity);

struct GpuCullInputs {
    RgBuffer instances{};
    RgBuffer frame{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t capacity = 0u;
};

struct GpuCullOutputs {
    RgBuffer commands{};
    RgBuffer counts{}; // visibleCount, emittedCommandCount
};

class GpuCullPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    [[nodiscard]] GpuCullOutputs addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const;

private:
    rhi::PipelineHandle m_pipeline{};
};

// CPU packing validates each index + vertexOffset and each InstanceGpu::materialIndex.
// Counts describe the valid prefixes of the supplied buffers; bufferSize guards their extents.
struct SceneGeometryInputs {
    RgBuffer vertices{};
    RgBuffer indices{};
    RgBuffer instances{};
    RgBuffer materials{};
    RgBuffer frame{};
    RgBindlessGroup materialTextures{};
    std::uint32_t vertexCount = 0u;
    std::uint32_t indexCount = 0u;
    std::uint32_t instanceCount = 0u;
    std::uint32_t materialCount = 0u;
    // Borrows immutable CPU commands until graph execution finishes.
    std::span<const SceneDrawCommand> directDraws{};
    // When set, consumes emitted count at byte offset 4 (or batches drawIndexedIndirect when
    // indirectDrawCount exceeds maxDrawIndirectCount). Capacity is the command buffer limit.
    std::optional<GpuCullOutputs> indirect{};
    std::uint32_t capacity = 0u;
    // Optional CPU-known draw count for CPU-culled indirect command buffers.
    std::optional<std::uint32_t> indirectDrawCount{};
};

// Dual-variant directional shadow pass:
// - Opaque casters execute on the pure depth-only pipeline (position-only, no FS, zero alpha
// reads).
// - Optional Alpha-Mask casters execute inside the same depth pass on the independent cutout
//   pipeline (position + UV, shared material_alpha.glsl discard rule).
// Optional indirect commands must be generated for the LIGHT view, not the main camera.
class ShadowPass {
public:
    ShadowPass() = default;
    ~ShadowPass() = default;
    ShadowPass(const ShadowPass&) = delete;
    ShadowPass& operator=(const ShadowPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const SceneGeometryInputs& casters,
        const DirectionalShadowView& light,
        std::optional<SceneGeometryInputs> maskCasters = std::nullopt) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::PipelineHandle m_alphaMaskPipeline{};
    rhi::BindlessHandle m_sampler{};
    std::uint32_t m_samplerSlot = 0u;
    std::uint32_t m_maxIndirectDraws = 0u;
    bool m_supportsIndirect = false;
};

// Complete sampled IBL textures. LightGpu.envParams.z must fit the specular mip range.
struct LightingEnvironmentInputs {
    RgTexture irradiance{}, specular{}, brdf{};
    float rotationRadians = 0.F;
};
struct DeferredLightingInputs {
    GBufferOutputs gbuffer{};
    RgBuffer frame{}, light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<RgTexture> shadow{};
    std::optional<LightingEnvironmentInputs> environment{};
    float receiverDepthBias = .0005F;
    float pcfRadiusTexels = 1.F;
};
// FrameGpu.view is a rigid camera transform; normal GBuffer values are in view space.
// Graph owns HDR/texture bindings; call release before BindingSystem shutdown.
class DeferredLightingPass {
public:
    DeferredLightingPass() = default;
    DeferredLightingPass(const DeferredLightingPass&) = delete;
    DeferredLightingPass& operator=(const DeferredLightingPass&) = delete;
    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::array<std::uint32_t, 2>> sharedSamplerSlots = std::nullopt);
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        rhi::Extent2D extent,
        std::optional<LightingEnvironmentInputs> environment = std::nullopt,
        float receiverDepthBias = .0005F,
        float pcfRadiusTexels = 1.F) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    std::array<rhi::BindlessHandle, 2> m_samplers{};
    std::array<std::uint32_t, 2> m_samplerSlots{};
};

struct SkyboxInputs {
    RgTexture hdr{}, depth{}, environment{};
    RgBuffer frame{};
    float intensity = 1.F;
    float rotationRadians = 0.F;
};
// Perspective FrameGpu only. Load preserves foreground HDR; release before BindingSystem closes.
class SkyboxPass {
public:
    SkyboxPass() = default;
    SkyboxPass(const SkyboxPass&) = delete;
    SkyboxPass& operator=(const SkyboxPass&) = delete;
    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, const SkyboxInputs& inputs) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        RgTexture environment,
        float intensity = 1.F,
        float rotationRadians = 0.F) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_sampler{};
    std::uint32_t m_samplerSlot = 0;
};

// Fixed E1a attachment formats and existing PackedStaticVertex/InstanceGpu/MaterialGpu/FrameGpu
// layouts. FrameGpu has an unflipped projection; this pass uses a negative-height viewport.
// The graph owns transient attachments. Device caches own the prepared PSO.
class GBufferPass {
public:
    GBufferPass() = default;
    ~GBufferPass() = default;
    GBufferPass(const GBufferPass&) = delete;
    GBufferPass& operator=(const GBufferPass&) = delete;
    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);
    [[nodiscard]] std::expected<GBufferOutputs, core::Error>
    addToGraph(RenderGraph& graph, const SceneGeometryInputs& inputs, rhi::Extent2D extent) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_sampler{};
    std::uint32_t m_samplerSlot = 0u;
    std::uint32_t m_maxIndirectDraws = 0u;
    bool m_supportsIndirect = false;
};

} // namespace ar::render
