#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

#include "core/BitFlags.h"
#include "core/Uuid.h"
#include "rhi/Buffer.h"
#include "rhi/Handles.h"
#include "rhi/Image.h"
#include "rhi/Types.h"

namespace ar::render {

inline constexpr std::uint16_t kInvalidRgResourceId = 0xFFFFu;
inline constexpr std::uint32_t kMaxRgColorAttachments = 8u;

// Combines an 8-byte NameId hash (for GPU timing keys) with an optional human-readable label
// (copied into the frame arena for RenderDoc labels, Vulkan object names, and error messages).
struct RgName {
    core::NameId id{};
    std::string_view label{};

    constexpr RgName() noexcept = default;
    constexpr RgName(core::NameId nameId, std::string_view text = {}) noexcept
        : id(nameId), label(text) {}
    constexpr RgName(std::string_view text) noexcept
        : id(core::NameId::fromLiteral(text)), label(text) {}
    constexpr RgName(const char* text) noexcept
        : RgName(text != nullptr ? std::string_view(text) : std::string_view{}) {}
};

namespace detail {
struct RgAccessTokenKey;
} // namespace detail

class RenderGraph;
class RasterContext;
class ComputeContext;
class TransferContext;

// Uniquely identifies one RenderGraph instance at a specific reset generation.
// Prevents cross-graph leaks even when two independent RenderGraph instances share the same
// generation counter.
struct RgGraphIdentity {
    std::uint64_t instanceId = 0u;
    std::uint32_t generation = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return instanceId != 0u && generation != 0u;
    }

    constexpr bool operator==(const RgGraphIdentity&) const noexcept = default;
};

// Explicit opt-in whitelist for self-contained trivially copyable CPU command/data structs that
// contain no pointers, spans, string_views, or indirect borrows and are safe to freeze into the
// RenderGraph frame arena via RenderGraph::copyToFrame().
template <typename T> struct IsFrameCopyable : std::false_type {};

template <typename T>
inline constexpr bool kIsFrameCopyable = IsFrameCopyable<std::remove_cv_t<T>>::value &&
                                         std::is_trivially_copyable_v<std::remove_cv_t<T>> &&
                                         std::is_trivially_destructible_v<std::remove_cv_t<T>> &&
                                         !std::is_pointer_v<std::remove_cv_t<T>>;

// Graph-owned frozen CPU slice backed by the frame linear arena.
// Default-constructed instances carry an invalid owner and are rejected on readArray().
// Legal empty slices produced via RenderGraph::copyToFrame() still carry the owning graph identity.
template <typename T>
    requires kIsFrameCopyable<T>
class FrameArray {
public:
    constexpr FrameArray() noexcept = default;

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return m_values.size();
    }
    [[nodiscard]] constexpr bool empty() const noexcept {
        return m_values.empty();
    }
    [[nodiscard]] constexpr bool valid() const noexcept {
        return m_owner.valid();
    }
    [[nodiscard]] constexpr RgGraphIdentity owner() const noexcept {
        return m_owner;
    }

private:
    friend class RenderGraph;
    friend class RasterContext;
    friend class ComputeContext;
    friend class TransferContext;

    constexpr FrameArray(std::span<const T> values, RgGraphIdentity owner) noexcept
        : m_values(values), m_owner(owner) {}

    std::span<const T> m_values{};
    RgGraphIdentity m_owner{};
};

// 8-byte SSA versioned virtual texture handle passed across passes.
// Writing a texture produces a new RgTexture with incremented version; graphGen rejects stale
// handles reused across RenderGraph::reset() boundaries.
struct RgTexture {
    std::uint16_t id = kInvalidRgResourceId;
    std::uint16_t version = 0u;
    std::uint32_t graphGen = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return id != kInvalidRgResourceId && graphGen != 0u;
    }

    constexpr bool operator==(const RgTexture&) const noexcept = default;
};
static_assert(sizeof(RgTexture) == 8u, "RgTexture must remain 8 bytes");

// 8-byte SSA versioned virtual buffer handle passed across passes.
struct RgBuffer {
    std::uint16_t id = kInvalidRgResourceId;
    std::uint16_t version = 0u;
    std::uint32_t graphGen = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return id != kInvalidRgResourceId && graphGen != 0u;
    }

    constexpr bool operator==(const RgBuffer&) const noexcept = default;
};
static_assert(sizeof(RgBuffer) == 8u, "RgBuffer must remain 8 bytes");

// 8-byte versioned read-only Bindless resource group handle (e.g., published material textures or
// IBL cubemap/LUT bundle) so indirect shader sampling participates in barrier planning and
// submission lifetime pinning.
struct RgBindlessGroup {
    std::uint16_t id = kInvalidRgResourceId;
    std::uint16_t reserved = 0u;
    std::uint32_t graphGen = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return id != kInvalidRgResourceId && graphGen != 0u;
    }

    constexpr bool operator==(const RgBindlessGroup&) const noexcept = default;
};
static_assert(sizeof(RgBindlessGroup) == 8u, "RgBindlessGroup must remain 8 bytes");

// Pass-local typed access token minted exclusively by a pass builder during Setup and consumed
// only by the matching pass's narrow record context. Prevents "two ledgers" drift where a pass
// binds a resource it never declared.
template <typename Tag> class RgAccessToken {
public:
    constexpr RgAccessToken() noexcept = default;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return m_passId != kInvalidRgResourceId && m_graphGen != 0u;
    }

    [[nodiscard]] constexpr std::uint16_t passId() const noexcept {
        return m_passId;
    }
    [[nodiscard]] constexpr std::uint16_t accessIndex() const noexcept {
        return m_accessIndex;
    }
    [[nodiscard]] constexpr std::uint32_t graphGen() const noexcept {
        return m_graphGen;
    }

    constexpr bool operator==(const RgAccessToken&) const noexcept = default;

private:
    friend struct detail::RgAccessTokenKey;

    constexpr RgAccessToken(
        std::uint16_t passId, std::uint16_t accessIndex, std::uint32_t graphGen) noexcept
        : m_passId(passId), m_accessIndex(accessIndex), m_graphGen(graphGen) {}

    std::uint16_t m_passId = kInvalidRgResourceId;
    std::uint16_t m_accessIndex = 0u;
    std::uint32_t m_graphGen = 0u;
};

struct RgSampledTextureTag {};
struct RgStorageTextureTag {};
struct RgBufferReadTag {};
struct RgBufferWriteTag {};
struct RgIndirectBufferTag {};
struct RgVertexBufferTag {};
struct RgIndexBufferTag {};
struct RgTransferTextureTag {};
struct RgTransferBufferTag {};

using RgSampledTexture = RgAccessToken<RgSampledTextureTag>;
using RgStorageTexture = RgAccessToken<RgStorageTextureTag>;
using RgBufferRead = RgAccessToken<RgBufferReadTag>;
using RgBufferWrite = RgAccessToken<RgBufferWriteTag>;
using RgIndirectBuffer = RgAccessToken<RgIndirectBufferTag>;
using RgVertexBuffer = RgAccessToken<RgVertexBufferTag>;
using RgIndexBuffer = RgAccessToken<RgIndexBufferTag>;
using RgTransferTexture = RgAccessToken<RgTransferTextureTag>;
using RgTransferBuffer = RgAccessToken<RgTransferBufferTag>;

static_assert(sizeof(RgSampledTexture) == 8u, "RgAccessToken must remain 8 bytes");

enum class RgPassType : std::uint8_t {
    Raster = 0u,
    Compute = 1u,
    Transfer = 2u,
};

enum class RgPassFlags : std::uint32_t {
    None = 0u,
    SideEffect = 1u << 0u,
};

// Subresource selection for graph declarations. aspectMask == ImageAspect::None defaults to the
// image format's primary aspect; remaining mip/layer sentinels expand to the full resource extent.
struct RgSubresourceRange {
    rhi::ImageAspect aspectMask = rhi::ImageAspect::None;
    std::uint32_t baseMipLevel = 0u;
    std::uint32_t levelCount = rhi::kRemainingMipLevels;
    std::uint32_t baseArrayLayer = 0u;
    std::uint32_t layerCount = rhi::kRemainingArrayLayers;

    [[nodiscard]] static constexpr RgSubresourceRange
    all(rhi::ImageAspect aspect = rhi::ImageAspect::None) noexcept {
        return RgSubresourceRange{
            aspect, 0u, rhi::kRemainingMipLevels, 0u, rhi::kRemainingArrayLayers};
    }

    [[nodiscard]] static constexpr RgSubresourceRange
    mip(std::uint32_t mipLevel,
        std::uint32_t arrayLayer = 0u,
        std::uint32_t layerCount = 1u,
        rhi::ImageAspect aspect = rhi::ImageAspect::None) noexcept {
        return RgSubresourceRange{aspect, mipLevel, 1u, arrayLayer, layerCount};
    }

    [[nodiscard]] static constexpr RgSubresourceRange mipRange(
        std::uint32_t baseMip,
        std::uint32_t levels,
        std::uint32_t baseLayer = 0u,
        std::uint32_t layers = rhi::kRemainingArrayLayers,
        rhi::ImageAspect aspect = rhi::ImageAspect::None) noexcept {
        return RgSubresourceRange{aspect, baseMip, levels, baseLayer, layers};
    }

    constexpr bool operator==(const RgSubresourceRange&) const noexcept = default;
};

// Transient texture descriptor. Physical rhi::ImageUsage flags are inferred automatically from
// surviving pass accesses during RenderGraph::compile() (never hand-assembled by pass authors).
struct RgTextureDesc {
    rhi::ImageType type = rhi::ImageType::Image2D;
    rhi::Format format = rhi::Format::Rgba8Unorm;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t depth = 1u;
    std::uint32_t mipLevels = 1u;
    std::uint32_t arrayLayers = 1u;
    rhi::SampleCount samples = rhi::SampleCount::Count1;
    bool allowSameFrameReuse = true;

    constexpr bool operator==(const RgTextureDesc&) const noexcept = default;
};

// Transient buffer descriptor. Physical rhi::BufferUsage flags are inferred automatically from
// surviving pass accesses during RenderGraph::compile().
struct RgBufferDesc {
    std::uint64_t size = 0u;
    rhi::MemoryDomain memory = rhi::MemoryDomain::DeviceLocal;
    bool allowSameFrameReuse = true;

    constexpr bool operator==(const RgBufferDesc&) const noexcept = default;
};

// Initial or required final synchronization state for an imported buffer.
struct RgBufferSyncState {
    rhi::PipelineStage stage = rhi::PipelineStage::None;
    rhi::AccessFlags access = rhi::AccessFlags::None;

    constexpr bool operator==(const RgBufferSyncState&) const noexcept = default;
};

// Paired return types for Compute / Transfer writes that simultaneously advance SSA version and
// mint the current pass's local access token.
struct RgStorageTextureWriteResult {
    RgTexture texture{};
    RgStorageTexture token{};
};

struct RgBufferWriteResult {
    RgBuffer buffer{};
    RgBufferWrite token{};
};

struct RgTransferTextureWriteResult {
    RgTexture texture{};
    RgTransferTexture token{};
};

struct RgTransferBufferWriteResult {
    RgBuffer buffer{};
    RgTransferBuffer token{};
};

// Compiled synchronization records (read-only inspection & execution input).
struct RgCompiledImageBarrier {
    std::uint16_t textureId = kInvalidRgResourceId;
    rhi::ImageHandle physicalImage{};
    rhi::SubresourceRange range{};
    rhi::ImageLayout oldLayout = rhi::ImageLayout::Undefined;
    rhi::ImageLayout newLayout = rhi::ImageLayout::Undefined;
    rhi::PipelineStage srcStage = rhi::PipelineStage::None;
    rhi::AccessFlags srcAccess = rhi::AccessFlags::None;
    rhi::PipelineStage dstStage = rhi::PipelineStage::None;
    rhi::AccessFlags dstAccess = rhi::AccessFlags::None;
    bool discardContents = false;
};

struct RgCompiledBufferBarrier {
    std::uint16_t bufferId = kInvalidRgResourceId;
    rhi::BufferHandle physicalBuffer{};
    std::uint64_t offset = 0u;
    std::uint64_t size = rhi::kWholeSize;
    rhi::PipelineStage srcStage = rhi::PipelineStage::None;
    rhi::AccessFlags srcAccess = rhi::AccessFlags::None;
    rhi::PipelineStage dstStage = rhi::PipelineStage::None;
    rhi::AccessFlags dstAccess = rhi::AccessFlags::None;
};

// Outstanding accesses at a virtual owner's lifetime end, not a layout or full history.
struct RgReuseSourceScope {
    rhi::PipelineStage stage = rhi::PipelineStage::None;
    rhi::AccessFlags access = rhi::AccessFlags::None;
};

struct RgResourceLifetime {
    std::uint32_t firstAlivePass = 0u;
    std::uint32_t lastAlivePass = 0u;
    bool alive = false;
};

struct RgCompileStats {
    std::uint32_t totalPasses = 0u;
    std::uint32_t alivePasses = 0u;
    std::uint32_t culledPasses = 0u;
    std::uint32_t totalTextures = 0u;
    std::uint32_t aliveTextures = 0u;
    std::uint32_t totalBuffers = 0u;
    std::uint32_t aliveBuffers = 0u;
    std::uint32_t imageBarrierCount = 0u;
    std::uint32_t bufferBarrierCount = 0u;
    std::uint32_t epilogueImageBarrierCount = 0u;
    std::uint32_t epilogueBufferBarrierCount = 0u;
    std::size_t arenaBytesUsed = 0u;
    std::size_t frameCopiedBytes = 0u;
};

} // namespace ar::render

AR_ENABLE_BITMASK_OPERATORS(ar::render::RgPassFlags)
