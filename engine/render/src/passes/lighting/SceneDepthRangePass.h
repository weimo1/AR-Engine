#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>

#include "SdsmGpu.h"
#include "core/Error.h"
#include "params/LightingParams.h"
#include "passes/common/ComputeDispatch.h"
#include "passes/common/RenderContext.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Types.h"

namespace ar::render {

// Distinct C++ contract wrapper sharing the exact 32-byte RenderSceneDepthRangePushParams ABI
// so Init uses strict WriteBuffer (overwrite) while Reduce uses strict Depth2D + ReadWriteBuffer.
struct SceneDepthRangeInitPushParams : gpu::RenderSceneDepthRangePushParams {};
static_assert(
    sizeof(SceneDepthRangeInitPushParams) == sizeof(gpu::RenderSceneDepthRangePushParams));

template <> struct ShaderPushContract<SceneDepthRangeInitPushParams> {
    using Push = SceneDepthRangeInitPushParams;
    static constexpr std::string_view kDefaultLabel = "SceneDepthRangeInit";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{1u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 1> kSlots{{
        writeBufferSlot<gpu::SceneDepthRangeGpu, Push>(&Push::rangeBufferSlot, "rangeBufferSlot"),
    }};
    static std::string summarizePush(const Push& p) {
        return std::to_string(p.width) + "x" + std::to_string(p.height);
    }
};

template <> struct ShaderPushContract<gpu::RenderSceneDepthRangePushParams> {
    using Push = gpu::RenderSceneDepthRangePushParams;
    static constexpr std::string_view kDefaultLabel = "SceneDepthRangeReduce";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{16u, 16u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 2> kSlots{{
        depthSlot<Push>(&Push::depthSlot, "depthSlot", true, false),
        readWriteBufferSlot<gpu::SceneDepthRangeGpu, Push>(
            &Push::rangeBufferSlot, "rangeBufferSlot"),
    }};
    static std::string summarizePush(const Push& p) {
        return std::to_string(p.width) + "x" + std::to_string(p.height);
    }
};

// T145.1 GPU valid scene depth range reduction pass.
// Reads the final main-view Reverse-Z D32Sfloat depth texture (never an intermediate prepass or
// HZB top mip containing background 0.0) and emits a 16-byte SceneDepthRangeGpu transient buffer.
class SceneDepthRangePass {
public:
    SceneDepthRangePass() = default;
    ~SceneDepthRangePass() = default;
    SceneDepthRangePass(const SceneDepthRangePass&) = delete;
    SceneDepthRangePass& operator=(const SceneDepthRangePass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    void release(rhi::BindingSystem& binding) noexcept;
    [[nodiscard]] bool valid() const noexcept {
        return m_initProgram.valid() && m_reduceProgram.valid();
    }

    [[nodiscard]] Buffer render(RenderContext& ctx, Texture finalDepth) const;
    [[nodiscard]] std::expected<RgBuffer, core::Error>
    addToGraph(RenderGraph& graph, RgTexture finalDepth) const;

private:
    ComputeProgram<SceneDepthRangeInitPushParams> m_initProgram{};
    ComputeProgram<gpu::RenderSceneDepthRangePushParams> m_reduceProgram{};
};

} // namespace ar::render
