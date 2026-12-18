#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Types.h"

namespace ar::render {

[[nodiscard]] core::Error makeContractError(
    std::string_view passName,
    std::string_view fieldName,
    std::string_view expected,
    std::string_view actual);

[[nodiscard]] std::expected<void, core::Error>
requireNonEmptyExtent(std::string_view passName, std::string_view fieldName, rhi::Extent2D extent);

[[nodiscard]] std::expected<void, core::Error>
requireFinite(std::string_view passName, std::string_view fieldName, float value);

[[nodiscard]] std::expected<void, core::Error>
requireNonNegativeFinite(std::string_view passName, std::string_view fieldName, float value);

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireImage2D(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    rhi::Format expectedFormat,
    std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
    bool requireSingleMip = true);

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireColor2D(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
    bool requireSingleMip = true);

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireColorCube(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture);

[[nodiscard]] std::expected<std::uint64_t, core::Error> requireBufferBytes(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t minBytes);

[[nodiscard]] std::expected<std::uint64_t, core::Error> requireBufferElementsRaw(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t elementCount,
    std::uint64_t elementBytes);

template <typename T>
[[nodiscard]] std::expected<std::uint64_t, core::Error> requireBufferElements(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t elementCount = 1u) {
    return requireBufferElementsRaw(graph, passName, fieldName, buffer, elementCount, sizeof(T));
}

} // namespace ar::render
