#include <array>
#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "render/presentation/OverlayResources.h"
#include "render/presentation/ViewportTargets.h"

namespace {

TEST_CASE(
    "ViewportTargets default state is unavailable with zero extent",
    "[render-viewport-and-overlay-resources]") {
    ar::render::ViewportTargets targets{};
    CHECK_FALSE(targets.available());
    CHECK_FALSE(targets.colorImage().valid());
    CHECK(targets.extent().width == 0u);
    CHECK(targets.extent().height == 0u);
    CHECK_FALSE(targets.snapshot().available);
}

TEST_CASE(
    "OverlayResources converts OverlayVertex explicitly without UB and validates handles",
    "[render-viewport-and-overlay-resources]") {
    const std::array<ar::render::OverlayVertex, 2> src{{
        {12.5F, 24.0F, 0.25F, 0.75F, 0xAABBCCDDu},
        {-3.0F, 99.5F, 1.0F, 0.0F, 0x11223344u},
    }};
    std::vector<ar::render::OverlayVertex> dst;
    ar::render::OverlayResources::convertVertices(src, dst);
    REQUIRE(dst.size() == 2u);
    CHECK(dst[0].x == 12.5F);
    CHECK(dst[0].y == 24.0F);
    CHECK(dst[0].u == 0.25F);
    CHECK(dst[0].v == 0.75F);
    CHECK(dst[0].rgba8 == 0xAABBCCDDu);
    CHECK(dst[1].x == -3.0F);
    CHECK(dst[1].y == 99.5F);
    CHECK(dst[1].rgba8 == 0x11223344u);

    ar::render::OverlayResources overlay{};
    ar::render::ViewportTargets viewport{};

    // Empty draw list passes validation.
    ar::render::OverlayDrawList emptyList{};
    CHECK(overlay.validateDrawList(emptyList, viewport, false).has_value());

    // Referencing unavailable viewport texture fails pre-acquire validation.
    ar::render::OverlayDrawList staleViewportList{};
    staleViewportList.vertices.push_back(src[0]);
    staleViewportList.indices = {0u, 0u, 0u};
    ar::render::OverlayDrawCommand cmd{};
    cmd.indexCount = 3u;
    cmd.texture = ar::render::OverlayTextureId{ar::render::kOverlayViewportTextureIndex, 1u};
    staleViewportList.commands.push_back(cmd);
    auto viewportRes = overlay.validateDrawList(staleViewportList, viewport, true);
    REQUIRE_FALSE(viewportRes.has_value());
    CHECK(viewportRes.error().category == ar::core::ErrorCategory::InvalidArguments);

    // Referencing unregistered user texture fails pre-acquire validation.
    ar::render::OverlayDrawList staleUserList = staleViewportList;
    staleUserList.commands[0].texture =
        ar::render::OverlayTextureId{ar::render::kOverlayUserTextureBaseIndex, 1u};
    auto userRes = overlay.validateDrawList(staleUserList, viewport, false);
    REQUIRE_FALSE(userRes.has_value());
    CHECK(userRes.error().category == ar::core::ErrorCategory::InvalidArguments);

    // Referencing out-of-range texture slot fails pre-acquire validation.
    ar::render::OverlayDrawList badSlotList = staleViewportList;
    badSlotList.commands[0].texture =
        ar::render::OverlayTextureId{ar::render::kOverlayTextureCapacity, 1u};
    auto badSlotRes = overlay.validateDrawList(badSlotList, viewport, false);
    REQUIRE_FALSE(badSlotRes.has_value());
    CHECK(badSlotRes.error().category == ar::core::ErrorCategory::InvalidArguments);
}

} // namespace
