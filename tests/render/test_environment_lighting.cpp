#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <numbers>

#include "assets/EnvironmentAsset.h"
#include "core/JobSystem.h"
#include "render/lighting/EnvironmentLighting.h"

TEST_CASE(
    "environment bake preserves constant radiance and cube layout",
    "[render-environment-lighting]") {
    using ar::render::EnvironmentPreset;
    const auto constant = ar::render::bakeEnvironmentLighting(EnvironmentPreset::Constant);
    REQUIRE(constant.diffuse.extent == 16);
    REQUIRE(constant.diffuse.texels.size() == 6 * 16 * 16);
    const auto checkConstant = [](const auto& mip) {
        for (const auto& texel : mip.texels) {
            REQUIRE(std::abs(texel[0] - 0.25F) < 1e-5F);
            REQUIRE(std::abs(texel[1] - 0.5F) < 1e-5F);
            REQUIRE(std::abs(texel[2] - 0.75F) < 1e-5F);
            REQUIRE(texel[3] == 1.F);
        }
    };
    checkConstant(constant.diffuse);
    for (std::size_t mip = 0; mip < constant.specular.size(); ++mip) {
        const auto extent = 16u >> mip;
        REQUIRE(constant.specular[mip].extent == extent);
        REQUIRE(constant.specular[mip].texels.size() == 6 * extent * extent);
        checkConstant(constant.specular[mip]);
    }
    REQUIRE(constant.brdf.size() == 32 * 32);
    for (const auto& sample : constant.brdf) {
        REQUIRE(std::isfinite(sample[0]));
        REQUIRE(std::isfinite(sample[1]));
        REQUIRE(sample[0] >= 0.F);
        REQUIRE(sample[1] >= 0.F);
        REQUIRE(sample[0] + sample[1] <= 1.001F);
    }

    const auto directional = ar::render::bakeEnvironmentLighting(EnvironmentPreset::Directional);
    const auto& sharp = directional.specular.front().texels;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto positive = (axis * 2) * 16 * 16 + 8 * 16 + 8;
        const auto negative = positive + 16 * 16;
        REQUIRE(sharp[positive][axis] > 0.99F);
        REQUIRE(sharp[negative][axis] < 0.01F);
        REQUIRE(directional.specular.back().texels[axis * 2][axis] < sharp[positive][axis]);
    }
    REQUIRE(sharp[8 * 16 + 2][2] > sharp[8 * 16 + 13][2]); // +X face points toward +Z on the left.
}

TEST_CASE(
    "HDR CPU IBL baker preserves constant radiance, 6-axis orientation/seams, roughness blur, "
    "determinism, and cancellation",
    "[render-environment-bake]") {
    using namespace ar::assets;
    using namespace ar::render;

    const auto makeEquirect =
        [](std::uint32_t w, std::uint32_t h, auto&& evaluateDir) -> DecodedEnvironment {
        DecodedEnvironment env{};
        env.width = w;
        env.height = h;
        env.sourceWidth = w;
        env.sourceHeight = h;
        env.contentIdentity = "synthetic-test-hdr";
        env.rgb.resize(static_cast<std::size_t>(w) * h * 3u);
        constexpr float kPi = std::numbers::pi_v<float>;
        for (std::uint32_t y = 0u; y < h; ++y) {
            const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(h);
            const float theta = v * kPi;
            const float sinTheta = std::sin(theta);
            const float dy = std::cos(theta);
            for (std::uint32_t x = 0u; x < w; ++x) {
                const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(w);
                const float phi = (u - 0.5F) * 2.F * kPi;
                const float dx = sinTheta * std::cos(phi);
                const float dz = sinTheta * std::sin(phi);
                const std::array<float, 3> rgb = evaluateDir(dx, dy, dz);
                const std::size_t idx =
                    (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 3u;
                env.rgb[idx] = rgb[0];
                env.rgb[idx + 1u] = rgb[1];
                env.rgb[idx + 2u] = rgb[2];
            }
        }
        return env;
    };

    SECTION("Constant HDR returns exact constant radiance across skybox, diffuse, and all mips") {
        const auto constantHdr = makeEquirect(
            32u, 16u, [](float, float, float) { return std::array{0.25F, 0.50F, 0.75F}; });
        EnvironmentBakeSettings settings{};
        settings.skyboxExtent = 16u;
        settings.diffuseExtent = 8u;
        settings.specularExtent = 16u;
        settings.specularMipCount = 5u;
        settings.diffuseSamples = 64u;
        settings.specularSamples = 64u;

        const auto baked = bakeEnvironment(constantHdr, settings);
        REQUIRE(baked.has_value());
        const auto checkAllConstant = [](const EnvironmentCubeMip& mip) {
            REQUIRE(mip.texels.size() == 6u * mip.extent * mip.extent);
            for (const auto& t : mip.texels) {
                REQUIRE(std::abs(t[0] - 0.25F) < 1e-3F);
                REQUIRE(std::abs(t[1] - 0.50F) < 1e-3F);
                REQUIRE(std::abs(t[2] - 0.75F) < 1e-3F);
                REQUIRE(t[3] == 1.F);
            }
        };
        checkAllConstant(baked->skybox);
        checkAllConstant(baked->diffuse);
        REQUIRE(baked->specular.size() == 5u);
        for (const auto& mip : baked->specular) {
            checkAllConstant(mip);
        }

        // Repeatability: bit-for-bit identical packed output.
        const auto baked2 = bakeEnvironment(constantHdr, settings);
        REQUIRE(baked2.has_value());
        const auto packed1 = packBakedEnvironment(*baked);
        const auto packed2 = packBakedEnvironment(*baked2);
        CHECK(packed1.bakeIdentity == packed2.bakeIdentity);
        CHECK(packed1.skybox == packed2.skybox);
        CHECK(packed1.diffuse == packed2.diffuse);
        CHECK(packed1.specular == packed2.specular);
        CHECK(packed1.brdf == packed2.brdf);
        const auto view = packed1.uploadView();
        CHECK(view.skyboxExtent == 16u);
        CHECK(view.diffuseExtent == 8u);
        CHECK(view.specularExtent == 16u);
        CHECK(view.specularMipCount == 5u);
        CHECK(view.brdfExtent == 32u);
    }

    SECTION("Six-axis colored HDR verifies Vulkan cubemap face orientation and cross-face seams") {
        // Assign distinct colors to the 6 dominant cardinal directions:
        // +X=(1,0,0), -X=(0,1,1), +Y=(0,1,0), -Y=(1,0,1), +Z=(0,0,1), -Z=(1,1,0).
        const auto axisHdr = makeEquirect(128u, 64u, [](float dx, float dy, float dz) {
            const float ax = std::abs(dx);
            const float ay = std::abs(dy);
            const float az = std::abs(dz);
            if (ax >= ay && ax >= az) {
                return dx >= 0.F ? std::array{1.F, 0.F, 0.F} : std::array{0.F, 1.F, 1.F};
            }
            if (ay >= ax && ay >= az) {
                return dy >= 0.F ? std::array{0.F, 1.F, 0.F} : std::array{1.F, 0.F, 1.F};
            }
            return dz >= 0.F ? std::array{0.F, 0.F, 1.F} : std::array{1.F, 1.F, 0.F};
        });
        EnvironmentBakeSettings settings{};
        settings.skyboxExtent = 32u;
        settings.diffuseExtent = 8u;
        settings.specularExtent = 16u;
        settings.specularMipCount = 5u;
        settings.diffuseSamples = 64u;
        settings.specularSamples = 64u;
        const auto baked = bakeEnvironment(axisHdr, settings);
        REQUIRE(baked.has_value());

        const auto faceCenter = [&](std::uint32_t face) {
            const std::uint32_t e = baked->skybox.extent;
            return baked->skybox.texels[face * e * e + (e / 2u) * e + (e / 2u)];
        };
        const auto px = faceCenter(0u);
        const auto nx = faceCenter(1u);
        const auto py = faceCenter(2u);
        const auto ny = faceCenter(3u);
        const auto pz = faceCenter(4u);
        const auto nz = faceCenter(5u);
        CHECK(px[0] > 0.95F);
        CHECK(px[1] < 0.05F);
        CHECK(nx[1] > 0.95F);
        CHECK(nx[2] > 0.95F);
        CHECK(py[1] > 0.95F);
        CHECK(py[0] < 0.05F);
        CHECK(ny[0] > 0.95F);
        CHECK(ny[2] > 0.95F);
        CHECK(pz[2] > 0.95F);
        CHECK(pz[0] < 0.05F);
        CHECK(nz[0] > 0.95F);
        CHECK(nz[1] > 0.95F);

        // Cross-face seam continuity: +X face left edge (x=0, +Z side) matches +Z face right edge
        // (x=e-1, +X side) on a smooth directional gradient.
        const auto smoothHdr = makeEquirect(64u, 32u, [](float dx, float dy, float dz) {
            return std::array{dx * 0.5F + 0.5F, dy * 0.5F + 0.5F, dz * 0.5F + 0.5F};
        });
        const auto smoothBaked = bakeEnvironment(smoothHdr, settings);
        REQUIRE(smoothBaked.has_value());
        const std::uint32_t e = smoothBaked->skybox.extent;
        const auto& pxLeft = smoothBaked->skybox.texels[0u * e * e + (e / 2u) * e + 0u];
        const auto& pzRight = smoothBaked->skybox.texels[4u * e * e + (e / 2u) * e + (e - 1u)];
        for (std::size_t c = 0u; c < 3u; ++c) {
            CHECK(std::abs(pxLeft[c] - pzRight[c]) < 0.08F);
        }
    }

    SECTION(
        "Roughness mip chain monotonically blurs an HDR hotspot and respects cancellation/budget") {
        const auto sunHdr = makeEquirect(128u, 64u, [](float dx, float dy, float dz) {
            // Bright HDR sun lobe centered at +X (1, 0, 0).
            const float cosAngle = dx;
            const float sun = cosAngle > 0.96F ? 40.0F : 0.2F;
            return std::array{sun, sun * 0.9F, 0.2F + 0.1F * std::max(0.F, dy + dz * 0.F)};
        });
        EnvironmentBakeSettings settings{};
        settings.skyboxExtent = 16u;
        settings.diffuseExtent = 8u;
        settings.specularExtent = 32u;
        settings.specularMipCount = 5u;
        settings.diffuseSamples = 128u;
        settings.specularSamples = 128u;

        const auto baked = bakeEnvironment(sunHdr, settings);
        REQUIRE(baked.has_value());
        const auto facePeakR = [](const EnvironmentCubeMip& mip, std::uint32_t face) {
            float peak = 0.F;
            const std::size_t faceCount = static_cast<std::size_t>(mip.extent) * mip.extent;
            for (std::size_t i = 0u; i < faceCount; ++i) {
                peak = std::max(peak, mip.texels[face * faceCount + i][0]);
            }
            return peak;
        };
        const float mip0Peak = facePeakR(baked->specular[0], 0u);
        const float mip2Peak = facePeakR(baked->specular[2], 0u);
        const float mip4Peak = facePeakR(baked->specular[4], 0u);
        CHECK(mip0Peak > 20.0F);
        CHECK(mip0Peak > mip2Peak);
        CHECK(mip2Peak > mip4Peak);
        CHECK(mip4Peak > 0.2F);

        // Pre-cancelled token aborts immediately.
        ar::core::CancelSource cancelSource;
        cancelSource.cancel();
        const auto cancelled = bakeEnvironment(sunHdr, settings, cancelSource.token());
        REQUIRE_FALSE(cancelled.has_value());
        CHECK(cancelled.error().category == ar::core::ErrorCategory::InvalidState);

        // Tiny byte budget is rejected before baking.
        settings.maxBakeBytes = 512u;
        const auto overBudget = bakeEnvironment(sunHdr, settings);
        REQUIRE_FALSE(overBudget.has_value());
        CHECK(overBudget.error().category == ar::core::ErrorCategory::InvalidArguments);
    }
}
