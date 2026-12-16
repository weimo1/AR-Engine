#pragma once

#include <cstdint>
#include <expected>

#include "core/Error.h"
#include "render/presentation/OverlayTypes.h"
#include "render/View.h"
#include "rhi/Device.h"
#include "rhi/Image.h"

namespace ar::render {

// Peer component in `ar_render` owning the persistent offscreen display output target (e.g.
// EditorViewport color image), its extent, generation, and availability state.
// Transient GBuffer/Depth/HDR attachments stay inside RenderGraph + TransientImagePool.
class ViewportTargets {
public:
    ViewportTargets() = default;
    ~ViewportTargets() = default;
    ViewportTargets(const ViewportTargets&) = delete;
    ViewportTargets& operator=(const ViewportTargets&) = delete;

    // Resizes, reuses, or collapses (on 0x0) the persistent offscreen viewport color target.
    // Old images are retired via RHI RetireQueue so in-flight GPU frames remain safe.
    [[nodiscard]] std::expected<ViewportSnapshot, core::Error>
    configure(rhi::Device& device, ViewportRequest request);

    [[nodiscard]] ViewportSnapshot snapshot() const noexcept {
        return m_snapshot;
    }

    [[nodiscard]] rhi::ImageHandle colorImage() const noexcept {
        return m_color;
    }

    [[nodiscard]] bool available() const noexcept {
        return m_snapshot.available && m_color.valid() && m_snapshot.width > 0u &&
               m_snapshot.height > 0u;
    }

    [[nodiscard]] rhi::Extent2D extent() const noexcept {
        return rhi::Extent2D{m_snapshot.width, m_snapshot.height};
    }

    [[nodiscard]] RenderOutputTarget makeOutputTarget() const noexcept {
        return RenderOutputTarget{
            m_color,
            rhi::Format::Rgba8Srgb,
            extent(),
            rhi::ImageLayout::ShaderReadOnly,
            true,
            false};
    }

    void release(rhi::Device& device) noexcept;

private:
    rhi::ImageHandle m_color{};
    ViewportSnapshot m_snapshot{};
    std::uint64_t m_generation = 0u;
};

} // namespace ar::render
