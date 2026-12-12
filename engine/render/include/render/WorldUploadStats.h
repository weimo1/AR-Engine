#pragma once
#include <cstdint>
namespace ar::render {
struct WorldUploadStats {
    std::uint64_t geometryBytes = 0, textureBytes = 0;
    std::uint64_t mainInstanceBytes = 0, shadowInstanceBytes = 0, transparentInstanceBytes = 0,
                  materialBytes = 0, lightBytes = 0;
};
} // namespace ar::render
