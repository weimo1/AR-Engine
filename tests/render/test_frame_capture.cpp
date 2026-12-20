#include <array>
#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <limits>

#include "render/frame/FrameCapture.h"
#include "rhi/CommandContext.h"

namespace {

TEST_CASE(
    "FrameCapture computes clamped probe pixels for asymmetric scene extents",
    "[render-frame-capture]") {
    const std::array<std::array<float, 2>, 5> uvs{{
        {0.0F, 0.0F},
        {0.5F, 0.5F},
        {1.0F, 1.0F},
        {-0.25F, 1.5F},
        {0.25F, 0.75F},
    }};

    const auto pixels =
        ar::render::FrameCapture::computeProbePixels(uvs, ar::rhi::Extent2D{320u, 180u});
    REQUIRE(pixels.size() == 5u);
    CHECK(pixels[0] == std::array<std::uint32_t, 2>{0u, 0u});
    CHECK(pixels[1] == std::array<std::uint32_t, 2>{160u, 90u});
    CHECK(pixels[2] == std::array<std::uint32_t, 2>{319u, 179u});
    CHECK(pixels[3] == std::array<std::uint32_t, 2>{0u, 179u});
    CHECK(pixels[4] == std::array<std::uint32_t, 2>{80u, 135u});

    const auto emptyZeroWidth =
        ar::render::FrameCapture::computeProbePixels(uvs, ar::rhi::Extent2D{0u, 180u});
    CHECK(emptyZeroWidth.empty());
    const auto emptyZeroHeight =
        ar::render::FrameCapture::computeProbePixels(uvs, ar::rhi::Extent2D{320u, 0u});
    CHECK(emptyZeroHeight.empty());
}

TEST_CASE("FrameCapture swizzles BGRA formats and leaves RGBA intact", "[render-frame-capture]") {
    std::vector<std::uint8_t> bgra{10u, 20u, 30u, 255u, 40u, 50u, 60u, 128u};
    ar::render::FrameCapture::swizzleBgraIfNeeded(bgra, ar::rhi::Format::Bgra8Srgb);
    CHECK(bgra == std::vector<std::uint8_t>{30u, 20u, 10u, 255u, 60u, 50u, 40u, 128u});

    std::vector<std::uint8_t> bgraUnorm{1u, 2u, 3u, 4u};
    ar::render::FrameCapture::swizzleBgraIfNeeded(bgraUnorm, ar::rhi::Format::Bgra8Unorm);
    CHECK(bgraUnorm == std::vector<std::uint8_t>{3u, 2u, 1u, 4u});

    std::vector<std::uint8_t> rgba{10u, 20u, 30u, 255u};
    ar::render::FrameCapture::swizzleBgraIfNeeded(rgba, ar::rhi::Format::Rgba8Srgb);
    CHECK(rgba == std::vector<std::uint8_t>{10u, 20u, 30u, 255u});
}

TEST_CASE("CaptureTicket default state and onSubmitted contract", "[render-frame-capture]") {
    ar::render::FrameCapture capture{};
    ar::render::CaptureTicket ticket{};
    CHECK_FALSE(ticket.valid());
    CHECK_FALSE(ticket.submitted);
    CHECK_FALSE(ticket.syncPoint.has_value());

    // onSubmitted on an invalid ticket is a safe no-op.
    capture.onSubmitted(ticket, ar::rhi::SyncPoint{0u, 1u});
    CHECK_FALSE(ticket.submitted);
    CHECK_FALSE(ticket.syncPoint.has_value());

    // Simulate a live readback ticket handle to verify single-handoff SyncPoint immutability.
    ticket.readbackBuffer = ar::rhi::BufferHandle::make(1u, 1u);
    REQUIRE(ticket.valid());

    // Invalid SyncPoint is rejected without marking the ticket submitted.
    capture.onSubmitted(ticket, ar::rhi::SyncPoint{});
    CHECK_FALSE(ticket.submitted);
    CHECK_FALSE(ticket.syncPoint.has_value());

    // First valid SyncPoint binds once; a duplicate onSubmitted call must not overwrite it.
    const ar::rhi::SyncPoint firstPoint{0u, 42u};
    const ar::rhi::SyncPoint duplicatePoint{0u, 99u};
    capture.onSubmitted(ticket, firstPoint);
    REQUIRE(ticket.submitted);
    REQUIRE(ticket.syncPoint.has_value());
    CHECK(*ticket.syncPoint == firstPoint);

    capture.onSubmitted(ticket, duplicatePoint);
    CHECK(ticket.submitted);
    REQUIRE(ticket.syncPoint.has_value());
    CHECK(*ticket.syncPoint == firstPoint);
}

TEST_CASE(
    "CommandContext::computeDispatchGroupCount handles zero, multiples, odd extents, and "
    "UINT32_MAX without overflow",
    "[render-frame-capture]") {
    using ar::rhi::CommandContext;
    constexpr std::uint32_t kMax = (std::numeric_limits<std::uint32_t>::max)();
    CHECK(CommandContext::computeDispatchGroupCount(0u, 8u) == 0u);
    CHECK(CommandContext::computeDispatchGroupCount(16u, 0u) == 0u);
    CHECK(CommandContext::computeDispatchGroupCount(0u, 0u) == 0u);
    CHECK(CommandContext::computeDispatchGroupCount(1u, 1u) == 1u);
    CHECK(CommandContext::computeDispatchGroupCount(1u, 8u) == 1u);
    CHECK(CommandContext::computeDispatchGroupCount(8u, 8u) == 1u);
    CHECK(CommandContext::computeDispatchGroupCount(17u, 8u) == 3u);
    CHECK(CommandContext::computeDispatchGroupCount(9u, 8u) == 2u);
    CHECK(CommandContext::computeDispatchGroupCount(kMax, 1u) == kMax);
    CHECK(CommandContext::computeDispatchGroupCount(kMax, 8u) == (kMax / 8u) + 1u);
    CHECK(CommandContext::computeDispatchGroupCount(kMax, kMax) == 1u);
}

} // namespace
