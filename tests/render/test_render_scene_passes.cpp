#include <array>
#include <type_traits>
#include <catch2/catch_test_macros.hpp>
#include "render/ScenePasses.h"
#include "render/MipChainPass.h"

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

TEST_CASE(
    "GBuffer pass rejects use before preparation and stale geometry inputs",
    "[render-gbuffer-input-validation]") {
    ar::core::FrameLinearArena arena(64u * 1024u, ar::core::MemoryTag::RenderWorld);
    ar::render::RenderGraph graph;
    graph.reset(arena);
    const auto buffer = graph.createBuffer("Metadata", ar::render::RgBufferDesc{128u});
    REQUIRE(graph.bufferSize(buffer).has_value());
    CHECK(*graph.bufferSize(buffer) == 128u);
    arena.reset();
    graph.reset(arena);
    CHECK_FALSE(graph.bufferSize(buffer).has_value());
    ar::render::GBufferPass pass;
    const auto result = pass.addToGraph(graph, ar::render::SceneGeometryInputs{}, {16u, 16u});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}

static_assert(!std::is_copy_constructible_v<ar::render::GBufferPass>);

TEST_CASE("Shadow depth rejects use before preparation", "[render-shadow-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::ShadowPass shadow;
    const auto result = shadow.addToGraph(graph, {}, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}

TEST_CASE("Deferred lighting requires prepared state", "[render-deferred-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::RgTextureDesc desc{};
    desc.width = 16;
    desc.height = 8;
    const auto texture = graph.createTexture("Metadata", desc);
    REQUIRE(graph.textureDesc(texture));
    CHECK(graph.textureDesc(texture)->height == 8);
    arena.reset();
    graph.reset(arena);
    CHECK_FALSE(graph.textureDesc(texture));
    const auto live = graph.createTexture("Live", desc);
    auto moved = std::move(graph);
    REQUIRE(moved.textureDesc(live));
    CHECK_FALSE(graph.textureDesc(live));
    ar::render::DeferredLightingPass pass;
    const auto result = pass.addToGraph(moved, {}, {16, 16});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}

static_assert(!std::is_copy_constructible_v<ar::render::DeferredLightingPass>);

TEST_CASE("Skybox rejects use before preparation", "[render-skybox-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::SkyboxPass pass;
    const auto result = pass.addToGraph(graph, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}
static_assert(!std::is_copy_constructible_v<ar::render::SkyboxPass>);

TEST_CASE("Mip postprocess requires preparation", "[render-mip-chain-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::MipChainPass pass;
    auto result = pass.addToGraph(graph, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}
