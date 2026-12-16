#include "render/lighting/EnvironmentLighting.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>

#include <glm/geometric.hpp>
#include <glm/gtc/packing.hpp>
#include <glm/vec3.hpp>

#include "assets/EnvironmentAsset.h"
#include "core/Profile.h"

namespace ar::render {
namespace {

constexpr std::uint32_t cubeExtent = 16;
constexpr std::uint32_t sampleCount = 128;

struct SamplePoint {
    float radial;
    float cosPhi;
    float sinPhi;
};

const auto samples = [] {
    std::array<SamplePoint, sampleCount> points{};
    for (std::uint32_t i = 0; i < sampleCount; ++i) {
        float radicalInverse = 0.F;
        float bitWeight = 0.5F;
        for (auto bits = i; bits != 0; bits >>= 1) {
            radicalInverse += static_cast<float>(bits & 1u) * bitWeight;
            bitWeight *= 0.5F;
        }
        const float phi = 2.F * std::numbers::pi_v<float> * radicalInverse;
        points[i] = {
            (static_cast<float>(i) + 0.5F) / static_cast<float>(sampleCount),
            std::cos(phi),
            std::sin(phi)};
    }
    return points;
}();

struct Basis {
    glm::vec3 normal;
    glm::vec3 tangent;
    glm::vec3 bitangent;

    explicit Basis(glm::vec3 direction) : normal(direction) {
        const glm::vec3 up =
            std::abs(normal.z) < 0.999F ? glm::vec3{0.F, 0.F, 1.F} : glm::vec3{1.F, 0.F, 0.F};
        tangent = glm::normalize(glm::cross(up, normal));
        bitangent = glm::cross(normal, tangent);
    }

    glm::vec3 direction(const SamplePoint& sample, float cosine) const {
        const float sine = std::sqrt(std::max(0.F, 1.F - cosine * cosine));
        return normal * cosine + (tangent * sample.cosPhi + bitangent * sample.sinPhi) * sine;
    }
};

glm::vec3 cubeDirection(std::uint32_t face, float u, float v) {
    const std::array<glm::vec3, 6> directions{{
        {1.F, -v, -u},
        {-1.F, -v, u},
        {u, 1.F, v},
        {u, -1.F, -v},
        {u, -v, 1.F},
        {-u, -v, -1.F},
    }};
    return glm::normalize(directions[face]);
}

glm::vec3 radiance(EnvironmentPreset preset, glm::vec3 direction) {
    if (preset == EnvironmentPreset::Constant) {
        return {0.25F, 0.5F, 0.75F};
    }
    return direction * 0.5F + glm::vec3{0.5F};
}

float ggxCosine(float radial, float alphaSquared) {
    return std::sqrt((1.F - radial) / (1.F - radial + alphaSquared * radial));
}

float smithG1(float cosine, float alphaSquared) {
    return 2.F * cosine /
           (cosine + std::sqrt(alphaSquared + (1.F - alphaSquared) * cosine * cosine));
}

glm::vec3 bakeDiffuse(EnvironmentPreset preset, glm::vec3 normal) {
    const Basis basis(normal);
    glm::vec3 total{0.F};
    for (const auto& sample : samples) {
        total += radiance(preset, basis.direction(sample, std::sqrt(1.F - sample.radial)));
    }
    return total / static_cast<float>(sampleCount);
}

glm::vec3 bakeSpecular(EnvironmentPreset preset, glm::vec3 normal, float roughness) {
    if (roughness == 0.F) {
        return radiance(preset, normal);
    }
    const float alpha = roughness * roughness;
    const Basis basis(normal);
    glm::vec3 total{0.F};
    float weight = 0.F;
    for (const auto& sample : samples) {
        const auto half = basis.direction(sample, ggxCosine(sample.radial, alpha * alpha));
        const auto light = glm::reflect(-normal, half);
        const float cosine = glm::dot(normal, light);
        if (cosine > 0.F) {
            total += radiance(preset, light) * cosine;
            weight += cosine;
        }
    }
    return total / weight;
}

std::array<float, 2> integrateBrdf(float nv, float roughness) {
    const glm::vec3 view{std::sqrt(1.F - nv * nv), 0.F, nv};
    const float alpha = std::max(roughness * roughness, 0.002F);
    const float alphaSquared = alpha * alpha;
    const float viewMask = smithG1(nv, alphaSquared);
    std::array<float, 2> total{};
    for (const auto& sample : samples) {
        const float nh = ggxCosine(sample.radial, alphaSquared);
        const float sine = std::sqrt(std::max(0.F, 1.F - nh * nh));
        const glm::vec3 half{sine * sample.cosPhi, sine * sample.sinPhi, nh};
        const float vh = glm::dot(view, half);
        const float nl = glm::reflect(-view, half).z;
        if (nl > 0.F && vh > 0.F) {
            const float visible = viewMask * smithG1(nl, alphaSquared) * vh / (nh * nv);
            const float factor = 1.F - std::min(vh, 1.F);
            const float squared = factor * factor;
            const float fresnel = squared * squared * factor;
            total[0] += (1.F - fresnel) * visible;
            total[1] += fresnel * visible;
        }
    }
    // Bound numerical overshoot at unit Fresnel for the finite sample sequence.
    const float normalization = std::max(static_cast<float>(sampleCount), total[0] + total[1]);
    return {total[0] / normalization, total[1] / normalization};
}

template <typename Evaluate> EnvironmentCubeMip bakeCube(std::uint32_t extent, Evaluate evaluate) {
    EnvironmentCubeMip result{extent, {}};
    result.texels.reserve(6u * extent * extent);
    const float scale = 2.F / static_cast<float>(extent);
    for (std::uint32_t face = 0; face < 6; ++face) {
        for (std::uint32_t y = 0; y < extent; ++y) {
            for (std::uint32_t x = 0; x < extent; ++x) {
                const auto normal = cubeDirection(
                    face,
                    (static_cast<float>(x) + 0.5F) * scale - 1.F,
                    (static_cast<float>(y) + 0.5F) * scale - 1.F);
                const auto rgb = evaluate(normal);
                result.texels.push_back({rgb.x, rgb.y, rgb.z, 1.F});
            }
        }
    }
    return result;
}

} // namespace

EnvironmentLightingData bakeEnvironmentLighting(EnvironmentPreset preset) {
    EnvironmentLightingData environment{};
    environment.diffuse =
        bakeCube(cubeExtent, [preset](auto normal) { return bakeDiffuse(preset, normal); });
    const auto lastMip = static_cast<float>(environment.specular.size() - 1);
    for (std::size_t mip = 0; mip < environment.specular.size(); ++mip) {
        const float roughness = static_cast<float>(mip) / lastMip;
        environment.specular[mip] = bakeCube(cubeExtent >> mip, [preset, roughness](auto normal) {
            return bakeSpecular(preset, normal, roughness);
        });
    }
    constexpr auto extent = EnvironmentLightingData::brdfExtent;
    environment.brdf.reserve(extent * extent);
    for (std::uint32_t y = 0; y < extent; ++y) {
        for (std::uint32_t x = 0; x < extent; ++x) {
            environment.brdf.push_back(integrateBrdf(
                (static_cast<float>(x) + 0.5F) / extent, (static_cast<float>(y) + 0.5F) / extent));
        }
    }
    return environment;
}

PackedEnvironmentLighting packEnvironmentLighting(const EnvironmentLightingData& environment) {
    PackedEnvironmentLighting packed;
    const auto append = [](auto& destination, const auto& texels) {
        if (!texels.empty()) {
            destination.reserve(destination.size() + texels.size() * texels.front().size());
        }
        for (const auto& texel : texels) {
            for (float channel : texel) {
                destination.push_back(glm::packHalf1x16(channel));
            }
        }
    };
    append(packed.diffuse, environment.diffuse.texels);
    for (const auto& mip : environment.specular) {
        append(packed.specular, mip.texels);
    }
    append(packed.brdf, environment.brdf);
    return packed;
}

namespace {

bool isPowerOfTwoU32(std::uint32_t value) noexcept {
    return value != 0u && (value & (value - 1u)) == 0u;
}

core::Error invalidBakeError(std::string message) {
    return core::Error{
        core::ErrorCategory::InvalidArguments,
        core::ErrorStage::Validation,
        std::move(message),
        std::nullopt};
}

core::Error cancelledBakeError() {
    return core::Error{
        core::ErrorCategory::InvalidState,
        core::ErrorStage::Capability,
        "environment bake cancelled",
        std::nullopt};
}

std::vector<SamplePoint> makeHammersleySamples(std::uint32_t count) {
    std::vector<SamplePoint> points;
    points.reserve(count);
    for (std::uint32_t i = 0u; i < count; ++i) {
        float radicalInverse = 0.F;
        float bitWeight = 0.5F;
        for (auto bits = i; bits != 0u; bits >>= 1u) {
            radicalInverse += static_cast<float>(bits & 1u) * bitWeight;
            bitWeight *= 0.5F;
        }
        const float phi = 2.F * std::numbers::pi_v<float> * radicalInverse;
        points.push_back(
            {(static_cast<float>(i) + 0.5F) / static_cast<float>(count),
             std::cos(phi),
             std::sin(phi)});
    }
    return points;
}

const std::vector<std::array<float, 2>>& cachedDefaultBrdfLut() {
    static const std::vector<std::array<float, 2>> kLut = [] {
        constexpr std::uint32_t extent = 32u;
        std::vector<std::array<float, 2>> out;
        out.reserve(static_cast<std::size_t>(extent) * extent);
        for (std::uint32_t y = 0u; y < extent; ++y) {
            for (std::uint32_t x = 0u; x < extent; ++x) {
                out.push_back(integrateBrdf(
                    (static_cast<float>(x) + 0.5F) / static_cast<float>(extent),
                    (static_cast<float>(y) + 0.5F) / static_cast<float>(extent)));
            }
        }
        return out;
    }();
    return kLut;
}

std::expected<void, core::Error> validateBakeSettings(const EnvironmentBakeSettings& s) {
    if (!isPowerOfTwoU32(s.skyboxExtent) || s.skyboxExtent < 16u || s.skyboxExtent > 1024u) {
        return std::unexpected(
            invalidBakeError("skyboxExtent must be a power of two in [16, 1024]"));
    }
    if (!isPowerOfTwoU32(s.diffuseExtent) || s.diffuseExtent < 8u || s.diffuseExtent > 128u) {
        return std::unexpected(
            invalidBakeError("diffuseExtent must be a power of two in [8, 128]"));
    }
    if (!isPowerOfTwoU32(s.specularExtent) || s.specularExtent < 16u || s.specularExtent > 256u) {
        return std::unexpected(
            invalidBakeError("specularExtent must be a power of two in [16, 256]"));
    }
    if (s.specularMipCount == 0u || s.specularMipCount > 8u ||
        (s.specularExtent >> (s.specularMipCount - 1u)) == 0u) {
        return std::unexpected(
            invalidBakeError("specularMipCount must be in [1, 8] and fit within specularExtent"));
    }
    if (s.diffuseSamples == 0u || s.diffuseSamples > 4096u || s.specularSamples == 0u ||
        s.specularSamples > 4096u) {
        return std::unexpected(
            invalidBakeError("diffuseSamples and specularSamples must be in [1, 4096]"));
    }
    if (!isPowerOfTwoU32(s.brdfExtent) || s.brdfExtent < 16u || s.brdfExtent > 256u) {
        return std::unexpected(invalidBakeError("brdfExtent must be a power of two in [16, 256]"));
    }
    std::uint64_t totalBytes =
        6u * static_cast<std::uint64_t>(s.skyboxExtent) * s.skyboxExtent * sizeof(float) * 4u +
        6u * static_cast<std::uint64_t>(s.diffuseExtent) * s.diffuseExtent * sizeof(float) * 4u +
        static_cast<std::uint64_t>(s.brdfExtent) * s.brdfExtent * sizeof(float) * 2u;
    for (std::uint32_t mip = 0u; mip < s.specularMipCount; ++mip) {
        const std::uint64_t e = s.specularExtent >> mip;
        totalBytes += 6u * e * e * sizeof(float) * 4u;
    }
    if (totalBytes > s.maxBakeBytes) {
        return std::unexpected(invalidBakeError(
            "environment bake output (" + std::to_string(totalBytes) +
            " B) exceeds maxBakeBytes (" + std::to_string(s.maxBakeBytes) + " B)"));
    }
    return {};
}

glm::vec3
sampleEquirectangular(const assets::DecodedEnvironment& env, const glm::vec3& direction) noexcept {
    const float dx = direction.x;
    const float dy = std::clamp(direction.y, -1.F, 1.F);
    const float dz = direction.z;
    constexpr float kTwoPi = 2.F * std::numbers::pi_v<float>;
    constexpr float kPi = std::numbers::pi_v<float>;
    float u = std::atan2(dz, dx) / kTwoPi + 0.5F;
    u -= std::floor(u);
    const float v = std::acos(dy) / kPi;

    const auto w = static_cast<int>(env.width);
    const auto h = static_cast<int>(env.height);
    const float fx = u * static_cast<float>(w) - 0.5F;
    const float fy = v * static_cast<float>(h) - 0.5F;
    const int x0 = static_cast<int>(std::floor(fx));
    const int y0 = static_cast<int>(std::floor(fy));
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);

    const auto wrapX = [w](int x) noexcept {
        int m = x % w;
        return m < 0 ? m + w : m;
    };
    const auto clampY = [h](int y) noexcept { return std::clamp(y, 0, h - 1); };

    const int ix0 = wrapX(x0);
    const int ix1 = wrapX(x0 + 1);
    const int iy0 = clampY(y0);
    const int iy1 = clampY(y0 + 1);

    const auto fetch = [&](int x, int y) noexcept -> glm::vec3 {
        const std::size_t idx =
            (static_cast<std::size_t>(y) * env.width + static_cast<std::size_t>(x)) * 3u;
        return {env.rgb[idx], env.rgb[idx + 1u], env.rgb[idx + 2u]};
    };
    const glm::vec3 c00 = fetch(ix0, iy0);
    const glm::vec3 c10 = fetch(ix1, iy0);
    const glm::vec3 c01 = fetch(ix0, iy1);
    const glm::vec3 c11 = fetch(ix1, iy1);
    const glm::vec3 top = c00 * (1.F - tx) + c10 * tx;
    const glm::vec3 bottom = c01 * (1.F - tx) + c11 * tx;
    return top * (1.F - ty) + bottom * ty;
}

template <typename SampleRadiance>
std::expected<EnvironmentCubeMip, core::Error> bakeCubeCancelable(
    std::uint32_t extent, SampleRadiance&& evaluate, const core::CancelToken& cancel) {
    EnvironmentCubeMip result{extent, {}};
    result.texels.reserve(static_cast<std::size_t>(6u) * extent * extent);
    const float scale = 2.F / static_cast<float>(extent);
    for (std::uint32_t face = 0u; face < 6u; ++face) {
        for (std::uint32_t y = 0u; y < extent; ++y) {
            if (cancel.cancelled()) {
                return std::unexpected(cancelledBakeError());
            }
            const float v = (static_cast<float>(y) + 0.5F) * scale - 1.F;
            for (std::uint32_t x = 0u; x < extent; ++x) {
                const float u = (static_cast<float>(x) + 0.5F) * scale - 1.F;
                const glm::vec3 dir = cubeDirection(face, u, v);
                const glm::vec3 rgb = evaluate(dir);
                result.texels.push_back({rgb.x, rgb.y, rgb.z, 1.F});
            }
        }
    }
    return result;
}

template <typename SampleRadiance>
std::expected<BakedEnvironment, core::Error> bakeFromRadiance(
    std::string sourceIdentity,
    SampleRadiance&& sampleRadiance,
    const EnvironmentBakeSettings& settings,
    const core::CancelToken& cancel) {
    AR_PROFILE_SCOPE_N("Environment.Bake");
    if (auto valid = validateBakeSettings(settings); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    if (cancel.cancelled()) {
        return std::unexpected(cancelledBakeError());
    }

    const std::vector<SamplePoint> diffusePts = makeHammersleySamples(settings.diffuseSamples);
    const std::vector<SamplePoint> specularPts = makeHammersleySamples(settings.specularSamples);
    const float invDiffuseCount = 1.F / static_cast<float>(diffusePts.size());

    auto skybox = bakeCubeCancelable(
        settings.skyboxExtent, [&](const glm::vec3& dir) { return sampleRadiance(dir); }, cancel);
    if (!skybox) {
        return std::unexpected(std::move(skybox.error()));
    }

    auto diffuse = bakeCubeCancelable(
        settings.diffuseExtent,
        [&](const glm::vec3& normal) {
            const Basis basis(normal);
            glm::vec3 total{0.F};
            for (const auto& pt : diffusePts) {
                total += sampleRadiance(basis.direction(pt, std::sqrt(1.F - pt.radial)));
            }
            return total * invDiffuseCount;
        },
        cancel);
    if (!diffuse) {
        return std::unexpected(std::move(diffuse.error()));
    }

    std::vector<EnvironmentCubeMip> specularMips;
    specularMips.reserve(settings.specularMipCount);
    const float lastMip =
        settings.specularMipCount > 1u ? static_cast<float>(settings.specularMipCount - 1u) : 1.F;
    for (std::uint32_t mip = 0u; mip < settings.specularMipCount; ++mip) {
        const float roughness =
            settings.specularMipCount > 1u ? (static_cast<float>(mip) / lastMip) : 0.F;
        auto bakedMip = bakeCubeCancelable(
            settings.specularExtent >> mip,
            [&](const glm::vec3& normal) {
                if (roughness == 0.F) {
                    return sampleRadiance(normal);
                }
                const float alpha = std::max(roughness * roughness, 0.002F);
                const float alphaSq = alpha * alpha;
                const Basis basis(normal);
                glm::vec3 total{0.F};
                float weight = 0.F;
                for (const auto& pt : specularPts) {
                    const glm::vec3 half = basis.direction(pt, ggxCosine(pt.radial, alphaSq));
                    const glm::vec3 light = glm::reflect(-normal, half);
                    const float nl = glm::dot(normal, light);
                    if (nl > 0.F) {
                        total += sampleRadiance(light) * nl;
                        weight += nl;
                    }
                }
                return weight > 0.F ? (total / weight) : sampleRadiance(normal);
            },
            cancel);
        if (!bakedMip) {
            return std::unexpected(std::move(bakedMip.error()));
        }
        specularMips.push_back(std::move(*bakedMip));
    }

    if (cancel.cancelled()) {
        return std::unexpected(cancelledBakeError());
    }

    std::vector<std::array<float, 2>> brdf;
    if (settings.brdfExtent == 32u) {
        brdf = cachedDefaultBrdfLut();
    } else {
        brdf.reserve(static_cast<std::size_t>(settings.brdfExtent) * settings.brdfExtent);
        for (std::uint32_t y = 0u; y < settings.brdfExtent; ++y) {
            if (cancel.cancelled()) {
                return std::unexpected(cancelledBakeError());
            }
            for (std::uint32_t x = 0u; x < settings.brdfExtent; ++x) {
                brdf.push_back(integrateBrdf(
                    (static_cast<float>(x) + 0.5F) / static_cast<float>(settings.brdfExtent),
                    (static_cast<float>(y) + 0.5F) / static_cast<float>(settings.brdfExtent)));
            }
        }
    }

    BakedEnvironment out{};
    out.sourceIdentity = std::move(sourceIdentity);
    out.bakeIdentity =
        "v" + std::to_string(kEnvironmentBakeAlgorithmVersion) + ":" + out.sourceIdentity + ":sky" +
        std::to_string(settings.skyboxExtent) + ":diff" + std::to_string(settings.diffuseExtent) +
        "x" + std::to_string(settings.diffuseSamples) + ":spec" +
        std::to_string(settings.specularExtent) + "m" + std::to_string(settings.specularMipCount) +
        "x" + std::to_string(settings.specularSamples) + ":brdf" +
        std::to_string(settings.brdfExtent);
    out.skyboxExtent = settings.skyboxExtent;
    out.diffuseExtent = settings.diffuseExtent;
    out.specularExtent = settings.specularExtent;
    out.specularMipCount = settings.specularMipCount;
    out.brdfExtent = settings.brdfExtent;
    out.skybox = std::move(*skybox);
    out.diffuse = std::move(*diffuse);
    out.specular = std::move(specularMips);
    out.brdf = std::move(brdf);
    return out;
}

} // namespace

std::expected<BakedEnvironment, core::Error> bakeEnvironment(
    const assets::DecodedEnvironment& decoded,
    const EnvironmentBakeSettings& settings,
    const core::CancelToken& cancel) {
    if (decoded.width == 0u || decoded.height == 0u) {
        return std::unexpected(invalidBakeError("decoded HDR environment has zero dimensions"));
    }
    const std::uint64_t expected = static_cast<std::uint64_t>(decoded.width) * decoded.height * 3u;
    if (expected != decoded.rgb.size()) {
        return std::unexpected(
            invalidBakeError("decoded HDR RGB buffer size does not match dimensions"));
    }
    for (float v : decoded.rgb) {
        if (!std::isfinite(v) || v < 0.F) {
            return std::unexpected(
                invalidBakeError("decoded HDR contains non-finite or negative radiance"));
        }
    }
    const std::string identity =
        decoded.contentIdentity.empty() ? "hdr-unnamed" : decoded.contentIdentity;
    return bakeFromRadiance(
        identity,
        [&](const glm::vec3& dir) { return sampleEquirectangular(decoded, dir); },
        settings,
        cancel);
}

std::expected<BakedEnvironment, core::Error> bakePresetEnvironment(
    EnvironmentPreset preset,
    const EnvironmentBakeSettings& settings,
    const core::CancelToken& cancel) {
    const std::string identity =
        preset == EnvironmentPreset::Constant ? "preset:constant" : "preset:directional";
    return bakeFromRadiance(
        identity,
        [preset](const glm::vec3& dir) { return radiance(preset, dir); },
        settings,
        cancel);
}

PackedBakedEnvironment packBakedEnvironment(const BakedEnvironment& baked) {
    PackedBakedEnvironment packed{};
    packed.bakeIdentity = baked.bakeIdentity;
    packed.skyboxExtent = baked.skyboxExtent;
    packed.diffuseExtent = baked.diffuseExtent;
    packed.specularExtent = baked.specularExtent;
    packed.specularMipCount = baked.specularMipCount;
    packed.brdfExtent = baked.brdfExtent;

    const auto append = [](auto& destination, const auto& texels) {
        if (!texels.empty()) {
            destination.reserve(destination.size() + texels.size() * texels.front().size());
        }
        for (const auto& texel : texels) {
            for (float channel : texel) {
                const float clamped =
                    std::isfinite(channel) ? std::clamp(channel, 0.F, 65504.F) : 0.F;
                destination.push_back(glm::packHalf1x16(clamped));
            }
        }
    };

    append(packed.skybox, baked.skybox.texels);
    append(packed.diffuse, baked.diffuse.texels);
    for (const auto& mip : baked.specular) {
        append(packed.specular, mip.texels);
    }
    append(packed.brdf, baked.brdf);
    return packed;
}

} // namespace ar::render
