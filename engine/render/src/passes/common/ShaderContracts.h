#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include "passes/common/RenderResources.h"
#include "render/graph/BindingTrace.h"
#include "render/graph/PassContext.h"
#include "rhi/Types.h"

namespace ar::render {

// ============================================================================
// 1. Single-source compile-time Shader Push Constant resource contract
// ============================================================================

inline constexpr std::size_t kMaxContractSlots = 16u;
inline constexpr std::size_t kMaxSampledBindings = 12u;
inline constexpr std::size_t kMaxWriteStorageBindings = 8u;
inline constexpr std::size_t kMaxReadBufferBindings = 6u;
inline constexpr std::size_t kMaxWriteBufferBindings = 8u;
inline constexpr std::size_t kMaxSamplerBindings = 4u;

enum class ShaderSlotKind : std::uint8_t {
    Depth2D = 0u,
    Depth2DArray,
    Depth2DOrArray,
    Color2D,
    DepthOrColor2D,
    ColorCube,
    WriteStorage2D,
    ReadBuffer,
    WriteBuffer,
    ReadWriteBuffer,
    Sampler,
};

[[nodiscard]] inline constexpr bool
isSlotKindCompatible(ShaderSlotKind expected, ShaderSlotKind actual) noexcept {
    if (expected == actual) {
        return true;
    }
    if (expected == ShaderSlotKind::Depth2DOrArray) {
        return actual == ShaderSlotKind::Depth2D || actual == ShaderSlotKind::Depth2DArray;
    }
    return expected == ShaderSlotKind::DepthOrColor2D &&
           (actual == ShaderSlotKind::Depth2D || actual == ShaderSlotKind::Color2D);
}

[[nodiscard]] inline constexpr std::string_view shaderSlotKindName(ShaderSlotKind kind) noexcept {
    switch (kind) {
    case ShaderSlotKind::Depth2D:
        return "Depth2D";
    case ShaderSlotKind::Depth2DArray:
        return "Depth2DArray";
    case ShaderSlotKind::Depth2DOrArray:
        return "Depth2DOrArray";
    case ShaderSlotKind::Color2D:
        return "Color2D";
    case ShaderSlotKind::DepthOrColor2D:
        return "DepthOrColor2D";
    case ShaderSlotKind::ColorCube:
        return "ColorCube";
    case ShaderSlotKind::WriteStorage2D:
        return "WriteStorage2D";
    case ShaderSlotKind::ReadBuffer:
        return "ReadBuffer";
    case ShaderSlotKind::WriteBuffer:
        return "WriteBuffer";
    case ShaderSlotKind::ReadWriteBuffer:
        return "ReadWriteBuffer";
    case ShaderSlotKind::Sampler:
        return "Sampler";
    }
    return "UnknownSlotKind";
}

// Declarative specification for one resource slot member in a shared GPU Push struct.
// Non-resource scalar members (e.g. radiusMeters, sliceCount, outputWidth) are intentionally
// absent from ShaderPushContract<Push>::kSlots and rejected if passed to bind*.
template <typename Push> struct ShaderSlotSpec {
    std::uint32_t Push::* member = nullptr;
    std::string_view name{};
    ShaderSlotKind kind = ShaderSlotKind::Color2D;
    bool required = true;
    rhi::Format format = rhi::Format::Undefined;
    std::uint64_t elementBytes = 0u; // Non-zero enforces sizeof(T) * count prefix validation
    bool allowMultiMip = true;
};

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> depthSlot(
    std::uint32_t Push::* member,
    std::string_view name,
    bool required = true,
    bool allowMultiMip = false) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::Depth2D,
        .required = required,
        .format = rhi::Format::D32Sfloat,
        .elementBytes = 0u,
        .allowMultiMip = allowMultiMip,
    };
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> optionalDepthSlot(
    std::uint32_t Push::* member, std::string_view name, bool allowMultiMip = true) noexcept {
    return depthSlot<Push>(member, name, false, allowMultiMip);
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> optionalDepthOrArraySlot(
    std::uint32_t Push::* member, std::string_view name, bool allowMultiMip = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::Depth2DOrArray,
        .required = false,
        .format = rhi::Format::D32Sfloat,
        .elementBytes = 0u,
        .allowMultiMip = allowMultiMip,
    };
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> colorSlot(
    std::uint32_t Push::* member,
    std::string_view name,
    rhi::Format format = rhi::Format::Undefined,
    bool allowMultiMip = false,
    bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::Color2D,
        .required = required,
        .format = format,
        .elementBytes = 0u,
        .allowMultiMip = allowMultiMip,
    };
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> optionalColorSlot(
    std::uint32_t Push::* member,
    std::string_view name,
    rhi::Format format = rhi::Format::Undefined,
    bool allowMultiMip = true) noexcept {
    return colorSlot<Push>(member, name, format, allowMultiMip, false);
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> depthOrColorSlot(
    std::uint32_t Push::* member,
    std::string_view name,
    rhi::Format colorFormat = rhi::Format::Undefined,
    bool allowMultiMip = true,
    bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::DepthOrColor2D,
        .required = required,
        .format = colorFormat,
        .elementBytes = 0u,
        .allowMultiMip = allowMultiMip,
    };
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push>
cubeSlot(std::uint32_t Push::* member, std::string_view name, bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::ColorCube,
        .required = required,
        .format = rhi::Format::Undefined,
        .elementBytes = 0u,
        .allowMultiMip = true,
    };
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push>
optionalCubeSlot(std::uint32_t Push::* member, std::string_view name) noexcept {
    return cubeSlot<Push>(member, name, false);
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> writeStorageTextureSlot(
    std::uint32_t Push::* member,
    std::string_view name,
    rhi::Format format = rhi::Format::Undefined,
    bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::WriteStorage2D,
        .required = required,
        .format = format,
        .elementBytes = 0u,
        .allowMultiMip = false,
    };
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> optionalWriteStorageTextureSlot(
    std::uint32_t Push::* member,
    std::string_view name,
    rhi::Format format = rhi::Format::Undefined) noexcept {
    return writeStorageTextureSlot<Push>(member, name, format, false);
}

template <typename ElemT, typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push>
bufferSlot(std::uint32_t Push::* member, std::string_view name, bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::ReadBuffer,
        .required = required,
        .format = rhi::Format::Undefined,
        .elementBytes = sizeof(ElemT),
        .allowMultiMip = false,
    };
}

template <typename ElemT, typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push>
optionalBufferSlot(std::uint32_t Push::* member, std::string_view name) noexcept {
    return bufferSlot<ElemT, Push>(member, name, false);
}

template <typename ElemT, typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> writeBufferSlot(
    std::uint32_t Push::* member, std::string_view name, bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::WriteBuffer,
        .required = required,
        .format = rhi::Format::Undefined,
        .elementBytes = sizeof(ElemT),
        .allowMultiMip = false,
    };
}

template <typename ElemT, typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push> readWriteBufferSlot(
    std::uint32_t Push::* member, std::string_view name, bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::ReadWriteBuffer,
        .required = required,
        .format = rhi::Format::Undefined,
        .elementBytes = sizeof(ElemT),
        .allowMultiMip = false,
    };
}

template <typename Push>
[[nodiscard]] consteval ShaderSlotSpec<Push>
samplerSlot(std::uint32_t Push::* member, std::string_view name, bool required = true) noexcept {
    return ShaderSlotSpec<Push>{
        .member = member,
        .name = name,
        .kind = ShaderSlotKind::Sampler,
        .required = required,
        .format = rhi::Format::Undefined,
        .elementBytes = 0u,
        .allowMultiMip = false,
    };
}

// Specialize ShaderPushContract<Push> once per shared GPU Push struct (adjacent to its pass).
// Required member:
//   static constexpr std::array<ShaderSlotSpec<Push>, N> kSlots = { ... };
// Optional members (auto-defaulted when omitted):
//   static constexpr std::string_view kDefaultLabel;
//   static constexpr FullscreenWriteMode kDefaultWriteMode;
//   static constexpr std::array<float, 4> kDefaultDebugColor;
//   static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize;
//   static constexpr std::uint32_t Push::* kExtentWidth;
//   static constexpr std::uint32_t Push::* kExtentHeight;
//   static std::string summarizePush(const Push& push);
template <typename Push> struct ShaderPushContract;

namespace detail {

template <typename Push>
[[nodiscard]] constexpr std::uint32_t Push::* resolveContractExtentWidth() noexcept {
    using Contract = ShaderPushContract<Push>;
    if constexpr (requires { Contract::kExtentWidth; }) {
        return Contract::kExtentWidth;
    } else if constexpr (requires { &Push::outputWidth; }) {
        return &Push::outputWidth;
    } else if constexpr (requires { &Push::dstWidth; }) {
        return &Push::dstWidth;
    } else if constexpr (requires { &Push::destinationWidth; }) {
        return &Push::destinationWidth;
    } else {
        return nullptr;
    }
}

template <typename Push>
[[nodiscard]] constexpr std::uint32_t Push::* resolveContractExtentHeight() noexcept {
    using Contract = ShaderPushContract<Push>;
    if constexpr (requires { Contract::kExtentHeight; }) {
        return Contract::kExtentHeight;
    } else if constexpr (requires { &Push::outputHeight; }) {
        return &Push::outputHeight;
    } else if constexpr (requires { &Push::dstHeight; }) {
        return &Push::dstHeight;
    } else if constexpr (requires { &Push::destinationHeight; }) {
        return &Push::destinationHeight;
    } else {
        return nullptr;
    }
}

template <typename Push> [[nodiscard]] constexpr std::string_view resolveContractLabel() noexcept {
    using Contract = ShaderPushContract<Push>;
    if constexpr (requires { Contract::kDefaultLabel; }) {
        return Contract::kDefaultLabel;
    } else {
        return {};
    }
}

template <typename Push>
[[nodiscard]] constexpr FullscreenWriteMode resolveContractWriteMode() noexcept {
    using Contract = ShaderPushContract<Push>;
    if constexpr (requires { Contract::kDefaultWriteMode; }) {
        return Contract::kDefaultWriteMode;
    } else {
        return FullscreenWriteMode::Overwrite;
    }
}

template <typename Push>
[[nodiscard]] constexpr std::array<float, 4> resolveContractDebugColor() noexcept {
    using Contract = ShaderPushContract<Push>;
    if constexpr (requires { Contract::kDefaultDebugColor; }) {
        return Contract::kDefaultDebugColor;
    } else {
        return {0.55F, 0.72F, 0.90F, 1.0F};
    }
}

template <typename Push>
[[nodiscard]] constexpr std::array<std::uint32_t, 3> resolveContractWorkgroupSize() noexcept {
    using Contract = ShaderPushContract<Push>;
    if constexpr (requires { Contract::kDefaultWorkgroupSize; }) {
        return Contract::kDefaultWorkgroupSize;
    } else {
        return {64u, 1u, 1u};
    }
}

template <typename Push> consteval bool verifyShaderPushContract() {
    static_assert(
        std::is_trivially_copyable_v<Push>, "ShaderPushContract Push must be trivially copyable");
    const auto& slots = ShaderPushContract<Push>::kSlots;
    static_assert(
        ShaderPushContract<Push>::kSlots.size() <= kMaxContractSlots,
        "ShaderPushContract::kSlots exceeds kMaxContractSlots");
    constexpr auto widthField = resolveContractExtentWidth<Push>();
    constexpr auto heightField = resolveContractExtentHeight<Push>();
    for (std::size_t i = 0u; i < slots.size(); ++i) {
        if (slots[i].member == nullptr || slots[i].name.empty()) {
            return false;
        }
        if (slots[i].member == widthField || slots[i].member == heightField) {
            return false;
        }
        for (std::size_t j = 0u; j < i; ++j) {
            if (slots[i].member == slots[j].member || slots[i].name == slots[j].name) {
                return false;
            }
        }
    }
    return true;
}

template <typename Push>
[[nodiscard]] constexpr const ShaderSlotSpec<Push>*
findContractSlot(std::uint32_t Push::* member) noexcept {
    static_assert(
        verifyShaderPushContract<Push>(),
        "ShaderPushContract<Push> contains null, duplicate, or extent-conflicting slot entries");
    for (const auto& spec : ShaderPushContract<Push>::kSlots) {
        if (spec.member == member) {
            return &spec;
        }
    }
    return nullptr;
}

template <typename Push>
[[nodiscard]] inline std::string formatContractPushSummary(const Push& push) {
    using Contract = ShaderPushContract<Push>;
    if constexpr (requires { Contract::summarizePush(push); }) {
        return Contract::summarizePush(push);
    } else {
        return {};
    }
}

} // namespace detail

// ============================================================================
// 2. Zero-allocation compiled PushConstant bindings + on-demand trace capture
// ============================================================================

template <
    typename Push,
    std::size_t MaxSampled = kMaxSampledBindings,
    std::size_t MaxReadBuf = kMaxReadBufferBindings,
    std::size_t MaxWriteBuf = kMaxWriteBufferBindings,
    std::size_t MaxSamplers = kMaxSamplerBindings,
    std::size_t MaxWriteStorage = kMaxWriteStorageBindings>
struct PushBindings {
    struct SampledEntry {
        RgSampledTexture token{};
        std::uint32_t Push::* slotMember = nullptr;
        std::string_view fieldName{};
        std::string_view debugAlias{};
        ShaderSlotKind kind = ShaderSlotKind::Color2D;
    };
    struct WriteStorageEntry {
        RgStorageTexture token{};
        std::uint32_t Push::* slotMember = nullptr;
        std::string_view fieldName{};
        std::string_view debugAlias{};
        ShaderSlotKind kind = ShaderSlotKind::WriteStorage2D;
    };
    struct ReadBufferEntry {
        RgBufferRead token{};
        std::uint32_t Push::* slotMember = nullptr;
        std::string_view fieldName{};
        std::string_view debugAlias{};
        ShaderSlotKind kind = ShaderSlotKind::ReadBuffer;
    };
    struct WriteBufferEntry {
        RgBufferWrite token{};
        std::uint32_t Push::* slotMember = nullptr;
        std::string_view fieldName{};
        std::string_view debugAlias{};
        ShaderSlotKind kind = ShaderSlotKind::WriteBuffer;
    };
    struct SamplerEntry {
        std::uint32_t slot = 0u;
        std::uint32_t Push::* slotMember = nullptr;
        std::string_view fieldName{};
        std::string_view debugAlias{};
    };

    std::array<SampledEntry, MaxSampled> sampled{};
    std::size_t sampledCount = 0u;
    std::array<WriteStorageEntry, MaxWriteStorage> writeStorages{};
    std::size_t writeStorageCount = 0u;
    std::array<ReadBufferEntry, MaxReadBuf> readBuffers{};
    std::size_t readBufferCount = 0u;
    std::array<WriteBufferEntry, MaxWriteBuf> writeBuffers{};
    std::size_t writeBufferCount = 0u;
    std::array<SamplerEntry, MaxSamplers> samplers{};
    std::size_t samplerCount = 0u;

    void resolve(RasterContext& ctx, Push& push) const {
        for (std::size_t i = 0u; i < sampledCount; ++i) {
            push.*(sampled[i].slotMember) = ctx.sampledSlot(sampled[i].token);
        }
        for (std::size_t i = 0u; i < readBufferCount; ++i) {
            push.*(readBuffers[i].slotMember) = ctx.bufferSlot(readBuffers[i].token);
        }
        for (std::size_t i = 0u; i < samplerCount; ++i) {
            push.*(samplers[i].slotMember) = samplers[i].slot;
        }
    }

    void resolve(ComputeContext& ctx, Push& push) const {
        for (std::size_t i = 0u; i < sampledCount; ++i) {
            push.*(sampled[i].slotMember) = ctx.sampledSlot(sampled[i].token);
        }
        for (std::size_t i = 0u; i < writeStorageCount; ++i) {
            push.*(writeStorages[i].slotMember) = ctx.storageSlot(writeStorages[i].token);
        }
        for (std::size_t i = 0u; i < readBufferCount; ++i) {
            push.*(readBuffers[i].slotMember) = ctx.bufferSlot(readBuffers[i].token);
        }
        for (std::size_t i = 0u; i < writeBufferCount; ++i) {
            push.*(writeBuffers[i].slotMember) = ctx.bufferSlot(writeBuffers[i].token);
        }
        for (std::size_t i = 0u; i < samplerCount; ++i) {
            push.*(samplers[i].slotMember) = samplers[i].slot;
        }
    }

    // Called ONLY when ctx.isBindingTraceActive() is true (never on normal hot path).
    void emitTrace(
        RasterContext& ctx,
        std::string_view shaderId,
        std::string_view variantLabel,
        const Push& resolvedPush) const {
        BindingTracePassSnapshot snap{};
        snap.passName = std::string(ctx.passLabel());
        snap.shaderId = std::string(shaderId);
        snap.variantLabel = std::string(variantLabel);
        snap.backend = ctx.bindingBackend();
        const auto bytes = std::as_bytes(std::span{&resolvedPush, 1u});
        snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
        snap.pushSummary = detail::formatContractPushSummary(resolvedPush);
        snap.bindings.reserve(sampledCount + readBufferCount + samplerCount);
        for (std::size_t i = 0u; i < sampledCount; ++i) {
            snap.bindings.push_back(ctx.inspectSampledBinding(
                sampled[i].token,
                sampled[i].fieldName,
                shaderSlotKindName(sampled[i].kind),
                sampled[i].debugAlias));
        }
        for (std::size_t i = 0u; i < readBufferCount; ++i) {
            snap.bindings.push_back(ctx.inspectBufferBinding(
                readBuffers[i].token,
                readBuffers[i].fieldName,
                shaderSlotKindName(readBuffers[i].kind),
                readBuffers[i].debugAlias));
        }
        for (std::size_t i = 0u; i < samplerCount; ++i) {
            snap.bindings.push_back(ctx.inspectSamplerBinding(
                samplers[i].slot,
                samplers[i].fieldName,
                shaderSlotKindName(ShaderSlotKind::Sampler),
                samplers[i].debugAlias));
        }
        ctx.emitBindingTracePass(std::move(snap));
    }

    void emitTrace(
        ComputeContext& ctx,
        std::string_view shaderId,
        std::string_view variantLabel,
        const Push& resolvedPush) const {
        BindingTracePassSnapshot snap{};
        snap.passName = std::string(ctx.passLabel());
        snap.shaderId = std::string(shaderId);
        snap.variantLabel = std::string(variantLabel);
        snap.backend = ctx.bindingBackend();
        const auto bytes = std::as_bytes(std::span{&resolvedPush, 1u});
        snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
        snap.pushSummary = detail::formatContractPushSummary(resolvedPush);
        snap.bindings.reserve(
            sampledCount + writeStorageCount + readBufferCount + writeBufferCount + samplerCount);
        for (std::size_t i = 0u; i < sampledCount; ++i) {
            snap.bindings.push_back(ctx.inspectSampledBinding(
                sampled[i].token,
                sampled[i].fieldName,
                shaderSlotKindName(sampled[i].kind),
                sampled[i].debugAlias));
        }
        for (std::size_t i = 0u; i < writeStorageCount; ++i) {
            snap.bindings.push_back(ctx.inspectStorageBinding(
                writeStorages[i].token,
                writeStorages[i].fieldName,
                shaderSlotKindName(writeStorages[i].kind),
                writeStorages[i].debugAlias));
        }
        for (std::size_t i = 0u; i < readBufferCount; ++i) {
            snap.bindings.push_back(ctx.inspectBufferBinding(
                readBuffers[i].token,
                readBuffers[i].fieldName,
                shaderSlotKindName(readBuffers[i].kind),
                readBuffers[i].debugAlias));
        }
        for (std::size_t i = 0u; i < writeBufferCount; ++i) {
            snap.bindings.push_back(ctx.inspectBufferWriteBinding(
                writeBuffers[i].token,
                writeBuffers[i].fieldName,
                shaderSlotKindName(writeBuffers[i].kind),
                writeBuffers[i].debugAlias));
        }
        for (std::size_t i = 0u; i < samplerCount; ++i) {
            snap.bindings.push_back(ctx.inspectSamplerBinding(
                samplers[i].slot,
                samplers[i].fieldName,
                shaderSlotKindName(ShaderSlotKind::Sampler),
                samplers[i].debugAlias));
        }
        ctx.emitBindingTracePass(std::move(snap));
    }
};

} // namespace ar::render
