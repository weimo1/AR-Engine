#include "passes/common/RenderContext.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string>

#include "FrameGpu.h"

namespace ar::render {

namespace detail {

bool rangesOverlap(
    RgTexture readTex,
    const RgSubresourceRange& readRange,
    RgTexture writeTex,
    const RgSubresourceRange& writeRange) noexcept {
    if (!readTex.valid() || !writeTex.valid()) {
        return false;
    }
    if (readTex.id != writeTex.id || readTex.graphGen != writeTex.graphGen) {
        return false;
    }
    const std::uint32_t readEnd = readRange.levelCount == rhi::kRemainingMipLevels
                                      ? 0xFFFFu
                                      : (readRange.baseMipLevel + readRange.levelCount);
    const std::uint32_t writeEnd = writeRange.levelCount == rhi::kRemainingMipLevels
                                       ? 0xFFFFu
                                       : (writeRange.baseMipLevel + writeRange.levelCount);
    const bool mipOverlap = readRange.baseMipLevel < writeEnd && writeRange.baseMipLevel < readEnd;
    if (!mipOverlap) {
        return false;
    }
    const std::uint32_t readLayerEnd = readRange.layerCount == rhi::kRemainingArrayLayers
                                           ? 0xFFFFu
                                           : (readRange.baseArrayLayer + readRange.layerCount);
    const std::uint32_t writeLayerEnd = writeRange.layerCount == rhi::kRemainingArrayLayers
                                            ? 0xFFFFu
                                            : (writeRange.baseArrayLayer + writeRange.layerCount);
    return readRange.baseArrayLayer < writeLayerEnd && writeRange.baseArrayLayer < readLayerEnd;
}

std::string_view formatMipLabel(
    std::array<char, 48>& storage, std::string_view prefix, std::uint32_t mipLevel) noexcept {
    const std::size_t maxPrefix = std::min(prefix.size(), storage.size() - 12u);
    std::memcpy(storage.data(), prefix.data(), maxPrefix);
    storage[maxPrefix] = '.';
    const auto [ptr, ec] =
        std::to_chars(storage.data() + maxPrefix + 1u, storage.data() + storage.size(), mipLevel);
    if (ec != std::errc{}) {
        return prefix;
    }
    return std::string_view{storage.data(), static_cast<std::size_t>(ptr - storage.data())};
}

std::optional<core::Error> validateFullscreenTarget(
    const RenderGraph& graph,
    std::string_view diagName,
    std::string_view passLabel,
    FullscreenWriteMode pipelineWriteMode,
    rhi::Format pipelineFormat,
    const TextureWriteIntent& target) {
    if (!target.valid()) {
        return makeContractError(
            diagName,
            passLabel,
            "valid unconsumed TextureWriteIntent",
            "invalid or already consumed");
    }
    if (!isWriteModeCompatible(pipelineWriteMode, target.mode())) {
        return makeContractError(
            diagName,
            passLabel,
            "write intent matching pipeline blend mode",
            "incompatible write mode");
    }
    const auto liveDesc = graph.textureDesc(target.currentRg());
    if (!liveDesc) {
        return makeContractError(
            diagName,
            passLabel,
            "target texture belonging to active graph",
            "invalid or stale handle");
    }
    if (pipelineFormat != rhi::Format::Undefined && liveDesc->format != pipelineFormat) {
        return makeContractError(
            diagName, passLabel, "target format matching prepared PSO", "format mismatch");
    }
    if (target.isSingleMip() && target.mipLevel() >= liveDesc->mipLevels) {
        return makeContractError(
            diagName,
            passLabel,
            "target mip within chain bounds",
            std::to_string(target.mipLevel()));
    }
    return std::nullopt;
}

std::optional<core::Error> validateRawBindings(
    const RenderGraph& graph,
    std::string_view diagName,
    std::span<const RawTextureBinding> textures,
    std::span<const RawBufferBinding> buffers,
    std::span<const RawSamplerBinding> samplers,
    RgTexture targetRg,
    const RgSubresourceRange& targetRange) {
    for (const auto& entry : textures) {
        const std::string_view fieldName = entry.diagField();
        switch (entry.kind) {
        case TextureBindKind::Depth2D: {
            auto desc = requireImage2D(
                graph,
                diagName,
                fieldName,
                entry.texture,
                rhi::Format::D32Sfloat,
                entry.req.extent,
                entry.req.requireSingleMip);
            if (!desc) {
                return std::move(desc.error());
            }
            if (rangesOverlap(entry.texture, RgSubresourceRange::all(), targetRg, targetRange)) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "non-overlapping read/write subresource",
                    "same depth target");
            }
            break;
        }
        case TextureBindKind::Color2D: {
            std::expected<RgTextureDesc, core::Error> desc =
                entry.req.format != rhi::Format::Undefined ? requireImage2D(
                                                                 graph,
                                                                 diagName,
                                                                 fieldName,
                                                                 entry.texture,
                                                                 entry.req.format,
                                                                 entry.req.extent,
                                                                 entry.req.requireSingleMip)
                                                           : requireColor2D(
                                                                 graph,
                                                                 diagName,
                                                                 fieldName,
                                                                 entry.texture,
                                                                 entry.req.extent,
                                                                 entry.req.requireSingleMip);
            if (!desc) {
                return std::move(desc.error());
            }
            if (entry.isSingleMip && entry.singleMipLevel >= desc->mipLevels) {
                return makeContractError(
                    diagName, fieldName, "valid mip level", std::to_string(entry.singleMipLevel));
            }
            if (rangesOverlap(entry.texture, entry.range, targetRg, targetRange)) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "non-overlapping read/write subresource",
                    "overlapping source and destination target");
            }
            break;
        }
        case TextureBindKind::ColorCube: {
            auto desc = requireColorCube(graph, diagName, fieldName, entry.texture);
            if (!desc) {
                return std::move(desc.error());
            }
            break;
        }
        case TextureBindKind::Depth2DArray: {
            auto desc = requireDepth2DArray(
                graph,
                diagName,
                fieldName,
                entry.texture,
                entry.minArrayLayers,
                entry.req.extent,
                entry.req.requireSingleMip);
            if (!desc) {
                return std::move(desc.error());
            }
            if (rangesOverlap(entry.texture, entry.range, targetRg, targetRange)) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "non-overlapping read/write subresource",
                    "same depth array target");
            }
            break;
        }
        case TextureBindKind::Depth2DLayer: {
            auto desc = requireDepth2DArray(
                graph,
                diagName,
                fieldName,
                entry.texture,
                entry.range.baseArrayLayer + 1u,
                entry.req.extent,
                entry.req.requireSingleMip);
            if (!desc) {
                return std::move(desc.error());
            }
            if (rangesOverlap(entry.texture, entry.range, targetRg, targetRange)) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "non-overlapping read/write subresource",
                    "same depth layer target");
            }
            break;
        }
        }
    }

    for (const auto& entry : buffers) {
        const std::string_view fieldName = entry.diagField();
        if (entry.overflowed) {
            return makeContractError(
                diagName, fieldName, "non-overflowing buffer byte requirement", "size overflow");
        }
        auto okBytes = requireBufferBytes(graph, diagName, fieldName, entry.buffer, entry.minBytes);
        if (!okBytes) {
            return std::move(okBytes.error());
        }
    }

    for (const auto& entry : samplers) {
        const std::string_view fieldName = entry.diagField();
        if (entry.slot == 0u) {
            return makeContractError(diagName, fieldName, "non-zero sampler slot", "0");
        }
    }

    return std::nullopt;
}

std::optional<core::Error> validateComputeBufferWrites(
    const RenderGraph& graph,
    std::string_view diagName,
    std::span<const RawBufferBinding> readBuffers,
    std::span<const RawBufferWriteBinding> writeBuffers) {
    for (std::size_t i = 0u; i < writeBuffers.size(); ++i) {
        const auto& w = writeBuffers[i];
        const std::string_view fieldName = w.diagField();
        if (w.overflowed) {
            return makeContractError(
                diagName, fieldName, "non-overflowing buffer byte requirement", "size overflow");
        }
        if (!w.intent || !w.intent->valid()) {
            return makeContractError(
                diagName,
                fieldName,
                "valid unconsumed BufferWriteIntent",
                "invalid or already consumed");
        }
        const RgBuffer writeRg = w.intent->currentRg();
        const auto size = graph.bufferSize(writeRg);
        if (!size) {
            return makeContractError(
                diagName,
                fieldName,
                "writable buffer belonging to active graph",
                "invalid or stale handle");
        }
        if (w.minBytes > *size) {
            return makeContractError(
                diagName,
                fieldName,
                "at least " + std::to_string(w.minBytes) + " bytes",
                std::to_string(*size) + " bytes");
        }
        for (std::size_t j = 0u; j < i; ++j) {
            const RgBuffer prevRg = writeBuffers[j].intent->currentRg();
            if (prevRg.id == writeRg.id && prevRg.graphGen == writeRg.graphGen) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "distinct writable graph buffer",
                    "aliased writable buffer target");
            }
        }
        for (const auto& r : readBuffers) {
            if (r.buffer.id == writeRg.id && r.buffer.graphGen == writeRg.graphGen) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "non-overlapping read/write buffer (use readWriteBuffer for in-place access)",
                    "buffer bound as both read-only and writable");
            }
        }
    }
    return std::nullopt;
}

std::optional<core::Error> validateComputeStorageTextureWrites(
    const RenderGraph& graph,
    std::string_view diagName,
    std::span<const RawTextureBinding> readTextures,
    std::span<const RawStorageTextureWriteBinding> writeTextures) {
    for (std::size_t i = 0u; i < writeTextures.size(); ++i) {
        const auto& w = writeTextures[i];
        const std::string_view fieldName = w.diagField();
        if (!w.intent || !w.intent->valid()) {
            return makeContractError(
                diagName,
                fieldName,
                "valid unconsumed TextureWriteIntent",
                "invalid or already consumed");
        }
        if (w.intent->mode() != FullscreenWriteMode::Overwrite) {
            return makeContractError(
                diagName,
                fieldName,
                "overwrite storage write intent",
                "unsupported non-overwrite write mode");
        }
        const RgTexture writeRg = w.intent->currentRg();
        const auto liveDesc = graph.textureDesc(writeRg);
        if (!liveDesc) {
            return makeContractError(
                diagName,
                fieldName,
                "writable storage texture belonging to active graph",
                "invalid or stale handle");
        }
        if (liveDesc->format == rhi::Format::Undefined || rhi::isDepthFormat(liveDesc->format)) {
            return makeContractError(
                diagName, fieldName, "color storage texture format", "undefined or depth format");
        }
        if (w.requiredFormat != rhi::Format::Undefined && liveDesc->format != w.requiredFormat) {
            return makeContractError(
                diagName, fieldName, "storage texture format matching contract", "format mismatch");
        }
        if (liveDesc->mipLevels > 1u && !w.intent->isSingleMip()) {
            return makeContractError(
                diagName,
                fieldName,
                "single-mip write intent for multi-mip storage texture",
                "whole-chain write intent");
        }
        if (w.intent->isSingleMip() && w.intent->mipLevel() >= liveDesc->mipLevels) {
            return makeContractError(
                diagName,
                fieldName,
                "target mip within chain bounds",
                std::to_string(w.intent->mipLevel()));
        }
        const RgSubresourceRange writeRange = w.intent->range();
        for (std::size_t j = 0u; j < i; ++j) {
            const auto& prev = writeTextures[j];
            if (rangesOverlap(
                    prev.intent->currentRg(), prev.intent->range(), writeRg, writeRange)) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "non-overlapping storage texture write subresources",
                    "overlapping storage write subresource");
            }
        }
        for (const auto& r : readTextures) {
            if (rangesOverlap(r.texture, r.range, writeRg, writeRange)) {
                return makeContractError(
                    diagName,
                    fieldName,
                    "non-overlapping sampled read and storage write subresources",
                    "overlapping read/write texture subresource");
            }
        }
    }
    return std::nullopt;
}

std::expected<RgBuffer, core::Error> clearGraphBuffer(
    RenderGraph& graph,
    std::string_view effectName,
    std::string_view label,
    RgBuffer target,
    std::uint64_t byteCount,
    std::uint32_t fillValue) {
    struct ClearData {
        RgTransferBuffer dst{};
        std::uint64_t bytes = 0u;
        std::uint32_t value = 0u;
    };
    RgBuffer written{};
    auto pass = addCheckedTransferPass<ClearData>(
        graph,
        label,
        [&](TransferPassBuilder& b, ClearData& d) {
            const auto res = b.writeBuffer(target);
            written = res.buffer;
            d.dst = res.token;
            d.bytes = byteCount;
            d.value = fillValue;
        },
        [](TransferContext& ctx, const ClearData& d) {
            ctx.fillBuffer(d.dst, 0u, d.bytes, d.value);
        });
    if (!pass) {
        return std::unexpected(std::move(pass.error()));
    }
    if (!written.valid()) {
        return std::unexpected(
            makeContractError(effectName, label, "valid cleared buffer version", "invalid"));
    }
    return written;
}

} // namespace detail

std::expected<SurfaceInput, core::Error> validateSurfaceInput(
    const RenderGraph& graph, std::string_view passName, const SurfaceInput& surface) {
    if (surface.validatedFor(graph)) {
        return surface;
    }

    RgTextureDesc depthDesc{};
    RgTextureDesc normalDesc{};
    PassInputValidator check(graph, passName);
    check
        .image2D(
            "depth",
            surface.depth.rg(),
            Image2DRequirement{.format = rhi::Format::D32Sfloat, .requireSingleMip = true},
            &depthDesc)
        .image2D(
            "normal",
            surface.normal.rg(),
            Image2DRequirement{
                .format = rhi::Format::Rgba16Float,
                .extent = rhi::Extent2D{depthDesc.width, depthDesc.height},
                .requireSingleMip = true},
            &normalDesc)
        .bufferElements<gpu::FrameGpu>("cameraFrameBuffer", surface.camera.rg());
    if (auto ok = std::move(check).finish(); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    const auto cameraBytes = graph.bufferSize(surface.camera.rg()).value_or(0u);
    SurfaceInput validated{};
    validated.depth = Texture{surface.depth.rg(), depthDesc};
    validated.normal = Texture{surface.normal.rg(), normalDesc};
    validated.camera = Buffer{surface.camera.rg(), cameraBytes};
    validated.m_seal = SurfaceInput::ValidationSeal{
        .graph = graph.identity(),
        .depth = surface.depth.rg(),
        .depthDesc = depthDesc,
        .normal = surface.normal.rg(),
        .normalDesc = normalDesc,
        .camera = surface.camera.rg(),
        .cameraBytes = cameraBytes,
    };
    return validated;
}

// ============================================================================
// RenderContext non-template methods
// ============================================================================

RenderContext::RenderContext(
    RenderGraph& graph, std::string_view effectName, const SharedSamplerSlots& samplers) noexcept
    : m_graph(graph), m_effectName(effectName), m_samplers(samplers) {
    if (m_graph.hasSetupError()) {
        m_error = *m_graph.setupError();
    }
}

bool RenderContext::failed() const noexcept {
    return m_error.has_value() || m_graph.hasSetupError();
}

std::optional<core::Error> RenderContext::error() const {
    if (m_error) {
        return m_error;
    }
    return m_graph.setupError();
}

void RenderContext::fail(core::Error err) {
    if (!m_error) {
        m_error = std::move(err);
    }
}

Texture RenderContext::texture(RgTexture handle) const noexcept {
    if (!handle.valid()) {
        return {};
    }
    const auto desc = m_graph.textureDesc(handle);
    if (!desc) {
        return {};
    }
    return Texture{handle, *desc};
}

Buffer RenderContext::buffer(RgBuffer handle) const noexcept {
    if (!handle.valid()) {
        return {};
    }
    const auto size = m_graph.bufferSize(handle);
    if (!size) {
        return {};
    }
    return Buffer{handle, *size};
}

SurfaceInput RenderContext::validateSurface(const SurfaceInput& surface) {
    if (failed()) {
        return {};
    }
    auto validated = validateSurfaceInput(m_graph, m_effectName, surface);
    if (!validated) {
        fail(std::move(validated.error()));
        return {};
    }
    return *validated;
}

TextureTarget RenderContext::borrowTarget(RgTexture handle) {
    if (failed()) {
        return {};
    }
    const auto desc = m_graph.textureDesc(handle);
    if (!desc) {
        fail(makeContractError(m_effectName, "target", "valid graph texture", "invalid"));
        return {};
    }
    return TextureTarget{handle, *desc};
}

BufferTarget RenderContext::borrowBufferTarget(RgBuffer handle) {
    if (failed()) {
        return {};
    }
    const auto size = m_graph.bufferSize(handle);
    if (!size) {
        fail(makeContractError(m_effectName, "bufferTarget", "valid graph buffer", "invalid"));
        return {};
    }
    return BufferTarget{handle, *size};
}

TextureTarget RenderContext::createTexture(const TextureCreateDesc& desc) {
    if (failed()) {
        return {};
    }
    if (desc.format == rhi::Format::Undefined || desc.extent.width == 0u ||
        desc.extent.height == 0u) {
        fail(makeContractError(
            m_effectName, desc.name, "non-empty format and extent", "undefined or zero"));
        return {};
    }
    RgTextureDesc rgDesc{};
    rgDesc.type = rhi::ImageType::Image2D;
    rgDesc.format = desc.format;
    rgDesc.width = desc.extent.width;
    rgDesc.height = desc.extent.height;
    rgDesc.mipLevels = std::max(1u, desc.mipLevels);
    rgDesc.arrayLayers = std::max(1u, desc.arrayLayers);
    rgDesc.samples = rhi::SampleCount::Count1;
    const RgTexture handle = m_graph.createTexture(desc.name, rgDesc);
    if (m_graph.hasSetupError()) {
        fail(*m_graph.setupError());
        return {};
    }
    return TextureTarget{handle, rgDesc};
}

MipChain RenderContext::createMipChain(const MipChainCreateDesc& desc) {
    if (failed()) {
        return {};
    }
    if (desc.format == rhi::Format::Undefined || desc.extent.width == 0u ||
        desc.extent.height == 0u) {
        fail(makeContractError(
            m_effectName, desc.name, "non-empty mip chain format and extent", "undefined or zero"));
        return {};
    }
    const std::uint32_t levels = mipChainLevels(desc.extent, desc.maxLevels);
    RgTextureDesc rgDesc{};
    rgDesc.type = rhi::ImageType::Image2D;
    rgDesc.format = desc.format;
    rgDesc.width = desc.extent.width;
    rgDesc.height = desc.extent.height;
    rgDesc.mipLevels = levels;
    rgDesc.arrayLayers = 1u;
    rgDesc.samples = rhi::SampleCount::Count1;
    const RgTexture handle = m_graph.createTexture(desc.name, rgDesc);
    if (m_graph.hasSetupError()) {
        fail(*m_graph.setupError());
        return {};
    }
    return MipChain{handle, rgDesc};
}

BufferTarget RenderContext::createBufferRaw(
    RgName name, std::uint64_t logicalBytes, std::uint64_t minPhysicalBytes) {
    const std::uint64_t physicalBytes = std::max(minPhysicalBytes, logicalBytes);
    const RgBuffer handle = m_graph.createBuffer(name, RgBufferDesc{physicalBytes});
    if (m_graph.hasSetupError()) {
        fail(*m_graph.setupError());
        return {};
    }
    return BufferTarget{handle, physicalBytes};
}

void RenderContext::clear(BufferTarget& target, std::uint32_t value, std::string_view label) {
    if (failed()) {
        return;
    }
    if (!target.valid()) {
        fail(makeContractError(m_effectName, label, "valid BufferTarget", "invalid"));
        return;
    }
    auto written = detail::clearGraphBuffer(
        m_graph, m_effectName, label, target.current().rg(), target.bytes(), value);
    if (!written) {
        fail(std::move(written.error()));
        return;
    }
    target.m_handle = *written;
}

} // namespace ar::render
