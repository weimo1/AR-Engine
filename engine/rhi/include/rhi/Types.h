#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <variant>
#include <vector>

#include "core/BitFlags.h"
#include "core/Diagnostics.h"
#include "core/Error.h"
#include "rhi/Handles.h"

namespace ar::rhi {

inline constexpr std::uint32_t
makeApiVersion(std::uint32_t major, std::uint32_t minor, std::uint32_t patch = 0u) noexcept {
    return (major << 22u) | (minor << 12u) | patch;
}

inline constexpr std::uint32_t kApiVersion1_3 = makeApiVersion(1u, 3u);
inline constexpr std::uint32_t kApiVersion1_4 = makeApiVersion(1u, 4u);

// Picks the first enumerated device for queries, or the first compatible graphics device.
struct FirstEnumerated {};

// Picks one enumerated index; an out-of-range index is invalid_arguments and never falls back.
struct ExplicitDeviceIndex {
    std::uint32_t index = 0u;
};

using DeviceSelection = std::variant<FirstEnumerated, ExplicitDeviceIndex>;

enum class PresentMode : std::uint8_t {
    Fifo = 0u,
    Mailbox = 1u,
    Immediate = 2u,
};

struct CloseResult {
    bool closed = false;
    bool resourcesReleased = true;
    std::vector<core::ResidualResource> residualResources;
    std::vector<core::Error> errors;
};

// Opaque OS native window handle (no Win32 or GLFW headers exposed in public RHI headers).
struct NativeWindowHandle {
    void* hwnd = nullptr;
    void* hinstance = nullptr;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return hwnd != nullptr;
    }
};

enum class Format : std::uint16_t {
    Undefined = 0u,
    R8Unorm,
    Rg8Unorm,
    Rgba8Unorm,
    Rgba8Srgb,
    Bgra8Unorm,
    Bgra8Srgb,
    R16Float,
    Rg16Float,
    Rgba16Float,
    R32Float,
    Rg32Float,
    Rgb32Float,
    Rgba32Float,
    R32Uint,
    Rg32Uint,
    Rgba32Uint,
    A2B10G10R10Unorm,
    B10G11R11Ufloat,
    D16Unorm,
    D32Sfloat,
    D24UnormS8Uint,
    D32SfloatS8Uint,
};

inline constexpr std::size_t kFormatCount = static_cast<std::size_t>(Format::D32SfloatS8Uint) + 1u;

[[nodiscard]] constexpr bool isDepthFormat(Format format) noexcept {
    return format == Format::D16Unorm || format == Format::D32Sfloat ||
           format == Format::D24UnormS8Uint || format == Format::D32SfloatS8Uint;
}

[[nodiscard]] constexpr bool isStencilFormat(Format format) noexcept {
    return format == Format::D24UnormS8Uint || format == Format::D32SfloatS8Uint;
}

[[nodiscard]] constexpr std::uint32_t formatBytesPerPixel(Format format) noexcept {
    switch (format) {
    case Format::R8Unorm:
        return 1u;
    case Format::Rg8Unorm:
    case Format::R16Float:
    case Format::D16Unorm:
        return 2u;
    case Format::Rgba8Unorm:
    case Format::Rgba8Srgb:
    case Format::Bgra8Unorm:
    case Format::Bgra8Srgb:
    case Format::Rg16Float:
    case Format::R32Float:
    case Format::R32Uint:
    case Format::A2B10G10R10Unorm:
    case Format::B10G11R11Ufloat:
    case Format::D32Sfloat:
    case Format::D24UnormS8Uint:
        return 4u;
    case Format::Rgba16Float:
    case Format::Rg32Float:
    case Format::Rg32Uint:
    case Format::D32SfloatS8Uint:
        return 8u;
    case Format::Rgb32Float:
        return 12u;
    case Format::Rgba32Float:
    case Format::Rgba32Uint:
        return 16u;
    case Format::Undefined:
    default:
        return 0u;
    }
}

enum class MemoryDomain : std::uint8_t {
    DeviceLocal = 0u,
    CpuToGpu = 1u,
    GpuToCpu = 2u,
};

enum class BufferUsage : std::uint32_t {
    None = 0u,
    TransferSrc = 1u << 0u,
    TransferDst = 1u << 1u,
    UniformBuffer = 1u << 2u,
    StorageBuffer = 1u << 3u,
    IndexBuffer = 1u << 4u,
    VertexBuffer = 1u << 5u,
    IndirectBuffer = 1u << 6u,
    ShaderDeviceAddress = 1u << 7u,
    DescriptorResourceHeap = 1u << 8u,
    DescriptorSamplerHeap = 1u << 9u,
};

enum class ImageType : std::uint8_t {
    Image2D = 0u,
    Image2DArray = 1u,
    ImageCube = 2u,
    Image3D = 3u,
};

enum class ImageUsage : std::uint32_t {
    None = 0u,
    TransferSrc = 1u << 0u,
    TransferDst = 1u << 1u,
    Sampled = 1u << 2u,
    Storage = 1u << 3u,
    ColorAttachment = 1u << 4u,
    DepthStencilAttachment = 1u << 5u,
    MutableFormat = 1u << 6u,
};

enum class ImageAspect : std::uint8_t {
    None = 0u,
    Color = 1u << 0u,
    Depth = 1u << 1u,
    Stencil = 1u << 2u,
};

[[nodiscard]] constexpr ImageAspect defaultAspectForFormat(Format format) noexcept {
    if (isDepthFormat(format)) {
        return isStencilFormat(format) ? static_cast<ImageAspect>(
                                             static_cast<std::uint8_t>(ImageAspect::Depth) |
                                             static_cast<std::uint8_t>(ImageAspect::Stencil))
                                       : ImageAspect::Depth;
    }
    return format == Format::Undefined ? ImageAspect::None : ImageAspect::Color;
}

enum class SampleCount : std::uint8_t {
    Count1 = 1u,
    Count2 = 2u,
    Count4 = 4u,
    Count8 = 8u,
};

enum class ImageLayout : std::uint8_t {
    Undefined = 0u,
    General,
    ColorAttachment,
    DepthStencilAttachment,
    DepthStencilReadOnly,
    ShaderReadOnly,
    TransferSrc,
    TransferDst,
    PresentSrc,
};

enum class PipelineStage : std::uint64_t {
    None = 0ull,
    TopOfPipe = 1ull << 0u,
    DrawIndirect = 1ull << 1u,
    VertexInput = 1ull << 2u,
    VertexShader = 1ull << 3u,
    FragmentShader = 1ull << 4u,
    EarlyFragmentTests = 1ull << 5u,
    LateFragmentTests = 1ull << 6u,
    ColorAttachmentOutput = 1ull << 7u,
    ComputeShader = 1ull << 8u,
    Transfer = 1ull << 9u,
    Copy = 1ull << 10u,
    Blit = 1ull << 11u,
    Clear = 1ull << 12u,
    Host = 1ull << 13u,
    AllGraphics = 1ull << 14u,
    AllCommands = 1ull << 15u,
    BottomOfPipe = 1ull << 16u,
};

enum class AccessFlags : std::uint64_t {
    None = 0ull,
    IndirectCommandRead = 1ull << 0u,
    IndexRead = 1ull << 1u,
    VertexAttributeRead = 1ull << 2u,
    UniformRead = 1ull << 3u,
    ShaderRead = 1ull << 4u,
    ShaderWrite = 1ull << 5u,
    ShaderSampledRead = 1ull << 6u,
    ShaderStorageRead = 1ull << 7u,
    ShaderStorageWrite = 1ull << 8u,
    ColorAttachmentRead = 1ull << 9u,
    ColorAttachmentWrite = 1ull << 10u,
    DepthStencilAttachmentRead = 1ull << 11u,
    DepthStencilAttachmentWrite = 1ull << 12u,
    TransferRead = 1ull << 13u,
    TransferWrite = 1ull << 14u,
    HostRead = 1ull << 15u,
    HostWrite = 1ull << 16u,
    MemoryRead = 1ull << 17u,
    MemoryWrite = 1ull << 18u,
};

enum class ShaderStage : std::uint32_t {
    None = 0u,
    Vertex = 1u << 0u,
    Fragment = 1u << 1u,
    Compute = 1u << 2u,
    AllGraphics = Vertex | Fragment,
    All = Vertex | Fragment | Compute,
};

enum class LoadOp : std::uint8_t {
    Load = 0u,
    Clear = 1u,
    DontCare = 2u,
};

enum class StoreOp : std::uint8_t {
    Store = 0u,
    DontCare = 1u,
    None = 2u,
};

enum class CompareOp : std::uint8_t {
    Never = 0u,
    Less,
    Equal,
    LessOrEqual,
    Greater,
    NotEqual,
    GreaterOrEqual,
    Always,
};

enum class Filter : std::uint8_t {
    Nearest = 0u,
    Linear = 1u,
};

enum class SamplerMipmapMode : std::uint8_t {
    Nearest = 0u,
    Linear = 1u,
};

enum class SamplerAddressMode : std::uint8_t {
    Repeat = 0u,
    MirroredRepeat,
    ClampToEdge,
    ClampToBorder,
};

enum class BorderColor : std::uint8_t {
    FloatTransparentBlack = 0u,
    FloatOpaqueBlack,
    FloatOpaqueWhite,
};

enum class PrimitiveTopology : std::uint8_t {
    TriangleList = 0u,
    TriangleStrip,
    LineList,
    PointList,
};

enum class CullMode : std::uint8_t {
    None = 0u,
    Front,
    Back,
};

enum class FrontFace : std::uint8_t {
    CounterClockwise = 0u,
    Clockwise,
};

enum class PolygonMode : std::uint8_t {
    Fill = 0u,
    Line,
};

enum class BlendFactor : std::uint8_t {
    Zero = 0u,
    One,
    SrcAlpha,
    OneMinusSrcAlpha,
    DstAlpha,
    OneMinusDstAlpha,
    SrcColor,
    OneMinusSrcColor,
};

enum class BlendOp : std::uint8_t {
    Add = 0u,
    Subtract,
    ReverseSubtract,
    Min,
    Max,
};

enum class IndexType : std::uint8_t {
    Uint16 = 0u,
    Uint32 = 1u,
};

inline constexpr std::uint32_t kQueueFamilyIgnored = (std::numeric_limits<std::uint32_t>::max)();
inline constexpr std::uint32_t kRemainingMipLevels = (std::numeric_limits<std::uint32_t>::max)();
inline constexpr std::uint32_t kRemainingArrayLayers = (std::numeric_limits<std::uint32_t>::max)();
inline constexpr std::uint64_t kWholeSize = (std::numeric_limits<std::uint64_t>::max)();

struct Extent2D {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    constexpr bool operator==(const Extent2D&) const noexcept = default;
};

struct Extent3D {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t depth = 1u;
    constexpr bool operator==(const Extent3D&) const noexcept = default;
};

struct Offset2D {
    std::int32_t x = 0;
    std::int32_t y = 0;
    constexpr bool operator==(const Offset2D&) const noexcept = default;
};

struct Offset3D {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t z = 0;
    constexpr bool operator==(const Offset3D&) const noexcept = default;
};

struct Rect2D {
    Offset2D offset{};
    Extent2D extent{};
    constexpr bool operator==(const Rect2D&) const noexcept = default;
};

struct Viewport {
    float x = 0.0F;
    float y = 0.0F;
    float width = 0.0F;
    float height = 0.0F;
    float minDepth = 0.0F;
    float maxDepth = 1.0F;
    constexpr bool operator==(const Viewport&) const noexcept = default;
};

struct SubresourceRange {
    ImageAspect aspectMask = ImageAspect::Color;
    std::uint32_t baseMipLevel = 0u;
    std::uint32_t levelCount = 1u;
    std::uint32_t baseArrayLayer = 0u;
    std::uint32_t layerCount = 1u;

    constexpr bool operator==(const SubresourceRange&) const noexcept = default;
};

struct ClearColorValue {
    std::array<float, 4> rgba{0.0F, 0.0F, 0.0F, 1.0F};
};

struct ClearDepthStencilValue {
    float depth = 0.0F; // Reverse-Z default far plane
    std::uint32_t stencil = 0u;
};

struct MemoryBarrier {
    PipelineStage srcStage = PipelineStage::None;
    AccessFlags srcAccess = AccessFlags::None;
    PipelineStage dstStage = PipelineStage::None;
    AccessFlags dstAccess = AccessFlags::None;
};

struct BufferBarrier {
    BufferHandle buffer{};
    std::uint64_t offset = 0u;
    std::uint64_t size = kWholeSize;
    PipelineStage srcStage = PipelineStage::None;
    AccessFlags srcAccess = AccessFlags::None;
    PipelineStage dstStage = PipelineStage::None;
    AccessFlags dstAccess = AccessFlags::None;
    std::uint32_t srcQueueFamily = kQueueFamilyIgnored;
    std::uint32_t dstQueueFamily = kQueueFamilyIgnored;
};

struct ImageBarrier {
    ImageHandle image{};
    SubresourceRange range{};
    ImageLayout oldLayout = ImageLayout::Undefined;
    ImageLayout newLayout = ImageLayout::Undefined;
    PipelineStage srcStage = PipelineStage::None;
    AccessFlags srcAccess = AccessFlags::None;
    PipelineStage dstStage = PipelineStage::None;
    AccessFlags dstAccess = AccessFlags::None;
    std::uint32_t srcQueueFamily = kQueueFamilyIgnored;
    std::uint32_t dstQueueFamily = kQueueFamilyIgnored;
};

[[nodiscard]] constexpr std::uint32_t
calculateMipLevels(std::uint32_t width, std::uint32_t height, std::uint32_t depth = 1u) noexcept {
    std::uint32_t dim = (std::max)({width, height, depth});
    if (dim == 0u) {
        return 0u;
    }
    std::uint32_t levels = 1u;
    while (dim > 1u) {
        dim >>= 1u;
        ++levels;
    }
    return levels;
}

} // namespace ar::rhi

AR_ENABLE_BITMASK_OPERATORS(ar::rhi::BufferUsage)
AR_ENABLE_BITMASK_OPERATORS(ar::rhi::ImageUsage)
AR_ENABLE_BITMASK_OPERATORS(ar::rhi::ImageAspect)
AR_ENABLE_BITMASK_OPERATORS(ar::rhi::PipelineStage)
AR_ENABLE_BITMASK_OPERATORS(ar::rhi::AccessFlags)
AR_ENABLE_BITMASK_OPERATORS(ar::rhi::ShaderStage)
