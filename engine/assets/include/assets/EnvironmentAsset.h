#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "core/Error.h"
#include "assets/AssetId.h"

namespace ar::assets {

struct HdrDecodeLimits {
    std::size_t maxFileBytes = 64u * 1024u * 1024u;
    std::uint32_t maxWidth = 8192u;
    std::uint32_t maxHeight = 4096u;
    // Single decoded linear float RGB image budget (width * height * 3 * sizeof(float)).
    // Note on transient process peak: without downscaling, transferring out of stb's C buffer
    // into std::vector<float> briefly peaks near 2x decoded bytes (plus compressed source bytes)
    // before freeing stb's allocation; when downscaling triggers, box filtering reads directly
    // from stb's validated buffer into the smaller target (~1x decoded + downscaled bytes).
    std::size_t maxDecodedBytes = 128u * 1024u * 1024u;
    // When non-zero and the decoded HDR exceeds this envelope, perform deterministic box
    // downscaling and mark DecodedEnvironment::downscaled = true instead of rejecting.
    std::uint32_t downscaleMaxWidth = 0u;
    std::uint32_t downscaleMaxHeight = 0u;
    // Clamps finite extreme radiance peaks (default FP16 max finite 65504) when > 0.
    float maxRadianceClamp = 65504.F;
};

struct DecodedEnvironment {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t sourceWidth = 0u;
    std::uint32_t sourceHeight = 0u;
    bool downscaled = false;
    // Tightly packed linear float RGB (width * height * 3 floats), guaranteed finite and >= 0.
    std::vector<float> rgb;
    // Deterministic SHA-256 hex digest of the encoded source bytes.
    std::string contentIdentity;
    std::filesystem::path source;
};

struct EnvironmentAsset {
    std::filesystem::path root;
    AssetId id;
    DecodedEnvironment image;
};

// Validates decoded linear RGB pixels in-place: rejects NaN, +/-Inf, or strictly negative values,
// normalizes -0.0F to +0.0F, and clamps finite values above maxRadianceClamp when > 0.
[[nodiscard]] std::expected<void, core::Error> validateHdrPixels(
    std::span<float> rgb,
    std::uint32_t width,
    std::uint32_t height,
    const std::filesystem::path& sourceLabel = {},
    float maxRadianceClamp = 65504.F);

// Decodes a Radiance .hdr file from disk into linear floating-point RGB with pre-decode header,
// overflow, and memory budget enforcement plus post-decode finite/non-negative validation.
[[nodiscard]] std::expected<DecodedEnvironment, core::Error>
decodeHdrFile(const std::filesystem::path& source, const HdrDecodeLimits& limits = {});

// Decodes an in-memory Radiance .hdr buffer with identical safety and budget checks.
[[nodiscard]] std::expected<DecodedEnvironment, core::Error> decodeHdrMemory(
    std::span<const std::byte> bytes,
    const std::filesystem::path& sourceLabel = {},
    const HdrDecodeLimits& limits = {});

} // namespace ar::assets
