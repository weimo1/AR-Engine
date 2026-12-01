#include "render/OverlayResources.h"

#include <algorithm>
#include <utility>

namespace ar::render {
namespace {

[[nodiscard]] core::Error
makeOverlayError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

[[nodiscard]] std::expected<void, core::Error> uploadRgbaImage(
    rhi::Device& device,
    rhi::ImageHandle image,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> rgba) {
    rhi::ImageUploadRegion region{};
    region.mipLevel = 0u;
    region.baseArrayLayer = 0u;
    region.imageExtent = {width, height, 1u};
    if (auto queued = device.uploader().enqueueImageUpload(image, region, std::as_bytes(rgba));
        !queued) {
        return std::unexpected(queued.error());
    }
    auto batch = device.uploader().flush();
    if (!batch) {
        return std::unexpected(batch.error());
    }
    if (batch->copyCount == 0u) {
        return {};
    }
    auto acquired = device.uploader().acquireOnGraphics(*batch);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    return device.queues().wait(*acquired);
}

} // namespace

void OverlayResources::init(std::uint32_t frameSlotCount) {
    m_slots.assign(frameSlotCount, FrameSlotBuffers{});
}

void OverlayResources::convertVertices(
    std::span<const rhi::OverlayVertex> src, std::vector<OverlayVertex>& dst) {
    dst.clear();
    dst.reserve(src.size());
    for (const auto& v : src) {
        dst.push_back(OverlayVertex{v.x, v.y, v.u, v.v, v.rgba8});
    }
}

std::expected<void, core::Error>
OverlayResources::uploadFont(rhi::Device& device, const rhi::OverlayFontAtlas& atlas) {
    const std::size_t expectedBytes =
        static_cast<std::size_t>(atlas.width) * static_cast<std::size_t>(atlas.height) * 4u;
    if (atlas.width == 0u || atlas.height == 0u || atlas.rgba.size() != expectedBytes) {
        return std::unexpected(makeOverlayError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "overlay font atlas dimensions or byte size invalid"));
    }

    rhi::ImageDesc desc{};
    desc.type = rhi::ImageType::Image2D;
    desc.format = rhi::Format::Rgba8Unorm;
    desc.width = atlas.width;
    desc.height = atlas.height;
    desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    desc.debugName = "OverlayFontAtlas";
    auto img = device.images().create(desc);
    if (!img) {
        return std::unexpected(img.error());
    }
    if (auto uploaded = uploadRgbaImage(device, *img, atlas.width, atlas.height, atlas.rgba);
        !uploaded) {
        static_cast<void>(device.images().destroy(*img));
        return uploaded;
    }

    auto& slot = m_textures[rhi::kOverlayFontTextureIndex];
    if (slot.image.valid()) {
        static_cast<void>(device.images().destroy(slot.image));
    }
    slot.image = *img;
    slot.generation = 1u;
    slot.decodeTexelSrgb = false;
    slot.occupied = true;
    m_fontUploaded = true;
    return {};
}

std::expected<rhi::OverlayTextureId, core::Error>
OverlayResources::registerTexture(rhi::Device& device, const rhi::OverlayTextureDesc& desc) {
    const std::size_t expectedBytes =
        static_cast<std::size_t>(desc.width) * static_cast<std::size_t>(desc.height) * 4u;
    if (desc.width == 0u || desc.height == 0u || desc.rgba.size() != expectedBytes) {
        return std::unexpected(makeOverlayError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "overlay texture dimensions or byte size invalid"));
    }

    std::uint32_t freeSlot = rhi::kOverlayTextureCapacity;
    for (std::uint32_t i = rhi::kOverlayUserTextureBaseIndex; i < rhi::kOverlayTextureCapacity;
         ++i) {
        if (!m_textures[i].occupied) {
            freeSlot = i;
            break;
        }
    }
    if (freeSlot == rhi::kOverlayTextureCapacity) {
        return std::unexpected(makeOverlayError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "overlay user texture registry is full"));
    }

    rhi::ImageDesc imgDesc{};
    imgDesc.type = rhi::ImageType::Image2D;
    imgDesc.format = desc.srgb ? rhi::Format::Rgba8Srgb : rhi::Format::Rgba8Unorm;
    imgDesc.width = desc.width;
    imgDesc.height = desc.height;
    imgDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    imgDesc.debugName = "OverlayUserTexture";
    auto img = device.images().create(imgDesc);
    if (!img) {
        return std::unexpected(img.error());
    }
    if (auto uploaded = uploadRgbaImage(device, *img, desc.width, desc.height, desc.rgba);
        !uploaded) {
        static_cast<void>(device.images().destroy(*img));
        return std::unexpected(uploaded.error());
    }

    auto& entry = m_textures[freeSlot];
    entry.image = *img;
    entry.generation = (entry.generation + 1u == 0u) ? 1u : (entry.generation + 1u);
    entry.decodeTexelSrgb = false;
    entry.occupied = true;
    return rhi::OverlayTextureId{freeSlot, entry.generation};
}

std::expected<void, core::Error>
OverlayResources::unregisterTexture(rhi::Device& device, rhi::OverlayTextureId id) {
    if (id.index < rhi::kOverlayUserTextureBaseIndex || id.index >= rhi::kOverlayTextureCapacity ||
        !id.valid()) {
        return std::unexpected(makeOverlayError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid overlay user texture id"));
    }
    auto& entry = m_textures[id.index];
    if (!entry.occupied || entry.generation != id.generation) {
        return std::unexpected(makeOverlayError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "stale or unregistered overlay texture id"));
    }
    if (entry.image.valid()) {
        static_cast<void>(device.images().destroy(entry.image));
        entry.image = {};
    }
    entry.occupied = false;
    return {};
}

std::expected<void, core::Error> OverlayResources::validateDrawList(
    const rhi::OverlayDrawList& drawList,
    const ViewportTargets& viewport,
    bool allowViewportTexture) const {
    if (drawList.commands.empty() || drawList.vertices.empty() || drawList.indices.empty()) {
        return {};
    }
    const bool hasViewportTex = allowViewportTexture && viewport.available();
    const rhi::ViewportSnapshot snap = viewport.snapshot();
    for (const auto& cmd : drawList.commands) {
        if (cmd.indexCount == 0u) {
            continue;
        }
        const std::uint32_t idx = cmd.texture.index;
        if (idx >= rhi::kOverlayTextureCapacity || !cmd.texture.valid()) {
            return std::unexpected(makeOverlayError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "overlay draw command references invalid texture id"));
        }
        if (idx == rhi::kOverlayViewportTextureIndex) {
            if (!hasViewportTex || cmd.texture != snap.texture) {
                return std::unexpected(makeOverlayError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "overlay draw command references stale or unavailable viewport texture"));
            }
        } else {
            const auto& entry = m_textures[idx];
            if (!entry.occupied || entry.generation != cmd.texture.generation ||
                !entry.image.valid()) {
                return std::unexpected(makeOverlayError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "overlay draw command references stale or unregistered texture id"));
            }
        }
    }
    return {};
}

std::expected<void, core::Error> OverlayResources::ensureSlotBuffers(
    rhi::Device& device,
    FrameSlotBuffers& slot,
    std::uint64_t vertexBytes,
    std::uint64_t indexBytes) {
    const std::uint64_t neededV = (std::max<std::uint64_t>)(vertexBytes, 4096u);
    if (!slot.vertices.valid() || slot.vertexCapacity < neededV) {
        const std::uint64_t cap = (std::max)(neededV, slot.vertexCapacity * 2u);
        auto buf = device.buffers().create(
            {cap, rhi::BufferUsage::VertexBuffer, rhi::MemoryDomain::CpuToGpu, "OverlayVB"});
        if (!buf) {
            return std::unexpected(buf.error());
        }
        if (slot.vertices.valid()) {
            static_cast<void>(device.buffers().destroy(slot.vertices));
        }
        slot.vertices = *buf;
        slot.vertexCapacity = cap;
    }
    const std::uint64_t neededI = (std::max<std::uint64_t>)(indexBytes, 2048u);
    if (!slot.indices.valid() || slot.indexCapacity < neededI) {
        const std::uint64_t cap = (std::max)(neededI, slot.indexCapacity * 2u);
        auto buf = device.buffers().create(
            {cap, rhi::BufferUsage::IndexBuffer, rhi::MemoryDomain::CpuToGpu, "OverlayIB"});
        if (!buf) {
            return std::unexpected(buf.error());
        }
        if (slot.indices.valid()) {
            static_cast<void>(device.buffers().destroy(slot.indices));
        }
        slot.indices = *buf;
        slot.indexCapacity = cap;
    }
    return {};
}

std::expected<std::optional<OverlayPassInputs>, core::Error> OverlayResources::preparePassInputs(
    rhi::Device& device,
    RenderGraph& graph,
    std::uint32_t slotIndex,
    const rhi::OverlayDrawList* drawList,
    const ViewportTargets& viewport,
    std::optional<RgTexture> viewportRgTexture) {
    if (drawList == nullptr || drawList->commands.empty() || drawList->vertices.empty() ||
        drawList->indices.empty()) {
        return std::optional<OverlayPassInputs>{};
    }
    if (slotIndex >= m_slots.size()) {
        return std::unexpected(makeOverlayError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "OverlayResources slotIndex out of range"));
    }

    auto& slot = m_slots[slotIndex];
    convertVertices(drawList->vertices, m_convertedVertices);
    const std::uint64_t vBytes =
        static_cast<std::uint64_t>(m_convertedVertices.size()) * sizeof(OverlayVertex);
    const std::uint64_t iBytes =
        static_cast<std::uint64_t>(drawList->indices.size()) * sizeof(std::uint16_t);
    if (auto ok = ensureSlotBuffers(device, slot, vBytes, iBytes); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = device.buffers().write(
            slot.vertices, 0u, std::as_bytes(std::span{m_convertedVertices}));
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok =
            device.buffers().write(slot.indices, 0u, std::as_bytes(std::span{drawList->indices}));
        !ok) {
        return std::unexpected(ok.error());
    }

    std::array<std::int32_t, rhi::kOverlayTextureCapacity> slotToLocal{};
    slotToLocal.fill(-1);
    m_frameBindings.clear();
    m_frameCommands.clear();
    m_frameCommands.reserve(drawList->commands.size());

    const rhi::ViewportSnapshot snap = viewport.snapshot();
    for (const auto& cmd : drawList->commands) {
        if (cmd.indexCount == 0u) {
            continue;
        }
        const std::uint32_t idx = cmd.texture.index;
        if (idx >= rhi::kOverlayTextureCapacity || !cmd.texture.valid()) {
            return std::unexpected(makeOverlayError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "overlay draw command references invalid texture id"));
        }
        std::int32_t localIndex = slotToLocal[idx];
        if (localIndex < 0) {
            if (idx == rhi::kOverlayViewportTextureIndex) {
                if (!viewportRgTexture.has_value() || cmd.texture != snap.texture) {
                    return std::unexpected(makeOverlayError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "overlay draw command references stale or unavailable viewport texture"));
                }
                localIndex = static_cast<std::int32_t>(m_frameBindings.size());
                m_frameBindings.push_back({*viewportRgTexture, false});
            } else {
                const auto& entry = m_textures[idx];
                if (!entry.occupied || entry.generation != cmd.texture.generation ||
                    !entry.image.valid()) {
                    return std::unexpected(makeOverlayError(
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "overlay draw command references stale or unregistered texture id"));
                }
                const RgTexture imported = graph.importTexture(
                    idx == rhi::kOverlayFontTextureIndex ? "OverlayFont" : "OverlayUserTex",
                    device.images(),
                    entry.image);
                localIndex = static_cast<std::int32_t>(m_frameBindings.size());
                m_frameBindings.push_back({imported, entry.decodeTexelSrgb});
            }
            slotToLocal[idx] = localIndex;
        }

        OverlayDrawCommand rc{};
        rc.indexOffset = cmd.indexOffset;
        rc.indexCount = cmd.indexCount;
        rc.vertexOffset = cmd.vertexOffset;
        rc.clipX = cmd.clipX;
        rc.clipY = cmd.clipY;
        rc.clipWidth = cmd.clipWidth;
        rc.clipHeight = cmd.clipHeight;
        rc.textureIndex = static_cast<std::uint32_t>(localIndex);
        m_frameCommands.push_back(rc);
    }

    if (m_frameCommands.empty()) {
        return std::optional<OverlayPassInputs>{};
    }

    const RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
    OverlayPassInputs inputs{};
    inputs.vertexBuffer = graph.importBuffer("OverlayVB", device.buffers(), slot.vertices, host);
    inputs.indexBuffer = graph.importBuffer("OverlayIB", device.buffers(), slot.indices, host);
    inputs.textures = m_frameBindings;
    inputs.drawData.displayWidth = drawList->displayWidth;
    inputs.drawData.displayHeight = drawList->displayHeight;
    inputs.drawData.vertices = m_convertedVertices;
    inputs.drawData.indices = drawList->indices;
    inputs.drawData.commands = m_frameCommands;
    return inputs;
}

void OverlayResources::release(rhi::Device& device) noexcept {
    for (auto& slot : m_textures) {
        if (slot.image.valid()) {
            static_cast<void>(device.images().destroy(slot.image));
            slot.image = {};
        }
        slot.occupied = false;
    }
    for (auto& slot : m_slots) {
        if (slot.vertices.valid()) {
            static_cast<void>(device.buffers().destroy(slot.vertices));
            slot.vertices = {};
        }
        if (slot.indices.valid()) {
            static_cast<void>(device.buffers().destroy(slot.indices));
            slot.indices = {};
        }
        slot.vertexCapacity = 0u;
        slot.indexCapacity = 0u;
    }
    m_fontUploaded = false;
}

} // namespace ar::render
