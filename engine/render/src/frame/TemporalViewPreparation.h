#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <vector>

#include "InstanceGpu.h"
#include "TemporalGpu.h"
#include "core/Error.h"
#include "frame/ViewHistoryStore.h"
#include "render/View.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Handles.h"

namespace ar::rhi {
class Device;
} // namespace ar::rhi

namespace ar::render {

class RenderGraph;

// Explicit consumer-driven demand for per-view temporal processing.
// Having a valid ViewHistoryKey never activates temporal work on its own; Off / FXAA paths pay
// zero O(N) instance traversal, zero hash-table allocation, and zero GPU history bandwidth.
struct TemporalRequirements {
    bool motionVectors = false;
    bool projectionJitter = false;
    bool objectHistory = false;
    bool colorHistory = false;
    bool depthHistory = false;
    bool aoHistory = false;
    bool aoPhase = false;
    bool taaResolve = false;
    bool gtaoTemporal = false;

    [[nodiscard]] constexpr bool active() const noexcept {
        return motionVectors || projectionJitter || objectHistory || colorHistory || depthHistory ||
               aoHistory || aoPhase || taaResolve || gtaoTemporal;
    }
};

[[nodiscard]] TemporalRequirements deriveTemporalRequirements(const ViewDesc& view) noexcept;

// Per-view ring-slot GPU buffers dedicated to temporal inputs (cull frustum, temporal matrices,
// and per-instance previous transforms). Owned by Renderer's per-slot ViewBuffers.
struct TemporalViewGpuBuffers {
    rhi::Device& device;
    rhi::BufferHandle cullFrame{};
    rhi::BufferHandle temporalView{};
    rhi::BufferHandle prevTransforms{};
    std::uint32_t prevTransformCapacity = 0u;

    explicit TemporalViewGpuBuffers(rhi::Device& owner) noexcept : device(owner) {}
    TemporalViewGpuBuffers(const TemporalViewGpuBuffers&) = delete;
    TemporalViewGpuBuffers& operator=(const TemporalViewGpuBuffers&) = delete;
    ~TemporalViewGpuBuffers();
};

// Move-only RAII scope for a prepared temporal view. Automatically rolls back staged history if
// Renderer::renderView() fails before RenderPipeline::addToGraph() succeeds.
class PreparedTemporalView {
public:
    PreparedTemporalView() = default;
    PreparedTemporalView(
        ViewDesc effectiveView,
        TemporalRequirements requirements,
        ViewHistoryLease lease,
        ViewHistoryStore* store,
        ViewHistoryKey pendingKey,
        bool armed) noexcept;
    ~PreparedTemporalView();

    PreparedTemporalView(const PreparedTemporalView&) = delete;
    PreparedTemporalView& operator=(const PreparedTemporalView&) = delete;
    PreparedTemporalView(PreparedTemporalView&& other) noexcept;
    PreparedTemporalView& operator=(PreparedTemporalView&& other) noexcept;

    [[nodiscard]] const ViewDesc& effectiveView() const noexcept {
        return m_effectiveView;
    }
    [[nodiscard]] const TemporalRequirements& requirements() const noexcept {
        return m_requirements;
    }
    [[nodiscard]] const ViewHistoryLease& lease() const noexcept {
        return m_lease;
    }

    void disarm() noexcept {
        m_armed = false;
    }

private:
    ViewDesc m_effectiveView{};
    TemporalRequirements m_requirements{};
    ViewHistoryLease m_lease{};
    ViewHistoryStore* m_store = nullptr;
    ViewHistoryKey m_pendingKey{};
    bool m_armed = false;
};

// Stage 1: Computes TemporalRequirements, resolves/stages ViewHistoryStore lease (or O(1) disabled
// handling), and applies subpixel camera jitter if requested.
[[nodiscard]] std::expected<PreparedTemporalView, core::Error> prepareTemporalView(
    ViewHistoryStore& historyStore,
    const ViewDesc& view,
    std::span<const gpu::InstanceGpu> cpuInstances,
    std::span<const std::uint64_t> cpuObjectIds,
    std::vector<gpu::InstancePrevTransformGpu>& scratchPrevTransforms);

// Stage 2: Uploads conservative cull frame, TemporalViewGpu, previous instance transforms, and
// imports cross-frame read/write history images into the RenderGraph as required.
[[nodiscard]] std::expected<void, core::Error> populateTemporalPipelineInputs(
    rhi::Device& device,
    RenderGraph& graph,
    TemporalViewGpuBuffers& buffers,
    const PreparedTemporalView& temporal,
    std::span<const gpu::InstancePrevTransformGpu> scratchPrevTransforms,
    RenderPipelineInputs& inputs);

} // namespace ar::render
