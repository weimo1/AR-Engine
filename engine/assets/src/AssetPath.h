#pragma once

#include "assets/StaticAssetCache.h"

namespace ar::assets::detail {
// HDR entry points accept ASCII extension case variants; glTF remains case-sensitive.
inline bool hasHdrExtension(const std::filesystem::path& reference) {
    auto ext = reference.extension().native();
    for (auto& c : ext) {
        if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
    }
    return ext == std::filesystem::path(".hdr").native();
}
// Uses the same containment rules as the synchronous loader. Root must be canonical.
std::expected<std::filesystem::path, AssetError>
resolveAssetPath(const std::filesystem::path& root, const std::filesystem::path& reference);
std::expected<std::filesystem::path, AssetError> resolveAssetPath(
    const std::filesystem::path& root,
    const std::filesystem::path& reference,
    const std::filesystem::path& extension);
} // namespace ar::assets::detail
