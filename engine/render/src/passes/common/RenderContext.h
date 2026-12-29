#pragma once

#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "core/Error.h"
#include "passes/common/ComputeDispatch.h"
#include "passes/common/FullscreenDraw.h"
#include "passes/common/RenderResources.h"
#include "passes/common/RenderValidation.h"
#include "passes/common/ShaderContracts.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/SharedSamplerSlots.h"

namespace ar::render {

// Unified short-lived per-effect graph authoring entry point.
// Delegates non-template validation & transfer clear to RenderContext.cpp; keeps only thin
// typed draw/dispatch factories here.
class RenderContext {
public:
    RenderContext(
        RenderGraph& graph,
        std::string_view effectName,
        const SharedSamplerSlots& samplers = {}) noexcept;

    RenderContext(const RenderContext&) = delete;
    RenderContext& operator=(const RenderContext&) = delete;

    [[nodiscard]] RenderGraph& graph() noexcept {
        return m_graph;
    }
    [[nodiscard]] const RenderGraph& graph() const noexcept {
        return m_graph;
    }
    [[nodiscard]] std::string_view effectName() const noexcept {
        return m_effectName;
    }
    [[nodiscard]] const SharedSamplerSlots& samplers() const noexcept {
        return m_samplers;
    }
    [[nodiscard]] bool failed() const noexcept;
    [[nodiscard]] std::optional<core::Error> error() const;

    void fail(core::Error err);

    [[nodiscard]] Texture texture(RgTexture handle) const noexcept;
    [[nodiscard]] Buffer buffer(RgBuffer handle) const noexcept;
    [[nodiscard]] SurfaceInput validateSurface(const SurfaceInput& surface);
    [[nodiscard]] TextureTarget borrowTarget(RgTexture handle);
    [[nodiscard]] BufferTarget borrowBufferTarget(RgBuffer handle);
    [[nodiscard]] TextureTarget createTexture(const TextureCreateDesc& desc);
    [[nodiscard]] MipChain createMipChain(const MipChainCreateDesc& desc);

    template <typename T>
    [[nodiscard]] BufferTarget createBuffer(RgName name, std::uint64_t elementCount) {
        if (failed()) {
            return {};
        }
        if (elementCount > 0u &&
            elementCount > (std::numeric_limits<std::uint64_t>::max)() / sizeof(T)) {
            fail(makeContractError(
                m_effectName, "createBuffer", "non-overflowing elementCount", "overflow"));
            return {};
        }
        return createBufferRaw(name, sizeof(T) * elementCount, sizeof(T));
    }

    // Real RenderGraph transfer clear; advances target cursor only after registration succeeds.
    void clear(BufferTarget& target, std::uint32_t value = 0u, std::string_view label = "Clear");

    template <typename Push>
    [[nodiscard]] FullscreenDraw<Push> fullscreen(const FullscreenProgram<Push>& program) noexcept {
        return FullscreenDraw<Push>{*this, program};
    }

    template <typename Push>
    [[nodiscard]] ComputeDispatch<Push> compute(const ComputeProgram<Push>& program) noexcept {
        return ComputeDispatch<Push>{*this, program};
    }

private:
    [[nodiscard]] BufferTarget
    createBufferRaw(RgName name, std::uint64_t logicalBytes, std::uint64_t minPhysicalBytes);

    RenderGraph& m_graph;
    std::string_view m_effectName{};
    SharedSamplerSlots m_samplers{};
    std::optional<core::Error> m_error{};
};

// ============================================================================
// Out-of-line typed FullscreenDraw & ComputeDispatch finalizers
// ============================================================================

template <typename Push> inline std::string_view FullscreenDraw<Push>::diagName() const noexcept {
    return m_ctx.effectName().empty() ? std::string_view{m_program.labelPrefix}
                                      : m_ctx.effectName();
}

template <typename Push>
inline std::string_view FullscreenDraw<Push>::internText(std::string_view text) {
    return text.empty() ? std::string_view{} : m_ctx.graph().internFrameString(text);
}

template <typename Push> inline void FullscreenDraw<Push>::drawTo(TextureWriteIntent&& target) {
    executeDrawTo(target);
}

template <typename Push>
inline void FullscreenDraw<Push>::drawTo(const TextureWriteIntent& target) {
    executeDrawTo(target);
}

template <typename Push>
inline Texture
FullscreenDraw<Push>::drawToNew(std::string_view name, rhi::Format format, rhi::Extent2D extent) {
    if (m_ctx.failed()) {
        m_finalized = true;
        return {};
    }
    if (m_finalized) {
        m_ctx.fail(makeContractError(
            diagName(),
            m_program.labelPrefix,
            "single draw finalization",
            "draw already finalized"));
        return {};
    }
    if (!m_program.valid()) {
        m_finalized = true;
        m_ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                std::string(diagName()) + ": fullscreen program is not prepared"});
        return {};
    }
    if (m_bindError) {
        m_finalized = true;
        m_ctx.fail(std::move(*m_bindError));
        return {};
    }
    if (auto reqErr = checkRequiredSlots()) {
        m_finalized = true;
        m_ctx.fail(std::move(*reqErr));
        return {};
    }
    if (!detail::isWriteModeCompatible(m_program.writeMode, FullscreenWriteMode::Overwrite)) {
        m_finalized = true;
        m_ctx.fail(makeContractError(
            diagName(),
            m_program.labelPrefix,
            "overwrite-compatible program for drawToNew",
            "blending program"));
        return {};
    }
    if (format == rhi::Format::Undefined || extent.width == 0u || extent.height == 0u) {
        m_finalized = true;
        m_ctx.fail(makeContractError(
            diagName(), name, "non-empty format and extent", "undefined or zero"));
        return {};
    }
    if (m_program.outputFormat != rhi::Format::Undefined && format != m_program.outputFormat) {
        m_finalized = true;
        m_ctx.fail(makeContractError(
            diagName(), name, "target format matching prepared PSO", "format mismatch"));
        return {};
    }
    if (auto bindErr = detail::validateRawBindings(
            m_ctx.graph(),
            diagName(),
            std::span{m_textures.data(), m_textureCount},
            std::span{m_buffers.data(), m_bufferCount},
            std::span{m_samplers.data(), m_samplerCount})) {
        m_finalized = true;
        m_ctx.fail(std::move(*bindErr));
        return {};
    }

    auto created = m_ctx.createTexture(
        TextureCreateDesc{.name = name, .format = format, .extent = extent, .mipLevels = 1u});
    if (!created.valid()) {
        m_finalized = true;
        return {};
    }
    m_finalized = true;
    const std::string_view baseLabel =
        m_labelOverride.has_value() ? *m_labelOverride : std::string_view{m_program.labelPrefix};
    registerDrawTo(created.overwrite(), baseLabel);
    return m_ctx.failed() ? Texture{} : created.current();
}

template <typename Push>
inline void FullscreenDraw<Push>::executeDrawTo(const TextureWriteIntent& target) {
    if (m_ctx.failed()) {
        m_finalized = true;
        return;
    }
    if (m_finalized) {
        m_ctx.fail(makeContractError(
            diagName(),
            m_program.labelPrefix,
            "single draw finalization",
            "draw already finalized"));
        return;
    }
    m_finalized = true;

    if (!m_program.valid()) {
        m_ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                std::string(diagName()) + ": fullscreen program is not prepared"});
        return;
    }
    if (m_bindError) {
        m_ctx.fail(std::move(*m_bindError));
        return;
    }
    if (auto reqErr = checkRequiredSlots()) {
        m_ctx.fail(std::move(*reqErr));
        return;
    }
    const std::string_view baseLabel =
        m_labelOverride.has_value() ? *m_labelOverride : std::string_view{m_program.labelPrefix};
    if (auto targetErr = detail::validateFullscreenTarget(
            m_ctx.graph(),
            diagName(),
            baseLabel,
            m_program.writeMode,
            m_program.outputFormat,
            target)) {
        m_ctx.fail(std::move(*targetErr));
        return;
    }
    if (auto bindErr = detail::validateRawBindings(
            m_ctx.graph(),
            diagName(),
            std::span{m_textures.data(), m_textureCount},
            std::span{m_buffers.data(), m_bufferCount},
            std::span{m_samplers.data(), m_samplerCount},
            target.currentRg(),
            target.range())) {
        m_ctx.fail(std::move(*bindErr));
        return;
    }
    registerDrawTo(target, baseLabel);
}

template <typename Push>
inline void
FullscreenDraw<Push>::registerDrawTo(const TextureWriteIntent& target, std::string_view baseLabel) {
    std::array<char, 48> labelBuf{};
    const std::string_view passLabel =
        (!m_labelOverride.has_value() && target.isSingleMip())
            ? detail::formatMipLabel(labelBuf, baseLabel, target.mipLevel())
            : baseLabel;

    struct PassData {
        PushBindings<Push> bindings{};
        Push basePush{};
    };

    RgTexture nextVersion{};
    const rhi::PipelineHandle pso = m_program.pipeline;
    const auto debugColor = m_program.debugColor;
    const auto widthField = m_program.extentWidth;
    const auto heightField = m_program.extentHeight;
    // Copy program strings into the RenderGraph FrameLinearArena so deferred recording remains
    // valid even if the caller resets or destroys the program before RenderGraph::execute().
    const std::string_view shaderId = m_ctx.graph().internFrameString(m_program.shaderId);
    const std::string_view variantLabel = m_ctx.graph().internFrameString(m_program.variantLabel);

    auto pass = addCheckedRasterPass<PassData>(
        m_ctx.graph(),
        passLabel,
        [&](RasterPassBuilder& builder, PassData& data) {
            builder.setDebugColor(debugColor);
            data.basePush = m_basePush;
            for (std::size_t i = 0u; i < m_textureCount; ++i) {
                const auto& entry = m_textures[i];
                const std::optional<rhi::ImageViewType> viewOverride =
                    (entry.kind == detail::TextureBindKind::Depth2DArray)
                        ? std::optional<rhi::ImageViewType>{rhi::ImageViewType::View2DArray}
                        : std::nullopt;
                const RgSampledTexture token = entry.kind == detail::TextureBindKind::ColorCube
                                                   ? builder.readTexture(entry.texture)
                                                   : builder.readTexture(
                                                         entry.texture,
                                                         entry.aspect,
                                                         entry.range,
                                                         rhi::ShaderStage::Fragment,
                                                         viewOverride);
                data.bindings.sampled[data.bindings.sampledCount++] = {
                    token, m_textureMembers[i], entry.field, entry.alias, m_textureKinds[i]};
            }
            for (std::size_t i = 0u; i < m_bufferCount; ++i) {
                const auto& entry = m_buffers[i];
                const RgBufferRead token = builder.readBuffer(entry.buffer, entry.stage);
                data.bindings.readBuffers[data.bindings.readBufferCount++] = {
                    token,
                    m_bufferMembers[i],
                    entry.field,
                    entry.alias,
                    ShaderSlotKind::ReadBuffer};
            }
            for (std::size_t i = 0u; i < m_samplerCount; ++i) {
                data.bindings.samplers[data.bindings.samplerCount++] = {
                    m_samplers[i].slot,
                    m_samplerMembers[i],
                    m_samplers[i].field,
                    m_samplers[i].alias};
            }
            nextVersion = builder.writeColor(
                0u,
                target.currentRg(),
                target.loadOp(),
                rhi::StoreOp::Store,
                target.clearColor(),
                target.range());
        },
        [pso, widthField, heightField, shaderId, variantLabel](
            RasterContext& ctx, const PassData& data) {
            Push push = data.basePush;
            data.bindings.resolve(ctx, push);
            if (widthField != nullptr) {
                push.*widthField = ctx.renderArea().extent.width;
            }
            if (heightField != nullptr) {
                push.*heightField = ctx.renderArea().extent.height;
            }
            if (ctx.isBindingTraceActive()) [[unlikely]] {
                data.bindings.emitTrace(ctx, shaderId, variantLabel, push);
            }
            ctx.bindPipeline(pso);
            ctx.pushConstants(push);
            ctx.draw(3u);
        });
    if (!pass) {
        m_ctx.fail(std::move(pass.error()));
        return;
    }
    if (!nextVersion.valid()) {
        m_ctx.fail(
            makeContractError(diagName(), passLabel, "valid output texture version", "invalid"));
        return;
    }
    target.commitVersion(nextVersion);
}

template <typename Push> inline std::string_view ComputeDispatch<Push>::diagName() const noexcept {
    return m_ctx.effectName().empty() ? std::string_view{m_program.label} : m_ctx.effectName();
}

template <typename Push>
inline std::string_view ComputeDispatch<Push>::internText(std::string_view text) {
    return text.empty() ? std::string_view{} : m_ctx.graph().internFrameString(text);
}

template <typename Push>
inline void
ComputeDispatch<Push>::dispatchThreads(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    finalizeDispatch(false, x, y, z);
}

template <typename Push>
inline void ComputeDispatch<Push>::dispatchGroups(
    std::uint32_t groupX, std::uint32_t groupY, std::uint32_t groupZ) {
    finalizeDispatch(true, groupX, groupY, groupZ);
}

template <typename Push>
inline void ComputeDispatch<Push>::finalizeDispatch(
    bool explicitGroups, std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    if (m_ctx.failed()) {
        m_finalized = true;
        return;
    }
    if (m_finalized) {
        m_ctx.fail(makeContractError(
            diagName(),
            m_program.label,
            "single dispatch finalization",
            "dispatch already finalized"));
        return;
    }
    m_finalized = true;

    if (!m_program.valid()) {
        m_ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                std::string(diagName()) + ": compute program is not prepared"});
        return;
    }
    if (!explicitGroups && (m_program.workgroupSize[0] == 0u || m_program.workgroupSize[1] == 0u ||
                            m_program.workgroupSize[2] == 0u)) {
        m_ctx.fail(makeContractError(
            diagName(), m_program.label, "non-zero compute workgroup size", "zero"));
        return;
    }
    if (m_bindError) {
        m_ctx.fail(std::move(*m_bindError));
        return;
    }
    if (auto reqErr = checkRequiredSlots()) {
        m_ctx.fail(std::move(*reqErr));
        return;
    }
    if (auto bindErr = detail::validateRawBindings(
            m_ctx.graph(),
            diagName(),
            std::span{m_textures.data(), m_textureCount},
            std::span{m_readBuffers.data(), m_readBufferCount},
            std::span{m_samplers.data(), m_samplerCount})) {
        m_ctx.fail(std::move(*bindErr));
        return;
    }
    std::array<detail::RawStorageTextureWriteBinding, kMaxWriteStorageBindings>
        resolvedStorageWrites{};
    for (std::size_t i = 0u; i < m_writeStorageCount; ++i) {
        resolvedStorageWrites[i] = m_writeStorages[i];
        resolvedStorageWrites[i].intent = &m_writeStorageIntents[i];
    }
    if (auto storageErr = detail::validateComputeStorageTextureWrites(
            m_ctx.graph(),
            diagName(),
            std::span{m_textures.data(), m_textureCount},
            std::span{resolvedStorageWrites.data(), m_writeStorageCount})) {
        m_ctx.fail(std::move(*storageErr));
        return;
    }
    std::array<detail::RawBufferWriteBinding, kMaxWriteBufferBindings> resolvedWrites{};
    for (std::size_t i = 0u; i < m_writeBufferCount; ++i) {
        resolvedWrites[i] = m_writeBuffers[i];
        resolvedWrites[i].intent = &m_writeIntents[i];
    }
    if (auto writeErr = detail::validateComputeBufferWrites(
            m_ctx.graph(),
            diagName(),
            std::span{m_readBuffers.data(), m_readBufferCount},
            std::span{resolvedWrites.data(), m_writeBufferCount})) {
        m_ctx.fail(std::move(*writeErr));
        return;
    }

    struct PassData {
        PushBindings<Push> bindings{};
        Push basePush{};
        std::array<std::uint32_t, 3> extent{0u, 0u, 0u};
        bool explicitGroups = false;
    };

    std::array<RgTexture, kMaxWriteStorageBindings> nextStorageVersions{};
    std::array<RgBuffer, kMaxWriteBufferBindings> nextVersions{};
    const std::string_view passLabel =
        m_labelOverride.has_value() ? *m_labelOverride : std::string_view{m_program.label};
    const rhi::PipelineHandle pso = m_program.pipeline;
    const auto groupSize = m_program.workgroupSize;
    const std::string_view shaderId = m_ctx.graph().internFrameString(m_program.shaderId);
    const std::string_view variantLabel = m_ctx.graph().internFrameString(m_program.variantLabel);

    auto pass = addCheckedComputePass<PassData>(
        m_ctx.graph(),
        passLabel,
        [&](ComputePassBuilder& builder, PassData& data) {
            data.basePush = m_basePush;
            data.extent = {x, y, z};
            data.explicitGroups = explicitGroups;
            for (std::size_t i = 0u; i < m_textureCount; ++i) {
                const auto& entry = m_textures[i];
                const std::optional<rhi::ImageViewType> viewOverride =
                    (entry.kind == detail::TextureBindKind::Depth2DArray)
                        ? std::optional<rhi::ImageViewType>{rhi::ImageViewType::View2DArray}
                        : std::nullopt;
                const RgSampledTexture token =
                    entry.kind == detail::TextureBindKind::ColorCube
                        ? builder.readTexture(entry.texture)
                        : builder.readTexture(
                              entry.texture, entry.aspect, entry.range, viewOverride);
                data.bindings.sampled[data.bindings.sampledCount++] = {
                    token, m_textureMembers[i], entry.field, entry.alias, m_textureKinds[i]};
            }
            for (std::size_t i = 0u; i < m_writeStorageCount; ++i) {
                const auto& entry = resolvedStorageWrites[i];
                RgTexture handle = entry.intent->currentRg();
                for (std::size_t j = i; j > 0u; --j) {
                    const RgTexture prev = nextStorageVersions[j - 1u];
                    if (prev.valid() && prev.id == handle.id && prev.graphGen == handle.graphGen) {
                        handle = prev;
                        break;
                    }
                }
                const RgSubresourceRange range = RgSubresourceRange::mip(
                    entry.intent->isSingleMip() ? entry.intent->mipLevel() : 0u);
                const auto written = builder.writeStorageTexture(handle, range);
                nextStorageVersions[i] = written.texture;
                data.bindings.writeStorages[data.bindings.writeStorageCount++] = {
                    written.token,
                    m_writeStorageMembers[i],
                    entry.field,
                    entry.alias,
                    ShaderSlotKind::WriteStorage2D};
            }
            for (std::size_t i = 0u; i < m_readBufferCount; ++i) {
                const auto& entry = m_readBuffers[i];
                const RgBufferRead token = builder.readBuffer(entry.buffer);
                data.bindings.readBuffers[data.bindings.readBufferCount++] = {
                    token,
                    m_readBufferMembers[i],
                    entry.field,
                    entry.alias,
                    ShaderSlotKind::ReadBuffer};
            }
            for (std::size_t i = 0u; i < m_writeBufferCount; ++i) {
                const auto& entry = resolvedWrites[i];
                const auto written = entry.intent->policy() == BufferWritePolicy::ReadWrite
                                         ? builder.readWriteBuffer(entry.intent->currentRg())
                                         : builder.writeBuffer(entry.intent->currentRg());
                nextVersions[i] = written.buffer;
                data.bindings.writeBuffers[data.bindings.writeBufferCount++] = {
                    written.token,
                    m_writeBufferMembers[i],
                    entry.field,
                    entry.alias,
                    m_writeBufferKinds[i]};
            }
            for (std::size_t i = 0u; i < m_samplerCount; ++i) {
                data.bindings.samplers[data.bindings.samplerCount++] = {
                    m_samplers[i].slot,
                    m_samplerMembers[i],
                    m_samplers[i].field,
                    m_samplers[i].alias};
            }
        },
        [pso, groupSize, shaderId, variantLabel](ComputeContext& ctx, const PassData& data) {
            Push push = data.basePush;
            data.bindings.resolve(ctx, push);
            if (ctx.isBindingTraceActive()) [[unlikely]] {
                data.bindings.emitTrace(ctx, shaderId, variantLabel, push);
            }
            ctx.bindPipeline(pso);
            ctx.pushConstants(push);
            if (data.extent[0] != 0u && data.extent[1] != 0u && data.extent[2] != 0u) {
                if (data.explicitGroups) {
                    ctx.dispatch(data.extent[0], data.extent[1], data.extent[2]);
                } else {
                    ctx.dispatchThreads(
                        data.extent[0],
                        data.extent[1],
                        data.extent[2],
                        groupSize[0],
                        groupSize[1],
                        groupSize[2]);
                }
            }
        });
    if (!pass) {
        m_ctx.fail(std::move(pass.error()));
        return;
    }
    for (std::size_t i = 0u; i < m_writeStorageCount; ++i) {
        if (!nextStorageVersions[i].valid()) {
            m_ctx.fail(makeContractError(
                diagName(), m_writeStorages[i].field, "valid output texture version", "invalid"));
            return;
        }
    }
    for (std::size_t i = 0u; i < m_writeBufferCount; ++i) {
        if (!nextVersions[i].valid()) {
            m_ctx.fail(makeContractError(
                diagName(), m_writeBuffers[i].field, "valid output buffer version", "invalid"));
            return;
        }
    }
    for (std::size_t i = 0u; i < m_writeStorageCount; ++i) {
        m_writeStorageIntents[i].commitVersion(nextStorageVersions[i]);
    }
    for (std::size_t i = 0u; i < m_writeBufferCount; ++i) {
        m_writeIntents[i].commitVersion(nextVersions[i]);
    }
}

// Unique error and publication exit for linear RenderContext-driven effects (§2.3).
template <typename Output, typename RenderFn>
[[nodiscard]] std::expected<Output, core::Error> buildEffect(
    RenderGraph& graph,
    std::string_view effectName,
    const SharedSamplerSlots& samplers,
    RenderFn&& renderFn) {
    RenderContext ctx(graph, effectName, samplers);
    if (ctx.failed()) {
        return std::unexpected(*ctx.error());
    }
    Output out = renderFn(ctx);
    if (auto err = ctx.error()) {
        return std::unexpected(std::move(*err));
    }
    return out;
}

} // namespace ar::render
