#include "render/MaterialPool.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>
#include "core/Color.h"
#include "RenderTestHooks.h"
#include "assets/StaticAssetCache.h"
#include "world/GpuRecordSlots.h"
namespace ar::render {
#ifdef AR_ENABLE_TEST_HOOKS
namespace {
std::atomic<bool> gFailTexture{false}, gFailMaterialSubmit{false};
}
namespace detail {
void failNextMaterialTextureUploadForTesting() noexcept {
    gFailTexture.store(true);
}
void failNextMaterialSubmitForTesting() noexcept {
    gFailMaterialSubmit.store(true);
}
} // namespace detail
#endif
namespace {
// Generate color mips in linear light. Alpha is coverage, never sRGB encoded.
// Integer interval boundaries include the last row/column of odd-sized textures.
std::vector<std::uint8_t> colorMipChain(rhi::ImageDesc& desc, std::span<const std::uint8_t> base) {
    static const auto decode = [] {
        std::array<float, 256> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            values[i] = core::srgbChannelToLinear(static_cast<float>(i) / 255.F);
        }
        return values;
    }();
    std::vector<std::uint8_t> data;
    data.reserve(base.size() * 3 / 2);
    data.assign(base.begin(), base.end());
    std::size_t offset = 0;
    auto w = desc.width, h = desc.height;
    while (w > 1 || h > 1) {
        const auto nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
        const auto next = data.size();
        data.resize(next + std::size_t(nw) * nh * 4);
        for (unsigned y = 0; y < nh; ++y) {
            for (unsigned x = 0; x < nw; ++x) {
                float rgb[3]{};
                unsigned alpha = 0, count = 0;
                for (auto j = y * h / nh; j < (y + 1) * h / nh; ++j) {
                    for (auto i = x * w / nw; i < (x + 1) * w / nw; ++i) {
                        const auto src = offset + (j * w + i) * 4;
                        const auto a = data[src + 3];
                        alpha += a;
                        ++count;
                        for (unsigned c = 0; c < 3; ++c) {
                            rgb[c] += decode[data[src + c]];
                        }
                    }
                }
                const auto dst = next + (y * nw + x) * 4;
                for (unsigned c = 0; c < 3; ++c) {
                    data[dst + c] = static_cast<std::uint8_t>(
                        core::linearChannelToSrgb(rgb[c] / static_cast<float>(count)) * 255.F +
                        0.5F);
                }
                data[dst + 3] = static_cast<std::uint8_t>((alpha + count / 2) / count);
            }
        }
        offset = next;
        w = nw;
        h = nh;
        ++desc.mipLevels;
    }
    return data;
}

struct TextureVersion {
    std::shared_ptr<detail::GpuImage> image;
    std::shared_ptr<const assets::StaticMesh> source;
    std::span<const std::uint8_t> pixels;
};
struct MaterialRecord {
    gpu::MaterialGpu value{};
    std::array<std::shared_ptr<TextureVersion>, 5> textures{};
    std::uint64_t revision = 0;
};
bool valid(const StaticDrawMaterial& m) {
    auto finite = [](float x) { return std::isfinite(x); };
    auto unit = [](float x) { return std::isfinite(x) && x >= 0 && x <= 1; };
    const bool validAlphaMode =
        (m.alphaMode == AlphaMode::Opaque || m.alphaMode == AlphaMode::Mask ||
         m.alphaMode == AlphaMode::Blend);
    return m.source && validAlphaMode && std::ranges::all_of(m.baseColorFactor, unit) &&
           std::ranges::all_of(
               m.emissiveFactor, [](float x) { return std::isfinite(x) && x >= 0; }) &&
           unit(m.metallicFactor) && unit(m.roughnessFactor) && unit(m.occlusionStrength) &&
           finite(m.alphaCutoff) && m.alphaCutoff >= 0.F && finite(m.normalScale) &&
           m.normalScale >= 0 && std::ranges::all_of(m.uvScaleOffset, finite);
}
struct TextureKey {
    const assets::StaticMesh* source;
    std::uint32_t role;
    bool operator<(const TextureKey& other) const noexcept {
        if (source != other.source) {
            return std::less<const assets::StaticMesh*>{}(source, other.source);
        }
        return role < other.role;
    }
};
} // namespace
struct MaterialPool::Impl {
    struct Publication {
        std::uint64_t baseline = 0;
        std::vector<std::shared_ptr<const MaterialRecord>> records;
        std::vector<rhi::ImageHandle> images;
    };
    rhi::Device& device;
    core::ThreadOwnerGuard thread;
    std::unique_ptr<detail::GpuRecordSlots> gpu;
    std::vector<Publication> published;
    std::map<std::uint64_t, std::uint32_t> byId;
    std::vector<std::shared_ptr<const MaterialRecord>> current;
    std::map<TextureKey, std::weak_ptr<TextureVersion>> cache;
    std::multimap<
        std::tuple<rhi::Format, std::uint32_t, std::uint32_t, std::uint64_t>,
        std::weak_ptr<TextureVersion>>
        contentCache;
    core::Uuid lineage = core::Uuid::generate();
    std::uint64_t revision = 0, textureBytes = 0;
    Impl(rhi::Device& d, std::uint32_t count) : device(d), published(count) {}
};
MaterialPool::MaterialPool(std::unique_ptr<Impl> p) : m_impl(std::move(p)) {}
MaterialPool::~MaterialPool() = default;
struct MaterialSnapshot::Impl {
    core::Uuid lineage;
    std::uint64_t revision;
    std::vector<gpu::MaterialGpu> rows;
    std::vector<std::uint64_t> versions;
    std::vector<rhi::ImageHandle> images;
    std::vector<std::shared_ptr<const MaterialRecord>> retained;
};
MaterialSnapshot::MaterialSnapshot(std::shared_ptr<Impl> p) : m_impl(std::move(p)) {}
MaterialSnapshot::~MaterialSnapshot() = default;
core::Uuid MaterialSnapshot::lineage() const noexcept {
    return m_impl->lineage;
}
std::uint64_t MaterialSnapshot::revision() const noexcept {
    return m_impl->revision;
}
std::span<const gpu::MaterialGpu> MaterialSnapshot::rows() const noexcept {
    return m_impl->rows;
}
std::span<const std::uint64_t> MaterialSnapshot::rowRevisions() const noexcept {
    return m_impl->versions;
}
std::span<const rhi::ImageHandle> MaterialSnapshot::images() const noexcept {
    return m_impl->images;
}
std::shared_ptr<const MaterialSnapshot> MaterialPool::snapshot() const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    auto p = std::make_shared<MaterialSnapshot::Impl>();
    p->lineage = s.lineage;
    p->revision = s.revision;
    p->retained = s.current;
    for (const auto& r : s.current) {
        p->rows.push_back(r->value);
        p->versions.push_back(r->revision);
        for (const auto& t : r->textures) {
            if (t && std::ranges::find(p->images, t->image->handle) == p->images.end()) {
                p->images.push_back(t->image->handle);
            }
        }
    }
    return std::shared_ptr<const MaterialSnapshot>(new MaterialSnapshot(std::move(p)));
}
std::expected<std::unique_ptr<MaterialPool>, core::Error> MaterialPool::fork(bool keep) const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    auto made = create(s.device, static_cast<std::uint32_t>(s.published.size()));
    if (!made) {
        return std::unexpected(made.error());
    }
    auto& p = *(*made)->m_impl;
    p.cache = s.cache;
    p.contentCache = s.contentCache;
    p.textureBytes = s.textureBytes;
    if (keep) {
        p.byId = s.byId;
        p.current = s.current;
        p.revision = s.revision;
        p.lineage = s.lineage;
    }
    return made;
}
std::expected<std::unique_ptr<MaterialPool>, core::Error>
MaterialPool::create(rhi::Device& d, std::uint32_t count) {
    if (!count || d.isClosed()) {
        return detail::GpuRecordSlots::error(
            "Material pool requires a live Device and frame slots");
    }
    auto p = std::make_unique<Impl>(d, count);
    return std::unique_ptr<MaterialPool>(new MaterialPool(std::move(p)));
}
std::optional<std::uint32_t> MaterialPool::indexOf(std::uint64_t id) const {
    m_impl->thread.assertOwnerThread();
    auto it = m_impl->byId.find(id);
    if (it == m_impl->byId.end()) {
        return {};
    }
    return it->second;
}
std::optional<gpu::MaterialGpu> MaterialPool::read(std::uint64_t id) const {
    auto row = indexOf(id);
    if (!row) {
        return {};
    }
    return m_impl->current[*row]->value;
}
std::expected<std::uint32_t, core::Error>
MaterialPool::clone(std::uint64_t source, std::uint64_t id) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    auto index = indexOf(source);
    if (!index || !id || indexOf(id) ||
        p.current.size() >= std::numeric_limits<std::uint32_t>::max() ||
        p.revision == std::numeric_limits<std::uint64_t>::max()) {
        return detail::GpuRecordSlots::error("Invalid material override identity or capacity");
    }
    auto record = std::make_shared<MaterialRecord>(*p.current[*index]);
    record->revision = p.revision + 1;
    p.current.reserve(p.current.size() + 1);
    const auto result = static_cast<std::uint32_t>(p.current.size());
    p.byId.emplace(id, result);
    p.current.push_back(std::move(record));
    ++p.revision;
    return result;
}
std::expected<std::uint32_t, core::Error>
MaterialPool::upsert(std::uint64_t id, const StaticDrawMaterial& material) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (!id || !valid(material) || p.revision == std::numeric_limits<std::uint64_t>::max()) {
        return detail::GpuRecordSlots::error("Invalid material identity, factors or revision");
    }
    std::erase_if(p.cache, [](const auto& entry) { return entry.second.expired(); });
    std::erase_if(p.contentCache, [](const auto& entry) { return entry.second.expired(); });
    auto index = indexOf(id);
    if (!index && p.current.size() >= std::numeric_limits<std::uint32_t>::max()) {
        return detail::GpuRecordSlots::error("Material row capacity exhausted");
    }
    auto record = std::make_shared<MaterialRecord>();
    detail::UploadBatch batch(p.device);
    std::uint64_t newBytes = 0;
    std::array<std::uint32_t, 5> slots{};
    for (std::uint32_t role = 0; role < 5; ++role) {
        const auto& source = *material.source;
        std::span<const std::uint8_t> bytes;
        std::uint32_t width = 0, height = 0;
        if (role == 0) {
            bytes = source.rgba;
            width = source.width;
            height = source.height;
        } else {
            const auto& option = role == 1   ? source.material.metallicRoughness
                                 : role == 2 ? source.material.normalTexture
                                 : role == 3 ? source.material.emissiveTexture
                                             : source.material.occlusionTexture;
            if (option) {
                bytes = option->rgba;
                width = option->width;
                height = option->height;
            }
        }
        if (bytes.empty()) {
            if (width || height) {
                return detail::GpuRecordSlots::error(
                    "Material texture has dimensions but no pixels");
            }
            continue;
        }
        if (!width || !height || width > 4096 || height > 4096 ||
            bytes.size() != std::uint64_t(width) * height * 4) {
            return detail::GpuRecordSlots::error(
                "Invalid material texture dimensions or byte size");
        }
        const TextureKey key{material.source.get(), role};
        auto& weak = p.cache[key];
        auto texture = weak.lock();
        const auto format =
            role == 0 || role == 3 ? rhi::Format::Rgba8Srgb : rhi::Format::Rgba8Unorm;
        const auto contentKey = std::tuple{
            format, width, height, texture ? 0ull : core::hashBytes(std::as_bytes(bytes))};
        if (!texture) {
            auto [first, last] = p.contentCache.equal_range(contentKey);
            for (auto it = first; it != last; ++it) {
                auto candidate = it->second.lock();
                if (candidate && std::ranges::equal(candidate->pixels, bytes)) {
                    texture = std::move(candidate);
                    break;
                }
            }
        }
        if (!texture) {
            rhi::ImageDesc desc{};
            desc.width = width;
            desc.height = height;
            desc.format = role == 0 || role == 3 ? rhi::Format::Rgba8Srgb : rhi::Format::Rgba8Unorm;
            desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst |
                         rhi::ImageUsage::TransferSrc;
            // Keep tiny point-sampled lookup textures unchanged.
            std::vector<std::uint8_t> chain;
            if (format == rhi::Format::Rgba8Srgb && std::max(width, height) >= 16u) {
                chain = colorMipChain(desc, bytes);
            }
            const auto upload = chain.empty() ? bytes : std::span<const std::uint8_t>(chain);
            auto image = batch.stageImage(desc, std::as_bytes(upload), 4, true);
            if (!image) {
                return std::unexpected(image.error());
            }
            texture = std::make_shared<TextureVersion>();
            texture->image = *image;
            texture->source = material.source;
            texture->pixels = bytes;
            p.contentCache.emplace(contentKey, texture);
            newBytes += upload.size();
        }
        weak = texture;
        slots[role] = texture->image->binding.shaderIndex;
        record->textures[role] = std::move(texture);
    }
    const auto packed = packMaterialGpu(material, slots[0], slots[1], slots[2], slots[3], slots[4]);
    static_assert(sizeof(packed) == sizeof(record->value));
    static_assert(offsetof(MaterialGpu, flags) == offsetof(gpu::MaterialGpu, flagsAndMeta));
    std::memcpy(&record->value, &packed, sizeof(packed));
    if (index &&
        std::memcmp(&record->value, &p.current[*index]->value, sizeof(record->value)) == 0) {
        return *index;
    }
    if (!index) {
        p.current.reserve(p.current.size() + 1);
    }
#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailTexture.exchange(false)) {
        return detail::GpuRecordSlots::error(
            "Injected material candidate rejection before upload commit");
    }
#endif
    if (auto submitted = batch.commitAndWait(); !submitted) {
        return std::unexpected(submitted.error());
    }
    record->revision = p.revision + 1;
    if (index) {
        p.current[*index] = std::move(record);
    } else {
        index = static_cast<std::uint32_t>(p.current.size());
        p.byId.emplace(id, *index);
        p.current.push_back(std::move(record));
    }
    ++p.revision;
    p.textureBytes += newBytes;
    return *index;
}
std::expected<MaterialBufferView, core::Error> MaterialPool::view(std::uint32_t slot) const {
    m_impl->thread.assertOwnerThread();
    if (slot >= m_impl->published.size()) {
        return detail::GpuRecordSlots::error("Material slot outside frame window");
    }
    if (!m_impl->gpu) {
        return MaterialBufferView{};
    }
    auto v = m_impl->gpu->view(slot);
    if (!v) {
        return std::unexpected(v.error());
    }
    return MaterialBufferView{
        v->buffer, v->capacity, v->count, v->revision, m_impl->published[slot].images};
}
std::expected<void, core::Error> MaterialPool::recordUse(std::uint32_t slot, rhi::SyncPoint point) {
    m_impl->thread.assertOwnerThread();
    if (!m_impl->gpu) {
        return detail::GpuRecordSlots::error("Material GPU mirror has not been uploaded");
    }
    return m_impl->gpu->recordUse(slot, point);
}
std::uint64_t MaterialPool::textureUploadBytes() const noexcept {
    return m_impl->textureBytes;
}
std::expected<MaterialBufferUpdate, core::Error> MaterialPool::update(
    std::uint32_t slot, std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (slot >= p.published.size()) {
        return detail::GpuRecordSlots::error("Material slot outside frame window");
    }
    if (!p.gpu) {
        auto gpu = detail::GpuRecordSlots::create(
            p.device, static_cast<std::uint32_t>(p.published.size()), sizeof(gpu::MaterialGpu));
        if (!gpu) {
            return std::unexpected(gpu.error());
        }
        p.gpu = std::move(*gpu);
    }
    if (auto w = p.gpu->writable(slot, completed); !w) {
        return std::unexpected(w.error());
    }
    auto& publication = p.published[slot];
    const auto count = static_cast<std::uint32_t>(p.current.size());
    const bool full = p.gpu->needsFull(slot, count);
    if (!full && publication.baseline == p.revision) {
        return MaterialBufferUpdate{*view(slot), {}, 0, false};
    }
    auto candidates = p.current;
    std::vector<rhi::ImageHandle> images;
    std::vector<gpu::MaterialGpu> records;
    std::vector<rhi::BufferCopyRegion> copies;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& record = *candidates[i];
        for (const auto& texture : record.textures) {
            if (texture) {
                auto h = texture->image->handle;
                if (std::ranges::find(images, h) == images.end()) {
                    images.push_back(h);
                }
            }
        }
        if (!full && record.revision <= publication.baseline) {
            continue;
        }
        const rhi::BufferCopyRegion copy{
            records.size() * sizeof(gpu::MaterialGpu),
            std::uint64_t(i) * sizeof(gpu::MaterialGpu),
            sizeof(gpu::MaterialGpu)};
        if (!copies.empty() && copies.back().dstOffset + copies.back().size == copy.dstOffset) {
            copies.back().size += copy.size;
        } else {
            copies.push_back(copy);
        }
        records.push_back(record.value);
    }
    bool reject = false;
#ifdef AR_ENABLE_TEST_HOOKS
    reject = gFailMaterialSubmit.exchange(false);
#endif
    auto result = p.gpu->upload(
        slot,
        count,
        p.revision,
        std::as_bytes(std::span(records)),
        copies,
        full,
        completed,
        reject);
    if (!result) {
        return std::unexpected(result.error());
    }
    publication.records = std::move(candidates);
    publication.images = std::move(images);
    publication.baseline = p.revision;
    return MaterialBufferUpdate{*view(slot), result->ready, result->bytes, result->full};
}
} // namespace ar::render
