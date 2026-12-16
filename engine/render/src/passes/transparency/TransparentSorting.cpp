#include "passes/transparency/TransparentSorting.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

#include "core/Profile.h"
#include "render/scene/StaticSceneDraw.h"
#include "rhi/Types.h"

namespace ar::render {

TransparentSortResult cullAndSortTransparentDraws(
    std::span<const gpu::InstanceGpu> instances,
    std::span<const std::uint64_t> objectIds,
    std::span<const gpu::MaterialGpu> materials,
    const glm::mat4& viewFromWorld,
    const glm::mat4& clipFromWorld,
    bool sortFarToNear) {
    TransparentSortResult result{};
    result.totalCount = static_cast<std::uint32_t>(instances.size());
    if (instances.empty()) {
        return result;
    }
    {
        const auto cullStart = std::chrono::steady_clock::now();
        AR_PROFILE_SCOPE_N("Transparent.Cull");
        result.draws.reserve(instances.size());
        for (std::size_t index = 0u; index < instances.size(); ++index) {
            const auto& instance = instances[index];
            const glm::mat4 clipFromModel = clipFromWorld * instance.modelMatrix;
            std::array<bool, 6> outside{true, true, true, true, true, true};
            for (std::uint32_t corner = 0u; corner < 8u; ++corner) {
                const glm::vec4 clip =
                    clipFromModel * glm::vec4{
                                        (corner & 1u) ? instance.boundsMax.x : instance.boundsMin.x,
                                        (corner & 2u) ? instance.boundsMax.y : instance.boundsMin.y,
                                        (corner & 4u) ? instance.boundsMax.z : instance.boundsMin.z,
                                        1.0F};
                outside[0] = outside[0] && clip.x < -clip.w;
                outside[1] = outside[1] && clip.x > clip.w;
                outside[2] = outside[2] && clip.y < -clip.w;
                outside[3] = outside[3] && clip.y > clip.w;
                outside[4] = outside[4] && clip.z < 0.0F;
                outside[5] = outside[5] && clip.z > clip.w;
            }
            if (std::ranges::any_of(outside, [](bool rejected) { return rejected; })) {
                continue;
            }
            ++result.visibleCount;

            const glm::vec3 localCenter =
                0.5F * (glm::vec3(instance.boundsMin) + glm::vec3(instance.boundsMax));
            const glm::vec4 worldCenter = instance.modelMatrix * glm::vec4(localCenter, 1.0F);
            const glm::vec4 viewCenter = viewFromWorld * worldCenter;
            const float viewDepth = std::isfinite(viewCenter.z) ? -viewCenter.z : 0.0F;

            bool doubleSided = false;
            if (instance.materialIndex < materials.size()) {
                doubleSided = (materials[instance.materialIndex].flagsAndMeta.x &
                               kMaterialFlagDoubleSided) != 0u;
            }
            TransparentPipelineKind pipeline = TransparentPipelineKind::SingleSidedCcw;
            if (doubleSided) {
                pipeline = TransparentPipelineKind::DoubleSided;
            } else if (glm::determinant(glm::mat3(instance.modelMatrix)) < 0.0F) {
                pipeline = TransparentPipelineKind::SingleSidedCw;
            }

            const std::uint64_t objectId =
                index < objectIds.size() ? objectIds[index] : static_cast<std::uint64_t>(index);
            result.draws.push_back(
                TransparentDraw{
                    SceneDrawCommand{
                        instance.indexCount,
                        1u,
                        instance.firstIndex,
                        instance.vertexOffset,
                        static_cast<std::uint32_t>(index)},
                    objectId,
                    viewDepth,
                    pipeline});
        }
        const auto cullEnd = std::chrono::steady_clock::now();
        result.cullAndClassifyMs =
            std::chrono::duration<double, std::milli>(cullEnd - cullStart).count();
    }

    if (sortFarToNear) {
        const auto sortStart = std::chrono::steady_clock::now();
        AR_PROFILE_SCOPE_N("Transparent.Sort");
        if (result.draws.size() > 1u) {
            std::ranges::sort(
                result.draws, [](const TransparentDraw& a, const TransparentDraw& b) noexcept {
                    if (a.viewDepth != b.viewDepth) {
                        return a.viewDepth > b.viewDepth;
                    }
                    if (a.objectId != b.objectId) {
                        return a.objectId < b.objectId;
                    }
                    return a.command.firstInstance < b.command.firstInstance;
                });
        }
        const auto sortEnd = std::chrono::steady_clock::now();
        result.sortMs = std::chrono::duration<double, std::milli>(sortEnd - sortStart).count();
    }
    result.drawCount = static_cast<std::uint32_t>(result.draws.size());
    return result;
}

} // namespace ar::render
