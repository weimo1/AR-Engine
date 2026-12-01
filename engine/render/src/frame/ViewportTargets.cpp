#include "render/ViewportTargets.h"

namespace ar::render {

std::expected<rhi::ViewportSnapshot, core::Error>
ViewportTargets::configure(rhi::Device& device, rhi::ViewportRequest request) {
    if (request.width == 0u || request.height == 0u) {
        if (m_color.valid()) {
            static_cast<void>(device.images().destroy(m_color));
            m_color = {};
        }
        m_snapshot = rhi::ViewportSnapshot{};
        return m_snapshot;
    }
    if (available() && m_snapshot.width == request.width && m_snapshot.height == request.height) {
        return m_snapshot;
    }

    rhi::ImageDesc desc{};
    desc.type = rhi::ImageType::Image2D;
    desc.format = rhi::Format::Rgba8Srgb;
    desc.width = request.width;
    desc.height = request.height;
    desc.mipLevels = 1u;
    desc.arrayLayers = 1u;
    desc.usage =
        rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferSrc;
    desc.debugName = "EditorViewportColor";

    auto img = device.images().create(desc);
    if (!img) {
        return std::unexpected(img.error());
    }
    if (m_color.valid()) {
        static_cast<void>(device.images().destroy(m_color));
    }
    m_color = *img;
    ++m_generation;
    const auto gen32 = static_cast<std::uint32_t>(m_generation & 0xffffffffu);
    m_snapshot = rhi::ViewportSnapshot{
        rhi::OverlayTextureId{rhi::kOverlayViewportTextureIndex, gen32 == 0u ? 1u : gen32},
        m_generation,
        request.width,
        request.height,
        true};
    return m_snapshot;
}

void ViewportTargets::release(rhi::Device& device) noexcept {
    if (m_color.valid()) {
        static_cast<void>(device.images().destroy(m_color));
        m_color = {};
    }
    m_snapshot = rhi::ViewportSnapshot{};
}

} // namespace ar::render
