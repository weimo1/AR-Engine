#include "render/frame/ViewPreparation.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <unordered_set>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "LightGpu.h"

namespace ar::render {
namespace {

static_assert(sizeof(gpu::LightGpu) == sizeof(PackedLightGpu::bytes));

[[nodiscard]] core::Error
makeViewError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

} // namespace

std::expected<CameraData, core::Error>
buildCameraData(const StaticCamera& camera, rhi::Extent2D extent) {
    const auto allFinite = [](auto span) {
        return std::ranges::all_of(span, [](float v) { return std::isfinite(v); });
    };
    if (!allFinite(camera.position) || !allFinite(camera.orientation)) {
        return std::unexpected(makeViewError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera position or orientation is non-finite"));
    }
    if (!std::isfinite(camera.nearPlane) || !std::isfinite(camera.farPlane) ||
        !(camera.nearPlane > 0.F) || !(camera.farPlane > camera.nearPlane)) {
        return std::unexpected(makeViewError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera clip planes require 0 < near < far"));
    }
    if (!std::isfinite(camera.verticalFovRadians) || !(camera.verticalFovRadians > 0.F) ||
        !(camera.verticalFovRadians < std::numbers::pi_v<float>)) {
        return std::unexpected(makeViewError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera vertical FOV must be in (0, pi)"));
    }
    const auto& [px, py, pz] = camera.position;
    const auto& [qx, qy, qz, qw] = camera.orientation;
    const float lenSq = qx * qx + qy * qy + qz * qz + qw * qw;
    if (!std::isfinite(lenSq) || !(lenSq > 0.F)) {
        return std::unexpected(makeViewError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "camera orientation quaternion must be non-zero"));
    }
    const float invLen = 1.F / std::sqrt(lenSq);
    const glm::quat orient(qw * invLen, qx * invLen, qy * invLen, qz * invLen);
    const glm::mat4 view = glm::mat4_cast(glm::conjugate(orient)) *
                           glm::translate(glm::mat4(1.F), glm::vec3{-px, -py, -pz});
    const float aspect = (extent.height > 0u)
                             ? static_cast<float>(extent.width) / static_cast<float>(extent.height)
                             : 1.F;
    const glm::mat4 proj =
        glm::perspectiveRH_ZO(camera.verticalFovRadians, aspect, camera.farPlane, camera.nearPlane);
    const glm::mat4 viewProj = proj * view;
    const glm::mat4 invViewProj = glm::inverse(viewProj);

    CameraData data{};
    data.view = view;
    data.proj = proj;
    data.viewProj = viewProj;
    data.invViewProj = invViewProj;
    data.unjitteredProj = proj;
    data.unjitteredViewProj = viewProj;
    data.cullViewProj = viewProj;
    data.jitterPixels = {0.F, 0.F};
    data.position = {px, py, pz};
    data.nearPlane = camera.nearPlane;
    data.farPlane = camera.farPlane;
    data.reverseZ = true;
    data.frustum = core::Frustum::fromViewProjectionReverseZ(viewProj);
    return data;
}

PackedLightGpu packLightGpu(
    const DirectionalLightingState& lighting,
    const CameraData& camera,
    float skyIntensity,
    std::uint32_t envSpecularMipCount) noexcept {
    gpu::LightGpu lightGpu{};
    if (lighting.legacyViewSpace) {
        const glm::vec3 worldDir =
            glm::normalize(glm::transpose(glm::mat3(camera.view)) * glm::vec3{0.F, 0.F, 1.F});
        lightGpu.directionAndIntensity = {worldDir.x, worldDir.y, worldDir.z, lighting.intensity};
    } else {
        glm::vec3 towardLight{
            -lighting.directionWorld[0], -lighting.directionWorld[1], -lighting.directionWorld[2]};
        const float len = glm::length(towardLight);
        if (len > 1e-6F) {
            towardLight /= len;
        } else {
            towardLight = {0.F, 1.F, 0.F};
        }
        lightGpu.directionAndIntensity = {
            towardLight.x, towardLight.y, towardLight.z, lighting.intensity};
    }
    lightGpu.colorAndShadowBias = {
        lighting.color[0], lighting.color[1], lighting.color[2], lighting.normalBias};
    std::memcpy(
        &lightGpu.lightViewProj, lighting.lightViewProj.data(), sizeof(lightGpu.lightViewProj));
    const float maxSpecMip =
        envSpecularMipCount > 0u ? static_cast<float>(envSpecularMipCount - 1u) : 0.F;
    lightGpu.envParams = {0.F, 0.F, maxSpecMip, skyIntensity};

    PackedLightGpu packed{};
    std::memcpy(packed.bytes.data(), &lightGpu, sizeof(lightGpu));
    return packed;
}

std::expected<std::vector<gpu::LocalLightGpu>, core::Error>
packLocalLights(std::span<const LocalLight> lights) {
    static_assert(kMaxLocalLights == gpu::kMaxLocalLights);
    if (lights.size() > kMaxLocalLights) {
        return std::unexpected(makeViewError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "local light count exceeds maximum capacity of 64"));
    }
    std::vector<gpu::LocalLightGpu> out;
    out.reserve(lights.size());
    std::unordered_set<std::uint64_t> seenIds;
    seenIds.reserve(lights.size());
    constexpr float kHalfPi = std::numbers::pi_v<float> * 0.5F;
    for (const auto& light : lights) {
        if (light.objectId == 0u || !seenIds.insert(light.objectId).second) {
            return std::unexpected(makeViewError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "local light objectId must be unique and non-zero"));
        }
        if (light.kind != LocalLightKind::Point && light.kind != LocalLightKind::Spot) {
            return std::unexpected(makeViewError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "local light kind must be Point or Spot"));
        }
        const auto allFinite3 = [](const std::array<float, 3>& v) {
            return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
        };
        if (!allFinite3(light.worldPosition) || !allFinite3(light.color)) {
            return std::unexpected(makeViewError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "local light position or color is non-finite"));
        }
        if (light.color[0] < 0.F || light.color[1] < 0.F || light.color[2] < 0.F) {
            return std::unexpected(makeViewError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "local light color channels must be non-negative"));
        }
        if (!std::isfinite(light.intensity) || light.intensity < 0.F) {
            return std::unexpected(makeViewError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "local light intensity must be finite and non-negative (candela)"));
        }
        if (!std::isfinite(light.range) || light.range <= 0.F) {
            return std::unexpected(makeViewError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "local light range must be finite and strictly positive"));
        }
        if (!std::isfinite(light.innerConeRadians) || !std::isfinite(light.outerConeRadians)) {
            return std::unexpected(makeViewError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "local light cone angles must be finite"));
        }

        gpu::LocalLightGpu packed{};
        packed.positionAndRange = {
            light.worldPosition[0], light.worldPosition[1], light.worldPosition[2], light.range};
        packed.colorAndIntensity = {
            light.color[0], light.color[1], light.color[2], light.intensity};
        packed.enabled = light.enabled ? 1u : 0u;
        packed.pad0 = 0u;
        if (light.kind == LocalLightKind::Spot) {
            if (!allFinite3(light.worldDirection)) {
                return std::unexpected(makeViewError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "spot light world direction is non-finite"));
            }
            const glm::vec3 rawDir{
                light.worldDirection[0], light.worldDirection[1], light.worldDirection[2]};
            const float len = glm::length(rawDir);
            if (!std::isfinite(len) || len <= 1e-6F) {
                return std::unexpected(makeViewError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "spot light world direction must be non-zero"));
            }
            if (light.innerConeRadians < 0.F || light.innerConeRadians >= light.outerConeRadians ||
                light.outerConeRadians > kHalfPi) {
                return std::unexpected(makeViewError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "spot light cone angles require 0 <= innerConeRadians < outerConeRadians <= "
                    "pi/2"));
            }
            const glm::vec3 unitDir = rawDir / len;
            packed.directionAndCosOuter = {
                unitDir.x, unitDir.y, unitDir.z, std::cos(light.outerConeRadians)};
            packed.cosInner = std::cos(light.innerConeRadians);
            packed.kind = gpu::kLocalLightKindSpot;
        } else {
            packed.directionAndCosOuter = {0.F, 0.F, -1.F, -1.F};
            packed.cosInner = 1.F;
            packed.kind = gpu::kLocalLightKindPoint;
        }
        out.push_back(packed);
    }
    return out;
}

} // namespace ar::render
