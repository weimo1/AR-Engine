#include <array>
#include <catch2/catch_test_macros.hpp>
#include "render/ScenePasses.h"

TEST_CASE(
    "Scene culling uses Vulkan clip volume and preserves source instance indices",
    "[render-scene-cull-reference]") {
    ar::gpu::InstanceGpu inside{};
    inside.modelMatrix = glm::mat4{1.0F};
    inside.boundsMin = {-0.25F, -0.25F, 0.25F, 0.0F};
    inside.boundsMax = {0.25F, 0.25F, 0.75F, 0.0F};
    inside.indexCount = 3u;
    auto outside = inside;
    outside.modelMatrix[3].x = 3.0F;
    const std::array instances{inside, outside};
    const auto visible = ar::render::cpuCullReference(instances, glm::mat4{1.0F}, 2u);
    REQUIRE(visible.visibleCount == 1u);
    REQUIRE(visible.commands.size() == 1u);
    CHECK(visible.commands[0].firstInstance == 0u);
    const auto truncated = ar::render::cpuCullReference(instances, glm::mat4{1.0F}, 0u);
    CHECK(truncated.visibleCount == 1u);
    CHECK(truncated.commands.empty());
}
