#include "assets/AssetStore.h"
#include "AssetPath.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include "core/ThreadAffinity.h"

namespace ar::assets {
namespace {
std::unexpected<AssetError> failure(const std::filesystem::path& source, std::string message) {
    return std::unexpected(AssetError{AssetStage::Resolve, source, std::move(message)});
}
bool validId(const AssetId& id, AssetKind kind) {
    const auto& p = id.reference;
    const auto text = p.generic_string();
    return id.kind == kind && id.subresource == 0 && !p.empty() && !p.has_root_path() &&
           p == p.lexically_normal() && p != "." && *p.begin() != ".." &&
           text.find(':') == std::string::npos && text.find('\0') == std::string::npos &&
           text.find('\\') == std::string::npos;
}
bool validMesh(const MeshAssetBundle& b, const std::filesystem::path& root) {
    if (b.root != root || !b.mesh || !b.material || !validId(b.mesh->id, AssetKind::Mesh) ||
        !validId(b.material->id, AssetKind::Material) ||
        b.mesh->id.reference.extension() != ".gltf" ||
        b.mesh->id.reference != b.material->id.reference ||
        b.mesh->defaultMaterial != b.material->id || b.mesh->vertices.empty() ||
        b.mesh->indices.empty() || b.mesh->indices.size() % 3 != 0 || b.textures.size() > 5) {
        return false;
    }
    for (auto index : b.mesh->indices) {
        if (index >= b.mesh->vertices.size()) {
            return false;
        }
    }
    for (std::size_t i = 0; i < b.textures.size(); ++i) {
        const auto& t = b.textures[i];
        if (!t || !validId(t->id, AssetKind::Texture) || t->id.reference.extension() != ".png" ||
            t->width == 0 || t->height == 0 || t->width > 4096 || t->height > 4096 ||
            t->rgba.size() != std::uint64_t(t->width) * t->height * 4) {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (t->id == b.textures[j]->id) {
                return false;
            }
        }
    }
    const auto check = [&](const std::optional<MaterialTextureBinding>& ref,
                           TextureColorSpace color) {
        return !ref ||
               (ref->colorSpace == color && std::ranges::any_of(b.textures, [&](const auto& t) {
                    return t->id == ref->texture;
                }));
    };
    const auto& m = *b.material;
    return check(m.baseColor, TextureColorSpace::Srgb) &&
           check(m.metallicRoughness, TextureColorSpace::Linear) &&
           check(m.normal, TextureColorSpace::Linear) &&
           check(m.emissive, TextureColorSpace::Srgb) &&
           check(m.occlusion, TextureColorSpace::Linear);
}
} // namespace

struct AssetStore::Impl {
    struct Entry {
        std::uint64_t revision = 0;
        std::shared_ptr<const MeshAssetVersion> mesh;
        std::shared_ptr<const EnvironmentAssetVersion> environment;
    };
    core::ThreadOwnerGuard thread;
    std::filesystem::path root;
    std::size_t maxAssets = 0;
    std::map<AssetId, Entry> entries;
    std::map<AssetId, std::weak_ptr<const TextureAsset>> textures;
};
AssetStore::AssetStore(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
AssetStore::~AssetStore() = default;
std::expected<std::unique_ptr<AssetStore>, AssetError>
AssetStore::create(std::filesystem::path root, std::size_t maxAssets) {
    auto importer = AssetImporter::create(root);
    if (!importer) {
        return std::unexpected(importer.error());
    }
    if (maxAssets == 0) {
        return failure(root, "asset store capacity must be nonzero");
    }
    auto impl = std::make_unique<Impl>();
    impl->root = importer->root();
    impl->maxAssets = maxAssets;
    return std::unique_ptr<AssetStore>(new AssetStore(std::move(impl)));
}
std::expected<std::shared_ptr<const MeshAssetVersion>, AssetError> AssetStore::publishMesh(
    std::shared_ptr<const MeshAssetBundle> candidate, std::uint64_t expectedRevision) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (!candidate || !validMesh(*candidate, p.root)) {
        return failure(p.root, "invalid mesh dependency closure or asset root");
    }
    const auto& id = candidate->mesh->id;
    const auto found = p.entries.find(id);
    const auto base = found == p.entries.end() ? 0 : found->second.revision;
    if (base != expectedRevision || base == std::numeric_limits<std::uint64_t>::max() ||
        (found == p.entries.end() && p.entries.size() >= p.maxAssets)) {
        return failure(id.reference, "stale mesh revision or asset capacity exhausted");
    }
    // Allocate and compare before committing either table.
    auto textures = p.textures;
    std::erase_if(textures, [](const auto& entry) { return entry.second.expired(); });
    auto bundle = std::make_shared<MeshAssetBundle>(*candidate);
    for (auto& t : bundle->textures) {
        if (auto it = textures.find(t->id); it != textures.end()) {
            if (auto old = it->second.lock();
                old && old->width == t->width && old->height == t->height && old->rgba == t->rgba) {
                t = std::move(old);
            }
        }
        textures.insert_or_assign(t->id, t);
    }
    auto version = std::make_shared<const MeshAssetVersion>(base + 1, std::move(bundle));
    auto [entry, inserted] = p.entries.try_emplace(id);
    (void)inserted;
    entry->second.revision = version->number;
    entry->second.mesh = version;
    p.textures.swap(textures);
    return version;
}
std::expected<std::shared_ptr<const EnvironmentAssetVersion>, AssetError>
AssetStore::publishEnvironment(
    std::shared_ptr<const EnvironmentAsset> candidate, std::uint64_t expectedRevision) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (!candidate || candidate->root != p.root ||
        !validId(candidate->id, AssetKind::Environment) ||
        !detail::hasHdrExtension(candidate->id.reference) || candidate->image.width == 0 ||
        candidate->image.height == 0 || candidate->image.rgb.size() % 3 != 0 ||
        candidate->image.rgb.size() / 3 !=
            std::uint64_t(candidate->image.width) * candidate->image.height ||
        !std::ranges::all_of(
            candidate->image.rgb, [](float v) { return std::isfinite(v) && v >= 0.F; })) {
        return failure(p.root, "invalid environment candidate or asset root");
    }
    // Keep the key alive after moving the caller's candidate below.
    const auto id = candidate->id;
    const auto found = p.entries.find(id);
    const auto base = found == p.entries.end() ? 0 : found->second.revision;
    if (base != expectedRevision || base == std::numeric_limits<std::uint64_t>::max() ||
        (found == p.entries.end() && p.entries.size() >= p.maxAssets)) {
        return failure(id.reference, "stale environment revision or asset capacity exhausted");
    }
    auto version = std::make_shared<const EnvironmentAssetVersion>(base + 1, std::move(candidate));
    auto [entry, inserted] = p.entries.try_emplace(id);
    (void)inserted;
    entry->second.revision = version->number;
    entry->second.environment = version;
    return version;
}
std::shared_ptr<const MeshAssetVersion> AssetStore::currentMesh(const AssetId& id) const {
    m_impl->thread.assertOwnerThread();
    auto it = m_impl->entries.find(id);
    return it == m_impl->entries.end() ? nullptr : it->second.mesh;
}
std::shared_ptr<const EnvironmentAssetVersion>
AssetStore::currentEnvironment(const AssetId& id) const {
    m_impl->thread.assertOwnerThread();
    auto it = m_impl->entries.find(id);
    return it == m_impl->entries.end() ? nullptr : it->second.environment;
}
std::uint64_t AssetStore::revision(const AssetId& id) const {
    m_impl->thread.assertOwnerThread();
    auto it = m_impl->entries.find(id);
    return it == m_impl->entries.end() ? 0 : it->second.revision;
}
bool AssetStore::unload(const AssetId& id) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    auto it = p.entries.find(id);
    if (it == p.entries.end() || (!it->second.mesh && !it->second.environment) ||
        it->second.revision == std::numeric_limits<std::uint64_t>::max()) {
        return false;
    }
    ++it->second.revision;
    it->second.mesh.reset();
    it->second.environment.reset();
    return true;
}
} // namespace ar::assets
