#include "render/frame/PreparedView.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

#include "passes/geometry/CpuCullReference.h"
#include "passes/transparency/TransparentSorting.h"

namespace ar::render {

void buildViewDrawLists(
    const ViewDrawListSources& sources,
    const ViewWorkInput& input,
    ViewDrawLists& outDraws,
    ViewCpuStats& outStats) {
    outDraws.clear();
    outStats = {};

    const bool enableShadows = input.shadowsEnabled();

    if (!input.useGpuCull) {
        const auto cullStart = std::chrono::steady_clock::now();
        const std::uint32_t cap =
            (std::min)(input.indirectCapacity,
                       static_cast<std::uint32_t>(sources.mainInstances.size()));
        auto mainResult =
            cpuCullReference(sources.mainInstances, input.camera.effectiveCullViewProj(), cap);
        outStats.visibleCount = mainResult.visibleCount;
        outStats.drawCount = static_cast<std::uint32_t>(mainResult.commands.size());
        outStats.overflowed = (mainResult.visibleCount > cap);
        outDraws.mainCpuDraws = std::move(mainResult.commands);
        if (input.sortMainDrawsByObjectId && !sources.mainObjectIds.empty()) {
            const auto ids = sources.mainObjectIds;
            std::ranges::sort(outDraws.mainCpuDraws, {}, [ids](const SceneDrawCommand& draw) {
                return draw.firstInstance < ids.size() ? ids[draw.firstInstance] : 0u;
            });
        }

        const DirectionalShadowMode shadowMode = input.effectiveShadowMode();
        if (shadowMode == DirectionalShadowMode::Csm && input.shadowCascades.has_value()) {
            const auto& csm = *input.shadowCascades;
            const std::uint32_t count = (std::min)(csm.cascadeCount, kMaxShadowCascades);
            for (std::uint32_t c = 0u; c < count; ++c) {
                glm::mat4 lightVp{1.F};
                std::memcpy(&lightVp, csm.cascades[c].lightViewProj.data(), sizeof(lightVp));
                const std::uint32_t casterCap =
                    (std::min)(input.indirectCapacity,
                               static_cast<std::uint32_t>(sources.shadowCasters.size()));
                auto shadowResult = cpuCullReference(sources.shadowCasters, lightVp, casterCap);
                outStats.shadowCascadeVisibleCounts[c] = shadowResult.visibleCount;
                outStats.shadowCascadeDrawCounts[c] =
                    static_cast<std::uint32_t>(shadowResult.commands.size());
                outDraws.shadowCascadeCpuDraws[c] = std::move(shadowResult.commands);
                if (!sources.shadowMaskCasters.empty()) {
                    const std::uint32_t maskCap =
                        (std::min)(input.indirectCapacity,
                                   static_cast<std::uint32_t>(sources.shadowMaskCasters.size()));
                    auto maskResult = cpuCullReference(sources.shadowMaskCasters, lightVp, maskCap);
                    outStats.shadowCascadeVisibleCounts[c] += maskResult.visibleCount;
                    outStats.shadowCascadeDrawCounts[c] +=
                        static_cast<std::uint32_t>(maskResult.commands.size());
                    outDraws.shadowMaskCascadeCpuDraws[c] = std::move(maskResult.commands);
                }
            }
        } else if (enableShadows) {
            glm::mat4 lightVp{1.F};
            std::memcpy(&lightVp, input.lighting.lightViewProj.data(), sizeof(lightVp));
            const std::uint32_t casterCap =
                (std::min)(input.indirectCapacity,
                           static_cast<std::uint32_t>(sources.shadowCasters.size()));
            auto shadowResult = cpuCullReference(sources.shadowCasters, lightVp, casterCap);
            outDraws.shadowCpuDraws = std::move(shadowResult.commands);
            if (!sources.shadowMaskCasters.empty()) {
                const std::uint32_t maskCap =
                    (std::min)(input.indirectCapacity,
                               static_cast<std::uint32_t>(sources.shadowMaskCasters.size()));
                auto maskShadowResult =
                    cpuCullReference(sources.shadowMaskCasters, lightVp, maskCap);
                outDraws.shadowMaskCpuDraws = std::move(maskShadowResult.commands);
            }
        }
        const auto cullEnd = std::chrono::steady_clock::now();
        outStats.cpuCullMs = std::chrono::duration<double, std::milli>(cullEnd - cullStart).count();
    }

    if (!sources.transparentInstances.empty()) {
        const bool sortFarToNear = (input.transparencyMode == TransparencyMode::SortedAlpha);
        auto sorted = cullAndSortTransparentDraws(
            sources.transparentInstances,
            sources.transparentObjectIds,
            sources.materials,
            input.camera.view,
            input.camera.effectiveCullViewProj(),
            sortFarToNear);
        outStats.transparentCullMs = sorted.cullAndClassifyMs;
        outStats.transparentSortMs = sorted.sortMs;
        outStats.transparentTotalCount = sorted.totalCount;
        outStats.transparentVisibleCount = sorted.visibleCount;
        outDraws.transparentDraws = std::move(sorted.draws);
    }
}

// Transfer the graph identity with the draw lists. An emptied source cannot be appended.
PreparedView::PreparedView(PreparedView&& other) noexcept
    : m_generation(std::exchange(other.m_generation, 0u)),
      m_autoBuiltShadowCascades(std::exchange(other.m_autoBuiltShadowCascades, false)),
      m_input(std::move(other.m_input)), m_draws(std::move(other.m_draws)),
      m_stats(std::move(other.m_stats)) {}

PreparedView& PreparedView::operator=(PreparedView&& other) noexcept {
    if (this != &other) {
        m_generation = std::exchange(other.m_generation, 0u);
        m_autoBuiltShadowCascades = std::exchange(other.m_autoBuiltShadowCascades, false);
        m_input = std::move(other.m_input);
        m_draws = std::move(other.m_draws);
        m_stats = std::move(other.m_stats);
    }
    return *this;
}

PreparedView::PreparedView(const ViewDrawListSources& sources, const ViewWorkInput& input)
    : m_input(input) {
    buildViewDrawLists(sources, m_input, m_draws, m_stats);
}

ViewDesc PreparedView::describe(RenderOutputTarget target) const noexcept {
    ViewDesc view{};
    view.viewId = m_input.viewId;
    view.historyKey = m_input.historyKey;
    view.sceneGeneration = m_input.sceneGeneration;
    view.cameraCut = m_input.cameraCut;
    view.camera = m_input.camera;
    view.renderExtent = m_input.renderExtent;
    view.output = target;
    view.config.exposureEV = m_input.exposureEV;
    view.config.debugView = m_input.debugView;
    view.config.postProcess = m_input.postProcess;
    view.config.transparencyMode = m_input.transparencyMode;
    view.config.shadow = m_input.shadowSettings;
    view.config.enableShadows = m_input.shadowsEnabled();
    view.config.enableGpuCull = m_input.useGpuCull;
    return view;
}

} // namespace ar::render
