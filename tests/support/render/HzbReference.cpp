#include "support/render/HzbReference.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>

#include "passes/geometry/HzbPass.h"

namespace ar::render {
namespace {

[[nodiscard]] float sanitizeDeviceDepthCpu(float z) noexcept {
    if (!std::isfinite(z) || z < 0.0F) {
        return 0.0F;
    }
    return std::min(z, 1.0F);
}

[[nodiscard]] std::uint32_t
mapLo64(std::uint32_t i, std::uint32_t src, std::uint32_t dst) noexcept {
    const std::uint64_t lo = (static_cast<std::uint64_t>(i) * src) / dst;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(lo, src - 1u));
}

[[nodiscard]] std::uint32_t
mapHi64(std::uint32_t i, std::uint32_t src, std::uint32_t dst) noexcept {
    const std::uint64_t num = static_cast<std::uint64_t>(i + 1u) * src;
    const std::uint64_t hi = (num + dst - 1u) / dst;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(hi, src));
}

[[nodiscard]] std::uint32_t
promoteCoordDown64(std::uint32_t coord, std::uint32_t srcSize, std::uint32_t dstSize) noexcept {
    const std::uint64_t mapped = (static_cast<std::uint64_t>(coord) * dstSize) / srcSize;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(mapped, dstSize - 1u));
}

[[nodiscard]] bool isFiniteMat4(const glm::mat4& m) noexcept {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (!std::isfinite(m[c][r])) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

HzbCpuPyramid
buildHzbPyramidCpu(rhi::Extent2D extent, std::span<const float> depthMip0, bool closest) {
    HzbCpuPyramid out{};
    if (extent.width == 0u || extent.height == 0u) {
        return out;
    }
    const std::size_t expectedPixels =
        static_cast<std::size_t>(extent.width) * static_cast<std::size_t>(extent.height);
    if (depthMip0.size() < expectedPixels) {
        return out;
    }

    const std::uint32_t levelCount = computeHzbMipCount(extent);
    out.baseExtent = extent;
    out.levelExtents.resize(levelCount);
    out.levels.resize(levelCount);

    out.levelExtents[0] = extent;
    out.levels[0].resize(expectedPixels);
    for (std::size_t i = 0u; i < expectedPixels; ++i) {
        out.levels[0][i] = sanitizeDeviceDepthCpu(depthMip0[i]);
    }

    for (std::uint32_t m = 1u; m < levelCount; ++m) {
        const rhi::Extent2D srcExt = out.levelExtents[m - 1u];
        const rhi::Extent2D dstExt = computeHzbMipExtent(extent, m);
        out.levelExtents[m] = dstExt;

        const auto& src = out.levels[m - 1u];
        auto& dst = out.levels[m];
        dst.resize(static_cast<std::size_t>(dstExt.width) * dstExt.height);

        for (std::uint32_t y = 0u; y < dstExt.height; ++y) {
            const std::uint32_t loY = mapLo64(y, srcExt.height, dstExt.height);
            const std::uint32_t hiY = std::max(loY + 1u, mapHi64(y, srcExt.height, dstExt.height));
            for (std::uint32_t x = 0u; x < dstExt.width; ++x) {
                const std::uint32_t loX = mapLo64(x, srcExt.width, dstExt.width);
                const std::uint32_t hiX =
                    std::max(loX + 1u, mapHi64(x, srcExt.width, dstExt.width));

                float acc = closest ? 0.0F : 1.0F;
                for (std::uint32_t sy = loY; sy < hiY; ++sy) {
                    const std::size_t row = static_cast<std::size_t>(sy) * srcExt.width;
                    for (std::uint32_t sx = loX; sx < hiX; ++sx) {
                        const float s = sanitizeDeviceDepthCpu(src[row + sx]);
                        acc = closest ? std::max(acc, s) : std::min(acc, s);
                    }
                }
                dst[static_cast<std::size_t>(y) * dstExt.width + x] = acc;
            }
        }
    }
    return out;
}

gpu::HzbOcclusionResultGpu queryHzbOcclusionCpu(
    const HzbCpuPyramid& furthestPyramid,
    const gpu::FrameGpu& frame,
    const gpu::InstanceGpu& instance,
    std::uint32_t rectGuardPixels,
    float depthBias,
    bool flippedYViewport) noexcept {
    gpu::HzbOcclusionResultGpu res{};
    res.projectedRectPx = {0.0F, 0.0F, 0.0F, 0.0F};
    res.nearestDepth = 1.0F;
    res.furthestDepth = 0.0F;
    res.selectedMip = 0u;
    res.visibility = 1u;
    res.rejectReason = gpu::kHzbReasonInvalidInstance;
    res.coveredTexelCount = 0u;
    res.texelBounds = {0u, 0u, 0u, 0u};

    const std::uint32_t fullW = furthestPyramid.baseExtent.width;
    const std::uint32_t fullH = furthestPyramid.baseExtent.height;
    const std::uint32_t mipCount = furthestPyramid.levelCount();
    if (fullW == 0u || fullH == 0u || mipCount == 0u) {
        return res;
    }

    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(instance.boundsMin[i]) || !std::isfinite(instance.boundsMax[i]) ||
            instance.boundsMin[i] > instance.boundsMax[i]) {
            return res;
        }
    }

    const glm::mat4& model = instance.modelMatrix;
    const glm::mat4& viewProj = frame.viewProj;
    if (!isFiniteMat4(model) || !isFiniteMat4(viewProj)) {
        return res;
    }
    float minU = 1e30F;
    float minV = 1e30F;
    float maxU = -1e30F;
    float maxV = -1e30F;
    float nearestDepth = 0.0F;
    float maxWorldAbs = 0.0F;
    float minClipW = 1e30F;
    bool hasNearOrBehind = false;
    bool hasFarOrInvalid = false;

    for (std::uint32_t corner = 0u; corner < 8u; ++corner) {
        const glm::vec4 localPos(
            (corner & 1u) != 0u ? instance.boundsMax[0] : instance.boundsMin[0],
            (corner & 2u) != 0u ? instance.boundsMax[1] : instance.boundsMin[1],
            (corner & 4u) != 0u ? instance.boundsMax[2] : instance.boundsMin[2],
            1.0F);
        const glm::vec4 worldPos = model * localPos;
        if (!std::isfinite(worldPos.x) || !std::isfinite(worldPos.y) ||
            !std::isfinite(worldPos.z) || !std::isfinite(worldPos.w)) {
            hasFarOrInvalid = true;
            continue;
        }
        maxWorldAbs = std::max(
            maxWorldAbs,
            std::max(std::abs(worldPos.x), std::max(std::abs(worldPos.y), std::abs(worldPos.z))));
        const glm::vec4 clip = viewProj * worldPos;
        if (!std::isfinite(clip.x) || !std::isfinite(clip.y) || !std::isfinite(clip.z) ||
            !std::isfinite(clip.w)) {
            hasFarOrInvalid = true;
            continue;
        }
        if (clip.w <= 1e-6F) {
            hasNearOrBehind = true;
            continue;
        }
        minClipW = std::min(minClipW, clip.w);
        const float invW = 1.0F / clip.w;
        const float ndcX = clip.x * invW;
        const float ndcY = clip.y * invW;
        const float ndcZ = clip.z * invW;
        if (!std::isfinite(ndcX) || !std::isfinite(ndcY) || !std::isfinite(ndcZ)) {
            hasFarOrInvalid = true;
            continue;
        }
        if (ndcZ >= 1.0F) {
            hasNearOrBehind = true;
            continue;
        }
        if (ndcZ <= 0.0F) {
            hasFarOrInvalid = true;
            continue;
        }
        const float u = 0.5F + 0.5F * ndcX;
        const float v = flippedYViewport ? (0.5F - 0.5F * ndcY) : (0.5F + 0.5F * ndcY);
        minU = std::min(minU, u);
        minV = std::min(minV, v);
        maxU = std::max(maxU, u);
        maxV = std::max(maxV, v);
        nearestDepth = std::max(nearestDepth, ndcZ);
    }

    if (hasNearOrBehind) {
        res.nearestDepth = 1.0F;
        res.rejectReason = gpu::kHzbReasonNearClipOrBehind;
        return res;
    }
    if (hasFarOrInvalid || !(minU <= maxU) || !(minV <= maxV)) {
        res.nearestDepth = nearestDepth;
        res.rejectReason = gpu::kHzbReasonFarOrInvalidDepth;
        return res;
    }

    res.nearestDepth = nearestDepth;
    int extraGuard = 0;
    if (maxWorldAbs > 65536.0F) {
        const float maxDim = static_cast<float>((std::max)(fullW, fullH));
        const float estPxErr = (maxWorldAbs * 2.5e-6F / (std::max)(minClipW, 1e-4F)) * maxDim;
        if (!std::isfinite(estPxErr) || estPxErr > 16.0F) {
            res.rejectReason = gpu::kHzbReasonFarOrInvalidDepth;
            return res;
        }
        extraGuard = static_cast<int>(std::ceil(estPxErr));
    }
    if (minU < 0.0F || maxU > 1.0F || minV < 0.0F || maxV > 1.0F) {
        res.rejectReason = gpu::kHzbReasonPartialOffscreen;
        return res;
    }

    const int guard = static_cast<int>(rectGuardPixels) + extraGuard;
    const int iFullW = static_cast<int>(fullW);
    const int iFullH = static_cast<int>(fullH);
    int rectMinX = static_cast<int>(std::floor(minU * static_cast<float>(fullW))) - guard;
    int rectMinY = static_cast<int>(std::floor(minV * static_cast<float>(fullH))) - guard;
    int rectEndX = static_cast<int>(std::ceil(maxU * static_cast<float>(fullW))) + guard;
    int rectEndY = static_cast<int>(std::ceil(maxV * static_cast<float>(fullH))) + guard;

    rectEndX = std::max(rectEndX, rectMinX + 1);
    rectEndY = std::max(rectEndY, rectMinY + 1);
    rectMinX = std::clamp(rectMinX, 0, iFullW);
    rectMinY = std::clamp(rectMinY, 0, iFullH);
    rectEndX = std::clamp(rectEndX, 0, iFullW);
    rectEndY = std::clamp(rectEndY, 0, iFullH);
    if (rectMinX >= iFullW) {
        rectMinX = iFullW - 1;
        rectEndX = iFullW;
    }
    if (rectMinY >= iFullH) {
        rectMinY = iFullH - 1;
        rectEndY = iFullH;
    }
    if (rectMinX >= rectEndX || rectMinY >= rectEndY) {
        res.rejectReason = gpu::kHzbReasonEmptyOrDegenerateRect;
        return res;
    }

    res.projectedRectPx = {
        static_cast<float>(rectMinX),
        static_cast<float>(rectMinY),
        static_cast<float>(rectEndX),
        static_cast<float>(rectEndY),
    };

    std::uint32_t levelW = fullW;
    std::uint32_t levelH = fullH;
    std::uint32_t firstX = static_cast<std::uint32_t>(rectMinX);
    std::uint32_t firstY = static_cast<std::uint32_t>(rectMinY);
    std::uint32_t lastX = static_cast<std::uint32_t>(rectEndX - 1);
    std::uint32_t lastY = static_cast<std::uint32_t>(rectEndY - 1);
    std::uint32_t chosenMip = 0u;

    for (std::uint32_t m = 0u; m < mipCount; ++m) {
        chosenMip = m;
        if ((lastX - firstX + 1u) <= 2u && (lastY - firstY + 1u) <= 2u) {
            break;
        }
        if (m + 1u >= mipCount) {
            break;
        }
        const std::uint32_t nextW = std::max(1u, levelW >> 1u);
        const std::uint32_t nextH = std::max(1u, levelH >> 1u);
        firstX = promoteCoordDown64(firstX, levelW, nextW);
        firstY = promoteCoordDown64(firstY, levelH, nextH);
        lastX = promoteCoordDown64(lastX, levelW, nextW);
        lastY = promoteCoordDown64(lastY, levelH, nextH);
        levelW = nextW;
        levelH = nextH;
    }

    const auto& mipData = furthestPyramid.levels[chosenMip];
    const auto mipExt = furthestPyramid.levelExtents[chosenMip];
    float furthest = 1.0F;
    std::uint32_t coveredCount = 0u;
    for (std::uint32_t ty = firstY; ty <= lastY; ++ty) {
        const std::size_t row = static_cast<std::size_t>(ty) * mipExt.width;
        for (std::uint32_t tx = firstX; tx <= lastX; ++tx) {
            furthest = std::min(furthest, sanitizeDeviceDepthCpu(mipData[row + tx]));
            ++coveredCount;
        }
    }

    res.selectedMip = chosenMip;
    res.furthestDepth = furthest;
    res.coveredTexelCount = coveredCount;
    res.texelBounds = {firstX, firstY, lastX, lastY};

    const float bias = (std::isfinite(depthBias) && depthBias > 0.0F) ? depthBias : 0.0F;
    if (furthest <= 0.0F) {
        res.visibility = 1u;
        res.rejectReason = gpu::kHzbReasonBackground;
    } else if (nearestDepth + bias < furthest) {
        res.visibility = 0u;
        res.rejectReason = gpu::kHzbReasonOccluded;
    } else {
        res.visibility = 1u;
        res.rejectReason = gpu::kHzbReasonVisibleDepth;
    }
    return res;
}

float scanOriginalDepthMinCpu(
    rhi::Extent2D extent,
    std::span<const float> depthMip0,
    std::array<std::uint32_t, 4> pixelRect) noexcept {
    if (extent.width == 0u || extent.height == 0u ||
        depthMip0.size() < static_cast<std::size_t>(extent.width) * extent.height) {
        return 0.0F;
    }
    const std::uint32_t minX = std::min(pixelRect[0], extent.width);
    const std::uint32_t minY = std::min(pixelRect[1], extent.height);
    const std::uint32_t endX = std::min(pixelRect[2], extent.width);
    const std::uint32_t endY = std::min(pixelRect[3], extent.height);
    if (minX >= endX || minY >= endY) {
        return 0.0F;
    }
    float minZ = 1.0F;
    for (std::uint32_t y = minY; y < endY; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * extent.width;
        for (std::uint32_t x = minX; x < endX; ++x) {
            minZ = std::min(minZ, sanitizeDeviceDepthCpu(depthMip0[row + x]));
        }
    }
    return minZ;
}

} // namespace ar::render
