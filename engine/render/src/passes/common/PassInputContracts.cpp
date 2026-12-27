#include "passes/common/PassInputContracts.h"

#include <cmath>
#include <limits>
#include <string>

namespace ar::render {
namespace {

[[nodiscard]] const char* formatName(rhi::Format format) noexcept {
    switch (format) {
    case rhi::Format::Undefined:
        return "Undefined";
    case rhi::Format::R8Unorm:
        return "R8Unorm";
    case rhi::Format::Rg8Unorm:
        return "Rg8Unorm";
    case rhi::Format::Rgba8Unorm:
        return "Rgba8Unorm";
    case rhi::Format::Rgba8Srgb:
        return "Rgba8Srgb";
    case rhi::Format::Bgra8Unorm:
        return "Bgra8Unorm";
    case rhi::Format::Bgra8Srgb:
        return "Bgra8Srgb";
    case rhi::Format::R16Float:
        return "R16Float";
    case rhi::Format::Rg16Float:
        return "Rg16Float";
    case rhi::Format::Rgba16Float:
        return "Rgba16Float";
    case rhi::Format::R32Float:
        return "R32Float";
    case rhi::Format::Rg32Float:
        return "Rg32Float";
    case rhi::Format::Rgb32Float:
        return "Rgb32Float";
    case rhi::Format::Rgba32Float:
        return "Rgba32Float";
    case rhi::Format::R32Uint:
        return "R32Uint";
    case rhi::Format::Rg32Uint:
        return "Rg32Uint";
    case rhi::Format::Rgba32Uint:
        return "Rgba32Uint";
    case rhi::Format::A2B10G10R10Unorm:
        return "A2B10G10R10Unorm";
    case rhi::Format::B10G11R11Ufloat:
        return "B10G11R11Ufloat";
    case rhi::Format::D16Unorm:
        return "D16Unorm";
    case rhi::Format::D32Sfloat:
        return "D32Sfloat";
    case rhi::Format::D24UnormS8Uint:
        return "D24UnormS8Uint";
    case rhi::Format::D32SfloatS8Uint:
        return "D32SfloatS8Uint";
    }
    return "UnknownFormat";
}

[[nodiscard]] const char* imageTypeName(rhi::ImageType type) noexcept {
    switch (type) {
    case rhi::ImageType::Image2D:
        return "Image2D";
    case rhi::ImageType::ImageCube:
        return "ImageCube";
    case rhi::ImageType::Image3D:
        return "Image3D";
    }
    return "UnknownImageType";
}

[[nodiscard]] std::string formatExtent(std::uint32_t width, std::uint32_t height) {
    return std::to_string(width) + "x" + std::to_string(height);
}

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireTexture2DCommon(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    std::optional<rhi::Extent2D> expectedExtent,
    bool requireSingleMip) {
    const auto desc = graph.textureDesc(texture);
    if (!desc) {
        return std::unexpected(makeContractError(
            passName, fieldName, "valid graph texture handle", "invalid or stale handle"));
    }
    if (desc->type != rhi::ImageType::Image2D) {
        return std::unexpected(
            makeContractError(passName, fieldName, "Image2D", imageTypeName(desc->type)));
    }
    if (desc->width == 0u || desc->height == 0u) {
        return std::unexpected(makeContractError(
            passName, fieldName, "non-zero 2D extent", formatExtent(desc->width, desc->height)));
    }
    if (expectedExtent &&
        (desc->width != expectedExtent->width || desc->height != expectedExtent->height)) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            "extent " + formatExtent(expectedExtent->width, expectedExtent->height),
            formatExtent(desc->width, desc->height)));
    }
    if (desc->arrayLayers != 1u) {
        return std::unexpected(makeContractError(
            passName, fieldName, "1 array layer", std::to_string(desc->arrayLayers)));
    }
    if (requireSingleMip && desc->mipLevels != 1u) {
        return std::unexpected(
            makeContractError(passName, fieldName, "1 mip level", std::to_string(desc->mipLevels)));
    }
    if (!requireSingleMip && desc->mipLevels == 0u) {
        return std::unexpected(makeContractError(passName, fieldName, ">= 1 mip level", "0"));
    }
    if (desc->samples != rhi::SampleCount::Count1) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            "sample count 1",
            std::to_string(static_cast<std::uint32_t>(desc->samples))));
    }
    return *desc;
}

} // namespace

core::Error makeContractError(
    std::string_view passName,
    std::string_view fieldName,
    std::string_view expected,
    std::string_view actual) {
    std::string message;
    message.reserve(passName.size() + fieldName.size() + expected.size() + actual.size() + 24u);
    message.append(passName);
    message.push_back('.');
    message.append(fieldName);
    message.append(": expected ");
    message.append(expected);
    message.append(", got ");
    message.append(actual);
    return core::Error{
        core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, std::move(message)};
}

std::expected<void, core::Error>
requireNonEmptyExtent(std::string_view passName, std::string_view fieldName, rhi::Extent2D extent) {
    if (extent.width == 0u || extent.height == 0u) {
        return std::unexpected(makeContractError(
            passName, fieldName, "non-zero extent", formatExtent(extent.width, extent.height)));
    }
    return {};
}

std::expected<void, core::Error>
requireFinite(std::string_view passName, std::string_view fieldName, float value) {
    if (!std::isfinite(value)) {
        return std::unexpected(
            makeContractError(passName, fieldName, "finite float", std::to_string(value)));
    }
    return {};
}

std::expected<void, core::Error>
requireNonNegativeFinite(std::string_view passName, std::string_view fieldName, float value) {
    if (!std::isfinite(value) || value < 0.F) {
        return std::unexpected(
            makeContractError(passName, fieldName, "finite float >= 0", std::to_string(value)));
    }
    return {};
}

std::expected<RgTextureDesc, core::Error> requireImage2D(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    rhi::Format expectedFormat,
    std::optional<rhi::Extent2D> expectedExtent,
    bool requireSingleMip) {
    auto desc = requireTexture2DCommon(
        graph, passName, fieldName, texture, expectedExtent, requireSingleMip);
    if (!desc) {
        return desc;
    }
    if (desc->format != expectedFormat) {
        return std::unexpected(makeContractError(
            passName, fieldName, formatName(expectedFormat), formatName(desc->format)));
    }
    return desc;
}

std::expected<RgTextureDesc, core::Error> requireDepth2DArray(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    std::uint32_t minArrayLayers,
    std::optional<rhi::Extent2D> expectedExtent,
    bool requireSingleMip) {
    const auto desc = graph.textureDesc(texture);
    if (!desc) {
        return std::unexpected(makeContractError(
            passName, fieldName, "valid graph texture handle", "invalid or stale handle"));
    }
    if (desc->type != rhi::ImageType::Image2D) {
        return std::unexpected(
            makeContractError(passName, fieldName, "Image2D", imageTypeName(desc->type)));
    }
    if (desc->format != rhi::Format::D32Sfloat) {
        return std::unexpected(
            makeContractError(passName, fieldName, "D32Sfloat", formatName(desc->format)));
    }
    if (desc->width == 0u || desc->height == 0u) {
        return std::unexpected(makeContractError(
            passName, fieldName, "non-zero 2D extent", formatExtent(desc->width, desc->height)));
    }
    if (expectedExtent &&
        (desc->width != expectedExtent->width || desc->height != expectedExtent->height)) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            "extent " + formatExtent(expectedExtent->width, expectedExtent->height),
            formatExtent(desc->width, desc->height)));
    }
    const std::uint32_t minLayers = std::max(1u, minArrayLayers);
    if (desc->arrayLayers < minLayers) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            ">= " + std::to_string(minLayers) + " array layers",
            std::to_string(desc->arrayLayers)));
    }
    if (requireSingleMip && desc->mipLevels != 1u) {
        return std::unexpected(
            makeContractError(passName, fieldName, "1 mip level", std::to_string(desc->mipLevels)));
    }
    if (!requireSingleMip && desc->mipLevels == 0u) {
        return std::unexpected(makeContractError(passName, fieldName, ">= 1 mip level", "0"));
    }
    if (desc->samples != rhi::SampleCount::Count1) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            "sample count 1",
            std::to_string(static_cast<std::uint32_t>(desc->samples))));
    }
    return *desc;
}

std::expected<RgTextureDesc, core::Error> requireColor2D(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    std::optional<rhi::Extent2D> expectedExtent,
    bool requireSingleMip) {
    auto desc = requireTexture2DCommon(
        graph, passName, fieldName, texture, expectedExtent, requireSingleMip);
    if (!desc) {
        return desc;
    }
    if (desc->format == rhi::Format::Undefined || rhi::isDepthFormat(desc->format)) {
        return std::unexpected(makeContractError(
            passName, fieldName, "non-depth color format", formatName(desc->format)));
    }
    return desc;
}

std::expected<RgTextureDesc, core::Error> requireColorCube(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture) {
    const auto desc = graph.textureDesc(texture);
    if (!desc) {
        return std::unexpected(makeContractError(
            passName, fieldName, "valid graph cube texture handle", "invalid or stale handle"));
    }
    if (desc->type != rhi::ImageType::ImageCube) {
        return std::unexpected(
            makeContractError(passName, fieldName, "ImageCube", imageTypeName(desc->type)));
    }
    if (desc->width == 0u || desc->height == 0u) {
        return std::unexpected(makeContractError(
            passName, fieldName, "non-zero cube extent", formatExtent(desc->width, desc->height)));
    }
    if (desc->arrayLayers != 6u) {
        return std::unexpected(makeContractError(
            passName, fieldName, "6 array layers", std::to_string(desc->arrayLayers)));
    }
    if (desc->mipLevels == 0u) {
        return std::unexpected(makeContractError(passName, fieldName, ">= 1 mip level", "0"));
    }
    if (desc->samples != rhi::SampleCount::Count1) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            "sample count 1",
            std::to_string(static_cast<std::uint32_t>(desc->samples))));
    }
    if (desc->format == rhi::Format::Undefined || rhi::isDepthFormat(desc->format)) {
        return std::unexpected(makeContractError(
            passName, fieldName, "non-depth color format", formatName(desc->format)));
    }
    return *desc;
}

std::expected<std::uint64_t, core::Error> requireBufferBytes(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t minBytes) {
    const auto actual = graph.bufferSize(buffer);
    if (!actual) {
        return std::unexpected(makeContractError(
            passName, fieldName, "valid graph buffer handle", "invalid or stale handle"));
    }
    if (*actual < minBytes) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            ">= " + std::to_string(minBytes) + " bytes",
            std::to_string(*actual) + " bytes"));
    }
    return *actual;
}

std::expected<std::uint64_t, core::Error> requireBufferElementsRaw(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t elementCount,
    std::uint64_t elementBytes) {
    if (elementBytes != 0u &&
        elementCount > (std::numeric_limits<std::uint64_t>::max)() / elementBytes) {
        return std::unexpected(makeContractError(
            passName,
            fieldName,
            "non-overflowing byte size",
            std::to_string(elementCount) + " * " + std::to_string(elementBytes)));
    }
    return requireBufferBytes(graph, passName, fieldName, buffer, elementCount * elementBytes);
}

} // namespace ar::render
