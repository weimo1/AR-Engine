#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

#include "core/Error.h"
#include "render/OverlayData.h"
#include "render/RenderGraph.h"
#include "render/RenderPasses.h"
#include "render/ViewportTargets.h"
#include "rhi/Buffer.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/Overlay.h"

namespace ar::render {

// Peer component in `ar_render` owning the UI font/user texture registry, generational handles,
// per-frame-slot vertex/index buffers, and reusable CPU conversion buffers for OverlayPass.
class OverlayResources {
public:
    OverlayResources() = default;
    ~OverlayResources() = default;
    OverlayResources(const OverlayResources&) = delete;
    OverlayResources& operator=(const OverlayResources&) = delete;

    void init(std::uint32_t frameSlotCount);

    [[nodiscard]] std::expected<void, core::Error>
    uploadFont(rhi::Device& device, const rhi::OverlayFontAtlas& atlas);

    [[nodiscard]] std::expected<rhi::OverlayTextureId, core::Error>
    registerTexture(rhi::Device& device, const rhi::OverlayTextureDesc& desc);

    [[nodiscard]] std::expected<void, core::Error>
    unregisterTexture(rhi::Device& device, rhi::OverlayTextureId id);

    // Validates all referenced OverlayTextureId handles before swapchain acquire so invalid or
    // stale UI handles fail cleanly without touching the swapchain.
    [[nodiscard]] std::expected<void, core::Error> validateDrawList(
        const rhi::OverlayDrawList& drawList,
        const ViewportTargets& viewport,
        bool allowViewportTexture) const;

    // Uploads vertices/indices to the active frame slot and builds OverlayPassInputs.
    // Returns std::nullopt when there are no non-empty draw commands.
    [[nodiscard]] std::expected<std::optional<OverlayPassInputs>, core::Error> preparePassInputs(
        rhi::Device& device,
        RenderGraph& graph,
        std::uint32_t slotIndex,
        const rhi::OverlayDrawList* drawList,
        const ViewportTargets& viewport,
        std::optional<RgTexture> viewportRgTexture);

    [[nodiscard]] bool hasFont() const noexcept {
        return m_fontUploaded;
    }

    void release(rhi::Device& device) noexcept;

    // Pure CPU helper: explicit field-by-field conversion from rhi::OverlayVertex to
    // render::OverlayVertex (strictly compliant with C++ [basic.lval], zero UB).
    static void
    convertVertices(std::span<const rhi::OverlayVertex> src, std::vector<OverlayVertex>& dst);

private:
    struct TextureSlot {
        rhi::ImageHandle image{};
        std::uint32_t generation = 0u;
        bool decodeTexelSrgb = false;
        bool occupied = false;
    };

    struct FrameSlotBuffers {
        rhi::BufferHandle vertices{};
        rhi::BufferHandle indices{};
        std::uint64_t vertexCapacity = 0u;
        std::uint64_t indexCapacity = 0u;
    };

    [[nodiscard]] std::expected<void, core::Error> ensureSlotBuffers(
        rhi::Device& device,
        FrameSlotBuffers& slot,
        std::uint64_t vertexBytes,
        std::uint64_t indexBytes);

    std::array<TextureSlot, rhi::kOverlayTextureCapacity> m_textures{};
    std::vector<FrameSlotBuffers> m_slots;
    std::vector<OverlayVertex> m_convertedVertices;
    std::vector<OverlayTextureBinding> m_frameBindings;
    std::vector<OverlayDrawCommand> m_frameCommands;
    bool m_fontUploaded = false;
};

} // namespace ar::render
