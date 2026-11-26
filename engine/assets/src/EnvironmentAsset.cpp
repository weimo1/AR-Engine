#include "assets/EnvironmentAsset.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <system_error>

#include <stb_image.h>

#include "core/Profile.h"

namespace ar::assets {
namespace {

namespace fs = std::filesystem;

std::string pathToUtf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

core::Error makeHdrError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    const fs::path& source,
    const std::string& message) {
    const std::string prefix = source.empty() ? std::string{} : (pathToUtf8(source) + ": ");
    return core::Error{category, stage, prefix + message, std::nullopt};
}

// Compact deterministic SHA-256 (FIPS 180-4) for stable asset contentIdentity.
std::string sha256Hex(std::span<const std::byte> data) {
    static constexpr std::array<std::uint32_t, 64> kRoundConstants{
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
        0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
        0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
        0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
        0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
        0xc67178f2u};

    std::array<std::uint32_t, 8> state{
        0x6a09e667u,
        0xbb67ae85u,
        0x3c6ef372u,
        0xa54ff53au,
        0x510e527fu,
        0x9b05688cu,
        0x1f83d9abu,
        0x5be0cd19u};

    const auto compress = [&](const std::uint8_t* block) {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0u; i < 16u; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[i * 4u]) << 24u) |
                   (static_cast<std::uint32_t>(block[i * 4u + 1u]) << 16u) |
                   (static_cast<std::uint32_t>(block[i * 4u + 2u]) << 8u) |
                   static_cast<std::uint32_t>(block[i * 4u + 3u]);
        }
        for (std::size_t i = 16u; i < 64u; ++i) {
            const std::uint32_t s0 =
                std::rotr(w[i - 15u], 7) ^ std::rotr(w[i - 15u], 18) ^ (w[i - 15u] >> 3u);
            const std::uint32_t s1 =
                std::rotr(w[i - 2u], 17) ^ std::rotr(w[i - 2u], 19) ^ (w[i - 2u] >> 10u);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = state;
        for (std::size_t i = 0u; i < 64u; ++i) {
            const std::uint32_t s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t t1 = h + s1 + ch + kRoundConstants[i] + w[i];
            const std::uint32_t s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    };

    const auto* raw = reinterpret_cast<const std::uint8_t*>(data.data());
    std::size_t offset = 0u;
    while (data.size() - offset >= 64u) {
        compress(raw + offset);
        offset += 64u;
    }

    std::array<std::uint8_t, 128> tail{};
    const std::size_t rem = data.size() - offset;
    for (std::size_t i = 0u; i < rem; ++i) {
        tail[i] = raw[offset + i];
    }
    tail[rem] = 0x80u;
    const std::size_t paddedLen = (rem < 56u) ? 64u : 128u;
    const std::uint64_t bitLen = static_cast<std::uint64_t>(data.size()) * 8u;
    for (std::size_t i = 0u; i < 8u; ++i) {
        tail[paddedLen - 1u - i] = static_cast<std::uint8_t>((bitLen >> (i * 8u)) & 0xffu);
    }
    compress(tail.data());
    if (paddedLen == 128u) {
        compress(tail.data() + 64u);
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64u);
    for (std::uint32_t word : state) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            hex.push_back(kHex[(word >> static_cast<unsigned>(shift)) & 0xfu]);
        }
    }
    return hex;
}

std::vector<float> downscaleBoxRgb(
    std::span<const float> src,
    std::uint32_t srcW,
    std::uint32_t srcH,
    std::uint32_t dstW,
    std::uint32_t dstH) {
    std::vector<float> dst(static_cast<std::size_t>(dstW) * dstH * 3u, 0.F);
    const double scaleX = static_cast<double>(srcW) / static_cast<double>(dstW);
    const double scaleY = static_cast<double>(srcH) / static_cast<double>(dstH);
    for (std::uint32_t y = 0u; y < dstH; ++y) {
        const auto y0 = static_cast<std::uint32_t>(std::floor(static_cast<double>(y) * scaleY));
        const auto y1 = std::min<std::uint32_t>(
            srcH,
            std::max<std::uint32_t>(
                y0 + 1u,
                static_cast<std::uint32_t>(std::ceil(static_cast<double>(y + 1u) * scaleY))));
        for (std::uint32_t x = 0u; x < dstW; ++x) {
            const auto x0 = static_cast<std::uint32_t>(std::floor(static_cast<double>(x) * scaleX));
            const auto x1 = std::min<std::uint32_t>(
                srcW,
                std::max<std::uint32_t>(
                    x0 + 1u,
                    static_cast<std::uint32_t>(std::ceil(static_cast<double>(x + 1u) * scaleX))));
            double r = 0.0;
            double g = 0.0;
            double b = 0.0;
            std::uint64_t count = 0u;
            for (std::uint32_t sy = y0; sy < y1; ++sy) {
                const std::size_t rowBase = static_cast<std::size_t>(sy) * srcW * 3u;
                for (std::uint32_t sx = x0; sx < x1; ++sx) {
                    const std::size_t idx = rowBase + static_cast<std::size_t>(sx) * 3u;
                    r += static_cast<double>(src[idx]);
                    g += static_cast<double>(src[idx + 1u]);
                    b += static_cast<double>(src[idx + 2u]);
                    ++count;
                }
            }
            const double inv = count > 0u ? (1.0 / static_cast<double>(count)) : 0.0;
            const std::size_t dstIdx =
                (static_cast<std::size_t>(y) * dstW + static_cast<std::size_t>(x)) * 3u;
            dst[dstIdx] = static_cast<float>(r * inv);
            dst[dstIdx + 1u] = static_cast<float>(g * inv);
            dst[dstIdx + 2u] = static_cast<float>(b * inv);
        }
    }
    return dst;
}

} // namespace

std::expected<void, core::Error> validateHdrPixels(
    std::span<float> rgb,
    std::uint32_t width,
    std::uint32_t height,
    const std::filesystem::path& sourceLabel,
    float maxRadianceClamp) {
    if (width == 0u || height == 0u) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR dimensions must be positive"));
    }
    const std::uint64_t expectedFloats =
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 3u;
    if (expectedFloats != rgb.size()) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "decoded HDR pixel count does not match width * height * 3"));
    }
    if (!std::isfinite(maxRadianceClamp) || maxRadianceClamp < 0.F) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR maxRadianceClamp must be finite and non-negative"));
    }
    std::size_t nonFiniteCount = 0u;
    std::size_t negativeCount = 0u;
    for (float& value : rgb) {
        if (!std::isfinite(value)) {
            ++nonFiniteCount;
        } else if (value < 0.F) {
            ++negativeCount;
        } else if (value == 0.F) {
            value = 0.F; // Normalize -0.0F to +0.0F.
        } else if (maxRadianceClamp > 0.F && value > maxRadianceClamp) {
            value = maxRadianceClamp;
        }
    }
    if (nonFiniteCount > 0u || negativeCount > 0u) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR contains invalid pixel values (non_finite=" + std::to_string(nonFiniteCount) +
                ", negative=" + std::to_string(negativeCount) + ")"));
    }
    return {};
}

std::expected<DecodedEnvironment, core::Error> decodeHdrMemory(
    std::span<const std::byte> bytes,
    const std::filesystem::path& sourceLabel,
    const HdrDecodeLimits& limits) {
    AR_PROFILE_SCOPE_N("Hdr.Decode");
    if (limits.maxFileBytes == 0u || limits.maxWidth == 0u || limits.maxHeight == 0u ||
        limits.maxDecodedBytes == 0u) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR decode limits must be positive"));
    }
    if (bytes.empty()) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR input buffer is empty"));
    }
    if (bytes.size() > limits.maxFileBytes ||
        bytes.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR byte size (" + std::to_string(bytes.size()) + ") exceeds limit (" +
                std::to_string(limits.maxFileBytes) + ")"));
    }

    const auto* raw = reinterpret_cast<const stbi_uc*>(bytes.data());
    const int rawLen = static_cast<int>(bytes.size());
    if (stbi_is_hdr_from_memory(raw, rawLen) == 0) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "input is not a valid Radiance .hdr file"));
    }

    int headerWidth = 0;
    int headerHeight = 0;
    int headerChannels = 0;
    if (stbi_info_from_memory(raw, rawLen, &headerWidth, &headerHeight, &headerChannels) == 0 ||
        headerWidth <= 0 || headerHeight <= 0 || headerChannels <= 0) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "invalid Radiance .hdr header dimensions or channels"));
    }

    const auto uWidth = static_cast<std::uint64_t>(headerWidth);
    const auto uHeight = static_cast<std::uint64_t>(headerHeight);
    if (uWidth > limits.maxWidth || uHeight > limits.maxHeight) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR dimensions " + std::to_string(uWidth) + "x" + std::to_string(uHeight) +
                " exceed limit " + std::to_string(limits.maxWidth) + "x" +
                std::to_string(limits.maxHeight)));
    }
    constexpr std::uint64_t kBytesPerRgbFloatPixel = 3u * sizeof(float);
    if (uWidth > (std::numeric_limits<std::uint64_t>::max)() / uHeight ||
        (uWidth * uHeight) > (std::numeric_limits<std::uint64_t>::max)() / kBytesPerRgbFloatPixel) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR decoded pixel buffer size overflows 64-bit arithmetic"));
    }
    const std::uint64_t decodedBytes = uWidth * uHeight * kBytesPerRgbFloatPixel;
    if (decodedBytes > limits.maxDecodedBytes) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "HDR decoded size (" + std::to_string(decodedBytes) +
                " B) exceeds decode memory budget (" + std::to_string(limits.maxDecodedBytes) +
                " B)"));
    }

    int actualWidth = 0;
    int actualHeight = 0;
    int actualChannels = 0;
    std::unique_ptr<float, decltype(&stbi_image_free)> pixels(
        stbi_loadf_from_memory(raw, rawLen, &actualWidth, &actualHeight, &actualChannels, 3),
        stbi_image_free);
    if (!pixels) {
        const char* reason = stbi_failure_reason();
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Validation,
            sourceLabel,
            std::string("failed to decode Radiance .hdr pixels: ") +
                (reason != nullptr ? reason : "unknown decoder error")));
    }
    if (actualWidth != headerWidth || actualHeight != headerHeight || actualWidth <= 0 ||
        actualHeight <= 0) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            sourceLabel,
            "decoded HDR dimensions do not match header"));
    }

    const auto floatCount = static_cast<std::size_t>(uWidth * uHeight * 3u);
    const std::span<float> rawSpan(pixels.get(), floatCount);
    if (auto valid = validateHdrPixels(
            rawSpan,
            static_cast<std::uint32_t>(actualWidth),
            static_cast<std::uint32_t>(actualHeight),
            sourceLabel,
            limits.maxRadianceClamp);
        !valid) {
        return std::unexpected(std::move(valid.error()));
    }

    DecodedEnvironment result{};
    result.sourceWidth = static_cast<std::uint32_t>(actualWidth);
    result.sourceHeight = static_cast<std::uint32_t>(actualHeight);
    result.width = result.sourceWidth;
    result.height = result.sourceHeight;
    result.source = sourceLabel;
    result.contentIdentity = sha256Hex(bytes);

    if (limits.downscaleMaxWidth > 0u && limits.downscaleMaxHeight > 0u &&
        (result.width > limits.downscaleMaxWidth || result.height > limits.downscaleMaxHeight)) {
        const double scaleW =
            static_cast<double>(limits.downscaleMaxWidth) / static_cast<double>(result.width);
        const double scaleH =
            static_cast<double>(limits.downscaleMaxHeight) / static_cast<double>(result.height);
        const double scale = (std::min)(scaleW, scaleH);
        const auto dstW = std::max<std::uint32_t>(
            1u, static_cast<std::uint32_t>(std::floor(static_cast<double>(result.width) * scale)));
        const auto dstH = std::max<std::uint32_t>(
            1u, static_cast<std::uint32_t>(std::floor(static_cast<double>(result.height) * scale)));
        // Read directly from stb's validated buffer to avoid a full-size intermediate copy.
        result.rgb = downscaleBoxRgb(rawSpan, result.width, result.height, dstW, dstH);
        pixels.reset();
        result.width = dstW;
        result.height = dstH;
        result.downscaled = true;
    } else {
        result.rgb.assign(rawSpan.begin(), rawSpan.end());
        pixels.reset();
    }

    return result;
}

std::expected<DecodedEnvironment, core::Error>
decodeHdrFile(const std::filesystem::path& source, const HdrDecodeLimits& limits) {
    AR_PROFILE_SCOPE_N("Hdr.Decode");
    if (source.empty()) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            source,
            "HDR file path is empty"));
    }
    std::error_code ec;
    if (!fs::is_regular_file(source, ec) || ec) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            source,
            "HDR file does not exist or is not a regular file"));
    }
    const auto fileSize = fs::file_size(source, ec);
    if (ec || fileSize == 0u || fileSize > limits.maxFileBytes) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            source,
            "HDR file size is unreadable, empty, or exceeds byte limit (" +
                std::to_string(limits.maxFileBytes) + " B)"));
    }
    std::ifstream stream(source, std::ios::binary);
    if (!stream) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Validation,
            source,
            "unable to open HDR file for reading"));
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(fileSize));
    if (!stream.read(
            reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return std::unexpected(makeHdrError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Validation,
            source,
            "incomplete read of HDR file"));
    }
    return decodeHdrMemory(bytes, source, limits);
}

} // namespace ar::assets
