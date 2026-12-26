#include "render/frame/TemporalCamera.h"

#include <algorithm>
#include <cmath>

#include <glm/gtc/matrix_inverse.hpp>

namespace ar::render {

namespace {

bool isFiniteVec2(const glm::vec2& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y);
}

bool isFiniteVec4(const glm::vec4& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}

} // namespace

float halton(std::uint32_t index, std::uint32_t base) noexcept {
    if (index == 0u || base < 2u) {
        return 0.0F;
    }
    float result = 0.0F;
    float fraction = 1.0F;
    std::uint32_t i = index;
    const float invBase = 1.0F / static_cast<float>(base);
    while (i > 0u) {
        fraction *= invBase;
        result += fraction * static_cast<float>(i % base);
        i /= base;
    }
    return result;
}

glm::vec2 halton23JitterPixels(std::uint32_t phaseIndex, std::uint32_t period) noexcept {
    const std::uint32_t clampedPeriod = std::clamp(period, 1u, kMaxJitterPeriod);
    const std::uint32_t seqIndex = (phaseIndex % clampedPeriod) + 1u;
    return glm::vec2{halton(seqIndex, 2u) - 0.5F, halton(seqIndex, 3u) - 0.5F};
}

glm::mat4 makeJitteredProjection(
    const glm::mat4& unjitteredProj, rhi::Extent2D extent, glm::vec2 jitterPixels) noexcept {
    if (extent.width == 0u || extent.height == 0u || !isFiniteVec2(jitterPixels)) {
        return unjitteredProj;
    }
    glm::mat4 jittered = unjitteredProj;
    // Right-handed perspectiveRH_ZO has proj[2][3] == -1.0, so clip.w == -view.z.
    // To achieve clipJ.xy = clip.xy + (2*jx/W, -2*jy/H) * clip.w under the negative-height
    // viewport convention (top-left UV, +Y down):
    //   clipJ.x = clip.x + (-2*jx/W) * view.z  =>  proj[2][0] -= 2*jx/W
    //   clipJ.y = clip.y + (+2*jy/H) * view.z  =>  proj[2][1] += 2*jy/H
    const float ndcShiftX = (2.0F * jitterPixels.x) / static_cast<float>(extent.width);
    const float ndcShiftY = (-2.0F * jitterPixels.y) / static_cast<float>(extent.height);
    const float wFromViewZ = unjitteredProj[2][3];
    if (std::abs(wFromViewZ) > 1e-6F) {
        jittered[2][0] += ndcShiftX * wFromViewZ;
        jittered[2][1] += ndcShiftY * wFromViewZ;
    }
    return jittered;
}

glm::mat4 makeConservativeCullProjection(
    const glm::mat4& unjitteredProj, rhi::Extent2D extent, float guardPixels) noexcept {
    if (extent.width == 0u || extent.height == 0u || !std::isfinite(guardPixels) ||
        guardPixels <= 0.0F) {
        return unjitteredProj;
    }
    glm::mat4 expanded = unjitteredProj;
    const float scaleX = 1.0F + (2.0F * guardPixels) / static_cast<float>(extent.width);
    const float scaleY = 1.0F + (2.0F * guardPixels) / static_cast<float>(extent.height);
    expanded[0][0] /= scaleX;
    expanded[1][1] /= scaleY;
    return expanded;
}

CameraData applyCameraJitter(
    const CameraData& unjittered,
    rhi::Extent2D extent,
    glm::vec2 jitterPixels,
    float cullGuardPixels) noexcept {
    CameraData out = unjittered;
    const glm::mat4 baseProj = unjittered.effectiveUnjitteredProj();
    const glm::mat4 baseViewProj = baseProj * unjittered.view;

    out.unjitteredProj = baseProj;
    out.unjitteredViewProj = baseViewProj;
    out.jitterPixels = isFiniteVec2(jitterPixels) ? jitterPixels : glm::vec2{0.0F, 0.0F};

    const glm::mat4 jitteredProj = makeJitteredProjection(baseProj, extent, out.jitterPixels);
    out.proj = jitteredProj;
    out.viewProj = jitteredProj * unjittered.view;
    out.invViewProj = glm::inverse(out.viewProj);

    const bool hasJitter =
        (std::abs(out.jitterPixels.x) > 0.0F || std::abs(out.jitterPixels.y) > 0.0F);
    const glm::mat4 cullProj =
        hasJitter ? makeConservativeCullProjection(baseProj, extent, cullGuardPixels) : baseProj;
    out.cullViewProj = cullProj * unjittered.view;
    out.frustum = core::Frustum::fromViewProjectionReverseZ(out.cullViewProj);
    return out;
}

std::optional<glm::vec2> projectClipToUv(const glm::vec4& clip) noexcept {
    if (!isFiniteVec4(clip) || !(clip.w > 1e-6F)) {
        return std::nullopt;
    }
    const float invW = 1.0F / clip.w;
    const float u = 0.5F + 0.5F * clip.x * invW;
    const float v = 0.5F - 0.5F * clip.y * invW;
    if (!std::isfinite(u) || !std::isfinite(v)) {
        return std::nullopt;
    }
    return glm::vec2{u, v};
}

std::optional<glm::vec2>
projectWorldToUv(const glm::mat4& viewProj, const glm::vec3& worldPos) noexcept {
    return projectClipToUv(viewProj * glm::vec4(worldPos, 1.0F));
}

ReferenceMotionSample computeReferenceMotion(
    const glm::mat4& curUnjitteredVP,
    const glm::mat4& prevUnjitteredVP,
    const glm::mat4& prevView,
    const glm::mat4& curModel,
    const glm::mat4& prevModel,
    const glm::vec3& localPos,
    bool hasPreviousTransform) noexcept {
    ReferenceMotionSample out{};
    if (!hasPreviousTransform) {
        return out;
    }
    const glm::vec4 curWorld = curModel * glm::vec4(localPos, 1.0F);
    const glm::vec4 prevWorld = prevModel * glm::vec4(localPos, 1.0F);
    const glm::vec4 curClip = curUnjitteredVP * curWorld;
    const glm::vec4 prevClip = prevUnjitteredVP * prevWorld;
    const auto curUv = projectClipToUv(curClip);
    const auto prevUv = projectClipToUv(prevClip);
    const float prevViewDepth = -(prevView * prevWorld).z;
    if (!curUv || !prevUv || !std::isfinite(prevViewDepth) || !(prevViewDepth > 0.0F) ||
        prevViewDepth > 65504.0F) {
        return out;
    }
    const glm::vec2 motionUv = *prevUv - *curUv;
    if (!isFiniteVec2(motionUv) || std::abs(motionUv.x) > 65000.0F ||
        std::abs(motionUv.y) > 65000.0F) {
        return out;
    }
    const float prevNdcZ = prevClip.z / prevClip.w;
    const bool inScreen =
        prevUv->x >= 0.0F && prevUv->x <= 1.0F && prevUv->y >= 0.0F && prevUv->y <= 1.0F;
    const bool inClipDepth = std::isfinite(prevNdcZ) && prevNdcZ >= 0.0F && prevNdcZ <= 1.0F;

    out.motionUv = motionUv;
    out.expectedPrevViewDepth = prevViewDepth;
    out.valid = true;
    out.motionValid = true;
    out.historyValid = inScreen && inClipDepth;
    return out;
}

} // namespace ar::render
