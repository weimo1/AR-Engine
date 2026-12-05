#include <array>
#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "render/FrameCapture.h"
#include "render/RenderPasses.h"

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
    capture.onSubmitted(ticket, ar::rhi::SyncPoint{});
    CHECK_FALSE(ticket.submitted);
    CHECK_FALSE(ticket.syncPoint.has_value());
}

TEST_CASE(
    "GpuDrivenDemoPass clamps per-call indirect draw count to device limits",
    "[render-frame-capture]") {
    using ar::render::GpuDrivenDemoPass;
    // Without multiDrawIndirect, Vulkan mandates drawCount <= 1 regardless of maxDrawIndirectCount.
    CHECK(GpuDrivenDemoPass::maxDrawsPerIndirectCall(false, 65536u) == 1u);
    CHECK(GpuDrivenDemoPass::maxDrawsPerIndirectCall(false, 0u) == 1u);
    // With multiDrawIndirect enabled, clamp <= 1 to 1 and preserve valid upper bounds.
    CHECK(GpuDrivenDemoPass::maxDrawsPerIndirectCall(true, 0u) == 1u);
    CHECK(GpuDrivenDemoPass::maxDrawsPerIndirectCall(true, 1u) == 1u);
    CHECK(GpuDrivenDemoPass::maxDrawsPerIndirectCall(true, 16u) == 16u);
    CHECK(GpuDrivenDemoPass::maxDrawsPerIndirectCall(true, 1024u) == 1024u);
}

} // namespace
