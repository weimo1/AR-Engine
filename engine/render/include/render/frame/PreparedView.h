#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/lighting/DirectionalShadow.h"
#include "render/scene/StaticSceneDraw.h"
#include "render/View.h"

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
    std::array<std::vector<SceneDrawCommand>, kMaxShadowCascades> shadowCascadeCpuDraws{};
    std::array<std::vector<SceneDrawCommand>, kMaxShadowCascades> shadowMaskCascadeCpuDraws{};
    std::vector<TransparentDraw> transparentDraws;
    std::optional<std::pair<float, float>> transparentLinearDepthBounds{};

    void clear() noexcept {
        mainCpuDraws.clear();
        shadowCpuDraws.clear();
        shadowMaskCpuDraws.clear();
        for (auto& list : shadowCascadeCpuDraws) {
            list.clear();
        }
        for (auto& list : shadowMaskCascadeCpuDraws) {
            list.clear();
        }
        transparentDraws.clear();
        transparentLinearDepthBounds.reset();
    }
};

// Per-view CPU culling and transparency statistics harvested alongside ViewDrawLists.
struct ViewCpuStats {
    std::optional<double> cpuCullMs;
    std::optional<std::uint32_t> visibleCount;
    std::optional<std::uint32_t> drawCount;
    bool overflowed = false;
    std::array<std::uint32_t, kMaxShadowCascades> shadowCascadeVisibleCounts{};
    std::array<std::uint32_t, kMaxShadowCascades> shadowCascadeDrawCounts{};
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
    DirectionalShadowSettings shadowSettings{};
    HzbSettings hzb{};
    std::optional<SceneWorldBounds> sceneBounds{};
    std::optional<CameraData> frozenShadowCamera{};
    std::optional<CascadeShadowSet> shadowCascades{};
    std::uint32_t indirectCapacity = 0u;
    bool sortMainDrawsByObjectId = false;
    std::uint32_t viewId = 0u;
    ViewHistoryKey historyKey{};
    std::uint64_t sceneGeneration = 0u;
    bool cameraCut = false;
    rhi::Extent2D renderExtent{};
    float exposureEV = 0.0F;
    DebugViewMode debugView = DebugViewMode::Final;
    PostProcessSettings postProcess{};

    [[nodiscard]] bool shadowsEnabled() const noexcept {
        return shadowsPipelineEnabled && lighting.shadowEnabled && !lighting.legacyViewSpace &&
               shadowSettings.mode != DirectionalShadowMode::Off;
    }

    [[nodiscard]] DirectionalShadowMode effectiveShadowMode() const noexcept {
        return shadowsEnabled() ? shadowSettings.mode : DirectionalShadowMode::Off;
    }
};

// Frozen CPU decisions. No borrowed instance spans survive construction.
class PreparedView {
public:
    PreparedView() = default;
    PreparedView(const PreparedView&) = delete;
    PreparedView& operator=(const PreparedView&) = delete;
    PreparedView(PreparedView&& other) noexcept;
    PreparedView& operator=(PreparedView&& other) noexcept;
    PreparedView(const ViewDrawListSources& sources, const ViewWorkInput& input);
    [[nodiscard]] const ViewWorkInput& input() const noexcept {
        return m_input;
    }
    [[nodiscard]] const ViewDrawLists& draws() const noexcept {
        return m_draws;
    }
    [[nodiscard]] const ViewCpuStats& stats() const noexcept {
        return m_stats;
    }
    [[nodiscard]] ViewDesc describe(RenderOutputTarget target) const noexcept;

private:
    friend class RenderFrame;
    std::uint32_t m_generation = 0;
    bool m_autoBuiltShadowCascades = false;
    ViewWorkInput m_input{};
    ViewDrawLists m_draws{};
    ViewCpuStats m_stats{};
};

// Pure CPU draw-list construction (main/shadow CPU culling when !useGpuCull, plus transparent
// frustum culling/classification and SortedAlpha-only sorting).
void buildViewDrawLists(
    const ViewDrawListSources& sources,
    const ViewWorkInput& input,
    ViewDrawLists& outDraws,
    ViewCpuStats& outStats);

} // namespace ar::render
