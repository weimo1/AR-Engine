#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "core/Error.h"
#include "render/RenderPipeline.h"
#include "render/RenderWorld.h"
#include "render/Renderer.h"
#include "render/scene/StaticSceneDraw.h"
#include "render/View.h"

namespace ar::rhi {
class Device;
} // namespace ar::rhi

namespace ar::render {

// Narrow sky options projected into render without pulling runtime FrameParams headers.
struct SkyViewInput {
    bool renderSkybox = false;
    float intensity = 1.0F;
    float rotationRadians = 0.0F;
};

// Owned per-view CPU draw lists produced before graph registration.
// Callers never embed self-referential spans pointing into these vectors.
struct ViewDrawLists {
    std::vector<SceneDrawCommand> mainCpuDraws;
    std::vector<SceneDrawCommand> shadowCpuDraws;
    std::vector<SceneDrawCommand> shadowMaskCpuDraws;
    std::vector<TransparentDraw> transparentDraws;

    void clear() noexcept {
        mainCpuDraws.clear();
        shadowCpuDraws.clear();
        shadowMaskCpuDraws.clear();
        transparentDraws.clear();
    }
};

// Per-view CPU culling and transparency statistics harvested alongside ViewDrawLists.
struct ViewCpuStats {
    std::optional<double> cpuCullMs;
    std::optional<std::uint32_t> visibleCount;
    std::optional<std::uint32_t> drawCount;
    bool overflowed = false;
    std::optional<double> transparentCullMs;
    // Populated only when TransparencyMode::SortedAlpha runs CPU sorting; nullopt in OIT mode.
    std::optional<double> transparentSortMs;
    std::uint32_t transparentTotalCount = 0u;
    std::uint32_t transparentVisibleCount = 0u;
};

// Pure-CPU instance/material span sources for deterministic unit testing and RenderWorld
// forwarding.
struct ViewDrawListSources {
    std::span<const gpu::InstanceGpu> mainInstances{};
    std::span<const std::uint64_t> mainObjectIds{};
    std::span<const gpu::InstanceGpu> shadowCasters{};
    std::span<const gpu::InstanceGpu> shadowMaskCasters{};
    std::span<const gpu::InstanceGpu> transparentInstances{};
    std::span<const std::uint64_t> transparentObjectIds{};
    std::span<const gpu::MaterialGpu> materials{};
};

// Inputs describing one scene view's render preparation (no window, swapchain, or runtime handles).
struct ViewWorkInput {
    CameraData camera{};
    DirectionalLightingState lighting{};
    SkyViewInput sky{};
    TransparencyMode transparencyMode = TransparencyMode::SortedAlpha;
    bool useGpuCull = true;
    bool shadowsPipelineEnabled = false;
    std::uint32_t shadowResolution = 2048u;
    std::uint32_t indirectCapacity = 0u;
    bool sortMainDrawsByObjectId = false;
    // Optional active Renderer frameIndex captured when preparing this view; when set,
    // appendSceneView rejects stale ViewWork reused across frames even on the same ring slot.
    std::optional<std::uint64_t> frameIndex{};
};

// Prepared per-view render work owned for the duration of one frame's graph construction.
// Holds no device close, queue submit, or swapchain present authority.
struct ViewWork {
    ViewDrawLists draws{};
    std::optional<WorldFrame> worldFrame;
    ViewCpuStats cpu{};
    std::uint32_t slotIndex = 0u;
    std::optional<std::uint64_t> frameIndex{};
    TransparencyMode preparedTransparencyMode = TransparencyMode::SortedAlpha;
    bool useGpuCull = false;
    bool enableShadows = false;
    bool enableIbl = false;
    bool enableSkybox = false;
    std::uint32_t indirectCapacity = 0u;
    std::uint32_t shadowResolution = 2048u;
    DirectionalLightingState lighting{};
    SkyViewInput sky{};
};

// Pure CPU draw-list construction (main/shadow CPU culling when !useGpuCull, plus transparent
// frustum culling/classification and SortedAlpha-only sorting).
void buildViewDrawLists(
    const ViewDrawListSources& sources,
    const ViewWorkInput& input,
    ViewDrawLists& outDraws,
    ViewCpuStats& outStats);

void buildViewDrawLists(
    const RenderWorld& world,
    const ViewWorkInput& input,
    ViewDrawLists& outDraws,
    ViewCpuStats& outStats);

// Prepares CPU draw lists, packs directional lighting, waits for the frame slot, and prepares
// WorldFrame for `slotIndex`. On error, `out` is left untouched (no half-published state).
[[nodiscard]] std::expected<void, core::Error> prepareViewWork(
    RenderWorld& world,
    rhi::Device& device,
    std::uint32_t slotIndex,
    const ViewWorkInput& input,
    ViewWork& out);

// Imports prepared ViewWork resources into `renderer.graph()` and appends the scene view passes.
// Synchronously freezes CPU draw lists into the graph arena via P0-A FrameArray.
[[nodiscard]] std::expected<RenderPipelineOutputs, core::Error> appendSceneView(
    Renderer& renderer,
    rhi::Device& device,
    ViewDesc view,
    const ViewWork& work,
    std::optional<OverlayPassInputs> overlay = std::nullopt);

} // namespace ar::render
