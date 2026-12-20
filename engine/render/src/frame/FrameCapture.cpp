#include "render/frame/FrameCapture.h"

#include "passes/common/CheckedGraphPass.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ar::render {
namespace {

[[nodiscard]] std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) noexcept {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

[[nodiscard]] bool isBgraFormat(rhi::Format format) noexcept {
    return format == rhi::Format::Bgra8Unorm || format == rhi::Format::Bgra8Srgb;
}

[[nodiscard]] core::Error
makeCaptureError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

} // namespace

std::vector<std::array<std::uint32_t, 2>> FrameCapture::computeProbePixels(
    std::span<const std::array<float, 2>> normalizedCoords, rhi::Extent2D extent) {
    std::vector<std::array<std::uint32_t, 2>> pixels;
    if (extent.width == 0u || extent.height == 0u || normalizedCoords.empty()) {
        return pixels;
    }
    pixels.reserve(normalizedCoords.size());
    const float maxX = static_cast<float>(extent.width - 1u);
    const float maxY = static_cast<float>(extent.height - 1u);
    for (const auto& uv : normalizedCoords) {
        const auto px = static_cast<std::uint32_t>(
            std::clamp(std::floor(uv[0] * static_cast<float>(extent.width)), 0.F, maxX));
        const auto py = static_cast<std::uint32_t>(
            std::clamp(std::floor(uv[1] * static_cast<float>(extent.height)), 0.F, maxY));
        pixels.push_back({px, py});
    }
    return pixels;
}

void FrameCapture::swizzleBgraIfNeeded(
    std::span<std::uint8_t> pixels, rhi::Format format) noexcept {
    if (!isBgraFormat(format)) {
        return;
    }
    for (std::size_t i = 0u; i + 3u < pixels.size(); i += 4u) {
        std::swap(pixels[i], pixels[i + 2u]);
    }
}

std::expected<CaptureTicket, core::Error>
FrameCapture::addToGraph(rhi::Device& device, RenderGraph& graph, const CaptureRequest& request) {
    if (!request.colorTarget.valid() || request.outputExtent.width == 0u ||
        request.outputExtent.height == 0u) {
        return std::unexpected(makeCaptureError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "FrameCapture::addToGraph requires a valid color target and non-zero outputExtent"));
    }

    CaptureTicket ticket{};
    ticket.viewId = request.viewId;
    ticket.submittedFrame = request.submittedFrame;
    ticket.outputExtent = request.outputExtent;
    ticket.outputFormat = request.outputFormat;
    ticket.sceneExtent = (request.sceneExtent.width > 0u && request.sceneExtent.height > 0u)
                             ? request.sceneExtent
                             : request.outputExtent;
    ticket.camera = request.camera;
    ticket.cpuVisibleCountOverride = request.cpuVisibleCountOverride;

    ticket.rgbaBytes = std::uint64_t{request.outputExtent.width} * request.outputExtent.height * 4u;
    std::uint64_t totalBytes = alignUp(ticket.rgbaBytes, 16u);

    const bool hasProbeLayout =
        (request.probeLayout != nullptr && !request.probeLayout->normalizedCoords.empty() &&
         request.probeLayout->sampleStrideBytes > 0u);
    if (hasProbeLayout) {
        ticket.probeStride = request.probeLayout->sampleStrideBytes;
        ticket.probeAttachmentOffsets = request.probeLayout->attachmentByteOffsets;
        if (request.sceneOutputs != nullptr) {
            ticket.captureProbes = true;
            ticket.probeOffset = totalBytes;
            auto pixels = std::make_shared<std::vector<std::array<std::uint32_t, 2>>>(
                computeProbePixels(request.probeLayout->normalizedCoords, ticket.sceneExtent));
            ticket.probeBytes = std::uint64_t{ticket.probeStride} * pixels->size();
            ticket.probePixels = std::move(pixels);
            totalBytes = alignUp(ticket.probeOffset + ticket.probeBytes, 16u);
        } else {
            // Empty-scene GBuffer capture: synthesize zero-depth probe samples matching clear
            // state using outputExtent.
            ticket.synthesizeEmptyProbes = true;
            ticket.probePixels = std::make_shared<std::vector<std::array<std::uint32_t, 2>>>(
                computeProbePixels(request.probeLayout->normalizedCoords, ticket.outputExtent));
        }
    }

    if (request.sceneOutputs != nullptr && request.sceneOutputs->visible.has_value() &&
        request.scene != nullptr) {
        ticket.captureIndirect = true;
        ticket.scene = request.scene;
        ticket.indirectReadCapacity =
            (std::min)(request.indirectCapacity,
                       static_cast<std::uint32_t>(request.scene->instances(false).size()));
        ticket.indirectCountsOffset = totalBytes;
        totalBytes = alignUp(ticket.indirectCountsOffset + 8u, 16u);
        ticket.indirectCmdsOffset = totalBytes;
        totalBytes = alignUp(
            ticket.indirectCmdsOffset + std::uint64_t{(std::max)(1u, ticket.indirectReadCapacity)} *
                                            sizeof(SceneDrawCommand),
            16u);
    }

    auto buf = device.buffers().create(
        {totalBytes,
         rhi::BufferUsage::TransferDst,
         rhi::MemoryDomain::GpuToCpu,
         "FrameCaptureReadback"});
    if (!buf) {
        return std::unexpected(buf.error());
    }
    ticket.readbackBuffer = *buf;

    const RgBuffer dstRg = graph.importBuffer(
        "CaptureDst",
        device.buffers(),
        ticket.readbackBuffer,
        RgBufferSyncState{},
        RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

    struct CaptureData {
        RgTransferTexture colorSrc{};
        RgTransferTexture baseColorSrc{};
        RgTransferTexture normalSrc{};
        RgTransferTexture materialSrc{};
        RgTransferTexture depthSrc{};
        RgTransferTexture hdrSrc{};
        RgTransferTexture emissiveAoSrc{};
        RgTransferBuffer countsSrc{};
        RgTransferBuffer cmdsSrc{};
        RgTransferBuffer dst{};
        rhi::Extent2D swapExtent{};
        bool hasProbes = false;
        bool hasIndirect = false;
        std::uint64_t probeOffset = 0u;
        std::uint32_t probeStride = 0u;
        std::array<std::uint32_t, 6> probeOffsets{};
        std::uint64_t countsOffset = 0u;
        std::uint64_t cmdsOffset = 0u;
        std::uint32_t cmdCount = 0u;
    };

    const auto pixelsShared = ticket.probePixels;
    const auto passResult = addCheckedTransferPass<CaptureData>(
        graph,
        "FrameCaptureReadback",
        [&](TransferPassBuilder& b, CaptureData& d) {
            b.markSideEffect();
            d.colorSrc = b.readTexture(request.colorTarget);
            d.swapExtent = ticket.outputExtent;
            d.hasProbes = ticket.captureProbes;
            d.hasIndirect = ticket.captureIndirect;
            d.probeOffset = ticket.probeOffset;
            d.probeStride = ticket.probeStride;
            d.probeOffsets = ticket.probeAttachmentOffsets;
            d.countsOffset = ticket.indirectCountsOffset;
            d.cmdsOffset = ticket.indirectCmdsOffset;
            d.cmdCount = ticket.indirectReadCapacity;
            if (ticket.captureProbes && request.sceneOutputs != nullptr) {
                d.baseColorSrc = b.readTexture(request.sceneOutputs->gbuffer.baseColor);
                d.normalSrc = b.readTexture(request.sceneOutputs->gbuffer.normal);
                d.materialSrc = b.readTexture(request.sceneOutputs->gbuffer.material);
                d.depthSrc = b.readTexture(
                    request.sceneOutputs->gbuffer.depth,
                    RgSubresourceRange::all(rhi::ImageAspect::Depth));
                d.hdrSrc = b.readTexture(request.sceneOutputs->hdr);
                d.emissiveAoSrc = b.readTexture(request.sceneOutputs->gbuffer.emissiveAo);
            }
            if (ticket.captureIndirect && request.sceneOutputs != nullptr &&
                request.sceneOutputs->visible.has_value()) {
                d.countsSrc = b.readBuffer(request.sceneOutputs->visible->counts);
                d.cmdsSrc = b.readBuffer(request.sceneOutputs->visible->commands);
            }
            d.dst = b.writeBuffer(dstRg).token;
        },
        [pixelsShared](TransferContext& ctx, const CaptureData& d) {
            rhi::BufferImageCopyRegion full{};
            full.bufferOffset = 0u;
            full.aspect = rhi::ImageAspect::Color;
            full.imageExtent = {d.swapExtent.width, d.swapExtent.height, 1u};
            ctx.copyImageToBuffer(d.colorSrc, d.dst, std::span{&full, 1u});

            if (d.hasProbes && pixelsShared != nullptr) {
                const std::array<std::pair<RgTransferTexture, rhi::ImageAspect>, 6> sources{{
                    {d.baseColorSrc, rhi::ImageAspect::Color},
                    {d.normalSrc, rhi::ImageAspect::Color},
                    {d.materialSrc, rhi::ImageAspect::Color},
                    {d.depthSrc, rhi::ImageAspect::Depth},
                    {d.hdrSrc, rhi::ImageAspect::Color},
                    {d.emissiveAoSrc, rhi::ImageAspect::Color},
                }};
                for (std::size_t a = 0u; a < sources.size(); ++a) {
                    if (a == 5u && d.probeOffsets[5] == 0u) {
                        continue;
                    }
                    std::vector<rhi::BufferImageCopyRegion> regions;
                    regions.reserve(pixelsShared->size());
                    for (std::size_t j = 0u; j < pixelsShared->size(); ++j) {
                        rhi::BufferImageCopyRegion r{};
                        r.bufferOffset =
                            d.probeOffset + std::uint64_t{j} * d.probeStride + d.probeOffsets[a];
                        r.aspect = sources[a].second;
                        r.imageOffset = {
                            static_cast<std::int32_t>((*pixelsShared)[j][0]),
                            static_cast<std::int32_t>((*pixelsShared)[j][1]),
                            0};
                        r.imageExtent = {1u, 1u, 1u};
                        regions.push_back(r);
                    }
                    ctx.copyImageToBuffer(sources[a].first, d.dst, regions);
                }
            }

            if (d.hasIndirect) {
                const rhi::BufferCopyRegion cntCopy{0u, d.countsOffset, 8u};
                ctx.copyBuffer(d.countsSrc, d.dst, std::span{&cntCopy, 1u});
                if (d.cmdCount > 0u) {
                    const std::uint64_t wantBytes =
                        std::uint64_t{d.cmdCount} * sizeof(SceneDrawCommand);
                    const std::uint64_t copyBytes =
                        (std::min)(ctx.bufferSize(d.cmdsSrc), wantBytes);
                    if (copyBytes > 0u) {
                        const rhi::BufferCopyRegion cmdCopy{0u, d.cmdsOffset, copyBytes};
                        ctx.copyBuffer(d.cmdsSrc, d.dst, std::span{&cmdCopy, 1u});
                    }
                }
            }
        });

    if (!passResult) {
        static_cast<void>(device.buffers().destroy(ticket.readbackBuffer));
        ticket = {};
        return std::unexpected(makeCaptureError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "FrameCapture failed to register FrameCaptureReadback transfer pass in RenderGraph"));
    }

    return ticket;
}

void FrameCapture::onSubmitted(CaptureTicket& ticket, rhi::SyncPoint syncPoint) noexcept {
    if (!ticket.valid() || ticket.submitted || !syncPoint.valid()) {
        return;
    }
    ticket.syncPoint = syncPoint;
    ticket.submitted = true;
}

void FrameCapture::onAborted(rhi::Device& device, CaptureTicket& ticket) noexcept {
    if (ticket.submitted) {
        discardSubmitted(device, ticket);
        return;
    }
    if (ticket.readbackBuffer.valid()) {
        static_cast<void>(device.buffers().destroy(ticket.readbackBuffer));
    }
    ticket = {};
}

void FrameCapture::discardSubmitted(rhi::Device& device, CaptureTicket& ticket) noexcept {
    if (ticket.readbackBuffer.valid()) {
        // RetireQueue keeps the buffer alive until the submitted SyncPoint recorded during
        // command submission completes; never waitIdle or reclaim eagerly here.
        static_cast<void>(device.buffers().destroy(ticket.readbackBuffer));
    }
    ticket = {};
}

std::expected<CaptureResult, core::Error>
FrameCapture::waitAndDecode(rhi::Device& device, CaptureTicket& ticket) {
    if (!ticket.valid() || !ticket.submitted || !ticket.syncPoint.has_value()) {
        return std::unexpected(makeCaptureError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "FrameCapture::waitAndDecode requires a submitted CaptureTicket with SyncPoint"));
    }

    auto cleanup = [&]() noexcept {
        if (ticket.readbackBuffer.valid()) {
            static_cast<void>(device.buffers().destroy(ticket.readbackBuffer));
        }
        ticket = {};
    };

    if (auto waited = device.queues().wait(*ticket.syncPoint); !waited) {
        cleanup();
        return std::unexpected(waited.error());
    }

    CaptureResult result{};
    result.viewId = ticket.viewId;
    result.submittedFrame = ticket.submittedFrame;
    result.width = ticket.outputExtent.width;
    result.height = ticket.outputExtent.height;
    result.sceneWidth = ticket.sceneExtent.width;
    result.sceneHeight = ticket.sceneExtent.height;
    result.camera = ticket.camera;
    result.rgba.resize(static_cast<std::size_t>(ticket.rgbaBytes));

    if (auto read = device.buffers().read(
            ticket.readbackBuffer, 0u, std::as_writable_bytes(std::span{result.rgba}));
        !read) {
        cleanup();
        return std::unexpected(read.error());
    }
    swizzleBgraIfNeeded(result.rgba, ticket.outputFormat);

    if (ticket.captureProbes && ticket.probePixels != nullptr) {
        auto& raw = result.rawProbes.emplace();
        raw.sampleStrideBytes = ticket.probeStride;
        raw.attachmentByteOffsets = ticket.probeAttachmentOffsets;
        raw.pixels = *ticket.probePixels;
        raw.includesHdr = true;
        raw.extentWidth = ticket.sceneExtent.width;
        raw.extentHeight = ticket.sceneExtent.height;
        raw.bytes.resize(static_cast<std::size_t>(ticket.probeBytes));
        if (auto read = device.buffers().read(ticket.readbackBuffer, ticket.probeOffset, raw.bytes);
            !read) {
            cleanup();
            return std::unexpected(read.error());
        }
    } else if (ticket.synthesizeEmptyProbes && ticket.probePixels != nullptr) {
        auto& raw = result.rawProbes.emplace();
        raw.sampleStrideBytes = ticket.probeStride;
        raw.attachmentByteOffsets = ticket.probeAttachmentOffsets;
        raw.includesHdr = true;
        raw.extentWidth = ticket.outputExtent.width;
        raw.extentHeight = ticket.outputExtent.height;
        raw.pixels = *ticket.probePixels;
        raw.bytes.assign(
            static_cast<std::size_t>(raw.sampleStrideBytes) * raw.pixels.size(), std::byte{0});
    }

    if (ticket.captureIndirect && ticket.scene != nullptr) {
        std::array<std::uint32_t, 2> counts{};
        if (auto read = device.buffers().read(
                ticket.readbackBuffer,
                ticket.indirectCountsOffset,
                std::as_writable_bytes(std::span{counts}));
            !read) {
            cleanup();
            return std::unexpected(read.error());
        }
        const std::uint32_t emitted = (std::min)(counts[1], ticket.indirectReadCapacity);
        auto& vis = result.indirect.emplace();
        vis.visible = ticket.cpuVisibleCountOverride.has_value() ? *ticket.cpuVisibleCountOverride
                                                                 : counts[0];
        vis.drawnIds.clear();
        if (emitted > 0u) {
            std::vector<SceneDrawCommand> cmds(emitted);
            if (auto read = device.buffers().read(
                    ticket.readbackBuffer,
                    ticket.indirectCmdsOffset,
                    std::as_writable_bytes(std::span{cmds}));
                !read) {
                cleanup();
                return std::unexpected(read.error());
            }
            const auto objectIds = ticket.scene->objectIds();
            vis.drawnIds.reserve(emitted);
            for (const auto& cmd : cmds) {
                if (cmd.firstInstance < objectIds.size()) {
                    vis.drawnIds.push_back(objectIds[cmd.firstInstance]);
                }
            }
            std::ranges::sort(vis.drawnIds);
        }
    }

    cleanup();
    return result;
}

} // namespace ar::render
