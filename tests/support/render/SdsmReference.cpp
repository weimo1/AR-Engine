#include "support/render/SdsmReference.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include <glm/geometric.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

namespace ar::render {
namespace {

[[nodiscard]] float unprojectLinearViewDepthCpu(const glm::mat4& invProj, float deviceZ) noexcept {
    const glm::vec4 h = invProj * glm::vec4(0.0F, 0.0F, deviceZ, 1.0F);
    if (!std::isfinite(h.w) || std::abs(h.w) <= 1e-7F) {
        return -1.0F;
    }
    const float viewZ = -(h.z / h.w);
    if (!std::isfinite(viewZ) || !(viewZ > 0.0F)) {
        return -1.0F;
    }
    return viewZ;
}

} // namespace

gpu::SceneDepthRangeGpu
computeSceneDepthRangeCpu(std::span<const float> depthPixels, rhi::Extent2D extent) noexcept {
    gpu::SceneDepthRangeGpu out{};
    out.minDeviceZBits = gpu::kSdsmInvalidMinDeviceZBits;
    out.maxDeviceZBits = gpu::kSdsmInvalidMaxDeviceZBits;
    out.validPixelCount = 0u;
    out.flags = 0u;

    if (extent.width == 0u || extent.height == 0u) {
        return out;
    }
    const std::size_t pixelCount =
        static_cast<std::size_t>(extent.width) * static_cast<std::size_t>(extent.height);
    if (depthPixels.size() < pixelCount) {
        return out;
    }

    for (std::size_t i = 0u; i < pixelCount; ++i) {
        const float d = depthPixels[i];
        if (!std::isfinite(d) || !(d > 0.0F) || d > 1.0F) {
            continue;
        }
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(d);
        out.minDeviceZBits = std::min(out.minDeviceZBits, bits);
        out.maxDeviceZBits = std::max(out.maxDeviceZBits, bits);
        out.validPixelCount += 1u;
    }
    return out;
}

AdaptiveCascadeCpuResult prepareAdaptiveCascadesCpu(
    const gpu::CascadePrepareParamsGpu& cfg,
    const gpu::SceneDepthRangeGpu& dr,
    const gpu::ShadowRangeHistoryGpu& prevHistIn) noexcept {
    AdaptiveCascadeCpuResult out{};

    const std::uint32_t cascadeCount = std::clamp(cfg.configMeta.x, 1u, gpu::kMaxShadowCascadesGpu);
    const std::uint32_t resolution = std::max(cfg.configMeta.y, 64u);
    const std::uint32_t hysteresisFrames = cfg.configMeta.z;
    const std::uint32_t ctrlFlags = cfg.configMeta.w;

    const float camNear = std::max(cfg.cameraClipAndShadow.x, 1e-4F);
    const float camFar = std::max(cfg.cameraClipAndShadow.y, camNear + 1e-3F);
    const float minFixedFar =
        std::min(camFar, camNear + std::max(1e-4F, 0.01F * (camFar - camNear)));
    const float fixedFar = std::clamp(cfg.cameraClipAndShadow.z, minFixedFar, camFar);
    const float splitLambda = std::clamp(cfg.cameraClipAndShadow.w, 0.0F, 1.0F);

    const float farFadeFraction = std::clamp(cfg.adaptiveAndFade.x, 0.0F, 0.5F);
    const float rangePadding = std::clamp(cfg.adaptiveAndFade.y, 0.0F, 0.5F);
    const float shrinkRate = std::clamp(cfg.adaptiveAndFade.z, 0.001F, 1.0F);
    float minRangeSpan = std::max(cfg.adaptiveAndFade.w, 0.25F);
    minRangeSpan = std::min(minRangeSpan, std::max(fixedFar - camNear, 1e-3F));

    const bool resetHistory = (ctrlFlags & gpu::kSdsmCtrlResetHistory) != 0u;
    const bool freezeRange = (ctrlFlags & gpu::kSdsmCtrlFreezeRange) != 0u;
    const bool reverseZ = (ctrlFlags & gpu::kSdsmCtrlReverseZ) != 0u;
    const bool hasPrevHistoryBuffer = (ctrlFlags & gpu::kSdsmCtrlHasValidPrevHistory) != 0u;

    gpu::ShadowRangeHistoryGpu prevHist{};
    prevHist.effectiveRange = glm::vec4(camNear, fixedFar, camNear, fixedFar);
    prevHist.meta = glm::uvec4(0u);
    if (hasPrevHistoryBuffer) {
        prevHist = prevHistIn;
    }
    const bool prevValid = hasPrevHistoryBuffer && !resetHistory && (prevHist.meta.x != 0u) &&
                           std::isfinite(prevHist.effectiveRange.x) &&
                           std::isfinite(prevHist.effectiveRange.y) &&
                           (prevHist.effectiveRange.y > prevHist.effectiveRange.x + 1e-4F);

    std::uint32_t statusFlags = 0u;
    const std::uint32_t validPixels = dr.validPixelCount;
    float rawNear = camNear;
    float rawFar = fixedFar;
    bool hasValidDepthRange = false;

    if (validPixels > 0u && dr.minDeviceZBits != gpu::kSdsmInvalidMinDeviceZBits &&
        dr.maxDeviceZBits != gpu::kSdsmInvalidMaxDeviceZBits &&
        dr.minDeviceZBits <= dr.maxDeviceZBits) {
        const float minDevZ = std::bit_cast<float>(dr.minDeviceZBits);
        const float maxDevZ = std::bit_cast<float>(dr.maxDeviceZBits);
        const float linFromMin = unprojectLinearViewDepthCpu(cfg.invUnjitteredProj, minDevZ);
        const float linFromMax = unprojectLinearViewDepthCpu(cfg.invUnjitteredProj, maxDevZ);
        if (linFromMin > 0.0F && linFromMax > 0.0F) {
            rawNear = reverseZ ? linFromMax : linFromMin;
            rawFar = reverseZ ? linFromMin : linFromMax;
            if (rawNear > rawFar) {
                std::swap(rawNear, rawFar);
            }
            hasValidDepthRange = true;
        }
    }

    if (cfg.transparentBounds.w > 0.5F) {
        const float tMin = cfg.transparentBounds.x;
        const float tMax = cfg.transparentBounds.y;
        if (std::isfinite(tMin) && std::isfinite(tMax) && tMax > 0.0F && tMax >= tMin) {
            if (hasValidDepthRange) {
                rawNear = std::min(rawNear, tMin);
                rawFar = std::max(rawFar, tMax);
            } else {
                rawNear = tMin;
                rawFar = tMax;
                hasValidDepthRange = true;
            }
            statusFlags |= gpu::kSdsmFlagUsedTransparentBounds;
        }
    }

    bool fallbackToFixed = false;
    if (!hasValidDepthRange || !(rawFar > camNear) || rawNear >= fixedFar) {
        fallbackToFixed = true;
        rawNear = camNear;
        rawFar = fixedFar;
        statusFlags |= gpu::kSdsmFlagFallbackToFixed;
    } else {
        rawNear = std::clamp(rawNear, camNear, fixedFar);
        rawFar = std::clamp(rawFar, rawNear, fixedFar);
    }

    float effNear = camNear;
    float effFar = fixedFar;
    std::uint32_t nextHold = 0u;

    if (freezeRange && prevValid) {
        effNear = std::clamp(prevHist.effectiveRange.x, camNear, fixedFar);
        effFar =
            std::clamp(prevHist.effectiveRange.y, std::min(fixedFar, effNear + 1e-3F), fixedFar);
        nextHold = prevHist.meta.y;
        statusFlags |= gpu::kSdsmFlagFrozen;
    } else if (fallbackToFixed) {
        effNear = camNear;
        effFar = fixedFar;
        nextHold = hysteresisFrames;
        if (freezeRange) {
            statusFlags |= gpu::kSdsmFlagFrozen;
        }
    } else {
        const float span = std::max(rawFar - rawNear, minRangeSpan);
        const float pad = span * rangePadding;
        float targetNear = std::clamp(rawNear - pad, camNear, fixedFar);
        float targetFar = std::clamp(rawFar + pad, targetNear, fixedFar);
        if (targetFar - targetNear < minRangeSpan) {
            const float missing = minRangeSpan - (targetFar - targetNear);
            const float growFar = std::min(missing, fixedFar - targetFar);
            targetFar += growFar;
            const float remaining = missing - growFar;
            targetNear = std::max(camNear, targetNear - remaining);
        }
        if (targetFar <= targetNear + 1e-3F) {
            targetNear = camNear;
            targetFar = fixedFar;
            statusFlags |= gpu::kSdsmFlagFallbackToFixed;
        }

        if (prevValid) {
            const float prevNear = std::clamp(prevHist.effectiveRange.x, camNear, fixedFar);
            const float prevFar = std::clamp(prevHist.effectiveRange.y, prevNear, fixedFar);
            const std::uint32_t prevHold = prevHist.meta.y;

            bool expanded = false;
            if (targetNear < prevNear) {
                effNear = targetNear;
                expanded = true;
            } else {
                effNear = prevNear;
            }
            if (targetFar > prevFar) {
                effFar = targetFar;
                expanded = true;
            } else {
                effFar = prevFar;
            }

            if (expanded) {
                nextHold = hysteresisFrames;
                statusFlags |= gpu::kSdsmFlagExpanded;
            } else if (targetNear > prevNear || targetFar < prevFar) {
                if (prevHold > 0u) {
                    effNear = prevNear;
                    effFar = prevFar;
                    nextHold = prevHold - 1u;
                    statusFlags |= gpu::kSdsmFlagHeldByHysteresis;
                } else {
                    effNear = std::min(targetNear, prevNear + (targetNear - prevNear) * shrinkRate);
                    effFar = std::max(targetFar, prevFar - (prevFar - targetFar) * shrinkRate);
                    nextHold = 0u;
                    statusFlags |= gpu::kSdsmFlagShrunk;
                }
            } else {
                nextHold = prevHold;
            }

            if (effFar - effNear < minRangeSpan) {
                const float missing = minRangeSpan - (effFar - effNear);
                const float growFar = std::min(missing, fixedFar - effFar);
                effFar += growFar;
                effNear = std::max(camNear, effNear - (missing - growFar));
            }
        } else {
            effNear = targetNear;
            effFar = targetFar;
            nextHold = hysteresisFrames;
        }

        if (freezeRange) {
            statusFlags |= gpu::kSdsmFlagFrozen;
        }
    }

    const float safeNear = std::max(effNear, 1e-4F);
    const float safeFar = std::max(effFar, safeNear + 1e-3F);
    const float ratio = safeFar / safeNear;
    const float range = safeFar - safeNear;
    std::array<float, kMaxShadowCascades> splits{};
    float prevS = safeNear;
    for (std::uint32_t i = 0u; i < cascadeCount; ++i) {
        const float p = static_cast<float>(i + 1u) / static_cast<float>(cascadeCount);
        const float uSplit = safeNear + range * p;
        const float lSplit = safeNear * std::pow(ratio, p);
        float s = uSplit + splitLambda * (lSplit - uSplit);
        if (i + 1u == cascadeCount) {
            s = safeFar;
        }
        s = std::max(s, prevS + 1e-4F);
        splits[i] = s;
        prevS = s;
    }
    for (std::uint32_t i = cascadeCount; i < kMaxShadowCascades; ++i) {
        splits[i] = splits[cascadeCount - 1u];
    }

    const float finalEffFar = splits[cascadeCount - 1u];
    out.nextHistory.effectiveRange = glm::vec4(safeNear, finalEffFar, rawNear, rawFar);
    out.nextHistory.meta = glm::uvec4(1u, nextHold, statusFlags, validPixels);

    const float zNearNdc = reverseZ ? 1.0F : 0.0F;
    const float zFarNdc = reverseZ ? 0.0F : 1.0F;
    constexpr std::array<glm::vec2, 4> kNdcXy{
        glm::vec2(-1.0F, -1.0F),
        glm::vec2(1.0F, -1.0F),
        glm::vec2(-1.0F, 1.0F),
        glm::vec2(1.0F, 1.0F),
    };
    std::array<glm::vec3, 4> nearCornersView{};
    std::array<glm::vec3, 4> farCornersView{};
    for (std::size_t k = 0u; k < 4u; ++k) {
        const glm::vec4 nh = cfg.invUnjitteredProj * glm::vec4(kNdcXy[k], zNearNdc, 1.0F);
        const glm::vec4 fh = cfg.invUnjitteredProj * glm::vec4(kNdcXy[k], zFarNdc, 1.0F);
        nearCornersView[k] = glm::vec3(nh) / nh.w;
        farCornersView[k] = glm::vec3(fh) / fh.w;
    }

    std::array<float, kMaxShadowCascades> worldTexels{};
    const float invCamRange = 1.0F / std::max(camFar - camNear, 1e-4F);
    const float resF = static_cast<float>(resolution);

    for (std::uint32_t c = 0u; c < kMaxShadowCascades; ++c) {
        if (c < cascadeCount) {
            const float splitNear = (c == 0u) ? safeNear : splits[c - 1u];
            const float splitFar = splits[c];
            const float tNear = std::clamp((splitNear - camNear) * invCamRange, 0.0F, 1.0F);
            const float tFar = std::clamp((splitFar - camNear) * invCamRange, 0.0F, 1.0F);

            std::array<glm::vec3, 8> cornersView{};
            glm::vec3 centerView(0.0F);
            for (std::size_t k = 0u; k < 4u; ++k) {
                cornersView[k] = glm::mix(nearCornersView[k], farCornersView[k], tNear);
                cornersView[4u + k] = glm::mix(nearCornersView[k], farCornersView[k], tFar);
                centerView += cornersView[k] + cornersView[4u + k];
            }
            centerView *= 0.125F;

            float sphereRadius = 0.0F;
            for (const auto& corner : cornersView) {
                sphereRadius = std::max(sphereRadius, glm::length(corner - centerView));
            }
            sphereRadius = std::max(std::ceil(sphereRadius * 16.0F) / 16.0F, 0.25F);

            const glm::vec3 centerWorld = glm::vec3(cfg.invView * glm::vec4(centerView, 1.0F));
            const glm::vec3 centerLS = glm::vec3(cfg.lightBasisView * glm::vec4(centerWorld, 1.0F));

            const float worldTexelSize = (2.0F * sphereRadius) / resF;
            const float snappedX = std::round(centerLS.x / worldTexelSize) * worldTexelSize;
            const float snappedY = std::round(centerLS.y / worldTexelSize) * worldTexelSize;

            const float zMargin = std::max(0.5F, 0.05F * sphereRadius);
            float casterMaxZ_LS = centerLS.z + sphereRadius + zMargin;
            if (cfg.transparentBounds.z > 0.5F) {
                casterMaxZ_LS = std::max(casterMaxZ_LS, cfg.lightDirAndSceneMaxZ.w + zMargin);
            } else {
                casterMaxZ_LS += std::max(sphereRadius * 2.0F, 20.0F);
            }
            const float receiverMinZ_LS = centerLS.z - sphereRadius - zMargin;

            constexpr float kLightZNear = 0.1F;
            const glm::vec3 lightEyeLS(snappedX, snappedY, casterMaxZ_LS + kLightZNear);
            const float zFar =
                std::max(kLightZNear + 0.1F, (casterMaxZ_LS + kLightZNear) - receiverMinZ_LS);

            glm::mat4 lightView = cfg.lightBasisView;
            lightView[3] = glm::vec4(-lightEyeLS, 1.0F);

            glm::mat4 lightProj(0.0F);
            lightProj[0][0] = 1.0F / sphereRadius;
            lightProj[1][1] = 1.0F / sphereRadius;
            lightProj[2][2] = -1.0F / (zFar - kLightZNear);
            lightProj[3][2] = -kLightZNear / (zFar - kLightZNear);
            lightProj[3][3] = 1.0F;

            const glm::mat4 lightViewProj = lightProj * lightView;

            const float normalBiasTexels = cfg.biasAndFilter.x;
            const float baseDepthBias = cfg.biasAndFilter.y;
            const float cascadeBlendFraction = cfg.biasAndFilter.w;
            const float depthRange = std::max(zFar - kLightZNear, 1e-3F);
            const float normalBiasWorld = normalBiasTexels * worldTexelSize;
            const float depthBias = (baseDepthBias > 0.0F)
                                        ? (baseDepthBias + 0.5F * (worldTexelSize / depthRange))
                                        : 0.0F;
            const float blendWidth =
                (c + 1u < cascadeCount) ? ((splitFar - splitNear) * cascadeBlendFraction) : 0.0F;

            out.cascade.lightViewProj[c] = lightViewProj;
            out.cascade.splitAndBias[c] =
                glm::vec4(splitNear, splitFar, normalBiasWorld, depthBias);
            out.cascade.texelAndBlend[c] =
                glm::vec4(worldTexelSize, 1.0F / resF, blendWidth, depthRange);

            gpu::FrameGpu frame{};
            frame.view = lightView;
            frame.proj = lightProj;
            frame.viewProj = lightViewProj;
            frame.invViewProj = glm::mat4(1.0F);
            out.cascadeFrames[c] = frame;
            worldTexels[c] = worldTexelSize;
        } else {
            out.cascade.lightViewProj[c] = glm::mat4(1.0F);
            out.cascade.splitAndBias[c] =
                glm::vec4(splits[cascadeCount - 1u], splits[cascadeCount - 1u], 0.0F, 0.0F);
            out.cascade.texelAndBlend[c] = glm::vec4(0.0F);
            gpu::FrameGpu frame{};
            frame.view = glm::mat4(1.0F);
            frame.proj = glm::mat4(1.0F);
            frame.viewProj = glm::mat4(1.0F);
            frame.invViewProj = glm::mat4(1.0F);
            out.cascadeFrames[c] = frame;
            worldTexels[c] = 0.0F;
        }
    }

    std::uint32_t shadowFlags = gpu::kShadowFlagEnabled | gpu::kShadowFlagCsm;
    if ((ctrlFlags & gpu::kSdsmCtrlVisualizeCascades) != 0u) {
        shadowFlags |= gpu::kShadowFlagVisualizeCascades;
    }
    const float lastNear = (cascadeCount > 1u) ? splits[cascadeCount - 2u] : safeNear;
    const float lastFar = splits[cascadeCount - 1u];
    const float lastSpan = std::max(lastFar - lastNear, 0.0F);
    const float farFadeStart = std::max(lastNear, lastFar - lastSpan * farFadeFraction);

    out.cascade.meta = glm::uvec4(cascadeCount, shadowFlags, resolution, statusFlags);
    out.cascade.params = glm::vec4(lastFar, farFadeStart, cfg.biasAndFilter.z, cfg.biasAndFilter.w);

    out.stats.rawAndEffectiveRange = glm::vec4(rawNear, rawFar, safeNear, finalEffFar);
    out.stats.splitFar = glm::vec4(splits[0], splits[1], splits[2], splits[3]);
    out.stats.worldTexelSize =
        glm::vec4(worldTexels[0], worldTexels[1], worldTexels[2], worldTexels[3]);
    out.stats.meta = glm::uvec4(validPixels, statusFlags, cascadeCount, nextHold);
    return out;
}

} // namespace ar::render
