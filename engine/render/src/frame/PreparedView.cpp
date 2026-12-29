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
        if (shadowMode == DirectionalShadowMode::Csm && input.shadowSettings.usesAdaptiveRange()) {
            // AdaptiveRange computes cascade frusta on GPU after GBuffer depth; in CPU/direct mode
            // never pre-cull against fixed cascades so adaptive cascades cannot lose casters.
            const std::uint32_t count =
                (std::min)(input.shadowSettings.cascadeCount, kMaxShadowCascades);
            const auto buildAllDraws = [](std::span<const gpu::InstanceGpu> insts,
                                          std::uint32_t cap) {
                std::vector<SceneDrawCommand> cmds;
                const std::uint32_t n = (std::min)(cap, static_cast<std::uint32_t>(insts.size()));
                cmds.reserve(n);
                for (std::uint32_t i = 0u; i < n; ++i) {
                    cmds.push_back(
                        SceneDrawCommand{
                            .indexCount = insts[i].indexCount,
                            .instanceCount = 1u,
                            .firstIndex = insts[i].firstIndex,
                            .vertexOffset = insts[i].vertexOffset,
                            .firstInstance = i,
                        });
                }
                return cmds;
            };
            const auto allCasters = buildAllDraws(sources.shadowCasters, input.indirectCapacity);
            const auto allMaskCasters =
                buildAllDraws(sources.shadowMaskCasters, input.indirectCapacity);
            for (std::uint32_t c = 0u; c < count; ++c) {
                outStats.shadowCascadeVisibleCounts[c] = static_cast<std::uint32_t>(
                    sources.shadowCasters.size() + sources.shadowMaskCasters.size());
                outStats.shadowCascadeDrawCounts[c] =
                    static_cast<std::uint32_t>(allCasters.size() + allMaskCasters.size());
                outDraws.shadowCascadeCpuDraws[c] = allCasters;
                outDraws.shadowMaskCascadeCpuDraws[c] = allMaskCasters;
            }
        } else if (shadowMode == DirectionalShadowMode::Csm && input.shadowCascades.has_value()) {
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

        // Compute conservative linear view-depth bounds across all visible transparent receivers
        // (8 transformed AABB corners) so T145 AdaptiveRange merges transparent depth without
        // GPU readback.
        if (!outDraws.transparentDraws.empty()) {
            float minZ = std::numeric_limits<float>::infinity();
            float maxZ = 0.0F;
            for (const auto& draw : outDraws.transparentDraws) {
                if (draw.command.firstInstance >= sources.transparentInstances.size()) {
                    continue;
                }
                const auto& inst = sources.transparentInstances[draw.command.firstInstance];
                const glm::mat4 mv = input.camera.view * inst.modelMatrix;
                for (int mask = 0; mask < 8; ++mask) {
                    const glm::vec4 corner(
                        (mask & 1) ? inst.boundsMax.x : inst.boundsMin.x,
                        (mask & 2) ? inst.boundsMax.y : inst.boundsMin.y,
                        (mask & 4) ? inst.boundsMax.z : inst.boundsMin.z,
                        1.0F);
                    const float viewDepth = -(mv * corner).z;
                    if (std::isfinite(viewDepth)) {
                        minZ = std::min(minZ, viewDepth);
                        maxZ = std::max(maxZ, viewDepth);
                    }
                }
            }
            if (std::isfinite(minZ) && maxZ > input.camera.nearPlane) {
                const float clampedMin = std::max(minZ, input.camera.nearPlane);
                const float clampedMax = std::max(maxZ, clampedMin);
                outDraws.transparentLinearDepthBounds =
                    std::pair<float, float>{clampedMin, clampedMax};
            }
        }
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
    view.config.hzb = m_input.hzb;
    view.config.enableShadows = m_input.shadowsEnabled();
    view.config.enableGpuCull = m_input.useGpuCull;
    return view;
}

} // namespace ar::render
