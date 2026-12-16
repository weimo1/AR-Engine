#include "render/frame/ViewWork.h"

#include <algorithm>
#include <chrono>
#include <cstring>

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

    const bool enableShadows = input.shadowsPipelineEnabled && input.lighting.shadowEnabled &&
                               !input.lighting.legacyViewSpace;

    if (!input.useGpuCull) {
        const auto cullStart = std::chrono::steady_clock::now();
        const std::uint32_t cap =
            (std::min)(input.indirectCapacity,
                       static_cast<std::uint32_t>(sources.mainInstances.size()));
        auto mainResult = cpuCullReference(sources.mainInstances, input.camera.viewProj, cap);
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

        if (enableShadows) {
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
            input.camera.viewProj,
            sortFarToNear);
        outStats.transparentCullMs = sorted.cullAndClassifyMs;
        outStats.transparentSortMs = sorted.sortMs;
        outStats.transparentTotalCount = sorted.totalCount;
        outStats.transparentVisibleCount = sorted.visibleCount;
        outDraws.transparentDraws = std::move(sorted.draws);
    }
}

void buildViewDrawLists(
    const RenderWorld& world,
    const ViewWorkInput& input,
    ViewDrawLists& outDraws,
    ViewCpuStats& outStats) {
    const ViewDrawListSources sources{
        world.instances(false),
        world.objectIds(),
        world.instances(true),
        world.maskShadowInstances(),
        world.transparentInstances(),
        world.transparentObjectIds(),
        world.materials()};
    buildViewDrawLists(sources, input, outDraws, outStats);
}

} // namespace ar::render
