#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "FrameGpu.h"
#include "InstanceGpu.h"
#include "core/Error.h"
#include "params/GeometryParams.h"
#include "passes/common/RenderContext.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

// GPU cull count layout: visibleCount at byte 0, emittedCommandCount at byte 4.
// Indirect count draws MUST read emittedCommandCount (offset 4), never visibleCount.
struct CullCounts {
    std::uint32_t visibleCount = 0u;
    std::uint32_t emittedCommandCount = 0u;
};
static_assert(sizeof(CullCounts) == 8u);
static_assert(offsetof(CullCounts, emittedCommandCount) == 4u);

template <> struct ShaderPushContract<gpu::RenderCullPushParams> {
    using P = gpu::RenderCullPushParams;
    static constexpr std::string_view kDefaultLabel = "GpuCull";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{64u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<P>, 4> kSlots = {{
        bufferSlot<gpu::InstanceGpu>(&P::instancesSlot, "instancesSlot"),
        bufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
        writeBufferSlot<SceneDrawCommand>(&P::commandsSlot, "commandsSlot"),
        readWriteBufferSlot<CullCounts>(&P::countsSlot, "countsSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "instances=" + std::to_string(push.instanceCount) +
               " capacity=" + std::to_string(push.capacity);
    }
};

struct GpuCullInputs {
    RgBuffer instances{};
    RgBuffer frame{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t capacity = 0u;
    std::string_view labelPrefix{};
};

struct CullInput {
    Buffer instances{};
    Buffer camera{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t commandCapacity = 0u;
    std::string_view labelPrefix{};
};

struct CullOutput {
    Buffer commands{};
    Buffer counts{};
};

class GpuCullPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    [[nodiscard]] CullOutput render(RenderContext& ctx, const CullInput& input) const;
    [[nodiscard]] std::expected<GpuCullOutputs, core::Error>
    addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const;
    void release() noexcept;

private:
    ComputeProgram<gpu::RenderCullPushParams> m_cull{};
};

} // namespace ar::render
