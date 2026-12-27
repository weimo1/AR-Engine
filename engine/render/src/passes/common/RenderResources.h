#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string_view>
#include <utility>

#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Types.h"

namespace ar::render {

// ============================================================================
// 1. Read-only graph resource views (borrow current SSA version & metadata)
// ============================================================================

class Texture {
public:
    constexpr Texture() noexcept = default;
    constexpr Texture(RgTexture handle, const RgTextureDesc& desc) noexcept
        : m_handle(handle), m_desc(desc) {}

    [[nodiscard]] constexpr bool valid() const noexcept {
        return m_handle.valid();
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return valid();
    }
    [[nodiscard]] constexpr RgTexture rg() const noexcept {
        return m_handle;
    }
    [[nodiscard]] constexpr const RgTextureDesc& desc() const noexcept {
        return m_desc;
    }
    [[nodiscard]] constexpr rhi::Extent2D extent() const noexcept {
        return valid() ? rhi::Extent2D{m_desc.width, m_desc.height} : rhi::Extent2D{0u, 0u};
    }
    [[nodiscard]] constexpr rhi::Format format() const noexcept {
        return valid() ? m_desc.format : rhi::Format::Undefined;
    }
    [[nodiscard]] constexpr std::uint32_t mipLevels() const noexcept {
        return valid() ? m_desc.mipLevels : 0u;
    }

private:
    RgTexture m_handle{};
    RgTextureDesc m_desc{};
};

struct TextureMip {
    Texture texture{};
    std::uint32_t mipLevel = 0u;
    bool singleMip = false;

    constexpr TextureMip() noexcept = default;
    constexpr TextureMip(Texture tex) noexcept : texture(tex), mipLevel(0u), singleMip(false) {}
    constexpr TextureMip(Texture tex, std::uint32_t level, bool onlyThisMip = true) noexcept
        : texture(tex), mipLevel(level), singleMip(onlyThisMip) {}

    [[nodiscard]] constexpr bool valid() const noexcept {
        return texture.valid();
    }
    [[nodiscard]] constexpr RgSubresourceRange range() const noexcept {
        return singleMip ? RgSubresourceRange::mip(mipLevel) : RgSubresourceRange::all();
    }
};

class Buffer {
public:
    constexpr Buffer() noexcept = default;
    constexpr Buffer(RgBuffer handle, std::uint64_t byteSize) noexcept
        : m_handle(handle), m_byteSize(byteSize) {}

    [[nodiscard]] constexpr bool valid() const noexcept {
        return m_handle.valid();
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return valid();
    }
    [[nodiscard]] constexpr RgBuffer rg() const noexcept {
        return m_handle;
    }
    [[nodiscard]] constexpr std::uint64_t bytes() const noexcept {
        return valid() ? m_byteSize : 0u;
    }

private:
    RgBuffer m_handle{};
    std::uint64_t m_byteSize = 0u;
};

// Named main-view surface bundle: Reverse-Z D32 depth, view-space RGBA16F normal, FrameGpu buffer.
// Validation provenance is encapsulated inside a private seal that can only be minted by
// validateSurfaceInput() and binds graph identity plus every handle and descriptor metadata field;
// mutating any handle or descriptor invalidates the cached seal automatically.
struct SurfaceInput {
    Texture depth{};
    Texture normal{};
    Buffer camera{};

    [[nodiscard]] static constexpr SurfaceInput
    fromHandles(RgTexture depthHandle, RgTexture normalHandle, RgBuffer cameraHandle) noexcept {
        SurfaceInput out{};
        out.depth = Texture{depthHandle, {}};
        out.normal = Texture{normalHandle, {}};
        out.camera = Buffer{cameraHandle, 0u};
        return out;
    }

    [[nodiscard]] constexpr rhi::Extent2D extent() const noexcept {
        return depth.extent();
    }

    [[nodiscard]] bool validatedFor(const RenderGraph& graph) const noexcept {
        return m_seal.graph.valid() && m_seal.graph == graph.identity() && depth.valid() &&
               normal.valid() && camera.valid() && depth.rg() == m_seal.depth &&
               depth.desc() == m_seal.depthDesc && normal.rg() == m_seal.normal &&
               normal.desc() == m_seal.normalDesc && camera.rg() == m_seal.camera &&
               camera.bytes() == m_seal.cameraBytes;
    }

private:
    struct ValidationSeal {
        RgGraphIdentity graph{};
        RgTexture depth{};
        RgTextureDesc depthDesc{};
        RgTexture normal{};
        RgTextureDesc normalDesc{};
        RgBuffer camera{};
        std::uint64_t cameraBytes = 0u;
    };

    friend std::expected<SurfaceInput, core::Error> validateSurfaceInput(
        const RenderGraph& graph, std::string_view passName, const SurfaceInput& surface);

    ValidationSeal m_seal{};
};

// ============================================================================
// 2. One-shot write intents & unique writable cursors
// ============================================================================

enum class FullscreenWriteMode : std::uint8_t {
    Overwrite = 0u,     // LoadOp::DontCare, blend disabled
    Clear = 1u,         // LoadOp::Clear, blend disabled
    PreserveBlend = 2u, // LoadOp::Load, premultiplied/custom alpha blend enabled
    PreserveAdd = 3u,   // LoadOp::Load, additive ONE/ONE blend enabled
};

enum class DepthWritePolicy : std::uint8_t {
    ClearReverseZ = 0u,      // LoadOp::Clear (depth 0.0F), StoreOp::Store
    ClearStandardDepth = 1u, // LoadOp::Clear (depth 1.0F), StoreOp::Store
};

// One-shot color attachment write intent. Constructing an intent never mutates the owning cursor;
// RenderContext advances the cursor only after the RenderGraph pass is accepted.
class TextureWriteIntent {
public:
    constexpr TextureWriteIntent() noexcept = default;
    TextureWriteIntent(const TextureWriteIntent&) = delete;
    TextureWriteIntent& operator=(const TextureWriteIntent&) = delete;

    TextureWriteIntent(TextureWriteIntent&& other) noexcept
        : m_cursor(other.m_cursor), m_desc(other.m_desc), m_mode(other.m_mode),
          m_mipLevel(other.m_mipLevel), m_singleMip(other.m_singleMip),
          m_clearColor(other.m_clearColor), m_consumed(other.m_consumed) {
        other.m_cursor = nullptr;
        other.m_consumed = true;
    }
    TextureWriteIntent& operator=(TextureWriteIntent&& other) noexcept {
        if (this != &other) {
            m_cursor = other.m_cursor;
            m_desc = other.m_desc;
            m_mode = other.m_mode;
            m_mipLevel = other.m_mipLevel;
            m_singleMip = other.m_singleMip;
            m_clearColor = other.m_clearColor;
            m_consumed = other.m_consumed;
            other.m_cursor = nullptr;
            other.m_consumed = true;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return m_cursor != nullptr && m_cursor->valid() && !m_consumed;
    }
    [[nodiscard]] RgTexture currentRg() const noexcept {
        return m_cursor != nullptr ? *m_cursor : RgTexture{};
    }
    [[nodiscard]] RgTextureDesc desc() const noexcept {
        return m_desc != nullptr ? *m_desc : RgTextureDesc{};
    }
    [[nodiscard]] FullscreenWriteMode mode() const noexcept {
        return m_mode;
    }
    [[nodiscard]] std::uint32_t mipLevel() const noexcept {
        return m_mipLevel;
    }
    [[nodiscard]] bool isSingleMip() const noexcept {
        return m_singleMip;
    }
    [[nodiscard]] RgSubresourceRange range() const noexcept {
        return m_singleMip ? RgSubresourceRange::mip(m_mipLevel) : RgSubresourceRange::all();
    }
    [[nodiscard]] rhi::ClearColorValue clearColor() const noexcept {
        return m_clearColor;
    }
    [[nodiscard]] rhi::LoadOp loadOp() const noexcept {
        switch (m_mode) {
        case FullscreenWriteMode::Overwrite:
            return rhi::LoadOp::DontCare;
        case FullscreenWriteMode::Clear:
            return rhi::LoadOp::Clear;
        case FullscreenWriteMode::PreserveBlend:
        case FullscreenWriteMode::PreserveAdd:
            return rhi::LoadOp::Load;
        }
        return rhi::LoadOp::DontCare;
    }

    void commitVersion(RgTexture next) const noexcept {
        if (m_cursor != nullptr) {
            *m_cursor = next;
        }
        m_consumed = true;
    }
    void markConsumed() const noexcept {
        m_consumed = true;
    }

private:
    friend class TextureTarget;
    friend class MipChain;

    TextureWriteIntent(
        RgTexture* cursor,
        const RgTextureDesc* desc,
        FullscreenWriteMode mode,
        std::uint32_t mipLevel,
        bool singleMip,
        rhi::ClearColorValue clearColor = {}) noexcept
        : m_cursor(cursor), m_desc(desc), m_mode(mode), m_mipLevel(mipLevel),
          m_singleMip(singleMip), m_clearColor(clearColor) {}

    RgTexture* m_cursor = nullptr;
    const RgTextureDesc* m_desc = nullptr;
    FullscreenWriteMode m_mode = FullscreenWriteMode::Overwrite;
    std::uint32_t m_mipLevel = 0u;
    bool m_singleMip = false;
    rhi::ClearColorValue m_clearColor{};
    mutable bool m_consumed = false;
};

class DepthWriteIntent {
public:
    constexpr DepthWriteIntent() noexcept = default;
    DepthWriteIntent(const DepthWriteIntent&) = delete;
    DepthWriteIntent& operator=(const DepthWriteIntent&) = delete;

    DepthWriteIntent(DepthWriteIntent&& other) noexcept
        : m_cursor(other.m_cursor), m_desc(other.m_desc), m_policy(other.m_policy),
          m_arrayLayer(other.m_arrayLayer), m_consumed(other.m_consumed) {
        other.m_cursor = nullptr;
        other.m_consumed = true;
    }
    DepthWriteIntent& operator=(DepthWriteIntent&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return m_cursor != nullptr && m_cursor->valid() && !m_consumed;
    }
    [[nodiscard]] RgTexture currentRg() const noexcept {
        return m_cursor != nullptr ? *m_cursor : RgTexture{};
    }
    [[nodiscard]] DepthWritePolicy policy() const noexcept {
        return m_policy;
    }
    [[nodiscard]] std::uint32_t arrayLayer() const noexcept {
        return m_arrayLayer;
    }
    [[nodiscard]] RgSubresourceRange range() const noexcept {
        return RgSubresourceRange::mip(0u, m_arrayLayer, 1u, rhi::ImageAspect::Depth);
    }
    [[nodiscard]] float clearDepthValue() const noexcept {
        return m_policy == DepthWritePolicy::ClearReverseZ ? 0.0F : 1.0F;
    }
    void commitVersion(RgTexture next) const noexcept {
        if (m_cursor != nullptr) {
            *m_cursor = next;
        }
        m_consumed = true;
    }

private:
    friend class TextureTarget;

    DepthWriteIntent(
        RgTexture* cursor,
        const RgTextureDesc* desc,
        DepthWritePolicy policy,
        std::uint32_t arrayLayer = 0u) noexcept
        : m_cursor(cursor), m_desc(desc), m_policy(policy), m_arrayLayer(arrayLayer) {}

    RgTexture* m_cursor = nullptr;
    const RgTextureDesc* m_desc = nullptr;
    DepthWritePolicy m_policy = DepthWritePolicy::ClearReverseZ;
    std::uint32_t m_arrayLayer = 0u;
    mutable bool m_consumed = false;
};

enum class BufferWritePolicy : std::uint8_t {
    Overwrite = 0u,
    ReadWrite = 1u,
};

class BufferWriteIntent {
public:
    constexpr BufferWriteIntent() noexcept = default;
    BufferWriteIntent(const BufferWriteIntent&) = delete;
    BufferWriteIntent& operator=(const BufferWriteIntent&) = delete;

    BufferWriteIntent(BufferWriteIntent&& other) noexcept
        : m_cursor(other.m_cursor), m_byteSize(other.m_byteSize), m_policy(other.m_policy),
          m_consumed(other.m_consumed) {
        other.m_cursor = nullptr;
        other.m_consumed = true;
    }
    BufferWriteIntent& operator=(BufferWriteIntent&& other) noexcept {
        if (this != &other) {
            m_cursor = other.m_cursor;
            m_byteSize = other.m_byteSize;
            m_policy = other.m_policy;
            m_consumed = other.m_consumed;
            other.m_cursor = nullptr;
            other.m_consumed = true;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return m_cursor != nullptr && m_cursor->valid() && !m_consumed;
    }
    [[nodiscard]] RgBuffer currentRg() const noexcept {
        return m_cursor != nullptr ? *m_cursor : RgBuffer{};
    }
    [[nodiscard]] std::uint64_t bytes() const noexcept {
        return m_byteSize;
    }
    [[nodiscard]] BufferWritePolicy policy() const noexcept {
        return m_policy;
    }
    void commitVersion(RgBuffer next) const noexcept {
        if (m_cursor != nullptr) {
            *m_cursor = next;
        }
        m_consumed = true;
    }
    void markConsumed() const noexcept {
        m_consumed = true;
    }

private:
    friend class BufferTarget;

    BufferWriteIntent(RgBuffer* cursor, std::uint64_t byteSize, BufferWritePolicy policy) noexcept
        : m_cursor(cursor), m_byteSize(byteSize), m_policy(policy) {}

    RgBuffer* m_cursor = nullptr;
    std::uint64_t m_byteSize = 0u;
    BufferWritePolicy m_policy = BufferWritePolicy::Overwrite;
    mutable bool m_consumed = false;
};

// Unique writable cursor for a single-mip (or full-resource) graph texture.
class TextureTarget {
public:
    constexpr TextureTarget() noexcept = default;
    TextureTarget(const TextureTarget&) = delete;
    TextureTarget& operator=(const TextureTarget&) = delete;

    TextureTarget(TextureTarget&& other) noexcept
        : m_handle(std::exchange(other.m_handle, RgTexture{})), m_desc(other.m_desc) {}
    TextureTarget& operator=(TextureTarget&& other) noexcept {
        if (this != &other) {
            m_handle = std::exchange(other.m_handle, RgTexture{});
            m_desc = other.m_desc;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return m_handle.valid();
    }
    [[nodiscard]] Texture current() const noexcept {
        return Texture{m_handle, m_desc};
    }
    [[nodiscard]] rhi::Extent2D extent() const noexcept {
        return valid() ? rhi::Extent2D{m_desc.width, m_desc.height} : rhi::Extent2D{0u, 0u};
    }
    [[nodiscard]] rhi::Format format() const noexcept {
        return valid() ? m_desc.format : rhi::Format::Undefined;
    }

    [[nodiscard]] TextureWriteIntent overwrite() noexcept {
        return TextureWriteIntent{&m_handle, &m_desc, FullscreenWriteMode::Overwrite, 0u, false};
    }
    [[nodiscard]] TextureWriteIntent
    clear(rhi::ClearColorValue color = rhi::ClearColorValue{{0.0F, 0.0F, 0.0F, 1.0F}}) noexcept {
        return TextureWriteIntent{&m_handle, &m_desc, FullscreenWriteMode::Clear, 0u, false, color};
    }
    [[nodiscard]] TextureWriteIntent blendInto() noexcept {
        return TextureWriteIntent{
            &m_handle, &m_desc, FullscreenWriteMode::PreserveBlend, 0u, false};
    }
    [[nodiscard]] TextureWriteIntent addInto() noexcept {
        return TextureWriteIntent{&m_handle, &m_desc, FullscreenWriteMode::PreserveAdd, 0u, false};
    }
    [[nodiscard]] DepthWriteIntent clearReverseZ() noexcept {
        return DepthWriteIntent{&m_handle, &m_desc, DepthWritePolicy::ClearReverseZ};
    }
    [[nodiscard]] DepthWriteIntent clearStandardDepth() noexcept {
        return DepthWriteIntent{&m_handle, &m_desc, DepthWritePolicy::ClearStandardDepth, 0u};
    }
    [[nodiscard]] DepthWriteIntent clearStandardDepthLayer(std::uint32_t arrayLayer) noexcept {
        return DepthWriteIntent{
            &m_handle, &m_desc, DepthWritePolicy::ClearStandardDepth, arrayLayer};
    }

private:
    friend class RenderContext;
    TextureTarget(RgTexture handle, const RgTextureDesc& desc) noexcept
        : m_handle(handle), m_desc(desc) {}

    RgTexture m_handle{};
    RgTextureDesc m_desc{};
};

// Unique writable cursor for a multi-mip logical texture chain.
class MipChain {
public:
    constexpr MipChain() noexcept = default;
    MipChain(const MipChain&) = delete;
    MipChain& operator=(const MipChain&) = delete;

    MipChain(MipChain&& other) noexcept
        : m_handle(std::exchange(other.m_handle, RgTexture{})), m_desc(other.m_desc) {}
    MipChain& operator=(MipChain&& other) noexcept {
        if (this != &other) {
            m_handle = std::exchange(other.m_handle, RgTexture{});
            m_desc = other.m_desc;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return m_handle.valid();
    }
    [[nodiscard]] std::uint32_t levels() const noexcept {
        return valid() ? m_desc.mipLevels : 0u;
    }
    [[nodiscard]] Texture current() const noexcept {
        return Texture{m_handle, m_desc};
    }
    [[nodiscard]] TextureMip readMip(std::uint32_t level) const noexcept {
        return TextureMip{Texture{m_handle, m_desc}, level, true};
    }
    [[nodiscard]] TextureWriteIntent overwriteMip(std::uint32_t level) noexcept {
        return TextureWriteIntent{&m_handle, &m_desc, FullscreenWriteMode::Overwrite, level, true};
    }
    [[nodiscard]] TextureWriteIntent addToMip(std::uint32_t level) noexcept {
        return TextureWriteIntent{
            &m_handle, &m_desc, FullscreenWriteMode::PreserveAdd, level, true};
    }

private:
    friend class RenderContext;
    MipChain(RgTexture handle, const RgTextureDesc& desc) noexcept
        : m_handle(handle), m_desc(desc) {}

    RgTexture m_handle{};
    RgTextureDesc m_desc{};
};

// Unique writable cursor for a graph buffer.
class BufferTarget {
public:
    constexpr BufferTarget() noexcept = default;
    BufferTarget(const BufferTarget&) = delete;
    BufferTarget& operator=(const BufferTarget&) = delete;

    BufferTarget(BufferTarget&& other) noexcept
        : m_handle(std::exchange(other.m_handle, RgBuffer{})), m_byteSize(other.m_byteSize) {}
    BufferTarget& operator=(BufferTarget&& other) noexcept {
        if (this != &other) {
            m_handle = std::exchange(other.m_handle, RgBuffer{});
            m_byteSize = other.m_byteSize;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return m_handle.valid();
    }
    [[nodiscard]] Buffer current() const noexcept {
        return Buffer{m_handle, m_byteSize};
    }
    [[nodiscard]] std::uint64_t bytes() const noexcept {
        return valid() ? m_byteSize : 0u;
    }
    [[nodiscard]] BufferWriteIntent overwrite() noexcept {
        return BufferWriteIntent{&m_handle, m_byteSize, BufferWritePolicy::Overwrite};
    }
    [[nodiscard]] BufferWriteIntent readWrite() noexcept {
        return BufferWriteIntent{&m_handle, m_byteSize, BufferWritePolicy::ReadWrite};
    }

private:
    friend class RenderContext;
    BufferTarget(RgBuffer handle, std::uint64_t byteSize) noexcept
        : m_handle(handle), m_byteSize(byteSize) {}

    RgBuffer m_handle{};
    std::uint64_t m_byteSize = 0u;
};

// ============================================================================
// 3. Extent helpers & resource creation descriptors
// ============================================================================

[[nodiscard]] inline constexpr rhi::Extent2D halfResolution(rhi::Extent2D extent) noexcept {
    if (extent.width == 0u || extent.height == 0u) {
        return {0u, 0u};
    }
    return {std::max(1u, extent.width / 2u), std::max(1u, extent.height / 2u)};
}

[[nodiscard]] inline std::uint32_t
mipChainLevels(rhi::Extent2D extent, std::uint32_t maxLevels = 0u) noexcept {
    if (extent.width == 0u || extent.height == 0u) {
        return 0u;
    }
    const auto natural =
        static_cast<std::uint32_t>(std::bit_width(std::max(extent.width, extent.height)));
    if (maxLevels == 0u) {
        return natural;
    }
    return std::clamp(maxLevels, 1u, natural);
}

struct TextureCreateDesc {
    std::string_view name{};
    rhi::Format format = rhi::Format::Undefined;
    rhi::Extent2D extent{};
    std::uint32_t mipLevels = 1u;
    std::uint32_t arrayLayers = 1u;
};

struct MipChainCreateDesc {
    std::string_view name{};
    rhi::Format format = rhi::Format::Undefined;
    rhi::Extent2D extent{};
    std::uint32_t maxLevels = 0u;
};

} // namespace ar::render
