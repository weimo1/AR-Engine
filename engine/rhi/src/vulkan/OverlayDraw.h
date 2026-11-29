#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>

#include <volk.h>

#include "OverlayTextureRegistry.h"
#include "core/Error.h"
#include "resources/DeviceResources.h"
#include "rhi/Overlay.h"

namespace ar::rhi::detail {

class DescriptorHeapTable;

// Renders multi-texture 2D UI draw lists (Dear ImGui + offscreen Scene View + registered textures)
// over the swapchain output using the active binding path (Descriptor Set on 1.3 with 65 fixed
// 1-binding sets, or Descriptor Heap on 1.4 with 65 external image slots and zero traditional
// DescriptorPool/Set/PipelineLayout). Owned by Presentation; close() must run after draining all
// in-flight frames and before DeviceResources destroys its VMA allocator.
class OverlayDraw {
public:
    OverlayDraw(
        VkDevice device,
        DeviceResources& resources,
        DescriptorHeapTable* heapBinding,
        const OverlayShaders& shaders) noexcept;
    ~OverlayDraw();

    OverlayDraw(const OverlayDraw&) = delete;
    OverlayDraw& operator=(const OverlayDraw&) = delete;

    [[nodiscard]] std::expected<void, core::Error> open();
    [[nodiscard]] std::expected<void, core::Error> createPipeline(VkFormat colorFormat);
    void destroyPipeline() noexcept;

    // Caller must drain all in-flight frames before replacing an existing font atlas.
    [[nodiscard]] std::expected<void, core::Error> uploadFont(const OverlayFontAtlas& atlas);
    [[nodiscard]] bool hasFont() const noexcept {
        return m_registry.fontReady();
    }

    // Registers or releases a user RGBA8 texture (indices 2..63). Caller must drain in-flight
    // frames before unregistering a texture that may still be referenced by a pending submission.
    [[nodiscard]] std::expected<OverlayTextureId, core::Error>
    registerTexture(const OverlayTextureDesc& desc);
    [[nodiscard]] std::expected<void, core::Error> unregisterTexture(OverlayTextureId id);

    // Updates logical viewport availability immediately (e.g., on configureViewport).
    void setViewportState(std::uint32_t generation, bool available, bool formatIsSrgb) noexcept {
        m_registry.setViewportState(generation, available, formatIsSrgb);
    }

    // Binds or resets a single frame slot's physical viewport descriptor after that frame slot's
    // submission fence has signaled (never touches the sibling in-flight frame slot).
    [[nodiscard]] std::expected<void, core::Error>
    bindViewportSlot(std::size_t frameIndex, VkImage image, VkImageView view, VkFormat format);
    void resetViewportSlot(std::size_t frameIndex) noexcept;

    // Validates all command texture IDs and writes per-frame dynamic vertex/index buffers after
    // the slot's submission fence has signaled. When clearTarget is true (EditorViewport mode),
    // returns true even with zero commands so record() still clears the swapchain background.
    [[nodiscard]] std::expected<bool, core::Error>
    prepareFrame(std::size_t frameIndex, const OverlayDrawList* list, bool clearTarget);

    void record(
        VkCommandBuffer commands,
        VkImageView targetView,
        VkExtent2D extent,
        bool swapchainIsSrgb,
        bool clearTarget,
        std::size_t frameIndex,
        const OverlayDrawList* list) const;

    void close() noexcept;

private:
    struct FrameBuffers {
        DeviceResources::BufferSlot vertices{};
        DeviceResources::BufferSlot indices{};
    };

    struct UserTextureResource {
        LegacyImageHandle imageHandle{};
        LegacyImageViewHandle viewHandle{};
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };

    void releaseFont() noexcept;
    void releaseUserResource(std::uint32_t userIndex) noexcept;
    [[nodiscard]] std::expected<void, core::Error> ensureBuffer(
        DeviceResources::BufferSlot& slot, std::size_t requiredBytes, VkBufferUsageFlags usage);

    VkDevice m_device = VK_NULL_HANDLE;
    DeviceResources& m_resources;
    DescriptorHeapTable* m_heapBinding = nullptr;
    const OverlayShaders& m_shaders;

    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_pool = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, OverlayTextureRegistry::kPhysicalSlotCount> m_sets{};
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;

    OverlayTextureRegistry m_registry{};
    LegacyImageHandle m_fontImageHandle{};
    LegacyImageViewHandle m_fontViewHandle{};
    VkImage m_fontImage = VK_NULL_HANDLE;
    VkImageView m_fontView = VK_NULL_HANDLE;

    std::array<UserTextureResource, kOverlayUserTextureCapacity> m_userResources{};
    std::array<FrameBuffers, 2> m_frames{};
};

} // namespace ar::rhi::detail
