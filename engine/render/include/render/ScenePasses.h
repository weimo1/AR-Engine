#pragma once
#include <cstdint>
#include <array>
#include <span>
#include <string>
#include <vector>
#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "render/EffectPass.h"
#include "render/FrameBlackboard.h"
#include "render/PassContext.h"
#include "render/RenderGraph.h"
#include "render/DirectionalShadow.h"
#include "render/View.h"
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
template <> struct IsFrameCopyable<SceneDrawCommand> : std::true_type {};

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

enum class TransparentPipelineKind : std::uint8_t {
    SingleSidedCcw = 0u,
    SingleSidedCw = 1u,
    DoubleSided = 2u,
};

struct TransparentDraw {
    SceneDrawCommand command{};
    std::uint64_t objectId = 0u;
    float viewDepth = 0.F;
    TransparentPipelineKind pipeline = TransparentPipelineKind::SingleSidedCcw;
};
template <> struct IsFrameCopyable<TransparentDraw> : std::true_type {};

struct TransparentSortResult {
    std::vector<TransparentDraw> draws;
    std::uint32_t totalCount = 0u;
    std::uint32_t visibleCount = 0u;
    std::uint32_t drawCount = 0u;
    double cullAndClassifyMs = 0.0;
    // Populated ONLY when sortFarToNear == true (SortedAlpha); nullopt when sorting is skipped
    // (OIT).
    std::optional<double> sortMs{};
};

// Frustum-culls Blend instances against clipFromWorld and orders surviving draws in a single
// unified far-to-near list (camera-space -viewPos.z descending, tie-breaking on objectId then
// instance index). Never buckets globally by pipeline state.
[[nodiscard]] TransparentSortResult cullAndSortTransparentDraws(
    std::span<const gpu::InstanceGpu> instances,
    std::span<const std::uint64_t> objectIds,
    std::span<const gpu::MaterialGpu> materials,
    const glm::mat4& viewFromWorld,
    const glm::mat4& clipFromWorld,
    bool sortFarToNear = true);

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
    // Synchronously frozen into RenderGraph frame arena during addToGraph(); callers may mutate or
    // destroy their backing container immediately after addToGraph() returns.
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
    std::optional<RgTexture> screenSpaceAo{};
    float receiverDepthBias = .0005F;
    float pcfRadiusTexels = 1.F;
    bool debugVisualizeGtao = false;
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
        float pcfRadiusTexels = 1.F,
        bool debugVisualizeGtao = false) const;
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

struct TransparentForwardInputs {
    RgTexture hdr{};
    RgTexture depth{};
    SceneGeometryInputs geometry{};
    // Synchronously frozen into RenderGraph frame arena during addToGraph(); callers may mutate or
    // destroy their backing container immediately after addToGraph() returns.
    std::span<const TransparentDraw> sortedDraws{};
    RgBuffer light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<RgTexture> shadow{};
    std::optional<LightingEnvironmentInputs> environment{};
    float receiverDepthBias = 0.0005F;
    float pcfRadiusTexels = 1.F;
};

// Sorted forward transparency pass (T110):
// - Reads opaque/mask depth strictly read-only via readDepthAttachment (StoreOp::None, Reverse-Z).
// - Outputs premultiplied linear HDR onto loaded HDR scene color (ONE / ONE_MINUS_SRC_ALPHA).
// - Shares world-space surface/lighting/shadow/IBL/local-light shaders with Deferred and T111 OIT.
// - Preserves strict far-to-near draw order, switching PSO only between differing adjacent draws.
class TransparentForwardPass {
public:
    TransparentForwardPass() = default;
    ~TransparentForwardPass() = default;
    TransparentForwardPass(const TransparentForwardPass&) = delete;
    TransparentForwardPass& operator=(const TransparentForwardPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::array<std::uint32_t, 3>> sharedSamplerSlots = std::nullopt);
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, const TransparentForwardInputs& inputs) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        const SceneGeometryInputs& geometry,
        std::span<const TransparentDraw> sortedDraws,
        std::optional<LightingEnvironmentInputs> environment = std::nullopt,
        float receiverDepthBias = 0.0005F,
        float pcfRadiusTexels = 1.F) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    std::array<rhi::PipelineHandle, 3> m_pipelines{};
    std::array<rhi::BindlessHandle, 3> m_samplers{};
    std::array<std::uint32_t, 3> m_samplerSlots{};
};

[[nodiscard]] OitSupport evaluateOitSupport(const rhi::DeviceCaps& caps);

struct OitAccumInputs {
    RgTexture depth{};
    SceneGeometryInputs geometry{};
    // Synchronously frozen into RenderGraph frame arena during addToGraph(); callers may mutate or
    // destroy their backing container immediately after addToGraph() returns.
    std::span<const TransparentDraw> draws{};
    RgBuffer light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<RgTexture> shadow{};
    std::optional<LightingEnvironmentInputs> environment{};
    float receiverDepthBias = 0.0005F;
    float pcfRadiusTexels = 1.F;
};

struct OitAccumOutputs {
    RgTexture accum{};
    RgTexture revealage{};
};

// Weighted Blended OIT accumulation pass (T111, McGuire & Bavoil 2013):
// - Creates transient RGBA16F Accum (clear 0, ONE/ONE) and R16F Revealage (clear 1,
//   ZERO/ONE_MINUS_SRC_COLOR) only when visible Blend draws are non-empty.
// - Reads opaque/mask depth strictly read-only via readDepthAttachment (StoreOp::None, Reverse-Z).
// - Reuses render_scene_transparent.vert and shaders/common/transparent_surface.glsl verbatim.
class OitAccumulationPass {
public:
    OitAccumulationPass() = default;
    ~OitAccumulationPass() = default;
    OitAccumulationPass(const OitAccumulationPass&) = delete;
    OitAccumulationPass& operator=(const OitAccumulationPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::array<std::uint32_t, 3>> sharedSamplerSlots = std::nullopt);
    [[nodiscard]] std::expected<OitAccumOutputs, core::Error>
    addToGraph(RenderGraph& graph, const OitAccumInputs& inputs) const;
    [[nodiscard]] std::expected<OitAccumOutputs, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        const SceneGeometryInputs& geometry,
        std::span<const TransparentDraw> draws,
        std::optional<LightingEnvironmentInputs> environment = std::nullopt,
        float receiverDepthBias = 0.0005F,
        float pcfRadiusTexels = 1.F) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    std::array<rhi::PipelineHandle, 3> m_pipelines{};
    std::array<rhi::BindlessHandle, 3> m_samplers{};
    std::array<std::uint32_t, 3> m_samplerSlots{};
};

// Weighted Blended OIT fullscreen composite pass (T111):
// - Reads transient Accum (RGBA16F) and Revealage (R16F), discards empty pixels, and blends
//   premultiplied (accum.rgb / max(accum.a, eps)) * (1 - revealage) onto loaded HDR scene color.
class OitCompositePass : public FullscreenEffectPass {
public:
    OitCompositePass() = default;
    ~OitCompositePass() override = default;
    OitCompositePass(const OitCompositePass&) = delete;
    OitCompositePass& operator=(const OitCompositePass&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override {
        return "OitComposite";
    }
    [[nodiscard]] std::string_view fragmentShader() const noexcept override {
        return "render_oit_composite.frag";
    }
    [[nodiscard]] rhi::Format outputFormat() const noexcept override {
        return rhi::Format::Rgba16Float;
    }
    [[nodiscard]] rhi::BlendState blendState() const noexcept override {
        return rhi::BlendState{
            true,
            rhi::BlendFactor::One,
            rhi::BlendFactor::OneMinusSrcAlpha,
            rhi::BlendOp::Add,
            rhi::BlendFactor::One,
            rhi::BlendFactor::OneMinusSrcAlpha,
            rhi::BlendOp::Add,
            0xFu};
    }

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdr,
        RgTexture accum,
        RgTexture revealage,
        const SharedSamplerSlots& frameSamplers = {}) const;
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb) const;
};

} // namespace ar::render
