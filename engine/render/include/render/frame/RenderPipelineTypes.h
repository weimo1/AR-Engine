#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>

#include "render/lighting/DirectionalShadow.h"
#include "render/presentation/OverlayData.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/View.h"

namespace ar::render {

// Canonical G-Buffer texture bundle shared directly by GBufferPass (producer),
// DeferredLightingPass, SkyboxPass, and DisplayPass (consumers) with zero field copying.
struct GBufferOutputs {
    RgTexture baseColor{};
    RgTexture normal{};
    RgTexture material{};
    RgTexture emissiveAo{};
    RgTexture depth{};
    // Optional 5th MRT (RGBA16F: motionU, motionV, expectedPrevViewDepth, validFlag).
    // Populated only when temporal motion vectors are requested.
    RgTexture motion{};
};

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

struct GpuCullOutputs {
    RgBuffer commands{};
    RgBuffer counts{}; // visibleCount, emittedCommandCount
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
    // Optional TA-01 temporal inputs (non-empty enables the 5th RGBA16F motion attachment).
    RgBuffer temporalView{};
    RgBuffer prevTransforms{};
    std::uint32_t prevTransformCount = 0u;
};

// Complete sampled IBL textures. LightGpu.envParams.z must fit the specular mip range.
struct LightingEnvironmentInputs {
    RgTexture irradiance{}, specular{}, brdf{};
    float rotationRadians = 0.F;
};

struct OverlayPassInputs {
    RgBuffer vertexBuffer{};
    RgBuffer indexBuffer{};
    std::span<const OverlayTextureBinding> textures;
    OverlayDrawData drawData{};
};

struct RenderPipelineInputs {
    SceneGeometryInputs geometry{};
    RgBuffer light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<SceneGeometryInputs> shadowCasters{};
    std::optional<SceneGeometryInputs> shadowMaskCasters{};
    std::optional<SceneGeometryInputs> transparentGeometry{};
    std::span<const TransparentDraw> transparentDraws{};
    RgBuffer shadowFrame{};
    DirectionalShadowView shadowView{};
    // Optional E4b 4-cascade CSM inputs (active when view.config.effectiveShadowMode() == Csm).
    std::optional<CascadeShadowSet> shadowCascades{};
    std::array<RgBuffer, kMaxShadowCascades> shadowCascadeFrames{};
    RgBuffer shadowCascadeBuffer{};
    std::array<std::optional<SceneGeometryInputs>, kMaxShadowCascades> shadowCascadeCasters{};
    std::array<std::optional<SceneGeometryInputs>, kMaxShadowCascades> shadowCascadeMaskCasters{};
    // Optional T145 AdaptiveRange SDSM inputs (zero cost when ShadowSplitMode::Fixed).
    DirectionalLight shadowDirectionalLight{};
    std::optional<SceneWorldBounds> shadowSceneBounds{};
    std::optional<CameraData> frozenShadowCamera{};
    std::optional<std::pair<float, float>> transparentLinearDepthBounds{};
    RgBuffer sdsmPrepareParams{};
    RgBuffer sdsmPrevHistory{};
    RgBuffer sdsmNextHistory{};
    std::uint64_t sdsmHistoryVramBytes = 0u;
    std::optional<LightingEnvironmentInputs> environment{};
    std::optional<RgTexture> skybox{};
    float environmentIntensity = 1.F;
    float environmentRotation = 0.F;
    std::optional<OverlayPassInputs> overlay{};
    // Optional conservative unjittered FrameGpu buffer for main-view GPU frustum culling (TA-02).
    RgBuffer cullFrame{};
    // Optional T142 Two-Pass cross-frame visibility history buffers imported by Renderer.
    RgBuffer occlusionPrevSlotMap{};
    RgBuffer occlusionPrevVisibility{};
    RgBuffer occlusionCurVisibility{};
    std::uint32_t occlusionPrevVisibilityCount = 0u;
    bool occlusionHasValidHistory = false;
    std::uint64_t occlusionHistoryVramBytes = 0u;
    // Optional TA-03 / TA-10 cross-frame physical history read/write targets imported by Renderer.
    std::optional<RgTexture> historyReadHdr{};
    std::optional<RgTexture> historyReadDepth{};
    std::optional<RgTexture> historyReadAo{};
    std::optional<RgTexture> historyWriteHdr{};
    std::optional<RgTexture> historyWriteDepth{};
    std::optional<RgTexture> historyWriteAo{};
    std::uint32_t historyAge = 0u;
    std::uint32_t aoHistoryAge = 0u;
    std::uint32_t aoTemporalPhase = 0u;
};

struct RenderPipelineOutputs {
    GBufferOutputs gbuffer{};
    RgTexture shadow{}, hdr{}, color{};
    RgTexture historyHdr{}, historyDepth{}, historyAo{};
    RgTexture hzbFurthest{}, hzbClosest{}, hzbDebugVis{};
    RgTexture sdsmDebugVis{};
    RgBuffer hzbOcclusionDiag{}, hzbOcclusionSummary{}, hzbCullStats{};
    RgBuffer sdsmDepthRange{}, sdsmStats{}, sdsmCascadeBuffer{};
    RgBuffer occlusionVisibilityOut{};
    std::optional<GpuCullOutputs> visible{};
    std::optional<GpuCullOutputs> shadowVisible{};
    std::optional<GpuCullOutputs> shadowMaskVisible{};
    std::array<std::optional<GpuCullOutputs>, kMaxShadowCascades> shadowCascadeVisible{};
    std::array<std::optional<GpuCullOutputs>, kMaxShadowCascades> shadowCascadeMaskVisible{};
    std::uint32_t transparentInstanceCount = 0u;
    std::uint32_t transparentDrawCount = 0u;
    TransparencyMode usedTransparencyMode = TransparencyMode::SortedAlpha;
    bool ranTransparentPass = false;
    bool ranOitPass = false;
    bool ranTaaPass = false;
    bool ranSharpenPass = false;
    bool ranGtaoTemporalPass = false;
    bool ranCsm = false;
    bool ranSdsm = false;
    std::uint32_t shadowCascadeCount = 0u;
    std::uint64_t additionalSdsmMemoryBytes = 0u;
    bool ranHzbPass = false;
    bool ranHzbQueryPass = false;
    bool ranDepthPrepass = false;
    bool ranHzbCullPass = false;
    bool ranTwoPassRetest = false;
    OcclusionCullingMode usedOcclusionMode = OcclusionCullingMode::FrustumOnly;
    std::uint64_t additionalHzbMemoryBytes = 0u;
    bool gpuCulled = false;
    bool wroteMotionVectors = false;
    bool wroteHistoryImages = false;
};

} // namespace ar::render
