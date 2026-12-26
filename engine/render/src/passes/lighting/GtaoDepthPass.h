#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "FrameGpu.h"
#include "core/Error.h"
#include "params/GtaoParams.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"
#include "render/graph/RenderGraphTypes.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderGtaoDepthPushParams> {
    using P = gpu::RenderGtaoDepthPushParams;
    static constexpr std::string_view kDefaultLabel = "GtaoDepth";
    static constexpr std::array<ShaderSlotSpec<P>, 2> kSlots = {{
        depthOrColorSlot(&P::sourceSlot, "sourceSlot", rhi::Format::R32Float, true),
        optionalBufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "level=" + std::to_string(push.level) + " out=" + std::to_string(push.outputWidth) +
               "x" + std::to_string(push.outputHeight) +
               " radius=" + std::to_string(push.radiusMeters);
    }
};

template <> struct ShaderPushContract<gpu::RenderGtaoDepthComputePushParams> {
    using P = gpu::RenderGtaoDepthComputePushParams;
    static constexpr std::string_view kDefaultLabel = "GtaoDepthCompute";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<P>, 7> kSlots = {{
        depthSlot(&P::depthSlot, "depthSlot"),
        bufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
        writeStorageTextureSlot(&P::outMip0Slot, "outMip0Slot", rhi::Format::R32Float, true),
        optionalWriteStorageTextureSlot(&P::outMip1Slot, "outMip1Slot", rhi::Format::R32Float),
        optionalWriteStorageTextureSlot(&P::outMip2Slot, "outMip2Slot", rhi::Format::R32Float),
        optionalWriteStorageTextureSlot(&P::outMip3Slot, "outMip3Slot", rhi::Format::R32Float),
        optionalWriteStorageTextureSlot(&P::outMip4Slot, "outMip4Slot", rhi::Format::R32Float),
    }};

    static std::string summarizePush(const P& push) {
        return "levels=" + std::to_string(push.levelCount) +
               " full=" + std::to_string(push.fullWidth) + "x" + std::to_string(push.fullHeight) +
               " radius=" + std::to_string(push.radiusMeters);
    }
};

struct GtaoDepthLevelSlice {
    std::uint32_t beginX = 0u;
    std::uint32_t beginY = 0u;
    std::uint32_t endX = 0u;
    std::uint32_t endY = 0u;
};

struct GtaoDepthWorkgroupPartition {
    std::uint32_t levelCount = 0u;
    std::array<rhi::Extent2D, 5> extents{};
    std::array<GtaoDepthLevelSlice, 5> slices{};
};

[[nodiscard]] rhi::Extent2D
computeGtaoDepthDispatchGroups(rhi::Extent2D fullExtent, std::uint32_t levelCount) noexcept;

[[nodiscard]] GtaoDepthWorkgroupPartition computeGtaoDepthWorkgroupPartition(
    rhi::Extent2D fullExtent,
    std::uint32_t levelCount,
    std::uint32_t groupX,
    std::uint32_t groupY) noexcept;

struct GtaoDepthChain {
    Texture viewDepth{};
    std::uint32_t levels = 0u;

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return levels != 0u && viewDepth.valid();
    }
};

// Prefilters Reverse-Z main depth into a positive view-distance R32F mip pyramid (up to 5 levels)
// for wide-radius GTAO marching without dropping odd-edge texels. Supports multi-pass Raster
// (default) and single-dispatch Compute backends sharing the same numerical contract.
class GtaoDepthPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] GtaoDepthChain render(
        RenderContext& ctx,
        Texture depth,
        Buffer camera,
        float radiusMeters,
        float falloff,
        GtaoDepthBackend backend = GtaoDepthBackend::Raster) const;

    [[nodiscard]] std::expected<GtaoDepthChain, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture depth,
        RgBuffer camera,
        float radius,
        float falloff,
        GtaoDepthBackend backend = GtaoDepthBackend::Raster) const;

    void release() noexcept {
        m_depth.reset();
        m_computeDepth.reset();
        m_computeSupport = {};
    }

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_depth.valid();
    }

    [[nodiscard]] const GtaoDepthComputeSupport& computeSupport() const noexcept {
        return m_computeSupport;
    }

private:
    FullscreenProgram<gpu::RenderGtaoDepthPushParams> m_depth{};
    ComputeProgram<gpu::RenderGtaoDepthComputePushParams> m_computeDepth{};
    GtaoDepthComputeSupport m_computeSupport{};
};

} // namespace ar::render
