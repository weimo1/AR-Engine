#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "core/Error.h"
#include "render/presentation/PresentationSpec.h"
#include "render/graph/RenderGraph.h"
#include "render/RenderPipeline.h"
#include "render/RenderWorld.h"
#include "render/View.h"
#include "rhi/Buffer.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/Queue.h"

namespace ar::render {

struct CaptureRequest {
    std::uint32_t viewId = 0u;
    std::uint64_t submittedFrame = 0u;
    RgTexture colorTarget{};
    rhi::Extent2D outputExtent{};
    rhi::Format outputFormat = rhi::Format::Undefined;
    rhi::Extent2D sceneExtent{};
    CameraData camera{};
    const RenderPipelineOutputs* sceneOutputs = nullptr;
    const AttachmentProbeLayout* probeLayout = nullptr;
    std::shared_ptr<const WorldSceneSnapshot> scene{};
    std::uint32_t indirectCapacity = 0u;
    std::optional<std::uint32_t> cpuVisibleCountOverride{};
};

struct CaptureResult {
    std::uint32_t viewId = 0u;
    std::uint64_t submittedFrame = 0u;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t sceneWidth = 0u;
    std::uint32_t sceneHeight = 0u;
    CameraData camera{};
    std::vector<std::uint8_t> rgba;
    std::optional<RawProbeCapture> rawProbes;
    struct IndirectVisibility {
        std::uint32_t visible = 0u;
        std::vector<std::uint64_t> drawnIds;
    };
    std::optional<IndirectVisibility> indirect;
};

struct CaptureTicket {
    std::uint32_t viewId = 0u;
    std::uint64_t submittedFrame = 0u;
    rhi::BufferHandle readbackBuffer{};
    std::optional<rhi::SyncPoint> syncPoint{};
    rhi::Extent2D outputExtent{};
    rhi::Format outputFormat = rhi::Format::Undefined;
    rhi::Extent2D sceneExtent{};
    CameraData camera{};
    std::uint64_t rgbaBytes = 0u;
    bool captureProbes = false;
    bool synthesizeEmptyProbes = false;
    std::uint64_t probeOffset = 0u;
    std::uint64_t probeBytes = 0u;
    std::uint32_t probeStride = 0u;
    std::array<std::uint32_t, 6> probeAttachmentOffsets{};
    std::shared_ptr<const std::vector<std::array<std::uint32_t, 2>>> probePixels{};
    bool captureIndirect = false;
    std::uint64_t indirectCountsOffset = 0u;
    std::uint64_t indirectCmdsOffset = 0u;
    std::uint32_t indirectReadCapacity = 0u;
    std::optional<std::uint32_t> cpuVisibleCountOverride{};
    std::shared_ptr<const WorldSceneSnapshot> scene{};
    bool submitted = false;

    [[nodiscard]] bool valid() const noexcept {
        return readbackBuffer.valid();
    }
};

// Peer component in `ar_render` owning capture readback staging, RenderGraph copy pass
// declaration, ticket metadata snapshot, and decoded readback results.
// Never allocates GPU buffers before the first request, and adds no graph pass when unused.
class FrameCapture {
public:
    FrameCapture() = default;
    ~FrameCapture() = default;
    FrameCapture(const FrameCapture&) = delete;
    FrameCapture& operator=(const FrameCapture&) = delete;

    // Allocates a readback buffer and appends the "FrameCaptureReadback" transfer pass to `graph`.
    // Fails cleanly (destroying any allocated buffer) if parameters are invalid or graph insertion
    // fails.
    [[nodiscard]] std::expected<CaptureTicket, core::Error>
    addToGraph(rhi::Device& device, RenderGraph& graph, const CaptureRequest& request);

    // Binds the GPU completion point once after `RenderFrame::submit()` succeeds.
    // Ignores invalid tickets, invalid SyncPoints, or duplicate calls on an already-submitted
    // ticket so a previously handed-off completion point is never overwritten.
    void onSubmitted(CaptureTicket& ticket, rhi::SyncPoint syncPoint) noexcept;

    // Releases an unsubmitted ticket when the frame fails or is cancelled before `endFrame()`
    // submits work to the GPU.
    void onAborted(rhi::Device& device, CaptureTicket& ticket) noexcept;

    // Discards an already-submitted ticket (e.g. Present returned OutOfDate or error) by retiring
    // its readback buffer through RHI RetireQueue (protected by SyncPoint).
    void discardSubmitted(rhi::Device& device, CaptureTicket& ticket) noexcept;

    // Waits on the ticket's SyncPoint, reads back and decodes RGBA (with BGRA swizzle), raw GBuffer
    // probes (preserving sceneExtent), and indirect visibility IDs (against the ticket's frozen
    // world scene snapshot), then retires the readback buffer.
    [[nodiscard]] std::expected<CaptureResult, core::Error>
    waitAndDecode(rhi::Device& device, CaptureTicket& ticket);

    // Pure CPU helper: clamps normalized UV probe coordinates into pixel indices of `extent`.
    [[nodiscard]] static std::vector<std::array<std::uint32_t, 2>> computeProbePixels(
        std::span<const std::array<float, 2>> normalizedCoords, rhi::Extent2D extent);

    // Pure CPU helper: swizzles BGRA8 pixel buffer in-place when `format` is BGRA.
    static void swizzleBgraIfNeeded(std::span<std::uint8_t> pixels, rhi::Format format) noexcept;
};

} // namespace ar::render
