#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

#include "core/Error.h"
#include "render/presentation/OverlayData.h"
#include "render/presentation/OverlayTypes.h"
#include "render/graph/RenderGraph.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/presentation/ViewportTargets.h"
#include "rhi/Buffer.h"
#include "rhi/Device.h"
#include "rhi/Image.h"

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
    uploadFont(rhi::Device& device, const OverlayFontAtlas& atlas);

    [[nodiscard]] std::expected<OverlayTextureId, core::Error>
    registerTexture(rhi::Device& device, const OverlayTextureDesc& desc);

    [[nodiscard]] std::expected<void, core::Error>
    unregisterTexture(rhi::Device& device, OverlayTextureId id);

    // Validates all referenced OverlayTextureId handles before swapchain acquire so invalid or
    // stale UI handles fail cleanly without touching the swapchain.
    [[nodiscard]] std::expected<void, core::Error> validateDrawList(
        const OverlayDrawList& drawList,
        const ViewportTargets& viewport,
        bool allowViewportTexture) const;

    // Uploads vertices/indices to the active frame slot and builds OverlayPassInputs.
    // Returns std::nullopt when there are no non-empty draw commands.
    [[nodiscard]] std::expected<std::optional<OverlayPassInputs>, core::Error> preparePassInputs(
        rhi::Device& device,
        RenderGraph& graph,
        std::uint32_t slotIndex,
        const OverlayDrawList* drawList,
        const ViewportTargets& viewport,
        std::optional<RgTexture> viewportRgTexture);

    [[nodiscard]] bool hasFont() const noexcept {
        return m_fontUploaded;
    }

    void release(rhi::Device& device) noexcept;

    // Copies UI vertices into the reusable staging buffer.
    static void
    convertVertices(std::span<const OverlayVertex> src, std::vector<OverlayVertex>& dst);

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

    std::array<TextureSlot, kOverlayTextureCapacity> m_textures{};
    std::vector<FrameSlotBuffers> m_slots;
    std::vector<OverlayVertex> m_convertedVertices;
    std::vector<OverlayTextureBinding> m_frameBindings;
    std::vector<OverlayPassDrawCommand> m_frameCommands;
    bool m_fontUploaded = false;
};

} // namespace ar::render
