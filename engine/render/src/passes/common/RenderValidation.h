#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "core/Error.h"
#include "passes/common/PassInputContracts.h"
#include "passes/common/RenderResources.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Types.h"

namespace ar::render {

// Validates main-view SurfaceInput (D32 depth, RGBA16F same-extent normal, FrameGpu camera) for
// the active graph generation. Reuses prior validation only when graph identity and all three
// handles match verbatim; replacing any field or resetting the graph forces re-validation.
[[nodiscard]] std::expected<SurfaceInput, core::Error> validateSurfaceInput(
    const RenderGraph& graph, std::string_view passName, const SurfaceInput& surface);

namespace detail {

enum class TextureBindKind : std::uint8_t {
    Color2D = 0u,
    Depth2D = 1u,
    ColorCube = 2u,
    Depth2DArray = 3u,
    Depth2DLayer = 4u,
};

struct RawTextureBinding {
    RgTexture texture{};
    RgSubresourceRange range{};
    rhi::ImageAspect aspect = rhi::ImageAspect::Color;
    TextureBindKind kind = TextureBindKind::Color2D;
    Image2DRequirement req{};
    std::string_view field{}; // Stable contract Shader member name
    std::string_view alias{}; // Optional arena-interned caller diagnostic alias
    std::uint32_t singleMipLevel = 0u;
    std::uint32_t minArrayLayers = 1u;
    bool isSingleMip = false;

    [[nodiscard]] constexpr std::string_view diagField() const noexcept {
        return alias.empty() ? field : alias;
    }
};

struct RawBufferBinding {
    RgBuffer buffer{};
    std::uint64_t minBytes = 1u;
    bool overflowed = false;
    rhi::ShaderStage stage = rhi::ShaderStage::Fragment;
    std::string_view field{}; // Stable contract Shader member name
    std::string_view alias{}; // Optional arena-interned caller diagnostic alias

    [[nodiscard]] constexpr std::string_view diagField() const noexcept {
        return alias.empty() ? field : alias;
    }
};

struct RawBufferWriteBinding {
    const BufferWriteIntent* intent = nullptr;
    std::uint64_t minBytes = 1u;
    bool overflowed = false;
    std::string_view field{}; // Stable contract Shader member name
    std::string_view alias{}; // Optional arena-interned caller diagnostic alias

    [[nodiscard]] constexpr std::string_view diagField() const noexcept {
        return alias.empty() ? field : alias;
    }
};

struct RawStorageTextureWriteBinding {
    const TextureWriteIntent* intent = nullptr;
    rhi::Format requiredFormat = rhi::Format::Undefined;
    std::string_view field{}; // Stable contract Shader member name
    std::string_view alias{}; // Optional arena-interned caller diagnostic alias

    [[nodiscard]] constexpr std::string_view diagField() const noexcept {
        return alias.empty() ? field : alias;
    }
};

struct RawSamplerBinding {
    std::uint32_t slot = 0u;
    std::string_view field{}; // Stable contract Shader member name
    std::string_view alias{}; // Optional arena-interned caller diagnostic alias

    [[nodiscard]] constexpr std::string_view diagField() const noexcept {
        return alias.empty() ? field : alias;
    }
};

[[nodiscard]] constexpr bool
isWriteModeCompatible(FullscreenWriteMode pipelineMode, FullscreenWriteMode intentMode) noexcept {
    if (pipelineMode == intentMode) {
        return true;
    }
    return (pipelineMode == FullscreenWriteMode::Overwrite ||
            pipelineMode == FullscreenWriteMode::Clear) &&
           (intentMode == FullscreenWriteMode::Overwrite ||
            intentMode == FullscreenWriteMode::Clear);
}

[[nodiscard]] bool rangesOverlap(
    RgTexture readTex,
    const RgSubresourceRange& readRange,
    RgTexture writeTex,
    const RgSubresourceRange& writeRange) noexcept;

[[nodiscard]] std::string_view formatMipLabel(
    std::array<char, 48>& storage, std::string_view prefix, std::uint32_t mipLevel) noexcept;

[[nodiscard]] std::optional<core::Error> validateFullscreenTarget(
    const RenderGraph& graph,
    std::string_view diagName,
    std::string_view passLabel,
    FullscreenWriteMode pipelineWriteMode,
    rhi::Format pipelineFormat,
    const TextureWriteIntent& target);

[[nodiscard]] std::optional<core::Error> validateRawBindings(
    const RenderGraph& graph,
    std::string_view diagName,
    std::span<const RawTextureBinding> textures,
    std::span<const RawBufferBinding> buffers,
    std::span<const RawSamplerBinding> samplers,
    RgTexture targetRg = {},
    const RgSubresourceRange& targetRange = RgSubresourceRange::all());

[[nodiscard]] std::optional<core::Error> validateComputeBufferWrites(
    const RenderGraph& graph,
    std::string_view diagName,
    std::span<const RawBufferBinding> readBuffers,
    std::span<const RawBufferWriteBinding> writeBuffers);

[[nodiscard]] std::optional<core::Error> validateComputeStorageTextureWrites(
    const RenderGraph& graph,
    std::string_view diagName,
    std::span<const RawTextureBinding> readTextures,
    std::span<const RawStorageTextureWriteBinding> writeTextures);

[[nodiscard]] std::expected<RgBuffer, core::Error> clearGraphBuffer(
    RenderGraph& graph,
    std::string_view effectName,
    std::string_view label,
    RgBuffer target,
    std::uint64_t byteCount,
    std::uint32_t fillValue);

} // namespace detail

} // namespace ar::render
