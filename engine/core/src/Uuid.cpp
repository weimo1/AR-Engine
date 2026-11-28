#include "core/Uuid.h"

#include <array>
#include <cstdio>
#include <random>

namespace ar::core {
namespace {

int hexValue(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

} // namespace

Uuid Uuid::generate() {
    thread_local std::mt19937_64 rng([]() {
        std::random_device rd;
        const std::uint64_t a = static_cast<std::uint64_t>(rd());
        const std::uint64_t b = static_cast<std::uint64_t>(rd());
        return mixHash64((a << 32u) ^ b);
    }());

    const std::uint64_t hi = rng();
    const std::uint64_t lo = rng();
    Uuid uuid{};
    for (std::size_t i = 0; i < 8; ++i) {
        uuid.bytes[i] = static_cast<std::uint8_t>((hi >> ((7u - i) * 8u)) & 0xFFu);
        uuid.bytes[i + 8u] = static_cast<std::uint8_t>((lo >> ((7u - i) * 8u)) & 0xFFu);
    }
    // RFC 4122 version 4 and variant 10xx.
    uuid.bytes[6] = static_cast<std::uint8_t>((uuid.bytes[6] & 0x0Fu) | 0x40u);
    uuid.bytes[8] = static_cast<std::uint8_t>((uuid.bytes[8] & 0x3Fu) | 0x80u);
    return uuid;
}

std::expected<Uuid, Error> Uuid::parse(std::string_view text) {
    if (text.size() != 36u || text[8] != '-' || text[13] != '-' || text[18] != '-' ||
        text[23] != '-') {
        return std::unexpected(
            Error{
                ErrorCategory::InvalidArguments,
                ErrorStage::Validation,
                "invalid UUID format: expected 36-character RFC 4122 string",
                std::nullopt});
    }

    static constexpr std::array<std::size_t, 16> kHexOffsets{
        0u, 2u, 4u, 6u, 9u, 11u, 14u, 16u, 19u, 21u, 24u, 26u, 28u, 30u, 32u, 34u};

    Uuid uuid{};
    for (std::size_t i = 0; i < 16u; ++i) {
        const int hi = hexValue(text[kHexOffsets[i]]);
        const int lo = hexValue(text[kHexOffsets[i] + 1u]);
        if (hi < 0 || lo < 0) {
            return std::unexpected(
                Error{
                    ErrorCategory::InvalidArguments,
                    ErrorStage::Validation,
                    "invalid UUID hex character",
                    std::nullopt});
        }
        uuid.bytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return uuid;
}

std::string Uuid::toString() const {
    char buffer[37]{};
    std::snprintf(
        buffer,
        sizeof(buffer),
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        bytes[0],
        bytes[1],
        bytes[2],
        bytes[3],
        bytes[4],
        bytes[5],
        bytes[6],
        bytes[7],
        bytes[8],
        bytes[9],
        bytes[10],
        bytes[11],
        bytes[12],
        bytes[13],
        bytes[14],
        bytes[15]);
    return std::string(buffer, 36u);
}

} // namespace ar::core
