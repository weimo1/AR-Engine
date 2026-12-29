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
#include "passes/common/ComputePipeline.h"
#include "passes/common/RenderValidation.h"
#include "passes/common/ShaderContracts.h"

namespace ar::render {

class RenderContext;

template <typename Push> struct ComputeStageOptions {
    std::string_view label{};
    std::string_view variantLabel{};
    std::optional<std::array<std::uint32_t, 3>> workgroupSize{};
    std::initializer_list<std::uint32_t Push::*> extraRequired{};
};

template <typename Push> struct ComputeProgram {
    rhi::PipelineHandle pipeline{};
    std::string shaderId{};
    std::string label{};
    std::string variantLabel{};
    std::array<std::uint32_t, 3> workgroupSize{64u, 1u, 1u};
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

    [[nodiscard]] ComputeStage stage(std::string_view shader) {
        return stage(shader, ComputeStageOptions<Push>{});
    }

    [[nodiscard]] ComputeStage
    stage(std::string_view shader, const ComputeStageOptions<Push>& options) {
        static_assert(
            detail::verifyShaderPushContract<Push>(),
            "ShaderPushContract<Push> failed compile-time validation");

        shaderId.assign(shader);
        const std::string_view defaultLabel = detail::resolveContractLabel<Push>();
        label.assign(
            !options.label.empty() ? options.label
                                   : (!defaultLabel.empty() ? defaultLabel : shader));
        variantLabel.assign(options.variantLabel);
        workgroupSize =
            options.workgroupSize.value_or(detail::resolveContractWorkgroupSize<Push>());
        extraRequiredCount = 0u;

        std::optional<core::Error> setupError{};
        if (options.extraRequired.size() > kMaxContractSlots) {
            setupError = makeContractError(
                label,
                "extraRequired",
                "<= kMaxContractSlots extraRequired slots",
                "capacity overflow");
        } else {
            for (const auto member : options.extraRequired) {
                const auto* spec = detail::findContractSlot<Push>(member);
                if (spec == nullptr) {
                    setupError = makeContractError(
                        label,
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
                        label, spec->name, "unique extraRequired slot", "duplicate declaration");
                    break;
                }
                if (extraRequiredCount >= kMaxContractSlots) {
                    setupError = makeContractError(
                        label,
                        spec->name,
                        "<= kMaxContractSlots extraRequired slots",
                        "capacity overflow");
                    break;
                }
                extraRequiredSlots[extraRequiredCount++] = member;
            }
        }

        return ComputeStage{pipeline, ComputePipelineDesc{shaderId, label}, std::move(setupError)};
    }

    void reset() noexcept {
        pipeline = {};
        shaderId.clear();
        label.clear();
        variantLabel.clear();
        extraRequiredCount = 0u;
    }
};

// Local explicit-binding compute dispatch builder driven by ShaderPushContract<Push>.
// Zero heap allocation on the hot path; destructor never triggers a dispatch.
template <typename Push> class ComputeDispatch {
    static_assert(
        detail::verifyShaderPushContract<Push>(),
        "ComputeDispatch requires a valid ShaderPushContract<Push>");

public:
    ComputeDispatch(const ComputeDispatch&) = delete;
    ComputeDispatch& operator=(const ComputeDispatch&) = delete;
    ComputeDispatch& operator=(ComputeDispatch&&) = delete;

    ComputeDispatch(ComputeDispatch&& other) noexcept
        : m_ctx(other.m_ctx), m_program(other.m_program), m_textures(other.m_textures),
          m_textureMembers(other.m_textureMembers), m_textureKinds(other.m_textureKinds),
          m_textureCount(other.m_textureCount),
          m_writeStorageIntents(std::move(other.m_writeStorageIntents)),
          m_writeStorages(other.m_writeStorages),
          m_writeStorageMembers(other.m_writeStorageMembers),
          m_writeStorageCount(other.m_writeStorageCount), m_readBuffers(other.m_readBuffers),
          m_readBufferMembers(other.m_readBufferMembers),
          m_readBufferCount(other.m_readBufferCount),
          m_writeIntents(std::move(other.m_writeIntents)), m_writeBuffers(other.m_writeBuffers),
          m_writeBufferMembers(other.m_writeBufferMembers),
          m_writeBufferKinds(other.m_writeBufferKinds),
          m_writeBufferCount(other.m_writeBufferCount), m_samplers(other.m_samplers),
          m_samplerMembers(other.m_samplerMembers), m_samplerCount(other.m_samplerCount),
          m_basePush(other.m_basePush), m_labelOverride(other.m_labelOverride),
          m_bindError(std::move(other.m_bindError)), m_finalized(other.m_finalized) {
        other.m_finalized = true;
    }

    ~ComputeDispatch() = default;

    ComputeDispatch& bindDepth(
        std::uint32_t Push::* slotMember,
        Texture source,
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
            .texture = source.rg(),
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

    ComputeDispatch& writeStorageTexture(
        std::uint32_t Push::* slotMember,
        TextureWriteIntent&& target,
        std::string_view debugAlias = {}) {
        const auto* spec =
            resolveAndValidateSlot(slotMember, ShaderSlotKind::WriteStorage2D, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_writeStorageCount >= kMaxWriteStorageBindings) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "<= 8 storage texture write bindings",
                "binding capacity overflow"));
            return *this;
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        m_writeStorageIntents[m_writeStorageCount] = std::move(target);
        m_writeStorages[m_writeStorageCount] = detail::RawStorageTextureWriteBinding{
            .intent = nullptr,
            .requiredFormat = spec->format,
            .field = spec->name,
            .alias = internedAlias,
        };
        m_writeStorageMembers[m_writeStorageCount] = slotMember;
        ++m_writeStorageCount;
        return *this;
    }

    ComputeDispatch& bindTexture(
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
        m_textures[m_textureCount] = detail::RawTextureBinding{
            .texture = source.texture.rg(),
            .range = source.range(),
            .aspect = rhi::ImageAspect::Color,
            .kind = detail::TextureBindKind::Color2D,
            .req =
                Image2DRequirement{
                    .format = spec->format,
                    .extent = expectedExtent,
                    .requireSingleMip = !spec->allowMultiMip && !source.singleMip},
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

    ComputeDispatch& bindBuffer(
        std::uint32_t Push::* slotMember,
        Buffer buffer,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {}) {
        const auto* spec =
            resolveAndValidateSlot(slotMember, ShaderSlotKind::ReadBuffer, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (m_readBufferCount >= kMaxReadBufferBindings) {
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
        m_readBuffers[m_readBufferCount] = detail::RawBufferBinding{
            .buffer = buffer.rg(),
            .minBytes = minBytes,
            .overflowed = overflowed,
            .stage = rhi::ShaderStage::Compute,
            .field = spec->name,
            .alias = internedAlias,
        };
        m_readBufferMembers[m_readBufferCount++] = slotMember;
        return *this;
    }

    template <typename ElemT>
    ComputeDispatch& bindBuffer(
        std::uint32_t Push::* slotMember,
        Buffer buffer,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {}) {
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
        if (m_readBufferCount >= kMaxReadBufferBindings) {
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
        m_readBuffers[m_readBufferCount] = detail::RawBufferBinding{
            .buffer = buffer.rg(),
            .minBytes = minBytes,
            .overflowed = overflowed,
            .stage = rhi::ShaderStage::Compute,
            .field = spec->name,
            .alias = internedAlias,
        };
        m_readBufferMembers[m_readBufferCount++] = slotMember;
        return *this;
    }

    // Enforces physical capacity >= max(contract elementBytes, elementCount * elementBytes).
    // Never allows callers to weaken the ShaderPushContract elementBytes floor; supports legal
    // zero-capacity placeholder buffers (elementCount == 0 requires at least 1 contract element).
    ComputeDispatch& writeBuffer(
        std::uint32_t Push::* slotMember,
        BufferWriteIntent&& target,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {}) {
        return bindWriteBufferImpl(
            slotMember,
            std::move(target),
            elementCount,
            0u,
            debugAlias,
            ShaderSlotKind::WriteBuffer,
            BufferWritePolicy::Overwrite);
    }

    template <typename ElemT>
    ComputeDispatch& writeBuffer(
        std::uint32_t Push::* slotMember,
        BufferWriteIntent&& target,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {}) {
        return bindWriteBufferImpl(
            slotMember,
            std::move(target),
            elementCount,
            sizeof(ElemT),
            debugAlias,
            ShaderSlotKind::WriteBuffer,
            BufferWritePolicy::Overwrite);
    }

    ComputeDispatch& readWriteBuffer(
        std::uint32_t Push::* slotMember,
        BufferWriteIntent&& target,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {}) {
        return bindWriteBufferImpl(
            slotMember,
            std::move(target),
            elementCount,
            0u,
            debugAlias,
            ShaderSlotKind::ReadWriteBuffer,
            BufferWritePolicy::ReadWrite);
    }

    template <typename ElemT>
    ComputeDispatch& readWriteBuffer(
        std::uint32_t Push::* slotMember,
        BufferWriteIntent&& target,
        std::uint64_t elementCount = 1u,
        std::string_view debugAlias = {}) {
        return bindWriteBufferImpl(
            slotMember,
            std::move(target),
            elementCount,
            sizeof(ElemT),
            debugAlias,
            ShaderSlotKind::ReadWriteBuffer,
            BufferWritePolicy::ReadWrite);
    }

    ComputeDispatch& bindSampler(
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

    ComputeDispatch& pushConstants(const Push& params) noexcept {
        m_basePush = params;
        return *this;
    }

    ComputeDispatch& label(std::string_view passLabel) {
        m_labelOverride = internText(passLabel);
        return *this;
    }

    void dispatchThreads(std::uint32_t x, std::uint32_t y = 1u, std::uint32_t z = 1u);
    void dispatchGroups(std::uint32_t groupX, std::uint32_t groupY = 1u, std::uint32_t groupZ = 1u);

private:
    friend class RenderContext;

    void finalizeDispatch(bool explicitGroups, std::uint32_t x, std::uint32_t y, std::uint32_t z);

    ComputeDispatch(RenderContext& ctx, const ComputeProgram<Push>& program) noexcept
        : m_ctx(ctx), m_program(program) {}

    [[nodiscard]] std::string_view internText(std::string_view text);

    ComputeDispatch& bindWriteBufferImpl(
        std::uint32_t Push::* slotMember,
        BufferWriteIntent&& target,
        std::uint64_t elementCount,
        std::uint64_t explicitElemBytes,
        std::string_view debugAlias,
        ShaderSlotKind slotKind,
        BufferWritePolicy expectedPolicy) {
        const auto* spec = resolveAndValidateSlot(slotMember, slotKind, debugAlias);
        if (spec == nullptr) {
            return *this;
        }
        const std::string_view diagField = debugAlias.empty() ? spec->name : debugAlias;
        if (explicitElemBytes != 0u && spec->elementBytes != 0u &&
            spec->elementBytes != explicitElemBytes) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                "buffer element size matching contract (" + std::to_string(spec->elementBytes) +
                    "B)",
                std::to_string(explicitElemBytes) + "B"));
            return *this;
        }
        if (target.policy() != expectedPolicy) {
            recordBindError(makeContractError(
                diagName(),
                diagField,
                expectedPolicy == BufferWritePolicy::Overwrite ? "BufferTarget::overwrite() intent"
                                                               : "BufferTarget::readWrite() intent",
                expectedPolicy == BufferWritePolicy::Overwrite ? "readWrite intent"
                                                               : "overwrite intent"));
            return *this;
        }
        const std::uint64_t elemBytes = spec->elementBytes > 0u
                                            ? spec->elementBytes
                                            : (explicitElemBytes > 0u ? explicitElemBytes : 1u);
        bool overflowed = false;
        std::uint64_t minBytes = elemBytes;
        if (elementCount > 0u) {
            if (elementCount > (std::numeric_limits<std::uint64_t>::max)() / elemBytes) {
                overflowed = true;
            } else {
                const std::uint64_t logicalBytes = elementCount * elemBytes;
                minBytes = logicalBytes > elemBytes ? logicalBytes : elemBytes;
            }
        }
        const std::string_view internedAlias = (!debugAlias.empty() && debugAlias != spec->name)
                                                   ? internText(debugAlias)
                                                   : std::string_view{};
        return appendWriteBuffer(
            slotMember,
            std::move(target),
            minBytes,
            overflowed,
            spec->name,
            internedAlias,
            slotKind);
    }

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
        for (std::size_t i = 0u; i < m_writeStorageCount; ++i) {
            if (m_writeStorageMembers[i] == slotMember) {
                return true;
            }
        }
        for (std::size_t i = 0u; i < m_readBufferCount; ++i) {
            if (m_readBufferMembers[i] == slotMember) {
                return true;
            }
        }
        for (std::size_t i = 0u; i < m_writeBufferCount; ++i) {
            if (m_writeBufferMembers[i] == slotMember) {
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

    ComputeDispatch& appendWriteBuffer(
        std::uint32_t Push::* slotMember,
        BufferWriteIntent&& target,
        std::uint64_t minBytes,
        bool overflowed,
        std::string_view field,
        std::string_view alias,
        ShaderSlotKind kind) {
        if (m_writeBufferCount >= kMaxWriteBufferBindings) {
            recordBindError(makeContractError(
                diagName(),
                alias.empty() ? field : alias,
                "<= 8 write buffer bindings",
                "binding capacity overflow"));
            return *this;
        }
        m_writeIntents[m_writeBufferCount] = std::move(target);
        m_writeBuffers[m_writeBufferCount] = detail::RawBufferWriteBinding{
            .intent = nullptr,
            .minBytes = minBytes,
            .overflowed = overflowed,
            .field = field,
            .alias = alias,
        };
        m_writeBufferMembers[m_writeBufferCount] = slotMember;
        m_writeBufferKinds[m_writeBufferCount] = kind;
        ++m_writeBufferCount;
        return *this;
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

    RenderContext& m_ctx;
    const ComputeProgram<Push>& m_program;
    std::array<detail::RawTextureBinding, kMaxSampledBindings> m_textures{};
    std::array<std::uint32_t Push::*, kMaxSampledBindings> m_textureMembers{};
    std::array<ShaderSlotKind, kMaxSampledBindings> m_textureKinds{};
    std::size_t m_textureCount = 0u;
    std::array<TextureWriteIntent, kMaxWriteStorageBindings> m_writeStorageIntents{};
    std::array<detail::RawStorageTextureWriteBinding, kMaxWriteStorageBindings> m_writeStorages{};
    std::array<std::uint32_t Push::*, kMaxWriteStorageBindings> m_writeStorageMembers{};
    std::size_t m_writeStorageCount = 0u;
    std::array<detail::RawBufferBinding, kMaxReadBufferBindings> m_readBuffers{};
    std::array<std::uint32_t Push::*, kMaxReadBufferBindings> m_readBufferMembers{};
    std::size_t m_readBufferCount = 0u;
    std::array<BufferWriteIntent, kMaxWriteBufferBindings> m_writeIntents{};
    std::array<detail::RawBufferWriteBinding, kMaxWriteBufferBindings> m_writeBuffers{};
    std::array<std::uint32_t Push::*, kMaxWriteBufferBindings> m_writeBufferMembers{};
    std::array<ShaderSlotKind, kMaxWriteBufferBindings> m_writeBufferKinds{};
    std::size_t m_writeBufferCount = 0u;
    std::array<detail::RawSamplerBinding, kMaxSamplerBindings> m_samplers{};
    std::array<std::uint32_t Push::*, kMaxSamplerBindings> m_samplerMembers{};
    std::size_t m_samplerCount = 0u;
    Push m_basePush{};
    std::optional<std::string_view> m_labelOverride{};
    std::optional<core::Error> m_bindError{};
    bool m_finalized = false;
};

} // namespace ar::render
