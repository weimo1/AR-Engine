#pragma once

#include <volk.h>

#include "rhi/Image.h"
#include "rhi/Sampler.h"
#include "rhi/Types.h"

namespace ar::rhi::detail {

[[nodiscard]] constexpr VkFormat toVkFormat(Format format) noexcept {
    switch (format) {
    case Format::Undefined:
        return VK_FORMAT_UNDEFINED;
    case Format::R8Unorm:
        return VK_FORMAT_R8_UNORM;
    case Format::Rg8Unorm:
        return VK_FORMAT_R8G8_UNORM;
    case Format::Rgba8Unorm:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case Format::Rgba8Srgb:
        return VK_FORMAT_R8G8B8A8_SRGB;
    case Format::Bgra8Unorm:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case Format::Bgra8Srgb:
        return VK_FORMAT_B8G8R8A8_SRGB;
    case Format::R16Float:
        return VK_FORMAT_R16_SFLOAT;
    case Format::Rg16Float:
        return VK_FORMAT_R16G16_SFLOAT;
    case Format::Rgba16Float:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case Format::R32Float:
        return VK_FORMAT_R32_SFLOAT;
    case Format::Rg32Float:
        return VK_FORMAT_R32G32_SFLOAT;
    case Format::Rgb32Float:
        return VK_FORMAT_R32G32B32_SFLOAT;
    case Format::Rgba32Float:
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case Format::R32Uint:
        return VK_FORMAT_R32_UINT;
    case Format::Rg32Uint:
        return VK_FORMAT_R32G32_UINT;
    case Format::Rgba32Uint:
        return VK_FORMAT_R32G32B32A32_UINT;
    case Format::A2B10G10R10Unorm:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case Format::B10G11R11Ufloat:
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case Format::D16Unorm:
        return VK_FORMAT_D16_UNORM;
    case Format::D32Sfloat:
        return VK_FORMAT_D32_SFLOAT;
    case Format::D24UnormS8Uint:
        return VK_FORMAT_D24_UNORM_S8_UINT;
    case Format::D32SfloatS8Uint:
        return VK_FORMAT_D32_SFLOAT_S8_UINT;
    }
    return VK_FORMAT_UNDEFINED;
}

[[nodiscard]] constexpr Format fromVkFormat(VkFormat format) noexcept {
    switch (format) {
    case VK_FORMAT_R8_UNORM:
        return Format::R8Unorm;
    case VK_FORMAT_R8G8_UNORM:
        return Format::Rg8Unorm;
    case VK_FORMAT_R8G8B8A8_UNORM:
        return Format::Rgba8Unorm;
    case VK_FORMAT_R8G8B8A8_SRGB:
        return Format::Rgba8Srgb;
    case VK_FORMAT_B8G8R8A8_UNORM:
        return Format::Bgra8Unorm;
    case VK_FORMAT_B8G8R8A8_SRGB:
        return Format::Bgra8Srgb;
    case VK_FORMAT_R16_SFLOAT:
        return Format::R16Float;
    case VK_FORMAT_R16G16_SFLOAT:
        return Format::Rg16Float;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return Format::Rgba16Float;
    case VK_FORMAT_R32_SFLOAT:
        return Format::R32Float;
    case VK_FORMAT_R32G32_SFLOAT:
        return Format::Rg32Float;
    case VK_FORMAT_R32G32B32_SFLOAT:
        return Format::Rgb32Float;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        return Format::Rgba32Float;
    case VK_FORMAT_R32_UINT:
        return Format::R32Uint;
    case VK_FORMAT_R32G32_UINT:
        return Format::Rg32Uint;
    case VK_FORMAT_R32G32B32A32_UINT:
        return Format::Rgba32Uint;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return Format::A2B10G10R10Unorm;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return Format::B10G11R11Ufloat;
    case VK_FORMAT_D16_UNORM:
        return Format::D16Unorm;
    case VK_FORMAT_D32_SFLOAT:
        return Format::D32Sfloat;
    case VK_FORMAT_D24_UNORM_S8_UINT:
        return Format::D24UnormS8Uint;
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return Format::D32SfloatS8Uint;
    default:
        return Format::Undefined;
    }
}

[[nodiscard]] constexpr VkBufferUsageFlags toVkBufferUsage(BufferUsage usage) noexcept {
    VkBufferUsageFlags out = 0u;
    if (core::hasAny(usage, BufferUsage::TransferSrc)) {
        out |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    }
    if (core::hasAny(usage, BufferUsage::TransferDst)) {
        out |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    }
    if (core::hasAny(usage, BufferUsage::UniformBuffer)) {
        out |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    }
    if (core::hasAny(usage, BufferUsage::StorageBuffer)) {
        out |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    if (core::hasAny(usage, BufferUsage::IndexBuffer)) {
        out |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    }
    if (core::hasAny(usage, BufferUsage::VertexBuffer)) {
        out |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    }
    if (core::hasAny(usage, BufferUsage::IndirectBuffer)) {
        out |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    }
    if (core::hasAny(usage, BufferUsage::ShaderDeviceAddress)) {
        out |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
#if defined(VK_EXT_descriptor_heap)
    if (core::hasAny(usage, BufferUsage::DescriptorResourceHeap) ||
        core::hasAny(usage, BufferUsage::DescriptorSamplerHeap)) {
        out |= VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT;
    }
#endif
    return out;
}

[[nodiscard]] constexpr VkImageType toVkImageType(ImageType type) noexcept {
    switch (type) {
    case ImageType::Image2D:
    case ImageType::Image2DArray:
    case ImageType::ImageCube:
        return VK_IMAGE_TYPE_2D;
    case ImageType::Image3D:
        return VK_IMAGE_TYPE_3D;
    }
    return VK_IMAGE_TYPE_2D;
}

[[nodiscard]] constexpr VkImageViewType toVkImageViewType(ImageViewType type) noexcept {
    switch (type) {
    case ImageViewType::View2D:
        return VK_IMAGE_VIEW_TYPE_2D;
    case ImageViewType::View2DArray:
        return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case ImageViewType::ViewCube:
        return VK_IMAGE_VIEW_TYPE_CUBE;
    case ImageViewType::ViewCubeArray:
        return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case ImageViewType::View3D:
        return VK_IMAGE_VIEW_TYPE_3D;
    }
    return VK_IMAGE_VIEW_TYPE_2D;
}

[[nodiscard]] constexpr ImageViewType defaultViewTypeForImage(const ImageInfo& info) noexcept {
    switch (info.type) {
    case ImageType::Image2D:
        return info.arrayLayers > 1u ? ImageViewType::View2DArray : ImageViewType::View2D;
    case ImageType::Image2DArray:
        return ImageViewType::View2DArray;
    case ImageType::ImageCube:
        return info.arrayLayers > 6u ? ImageViewType::ViewCubeArray : ImageViewType::ViewCube;
    case ImageType::Image3D:
        return ImageViewType::View3D;
    }
    return ImageViewType::View2D;
}

[[nodiscard]] constexpr VkImageUsageFlags toVkImageUsage(ImageUsage usage) noexcept {
    VkImageUsageFlags out = 0u;
    if (core::hasAny(usage, ImageUsage::TransferSrc)) {
        out |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    if (core::hasAny(usage, ImageUsage::TransferDst)) {
        out |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    if (core::hasAny(usage, ImageUsage::Sampled)) {
        out |= VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    if (core::hasAny(usage, ImageUsage::Storage)) {
        out |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    if (core::hasAny(usage, ImageUsage::ColorAttachment)) {
        out |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if (core::hasAny(usage, ImageUsage::DepthStencilAttachment)) {
        out |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    return out;
}

[[nodiscard]] constexpr VkSampleCountFlagBits toVkSampleCount(SampleCount samples) noexcept {
    switch (samples) {
    case SampleCount::Count1:
        return VK_SAMPLE_COUNT_1_BIT;
    case SampleCount::Count2:
        return VK_SAMPLE_COUNT_2_BIT;
    case SampleCount::Count4:
        return VK_SAMPLE_COUNT_4_BIT;
    case SampleCount::Count8:
        return VK_SAMPLE_COUNT_8_BIT;
    }
    return VK_SAMPLE_COUNT_1_BIT;
}

[[nodiscard]] constexpr VkFilter toVkFilter(Filter filter) noexcept {
    return filter == Filter::Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
}

[[nodiscard]] constexpr VkSamplerMipmapMode toVkSamplerMipmapMode(SamplerMipmapMode mode) noexcept {
    return mode == SamplerMipmapMode::Nearest ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                                              : VK_SAMPLER_MIPMAP_MODE_LINEAR;
}

[[nodiscard]] constexpr VkSamplerAddressMode
toVkSamplerAddressMode(SamplerAddressMode mode) noexcept {
    switch (mode) {
    case SamplerAddressMode::Repeat:
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case SamplerAddressMode::MirroredRepeat:
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case SamplerAddressMode::ClampToEdge:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case SamplerAddressMode::ClampToBorder:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    }
    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
}

[[nodiscard]] constexpr VkBorderColor toVkBorderColor(BorderColor color) noexcept {
    switch (color) {
    case BorderColor::FloatTransparentBlack:
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    case BorderColor::FloatOpaqueBlack:
        return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    case BorderColor::FloatOpaqueWhite:
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    }
    return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
}

[[nodiscard]] constexpr VkCompareOp toVkCompareOp(CompareOp op) noexcept {
    switch (op) {
    case CompareOp::Never:
        return VK_COMPARE_OP_NEVER;
    case CompareOp::Less:
        return VK_COMPARE_OP_LESS;
    case CompareOp::Equal:
        return VK_COMPARE_OP_EQUAL;
    case CompareOp::LessOrEqual:
        return VK_COMPARE_OP_LESS_OR_EQUAL;
    case CompareOp::Greater:
        return VK_COMPARE_OP_GREATER;
    case CompareOp::NotEqual:
        return VK_COMPARE_OP_NOT_EQUAL;
    case CompareOp::GreaterOrEqual:
        return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case CompareOp::Always:
        return VK_COMPARE_OP_ALWAYS;
    }
    return VK_COMPARE_OP_NEVER;
}

} // namespace ar::rhi::detail
