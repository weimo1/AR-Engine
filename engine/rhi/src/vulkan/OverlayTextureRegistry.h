#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>

#include "core/Error.h"
#include "rhi/Overlay.h"

namespace ar::rhi::detail {

// Pure CPU logical registry backing OverlayDraw's 64-entry texture table (0 = font, 1 = active
// offscreen viewport across 2 frame slots, 2..63 = user textures). Header-only and Vulkan-free so
// CPU unit tests can validate capacity, generation invalidation, and physical slot mapping.
class OverlayTextureRegistry {
public:
    static constexpr std::uint32_t kFrameSlotCount = 2u;
    static constexpr std::uint32_t kPhysicalFontSlot = 0u;
    static constexpr std::uint32_t kPhysicalViewportSlotBase = 1u;
    static constexpr std::uint32_t kPhysicalUserSlotBase =
        kPhysicalViewportSlotBase + kFrameSlotCount;
    static constexpr std::uint32_t kPhysicalSlotCount =
        1u + kFrameSlotCount + kOverlayUserTextureCapacity;

    struct ResolvedBinding {
        std::uint32_t physicalSlot = 0u;
        bool decodeTexelSrgb = true;
    };

    void setFontReady(bool ready) noexcept {
        m_fontReady = ready;
    }

    [[nodiscard]] bool fontReady() const noexcept {
        return m_fontReady;
    }

    void setViewportState(std::uint32_t generation, bool available, bool formatIsSrgb) noexcept {
        m_viewportGen = generation;
        m_viewportAvailable = available;
        m_viewportFormatIsSrgb = formatIsSrgb;
    }

    [[nodiscard]] OverlayTextureId viewportTextureId() const noexcept {
        return m_viewportAvailable && m_viewportGen != 0u
                   ? OverlayTextureId{kOverlayViewportTextureIndex, m_viewportGen}
                   : OverlayTextureId{};
    }

    [[nodiscard]] std::expected<OverlayTextureId, core::Error> allocateUser(bool srgb) {
        for (std::uint32_t i = 0u; i < kOverlayUserTextureCapacity; ++i) {
            auto& slot = m_users[i];
            if (!slot.active) {
                slot.active = true;
                slot.generation = (slot.generation == 0xffffffffu) ? 1u : (slot.generation + 1u);
                slot.srgb = srgb;
                return OverlayTextureId{kOverlayUserTextureBaseIndex + i, slot.generation};
            }
        }
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "overlay texture registry capacity exhausted (max " +
                    std::to_string(kOverlayUserTextureCapacity) + " user textures)",
                std::nullopt});
    }

    [[nodiscard]] std::expected<std::uint32_t, core::Error> releaseUser(OverlayTextureId id) {
        if (!id.valid() || id.index < kOverlayUserTextureBaseIndex ||
            id.index >= kOverlayTextureCapacity) {
            return std::unexpected(validationError(
                "overlay texture id index=" + std::to_string(id.index) +
                " gen=" + std::to_string(id.generation) + " is not a user texture"));
        }
        const std::uint32_t userIndex = id.index - kOverlayUserTextureBaseIndex;
        auto& slot = m_users[userIndex];
        if (!slot.active || slot.generation != id.generation) {
            return std::unexpected(validationError(
                "overlay texture id index=" + std::to_string(id.index) +
                " gen=" + std::to_string(id.generation) + " is unregistered or stale"));
        }
        slot.active = false;
        return userIndex;
    }

    [[nodiscard]] std::expected<ResolvedBinding, core::Error>
    resolve(OverlayTextureId id, std::size_t frameIndex) const {
        if (!id.valid() || id.index >= kOverlayTextureCapacity || frameIndex >= kFrameSlotCount) {
            return std::unexpected(validationError(
                "overlay draw references invalid texture id index=" + std::to_string(id.index) +
                " gen=" + std::to_string(id.generation)));
        }
        if (id.index == kOverlayFontTextureIndex) {
            if (!m_fontReady || id.generation != kFontOverlayTextureId.generation) {
                return std::unexpected(validationError(
                    "overlay draw references unavailable or stale font texture id"));
            }
            return ResolvedBinding{kPhysicalFontSlot, true};
        }
        if (id.index == kOverlayViewportTextureIndex) {
            if (!m_viewportAvailable || m_viewportGen == 0u || id.generation != m_viewportGen) {
                return std::unexpected(validationError(
                    "overlay draw references unavailable or stale viewport texture id gen=" +
                    std::to_string(id.generation) + " (active=" + std::to_string(m_viewportGen) +
                    ")"));
            }
            return ResolvedBinding{
                kPhysicalViewportSlotBase + static_cast<std::uint32_t>(frameIndex),
                !m_viewportFormatIsSrgb};
        }
        const std::uint32_t userIndex = id.index - kOverlayUserTextureBaseIndex;
        const auto& slot = m_users[userIndex];
        if (!slot.active || slot.generation != id.generation) {
            return std::unexpected(validationError(
                "overlay draw references unregistered or stale user texture id index=" +
                std::to_string(id.index) + " gen=" + std::to_string(id.generation)));
        }
        return ResolvedBinding{kPhysicalUserSlotBase + userIndex, slot.srgb};
    }

    [[nodiscard]] std::uint32_t activeUserCount() const noexcept {
        std::uint32_t count = 0u;
        for (const auto& slot : m_users) {
            if (slot.active) {
                ++count;
            }
        }
        return count;
    }

    void reset() noexcept {
        m_fontReady = false;
        m_viewportAvailable = false;
        m_viewportFormatIsSrgb = false;
        m_viewportGen = 0u;
        for (auto& slot : m_users) {
            slot.active = false;
        }
    }

private:
    struct UserSlot {
        bool active = false;
        std::uint32_t generation = 0u;
        bool srgb = true;
    };

    static core::Error validationError(std::string message) {
        return core::Error{
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            std::move(message),
            std::nullopt};
    }

    bool m_fontReady = false;
    bool m_viewportAvailable = false;
    bool m_viewportFormatIsSrgb = false;
    std::uint32_t m_viewportGen = 0u;
    std::array<UserSlot, kOverlayUserTextureCapacity> m_users{};
};

} // namespace ar::rhi::detail
