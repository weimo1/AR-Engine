#include "passes/geometry/CpuCullReference.h"

#include <algorithm>
#include <array>

namespace ar::render {

CpuCullResult cpuCullReference(
    std::span<const gpu::InstanceGpu> instances,
    const glm::mat4& clipFromWorld,
    std::uint32_t capacity) {
    CpuCullResult result{};
    result.commands.reserve((std::min)(instances.size(), static_cast<std::size_t>(capacity)));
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
        if (result.commands.size() < capacity) {
            result.commands.push_back(
                SceneDrawCommand{
                    instance.indexCount,
                    1u,
                    instance.firstIndex,
                    instance.vertexOffset,
                    static_cast<std::uint32_t>(index)});
        }
    }
    return result;
}

} // namespace ar::render
