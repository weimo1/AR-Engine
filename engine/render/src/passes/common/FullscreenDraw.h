#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FullscreenPipeline.h"
#include "passes/common/RenderValidation.h"
#include "passes/common/ShaderContracts.h"

namespace ar::render {

class RenderContext;

// Optional overrides when a specific fullscreen variant differs from ShaderPushContract<Push>
// defaults (e.g. additive blend for Bloom upsample, or activating an optional slot as required in a
// variant).
template <typename Push> struct FullscreenStageOptions {
    std::optional<FullscreenWriteMode> writeMode{};
    std::string_view label{};
    std::string_view variantLabel{};
    std::optional<std::array<float, 4>> debugColor{};
    std::initializer_list<std::uint32_t Push::*> extraRequired{};
};

template <typename Push> struct FullscreenProgram {
    rhi::PipelineHandle pipeline{};
    FullscreenWriteMode writeMode = FullscreenWriteMode::Overwrite;
    rhi::Format outputFormat = rhi::Format::Undefined;
    std::string shaderId{};
    std::string labelPrefix{};
    std::string variantLabel{};
    std::array<float, 4> debugColor{0.55F, 0.72F, 0.90F, 1.0F};
    std::uint32_t Push::* extentWidth = nullptr;
    std::uint32_t Push::* extentHeight = nullptr;
    std::array<std::uint32_t Push::*, kMaxContractSlots> extraRequiredSlots{};
    std::size_t extraRequiredCount = 0u;

    [[nodiscard]] bool valid() const noexcept {
        return pipeline.valid();
    }

    [[nodiscard]] bool isRequiredSlot(const ShaderSlotSpec<Push>& spec) const noexcept {
        if (spec.required) {
            return true;
        }
        for (std::size_t i = 0u; i < extraRequiredCount; ++i) {
            if (extraRequiredSlots[i] == spec.member) {
                return true;
            }
        }
        return false;
    }

    // Standard 2-argument stage declaration inheriting defaults & slot contract from
    // ShaderPushContract<Push>.
    [[nodiscard]] FullscreenStage stage(std::string_view shader, rhi::Format format) {
        return stage(shader, format, FullscreenStageOptions<Push>{});
    }

    // Stage declaration with explicit overrides for non-default blend mode, label, or
    // variant-required slots.
    [[nodiscard]] FullscreenStage stage(
        std::string_view shader, rhi::Format format, const FullscreenStageOptions<Push>& options) {
        static_assert(
            detail::verifyShaderPushContract<Push>(),
            "ShaderPushContract<Push> failed compile-time validation");

        shaderId.assign(shader);
        outputFormat = format;
        writeMode = options.writeMode.value_or(detail::resolveContractWriteMode<Push>());
        const std::string_view defaultLabel = detail::resolveContractLabel<Push>();
        labelPrefix.assign(
            !options.label.empty() ? options.label
                                   : (!defaultLabel.empty() ? defaultLabel : shader));
        variantLabel.assign(options.variantLabel);
        debugColor = options.debugColor.value_or(detail::resolveContractDebugColor<Push>());
        extentWidth = detail::resolveContractExtentWidth<Push>();
        extentHeight = detail::resolveContractExtentHeight<Push>();
        extraRequiredCount = 0u;

        std::optional<core::Error> setupError{};
        if (options.extraRequired.size() > kMaxContractSlots) {
            setupError = makeContractError(
                labelPrefix,
                "extraRequired",
                "<= kMaxContractSlots extraRequired slots",
                "capacity overflow");
        } else {
            for (const auto member : options.extraRequired) {
                const auto* spec = detail::findContractSlot<Push>(member);
                if (spec == nullptr) {
                    setupError = makeContractError(
                        labelPrefix,
                        "extraRequired",
                        "declared ShaderPushContract resource slot",
                        "undeclared or scalar member");
                    break;
                }
                bool duplicate = false;
                for (std::size_t i = 0u; i < extraRequiredCount; ++i) {
                    if (extraRequiredSlots[i] == member) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) {
                    setupError = makeContractError(
                        labelPrefix,
                        spec->name,
                        "unique extraRequired slot",
                        "duplicate declaration");
                    break;
                }
                if (extraRequiredCount >= kMaxContractSlots) {
                    setupError = makeContractError(
                        labelPrefix,
                        spec->name,
                        "<= kMaxContractSlots extraRequired slots",
                        "capacity overflow");
                    break;
                }
                extraRequiredSlots[extraRequiredCount++] = member;
            }
        }

        rhi::BlendState blend{};
        if (writeMode == FullscreenWriteMode::PreserveAdd) {
            blend = kAdditiveBlend;
        } else if (writeMode == FullscreenWriteMode::PreserveBlend) {
            blend = kPremultipliedAlphaBlend;
        }
        return FullscreenStage{
            pipeline,
            FullscreenPipelineDesc{shaderId, format, blend, labelPrefix},
            std::move(setupError)};
    }

    void reset() noexcept {
        pipeline = {};
        shaderId.clear();
        labelPrefix.clear();
        variantLabel.clear();
        extentWidth = nullptr;
        extentHeight = nullptr;
        extraRequiredCount = 0u;
    }
};

// Local explicit-binding fullscreen draw builder driven by ShaderPushContract<Push>.
// Zero heap allocation on the hot path; destructor never triggers a draw.
template <typename Push> class FullscreenDraw {
    static_assert(
        detail::verifyShaderPushContract<Push>(),
        "FullscreenDraw requires a valid ShaderPushContract<Push>");

public:
    FullscreenDraw(const FullscreenDraw&) = delete;
    FullscreenDraw& operator=(const FullscreenDraw&) = delete;
    FullscreenDraw& operator=(FullscreenDraw&&) = delete;

    FullscreenDraw(FullscreenDraw&& other) noexcept
        : m_ctx(other.m_ctx), m_program(other.m_program), m_textures(other.m_textures),
          m_textureMembers(other.m_textureMembers), m_textureKinds(other.m_textureKinds),
          m_textureCount(other.m_textureCount), m_buffers(other.m_buffers),
          m_bufferMembers(other.m_bufferMembers), m_bufferCount(other.m_bufferCount),
          m_samplers(other.m_samplers), m_samplerMembers(other.m_samplerMembers),
          m_samplerCount(other.m_samplerCount), m_basePush(other.m_basePush),
          m_labelOverride(other.m_labelOverride), m_bindError(std::move(other.m_bindError)),
          m_finalized(other.m_finalized) {
        other.m_finalized = true;
    }

    // Destructor intentionally performs no graph registration.
    ~FullscreenDraw() = default;

    FullscreenDraw& bindDepth(
        std::uint32_t Push::* slotMember,
        Texture depth,
        std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
        std::string_view debugAlias = {}) {
        const auto* spec = resolveAndValidateSlot(slotMember, ShaderSlotKind::Depth2D, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_textureCount >= kMaxSampledBindings) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "<= 12 sampled texture bindings",
                "binding capacity overflow"));
            return *this;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_textures[m_textureCount] = detail::RawTextureBinding{
            .texture = depth.rg(),
            .range = RgSubresourceRange::all(),
            .aspect = rhi::ImageAspect::Depth,
            .kind = detail::TextureBindKind::Depth2D,
            .req =
                Image2DRequirement{
                    .format = rhi::Format::D32Sfloat,
                    .extent = expectedExtent,
                    .requireSingleMip = !spec->allowMultiMip},
            .field = spec->name,
            .alias = internedAlias,
            .singleMipLevel = 0u,
            .isSingleMip = false,
        };
        m_textureMembers[m_textureCount] = slotMember;
        m_textureKinds[m_textureCount] = ShaderSlotKind::Depth2D;
        ++m_textureCount;
        return *this;
    }

    FullscreenDraw& bindDepthArray(
        std::uint32_t Push::* slotMember,
        Texture depthArray,
        std::uint32_t minLayers = 1u,
        std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
        std::string_view debugAlias = {}) {
        const auto* spec =
            resolveAndValidateSlot(slotMember, ShaderSlotKind::Depth2DArray, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_textureCount >= kMaxSampledBindings) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "<= 12 sampled texture bindings",
                "binding capacity overflow"));
            return *this;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_textures[m_textureCount] = detail::RawTextureBinding{
            .texture = depthArray.rg(),
            .range = RgSubresourceRange::all(rhi::ImageAspect::Depth),
            .aspect = rhi::ImageAspect::Depth,
            .kind = detail::TextureBindKind::Depth2DArray,
            .req =
                Image2DRequirement{
                    .format = rhi::Format::D32Sfloat,
                    .extent = expectedExtent,
                    .requireSingleMip = !spec->allowMultiMip},
            .field = spec->name,
            .alias = internedAlias,
            .singleMipLevel = 0u,
            .minArrayLayers = std::max(1u, minLayers),
            .isSingleMip = false,
        };
        m_textureMembers[m_textureCount] = slotMember;
        m_textureKinds[m_textureCount] = ShaderSlotKind::Depth2DArray;
        ++m_textureCount;
        return *this;
    }

    FullscreenDraw& bindDepthLayer(
        std::uint32_t Push::* slotMember,
        Texture depthTexture,
        std::uint32_t arrayLayer,
        std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
        std::string_view debugAlias = {}) {
        const auto* spec = resolveAndValidateSlot(slotMember, ShaderSlotKind::Depth2D, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_textureCount >= kMaxSampledBindings) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "<= 12 sampled texture bindings",
                "binding capacity overflow"));
            return *this;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_textures[m_textureCount] = detail::RawTextureBinding{
            .texture = depthTexture.rg(),
            .range = RgSubresourceRange::mip(0u, arrayLayer, 1u, rhi::ImageAspect::Depth),
            .aspect = rhi::ImageAspect::Depth,
            .kind = detail::TextureBindKind::Depth2DLayer,
            .req =
                Image2DRequirement{
                    .format = rhi::Format::D32Sfloat,
                    .extent = expectedExtent,
                    .requireSingleMip = !spec->allowMultiMip},
            .field = spec->name,
            .alias = internedAlias,
            .singleMipLevel = 0u,
            .minArrayLayers = arrayLayer + 1u,
            .isSingleMip = false,
        };
        m_textureMembers[m_textureCount] = slotMember;
        m_textureKinds[m_textureCount] = ShaderSlotKind::Depth2D;
        ++m_textureCount;
        return *this;
    }

    FullscreenDraw& bindTexture(
        std::uint32_t Push::* slotMember,
        TextureMip source,
        std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
        std::string_view debugAlias = {}) {
        const auto* spec = resolveAndValidateSlot(slotMember, ShaderSlotKind::Color2D, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_textureCount >= kMaxSampledBindings) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "<= 12 sampled texture bindings",
                "binding capacity overflow"));
            return *this;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        const Image2DRequirement req{
            .format = spec->format,
            .extent = expectedExtent,
            .requireSingleMip = !spec->allowMultiMip && !source.singleMip,
        };
        m_textures[m_textureCount] = detail::RawTextureBinding{
            .texture = source.texture.rg(),
            .range = source.range(),
            .aspect = rhi::ImageAspect::Color,
            .kind = detail::TextureBindKind::Color2D,
            .req = req,
            .field = spec->name,
            .alias = internedAlias,
            .singleMipLevel = source.mipLevel,
            .isSingleMip = source.singleMip,
        };
        m_textureMembers[m_textureCount] = slotMember;
        m_textureKinds[m_textureCount] = ShaderSlotKind::Color2D;
        ++m_textureCount;
        return *this;
    }

    FullscreenDraw&
    bindCube(std::uint32_t Push::* slotMember, Texture cube, std::string_view debugAlias = {}) {
        const auto* spec =
            resolveAndValidateSlot(slotMember, ShaderSlotKind::ColorCube, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_textureCount >= kMaxSampledBindings) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "<= 12 sampled texture bindings",
                "binding capacity overflow"));
            return *this;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_textures[m_textureCount] = detail::RawTextureBinding{
            .texture = cube.rg(),
            .range = RgSubresourceRange::all(),
            .aspect = rhi::ImageAspect::Color,
            .kind = detail::TextureBindKind::ColorCube,
            .req = {},
            .field = spec->name,
            .alias = internedAlias,
            .singleMipLevel = 0u,
            .isSingleMip = false,
        };
        m_textureMembers[m_textureCount] = slotMember;
        m_textureKinds[m_textureCount] = ShaderSlotKind::ColorCube;
        ++m_textureCount;
        return *this;
    }

    // Automatically applies elementBytes from ShaderPushContract<Push> (e.g.
    // sizeof(gpu::FrameGpu)).
    FullscreenDraw& bindBuffer(
        std::uint32_t Push::* slotMember,
        Buffer buffer,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {},
        rhi::ShaderStage stage = rhi::ShaderStage::Fragment) {
        const auto* spec =
            resolveAndValidateSlot(slotMember, ShaderSlotKind::ReadBuffer, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_bufferCount >= kMaxReadBufferBindings) {
            recordBindError(makeContractError(
                diagName(), diagField, "<= 6 read buffer bindings", "binding capacity overflow"));
            return *this;
        }
        const std::uint64_t elemBytes = spec->elementBytes > 0u ? spec->elementBytes : 1u;
        bool overflowed = false;
        std::uint64_t minBytes = 0u;
        if (elementCount > 0u &&
            elementCount > (std::numeric_limits<std::uint64_t>::max)() / elemBytes) {
            overflowed = true;
        } else {
            minBytes = elementCount * elemBytes;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_buffers[m_bufferCount] = detail::RawBufferBinding{
            .buffer = buffer.rg(),
            .minBytes = minBytes,
            .overflowed = overflowed,
            .stage = stage,
            .field = spec->name,
            .alias = internedAlias,
        };
        m_bufferMembers[m_bufferCount++] = slotMember;
        return *this;
    }

    template <typename ElemT>
    FullscreenDraw& bindBuffer(
        std::uint32_t Push::* slotMember,
        Buffer buffer,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {},
        rhi::ShaderStage stage = rhi::ShaderStage::Fragment) {
        const auto* spec =
            resolveAndValidateSlot(slotMember, ShaderSlotKind::ReadBuffer, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (spec->elementBytes != 0u && spec->elementBytes != sizeof(ElemT)) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "buffer element size matching contract (" + std::to_string(spec->elementBytes) +
                    "B)",
                std::to_string(sizeof(ElemT)) + "B"));
            return *this;
        }
        if (m_bufferCount >= kMaxReadBufferBindings) {
            recordBindError(makeContractError(
                diagName(), diagField, "<= 6 read buffer bindings", "binding capacity overflow"));
            return *this;
        }
        bool overflowed = false;
        std::uint64_t minBytes = 0u;
        if (elementCount > 0u &&
            elementCount > (std::numeric_limits<std::uint64_t>::max)() / sizeof(ElemT)) {
            overflowed = true;
        } else {
            minBytes = elementCount * sizeof(ElemT);
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_buffers[m_bufferCount] = detail::RawBufferBinding{
            .buffer = buffer.rg(),
            .minBytes = minBytes,
            .overflowed = overflowed,
            .stage = stage,
            .field = spec->name,
            .alias = internedAlias,
        };
        m_bufferMembers[m_bufferCount++] = slotMember;
        return *this;
    }

    FullscreenDraw& bindSampler(
        std::uint32_t Push::* slotMember,
        std::uint32_t samplerSlotValue,
        std::string_view debugAlias = {}) {
        const auto* spec = resolveAndValidateSlot(slotMember, ShaderSlotKind::Sampler, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_samplerCount >= kMaxSamplerBindings) {
            recordBindError(makeContractError(
                diagName(), diagField, "<= 4 sampler bindings", "binding capacity overflow"));
            return *this;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_samplers[m_samplerCount] = detail::RawSamplerBinding{
            .slot = samplerSlotValue, .field = spec->name, .alias = internedAlias};
        m_samplerMembers[m_samplerCount++] = slotMember;
        return *this;
    }

    FullscreenDraw& pushConstants(const Push& params) noexcept {
        m_basePush = params;
        return *this;
    }

    FullscreenDraw& label(std::string_view passLabel) {
        m_labelOverride = internText(passLabel);
        return *this;
    }

    void drawTo(TextureWriteIntent&& target);
    void drawTo(const TextureWriteIntent& target);

    [[nodiscard]] Texture
    drawToNew(std::string_view name, rhi::Format format, rhi::Extent2D extent);

private:
    friend class RenderContext;

    FullscreenDraw(RenderContext& ctx, const FullscreenProgram<Push>& program) noexcept
        : m_ctx(ctx), m_program(program) {}

    [[nodiscard]] std::string_view internText(std::string_view text);

    [[nodiscard]] std::string_view diagName() const noexcept;

    void recordBindError(core::Error err) {
        if (!m_bindError) {
            m_bindError = std::move(err);
        }
    }

    [[nodiscard]] bool isSlotAlreadyBound(std::uint32_t Push::* slotMember) const noexcept {
        for (std::size_t i = 0u; i < m_textureCount; ++i) {
            if (m_textureMembers[i] == slotMember) {
                return true;
            }
        }
        for (std::size_t i = 0u; i < m_bufferCount; ++i) {
            if (m_bufferMembers[i] == slotMember) {
                return true;
            }
        }
        for (std::size_t i = 0u; i < m_samplerCount; ++i) {
            if (m_samplerMembers[i] == slotMember) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] const ShaderSlotSpec<Push>* resolveAndValidateSlot(
        std::uint32_t Push::* slotMember,
        ShaderSlotKind actualKind,
        std::string_view fieldOverride) {
        if (m_bindError) {
            return nullptr;
        }
        if (slotMember == nullptr) {
            recordBindError(makeContractError(
                diagName(),
                fieldOverride.empty() ? "slot" : fieldOverride,
                "non-null resource slot member",
                "null"));
            return nullptr;
        }
        if (slotMember == m_program.extentWidth || slotMember == m_program.extentHeight) {
            recordBindError(makeContractError(
                diagName(),
                fieldOverride.empty() ? "extent" : fieldOverride,
                "declared resource slot",
                "system-managed extent field"));
            return nullptr;
        }
        const auto* spec = detail::findContractSlot<Push>(slotMember);
        if (spec == nullptr) {
            recordBindError(makeContractError(
                diagName(),
                fieldOverride.empty() ? "pushField" : fieldOverride,
                "declared ShaderPushContract resource slot",
                "scalar or undeclared push member"));
            return nullptr;
        }
        const std::string_view field = fieldOverride.empty() ? spec->name : fieldOverride;
        if (!isSlotKindCompatible(spec->kind, actualKind)) {
            recordBindError(makeContractError(
                diagName(), field, shaderSlotKindName(spec->kind), shaderSlotKindName(actualKind)));
            return nullptr;
        }
        if (isSlotAlreadyBound(slotMember)) {
            recordBindError(makeContractError(
                diagName(), field, "unique push slot binding", "duplicate slot binding"));
            return nullptr;
        }
        return spec;
    }

    [[nodiscard]] std::optional<core::Error> checkRequiredSlots() const {
        for (const auto& spec : ShaderPushContract<Push>::kSlots) {
            if (m_program.isRequiredSlot(spec) && !isSlotAlreadyBound(spec.member)) {
                return makeContractError(
                    diagName(), spec.name, "required shader slot binding", "unbound");
            }
        }
        return std::nullopt;
    }

    void executeDrawTo(const TextureWriteIntent& target);
    void registerDrawTo(const TextureWriteIntent& target, std::string_view baseLabel);

    RenderContext& m_ctx;
    const FullscreenProgram<Push>& m_program;
    std::array<detail::RawTextureBinding, kMaxSampledBindings> m_textures{};
    std::array<std::uint32_t Push::*, kMaxSampledBindings> m_textureMembers{};
    std::array<ShaderSlotKind, kMaxSampledBindings> m_textureKinds{};
    std::size_t m_textureCount = 0u;
    std::array<detail::RawBufferBinding, kMaxReadBufferBindings> m_buffers{};
    std::array<std::uint32_t Push::*, kMaxReadBufferBindings> m_bufferMembers{};
    std::size_t m_bufferCount = 0u;
    std::array<detail::RawSamplerBinding, kMaxSamplerBindings> m_samplers{};
    std::array<std::uint32_t Push::*, kMaxSamplerBindings> m_samplerMembers{};
    std::size_t m_samplerCount = 0u;
    Push m_basePush{};
    std::optional<std::string_view> m_labelOverride{};
    std::optional<core::Error> m_bindError{};
    bool m_finalized = false;
};

} // namespace ar::render
