#include "render/lighting/DirectionalShadow.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/geometric.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include "assets/StaticAssetCache.h"

namespace ar::render {
namespace {

bool allFinite(std::span<const float> values) noexcept {
    return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
}

bool allFiniteMat4(const glm::mat4& mat) noexcept {
    return allFinite(std::span<const float, 16>{glm::value_ptr(mat), 16u});
}

bool allFiniteDMat4(const glm::dmat4& mat) noexcept {
    const double* data = glm::value_ptr(mat);
    for (std::size_t i = 0u; i < 16u; ++i) {
        if (!std::isfinite(data[i])) {
            return false;
        }
    }
    return true;
}

void copyDMat4ToFloatArray(const glm::dmat4& src, std::array<float, 16>& dst) noexcept {
    const double* data = glm::value_ptr(src);
    for (std::size_t i = 0u; i < 16u; ++i) {
        dst[i] = static_cast<float>(data[i]);
    }
}

core::Error invalidArg(const char* message) {
    return core::Error{
        core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message, {}};
}

std::expected<glm::dvec3, core::Error>
normalizeDirectionDouble(const std::array<float, 3>& direction) {
    if (!allFinite(direction)) {
        return std::unexpected(invalidArg("directional light direction must be finite"));
    }
    const double lengthSquared = static_cast<double>(direction[0]) * direction[0] +
                                 static_cast<double>(direction[1]) * direction[1] +
                                 static_cast<double>(direction[2]) * direction[2];
    if (!std::isfinite(lengthSquared) || lengthSquared <= 1e-12) {
        return std::unexpected(invalidArg("directional light direction must be non-zero"));
    }
    const double invLength = 1.0 / std::sqrt(lengthSquared);
    return glm::dvec3{
        static_cast<double>(direction[0]) * invLength,
        static_cast<double>(direction[1]) * invLength,
        static_cast<double>(direction[2]) * invLength,
    };
}

std::expected<glm::vec3, core::Error> normalizeDirection(const std::array<float, 3>& direction) {
    auto d = normalizeDirectionDouble(direction);
    if (!d) {
        return std::unexpected(std::move(d.error()));
    }
    return glm::vec3{
        static_cast<float>(d->x),
        static_cast<float>(d->y),
        static_cast<float>(d->z),
    };
}

} // namespace

DirectionalLight defaultDirectionalLight() noexcept {
    constexpr double dx = -0.4;
    constexpr double dy = -0.85;
    constexpr double dz = -0.35;
    const double inv = 1.0 / std::sqrt(dx * dx + dy * dy + dz * dz);
    return DirectionalLight{
        {static_cast<float>(dx * inv), static_cast<float>(dy * inv), static_cast<float>(dz * inv)},
        {1.F, 1.F, 1.F},
        6.0F,
        true,
    };
}

std::expected<void, core::Error> validateDirectionalLight(const DirectionalLight& light) {
    if (auto normalized = normalizeDirection(light.direction); !normalized) {
        return std::unexpected(std::move(normalized.error()));
    }
    if (!allFinite(light.color) ||
        std::ranges::any_of(light.color, [](float channel) { return channel < 0.F; })) {
        return std::unexpected(
            invalidArg("directional light color components must be finite and non-negative"));
    }
    if (!std::isfinite(light.intensity) || light.intensity < 0.F) {
        return std::unexpected(
            invalidArg("directional light intensity must be finite and non-negative"));
    }
    return {};
}

std::expected<EffectiveDirectionalLight, core::Error> resolveDirectionalLight(
    const std::optional<DirectionalLight>& sceneLight, bool shadowPipelineEnabled) {
    if (!sceneLight) {
        if (!shadowPipelineEnabled) {
            return EffectiveDirectionalLight{
                true,
                {0.F, 0.F, -1.F},
                {1.F, 1.F, 1.F},
                6.0F,
                false,
            };
        }
        const DirectionalLight fallback = defaultDirectionalLight();
        return EffectiveDirectionalLight{
            false,
            fallback.direction,
            fallback.color,
            fallback.intensity,
            true,
        };
    }

    if (auto valid = validateDirectionalLight(*sceneLight); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    const auto normalized = normalizeDirection(sceneLight->direction);
    if (!normalized) {
        return std::unexpected(std::move(normalized.error()));
    }
    return EffectiveDirectionalLight{
        false,
        {normalized->x, normalized->y, normalized->z},
        sceneLight->color,
        sceneLight->intensity,
        shadowPipelineEnabled && sceneLight->castShadows,
    };
}

std::expected<SceneWorldBounds, core::Error>
computeSceneWorldBounds(const StaticRenderInput& input) {
    if (input.draws.empty()) {
        return SceneWorldBounds{{-1.F, -1.F, -1.F}, {1.F, 1.F, 1.F}};
    }

    glm::vec3 worldMin(std::numeric_limits<float>::infinity());
    glm::vec3 worldMax(-std::numeric_limits<float>::infinity());
    bool anyVertex = false;

    for (const auto& draw : input.draws) {
        if (!draw.mesh || draw.mesh->vertices.empty()) {
            return std::unexpected(invalidArg("scene draw requires a non-empty static mesh"));
        }
        if (!allFinite(draw.modelMatrix)) {
            return std::unexpected(invalidArg("scene draw model matrix must be finite"));
        }
        glm::vec3 localMin(std::numeric_limits<float>::infinity());
        glm::vec3 localMax(-std::numeric_limits<float>::infinity());
        for (const auto& vertex : draw.mesh->vertices) {
            if (!allFinite(vertex.position)) {
                return std::unexpected(invalidArg("static mesh vertex position must be finite"));
            }
            const glm::vec3 p(vertex.position[0], vertex.position[1], vertex.position[2]);
            localMin = glm::min(localMin, p);
            localMax = glm::max(localMax, p);
        }
        const glm::mat4 model = glm::make_mat4(draw.modelMatrix.data());
        for (int mask = 0; mask < 8; ++mask) {
            const glm::vec4 corner(
                (mask & 1) ? localMax.x : localMin.x,
                (mask & 2) ? localMax.y : localMin.y,
                (mask & 4) ? localMax.z : localMin.z,
                1.F);
            const glm::vec4 transformed = model * corner;
            if (!std::isfinite(transformed.x) || !std::isfinite(transformed.y) ||
                !std::isfinite(transformed.z)) {
                return std::unexpected(invalidArg("transformed scene bounds must be finite"));
            }
            const glm::vec3 point(transformed.x, transformed.y, transformed.z);
            worldMin = glm::min(worldMin, point);
            worldMax = glm::max(worldMax, point);
            anyVertex = true;
        }
    }

    if (!anyVertex) {
        return SceneWorldBounds{{-1.F, -1.F, -1.F}, {1.F, 1.F, 1.F}};
    }
    return SceneWorldBounds{
        {worldMin.x, worldMin.y, worldMin.z},
        {worldMax.x, worldMax.y, worldMax.z},
    };
}

std::expected<DirectionalShadowView, core::Error> buildDirectionalShadowView(
    const SceneWorldBounds& bounds,
    const DirectionalLight& light,
    const DirectionalShadowConfig& config) {
    if (!allFinite(bounds.min) || !allFinite(bounds.max)) {
        return std::unexpected(invalidArg("scene world bounds must be finite"));
    }
    for (std::size_t axis = 0; axis < 3u; ++axis) {
        if (bounds.min[axis] > bounds.max[axis]) {
            return std::unexpected(invalidArg("scene world bounds min must not exceed max"));
        }
    }
    if (auto valid = validateDirectionalLight(light); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    if (config.resolution < kMinShadowResolution || config.resolution > kMaxShadowResolution) {
        return std::unexpected(invalidArg("shadow map resolution must be within [64, 4096]"));
    }
    if (!std::isfinite(config.normalBias) || config.normalBias < 0.F ||
        !std::isfinite(config.depthBias) || config.depthBias < 0.F ||
        !std::isfinite(config.pcfRadiusTexels) || config.pcfRadiusTexels < 0.F) {
        return std::unexpected(
            invalidArg("shadow bias and PCF radius parameters must be finite and non-negative"));
    }

    const auto forwardResult = normalizeDirection(light.direction);
    if (!forwardResult) {
        return std::unexpected(std::move(forwardResult.error()));
    }
    const glm::vec3 forward = *forwardResult;
    const glm::vec3 bMin(bounds.min[0], bounds.min[1], bounds.min[2]);
    const glm::vec3 bMax(bounds.max[0], bounds.max[1], bounds.max[2]);
    const glm::vec3 center = 0.5F * (bMin + bMax);
    const glm::vec3 extent = bMax - bMin;
    const float maxExtent = std::max({extent.x, extent.y, extent.z});
    const float radius = std::max(0.5F * glm::length(extent), 0.5F);
    const glm::vec3 upRef = std::abs(glm::dot(forward, glm::vec3(0.F, 1.F, 0.F))) > 0.99F
                                ? glm::vec3(0.F, 0.F, -1.F)
                                : glm::vec3(0.F, 1.F, 0.F);
    const glm::vec3 lightEye = center - forward * (2.0F * radius);
    const glm::mat4 lightView = glm::lookAtRH(lightEye, center, upRef);

    float minX = std::numeric_limits<float>::infinity();
    float maxX = -std::numeric_limits<float>::infinity();
    float minY = std::numeric_limits<float>::infinity();
    float maxY = -std::numeric_limits<float>::infinity();
    float minZ = std::numeric_limits<float>::infinity();
    float maxZ = -std::numeric_limits<float>::infinity();
    for (int mask = 0; mask < 8; ++mask) {
        const glm::vec4 corner(
            (mask & 1) ? bMax.x : bMin.x,
            (mask & 2) ? bMax.y : bMin.y,
            (mask & 4) ? bMax.z : bMin.z,
            1.F);
        const glm::vec4 viewCorner = lightView * corner;
        minX = std::min(minX, viewCorner.x);
        maxX = std::max(maxX, viewCorner.x);
        minY = std::min(minY, viewCorner.y);
        maxY = std::max(maxY, viewCorner.y);
        minZ = std::min(minZ, viewCorner.z);
        maxZ = std::max(maxZ, viewCorner.z);
    }

    const float margin = std::max(0.25F, 0.05F * maxExtent);
    const float left = minX - margin;
    const float right = maxX + margin;
    const float bottom = minY - margin;
    const float top = maxY + margin;
    const float zNear = std::max(0.1F, -maxZ - margin);
    const float zFar = std::max(zNear + 0.1F, -minZ + margin);

    const glm::mat4 lightProj = glm::orthoRH_ZO(left, right, bottom, top, zNear, zFar);
    const glm::mat4 lightViewProj = lightProj * lightView;

    DirectionalShadowView result{};
    std::copy_n(glm::value_ptr(lightView), result.lightView.size(), result.lightView.begin());
    std::copy_n(glm::value_ptr(lightProj), result.lightProj.size(), result.lightProj.begin());
    std::copy_n(
        glm::value_ptr(lightViewProj), result.lightViewProj.size(), result.lightViewProj.begin());
    result.lightEye = {lightEye.x, lightEye.y, lightEye.z};
    result.zNear = zNear;
    result.zFar = zFar;
    result.resolution = config.resolution;
    result.normalBias = config.normalBias;
    result.depthBias = config.depthBias;
    result.pcfRadiusTexels = config.pcfRadiusTexels;

    if (!allFinite(result.lightView) || !allFinite(result.lightProj) ||
        !allFinite(result.lightViewProj) || !allFinite(result.lightEye) ||
        !std::isfinite(result.zNear) || !std::isfinite(result.zFar)) {
        return std::unexpected(
            invalidArg("directional shadow parameters produced non-finite matrices"));
    }
    return result;
}

std::expected<void, core::Error> CascadeBuilder::validateConfig(const CascadeShadowConfig& config) {
    if (config.cascadeCount < 1u || config.cascadeCount > kMaxShadowCascades) {
        return std::unexpected(invalidArg("cascadeCount must be within [1, 4]"));
    }
    if (config.resolution < kMinShadowResolution || config.resolution > kMaxShadowResolution) {
        return std::unexpected(invalidArg("cascade shadow resolution must be within [64, 4096]"));
    }
    if (!std::isfinite(config.maxShadowDistance) || !(config.maxShadowDistance > 0.F) ||
        config.maxShadowDistance > 10000.F) {
        return std::unexpected(
            invalidArg("maxShadowDistance must be finite and within (0, 10000]"));
    }
    if (!std::isfinite(config.splitLambda) || config.splitLambda < 0.F ||
        config.splitLambda > 1.F) {
        return std::unexpected(invalidArg("splitLambda must be finite and within [0, 1]"));
    }
    if (!std::isfinite(config.cascadeBlendFraction) || config.cascadeBlendFraction < 0.F ||
        config.cascadeBlendFraction > 0.5F) {
        return std::unexpected(
            invalidArg("cascadeBlendFraction must be finite and within [0, 0.5]"));
    }
    if (!std::isfinite(config.farFadeFraction) || config.farFadeFraction < 0.F ||
        config.farFadeFraction > 0.5F) {
        return std::unexpected(invalidArg("farFadeFraction must be finite and within [0, 0.5]"));
    }
    if (!std::isfinite(config.normalBiasTexels) || config.normalBiasTexels < 0.F ||
        !std::isfinite(config.depthBias) || config.depthBias < 0.F ||
        !std::isfinite(config.pcfRadiusTexels) || config.pcfRadiusTexels < 0.F) {
        return std::unexpected(
            invalidArg("cascade shadow bias and PCF parameters must be finite and non-negative"));
    }
    return {};
}

std::expected<std::array<float, kMaxShadowCascades>, core::Error>
CascadeBuilder::computePracticalSplits(
    float cameraNear,
    float cameraFar,
    float maxShadowDistance,
    float splitLambda,
    std::uint32_t cascadeCount) {
    if (!std::isfinite(cameraNear) || !std::isfinite(cameraFar) || !(cameraNear > 0.F) ||
        !(cameraFar > cameraNear)) {
        return std::unexpected(invalidArg("camera clip planes require 0 < near < far"));
    }
    if (!std::isfinite(maxShadowDistance) || !(maxShadowDistance > 0.F)) {
        return std::unexpected(
            invalidArg("maxShadowDistance must be finite and strictly positive"));
    }
    if (!std::isfinite(splitLambda) || splitLambda < 0.F || splitLambda > 1.F) {
        return std::unexpected(invalidArg("splitLambda must be finite and within [0, 1]"));
    }
    if (cascadeCount < 1u || cascadeCount > kMaxShadowCascades) {
        return std::unexpected(invalidArg("cascadeCount must be within [1, 4]"));
    }

    const double nearZ = static_cast<double>(cameraNear);
    const double farZ = static_cast<double>(cameraFar);
    const double minEffectiveFar = std::min(farZ, nearZ + std::max(1e-4, 0.01 * (farZ - nearZ)));
    const double effectiveFar =
        std::clamp(static_cast<double>(maxShadowDistance), minEffectiveFar, farZ);
    const double ratio = effectiveFar / nearZ;
    const double range = effectiveFar - nearZ;
    const double lambda = static_cast<double>(splitLambda);

    std::array<float, kMaxShadowCascades> splits{};
    double prevSplit = nearZ;
    for (std::uint32_t i = 0u; i < cascadeCount; ++i) {
        const double p = static_cast<double>(i + 1u) / static_cast<double>(cascadeCount);
        const double uniformSplit = nearZ + range * p;
        const double logSplit = nearZ * std::pow(ratio, p);
        double split = uniformSplit + lambda * (logSplit - uniformSplit);
        if (i + 1u == cascadeCount) {
            split = effectiveFar;
        }
        if (!(split > prevSplit)) {
            return std::unexpected(
                invalidArg("practical cascade splits are not strictly monotonic"));
        }
        splits[i] = static_cast<float>(split);
        prevSplit = split;
    }
    for (std::uint32_t i = cascadeCount; i < kMaxShadowCascades; ++i) {
        splits[i] = splits[cascadeCount - 1u];
    }
    return splits;
}

std::expected<CascadeShadowSet, core::Error> CascadeBuilder::build(
    const CameraData& camera,
    const DirectionalLight& light,
    const CascadeShadowConfig& config,
    const std::optional<SceneWorldBounds>& sceneBounds) {
    if (auto ok = validateConfig(config); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = validateDirectionalLight(light); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!std::isfinite(camera.nearPlane) || !std::isfinite(camera.farPlane) ||
        !(camera.nearPlane > 0.F) || !(camera.farPlane > camera.nearPlane)) {
        return std::unexpected(invalidArg("camera clip planes require 0 < near < far"));
    }

    const glm::mat4 unjitteredProj = camera.effectiveUnjitteredProj();
    if (!allFiniteMat4(camera.view) || !allFiniteMat4(unjitteredProj)) {
        return std::unexpected(invalidArg("camera view and unjittered projection must be finite"));
    }

    const glm::dmat4 viewD(camera.view);
    const glm::dmat4 projD(unjitteredProj);
    const double viewDet = glm::determinant(viewD);
    const double projDet = glm::determinant(projD);
    if (!std::isfinite(viewDet) || std::abs(viewDet) <= 1e-12 || !std::isfinite(projDet) ||
        std::abs(projDet) <= 1e-12) {
        return std::unexpected(
            invalidArg("camera view and unjittered projection must be invertible"));
    }
    const glm::dmat4 invView = glm::inverse(viewD);
    const glm::dmat4 invProj = glm::inverse(projD);
    if (!allFiniteDMat4(invView) || !allFiniteDMat4(invProj)) {
        return std::unexpected(invalidArg("camera inverse matrices must be finite"));
    }

    if (sceneBounds.has_value()) {
        if (!allFinite(sceneBounds->min) || !allFinite(sceneBounds->max)) {
            return std::unexpected(invalidArg("scene world bounds must be finite"));
        }
        for (std::size_t axis = 0u; axis < 3u; ++axis) {
            if (sceneBounds->min[axis] > sceneBounds->max[axis]) {
                return std::unexpected(invalidArg("scene world bounds min must not exceed max"));
            }
        }
    }

    auto forwardResult = normalizeDirectionDouble(light.direction);
    if (!forwardResult) {
        return std::unexpected(std::move(forwardResult.error()));
    }
    const glm::dvec3 forward = *forwardResult;

    auto splitsResult = computePracticalSplits(
        camera.nearPlane,
        camera.farPlane,
        config.maxShadowDistance,
        config.splitLambda,
        config.cascadeCount);
    if (!splitsResult) {
        return std::unexpected(std::move(splitsResult.error()));
    }
    const auto splits = *splitsResult;

    // Reconstruct the 4 view-space corner rays using the UNJITTERED projection only, so TAA
    // sub-pixel Halton jitter never perturbs cascade frustum corners or matrices.
    const double zNearNdc = camera.reverseZ ? 1.0 : 0.0;
    const double zFarNdc = camera.reverseZ ? 0.0 : 1.0;
    constexpr std::array<std::array<double, 2>, 4> kNdcXy{{
        {-1.0, -1.0},
        {1.0, -1.0},
        {-1.0, 1.0},
        {1.0, 1.0},
    }};
    std::array<glm::dvec3, 4> nearCornersView{};
    std::array<glm::dvec3, 4> farCornersView{};
    for (std::size_t k = 0u; k < 4u; ++k) {
        const glm::dvec4 nh = invProj * glm::dvec4(kNdcXy[k][0], kNdcXy[k][1], zNearNdc, 1.0);
        const glm::dvec4 fh = invProj * glm::dvec4(kNdcXy[k][0], kNdcXy[k][1], zFarNdc, 1.0);
        if (!std::isfinite(nh.w) || std::abs(nh.w) <= 1e-12 || !std::isfinite(fh.w) ||
            std::abs(fh.w) <= 1e-12) {
            return std::unexpected(invalidArg("unjittered projection produced degenerate frustum"));
        }
        nearCornersView[k] = glm::dvec3(nh) / nh.w;
        farCornersView[k] = glm::dvec3(fh) / fh.w;
        if (!std::isfinite(nearCornersView[k].x) || !std::isfinite(nearCornersView[k].y) ||
            !std::isfinite(nearCornersView[k].z) || !std::isfinite(farCornersView[k].x) ||
            !std::isfinite(farCornersView[k].y) || !std::isfinite(farCornersView[k].z) ||
            !(nearCornersView[k].z < 0.0) || !(farCornersView[k].z < nearCornersView[k].z)) {
            return std::unexpected(
                invalidArg("unjittered projection does not form a valid -Z frustum"));
        }
    }

    // World-origin-anchored orthonormal light basis (pure rotation, independent of camera pose).
    const glm::dvec3 upRef = std::abs(glm::dot(forward, glm::dvec3(0.0, 1.0, 0.0))) > 0.99
                                 ? glm::dvec3(0.0, 0.0, -1.0)
                                 : glm::dvec3(0.0, 1.0, 0.0);
    const glm::dmat4 lightBasisView = glm::lookAtRH(glm::dvec3(0.0), forward, upRef);
    const glm::dmat4 invLightBasisView = glm::transpose(lightBasisView);

    bool hasSceneBoundsLS = false;
    double sceneMaxZ_LS = -std::numeric_limits<double>::infinity();
    if (sceneBounds.has_value()) {
        for (int mask = 0; mask < 8; ++mask) {
            const glm::dvec4 corner(
                (mask & 1) ? static_cast<double>(sceneBounds->max[0])
                           : static_cast<double>(sceneBounds->min[0]),
                (mask & 2) ? static_cast<double>(sceneBounds->max[1])
                           : static_cast<double>(sceneBounds->min[1]),
                (mask & 4) ? static_cast<double>(sceneBounds->max[2])
                           : static_cast<double>(sceneBounds->min[2]),
                1.0);
            const glm::dvec4 ls = lightBasisView * corner;
            sceneMaxZ_LS = std::max(sceneMaxZ_LS, ls.z);
            hasSceneBoundsLS = true;
        }
    }

    const double camNear = static_cast<double>(camera.nearPlane);
    const double camFar = static_cast<double>(camera.farPlane);
    const double invCamRange = 1.0 / (camFar - camNear);
    const double resD = static_cast<double>(config.resolution);

    CascadeShadowSet out{};
    out.cascadeCount = config.cascadeCount;
    out.resolution = config.resolution;
    out.maxShadowDistance = splits[config.cascadeCount - 1u];
    out.splitLambda = config.splitLambda;
    out.cascadeBlendFraction = config.cascadeBlendFraction;
    out.pcfRadiusTexels = config.pcfRadiusTexels;

    for (std::uint32_t i = 0u; i < config.cascadeCount; ++i) {
        const double splitNear = (i == 0u) ? camNear : static_cast<double>(splits[i - 1u]);
        const double splitFar = static_cast<double>(splits[i]);
        const double tNear = (splitNear - camNear) * invCamRange;
        const double tFar = (splitFar - camNear) * invCamRange;

        std::array<glm::dvec3, 8> cornersView{};
        glm::dvec3 centerView(0.0);
        for (std::size_t k = 0u; k < 4u; ++k) {
            cornersView[k] = glm::mix(nearCornersView[k], farCornersView[k], tNear);
            cornersView[4u + k] = glm::mix(nearCornersView[k], farCornersView[k], tFar);
            centerView += cornersView[k] + cornersView[4u + k];
        }
        centerView *= 0.125;

        // Rotation-invariant bounding sphere computed purely in view space, quantized to 1/16 m
        // so sub-ULP noise never alters worldTexelSize during camera movement or rotation.
        double sphereRadius = 0.0;
        for (const auto& corner : cornersView) {
            sphereRadius = std::max(sphereRadius, glm::length(corner - centerView));
        }
        sphereRadius = std::max(std::ceil(sphereRadius * 16.0) / 16.0, 0.25);

        const glm::dvec3 centerWorld = glm::dvec3(invView * glm::dvec4(centerView, 1.0));
        const glm::dvec3 centerLS = glm::dvec3(lightBasisView * glm::dvec4(centerWorld, 1.0));

        const double worldTexelSize = (2.0 * sphereRadius) / resD;
        const double snappedX = std::round(centerLS.x / worldTexelSize) * worldTexelSize;
        const double snappedY = std::round(centerLS.y / worldTexelSize) * worldTexelSize;

        // Extend upstream Z toward the sun to capture off-screen casters outside the camera
        // frustum, while preserving the full cascade sphere depth downstream.
        const double zMargin = std::max(0.5, 0.05 * sphereRadius);
        double casterMaxZ_LS = centerLS.z + sphereRadius + zMargin;
        if (hasSceneBoundsLS) {
            casterMaxZ_LS = std::max(casterMaxZ_LS, sceneMaxZ_LS + zMargin);
        } else {
            casterMaxZ_LS += std::max(sphereRadius * 2.0, 20.0);
        }
        const double receiverMinZ_LS = centerLS.z - sphereRadius - zMargin;

        constexpr double kLightZNear = 0.1;
        const glm::dvec3 lightEyeLS(snappedX, snappedY, casterMaxZ_LS + kLightZNear);
        const glm::dvec3 lightEyeWorld =
            glm::dvec3(invLightBasisView * glm::dvec4(lightEyeLS, 1.0));
        const double zFar =
            std::max(kLightZNear + 0.1, (casterMaxZ_LS + kLightZNear) - receiverMinZ_LS);

        const glm::dmat4 lightView = glm::lookAtRH(lightEyeWorld, lightEyeWorld + forward, upRef);
        const glm::dmat4 lightProj = glm::orthoRH_ZO(
            -sphereRadius, sphereRadius, -sphereRadius, sphereRadius, kLightZNear, zFar);
        const glm::dmat4 lightViewProj = lightProj * lightView;

        ShadowCascade cascade{};
        copyDMat4ToFloatArray(lightView, cascade.lightView);
        copyDMat4ToFloatArray(lightProj, cascade.lightProj);
        copyDMat4ToFloatArray(lightViewProj, cascade.lightViewProj);
        cascade.lightEye = {
            static_cast<float>(lightEyeWorld.x),
            static_cast<float>(lightEyeWorld.y),
            static_cast<float>(lightEyeWorld.z),
        };
        cascade.splitNear = static_cast<float>(splitNear);
        cascade.splitFar = static_cast<float>(splitFar);
        cascade.zNear = static_cast<float>(kLightZNear);
        cascade.zFar = static_cast<float>(zFar);
        cascade.sphereRadius = static_cast<float>(sphereRadius);
        cascade.worldTexelSize = static_cast<float>(worldTexelSize);
        cascade.normalBiasWorld = static_cast<float>(config.normalBiasTexels * worldTexelSize);
        const double depthRange = std::max(zFar - kLightZNear, 1e-3);
        cascade.depthBias =
            (config.depthBias > 0.F)
                ? static_cast<float>(
                      static_cast<double>(config.depthBias) + 0.5 * (worldTexelSize / depthRange))
                : 0.0F;
        cascade.blendWidth =
            (i + 1u < config.cascadeCount)
                ? static_cast<float>((splitFar - splitNear) * config.cascadeBlendFraction)
                : 0.0F;

        if (!allFinite(cascade.lightView) || !allFinite(cascade.lightProj) ||
            !allFinite(cascade.lightViewProj) || !allFinite(cascade.lightEye) ||
            !std::isfinite(cascade.worldTexelSize) || !std::isfinite(cascade.normalBiasWorld) ||
            !std::isfinite(cascade.depthBias)) {
            return std::unexpected(
                invalidArg("cascade shadow parameters produced non-finite matrices"));
        }
        out.cascades[i] = cascade;
    }

    const auto& lastCascade = out.cascades[config.cascadeCount - 1u];
    const float lastSpan = std::max(lastCascade.splitFar - lastCascade.splitNear, 0.0F);
    out.farFadeStart =
        std::max(lastCascade.splitNear, lastCascade.splitFar - lastSpan * config.farFadeFraction);
    return out;
}

} // namespace ar::render
