#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>

#include "core/Error.h"
#include "core/Hash.h"

namespace ar::core {

// 64-bit compile-time/runtime string hash identifier for Pass names, ShaderIds, and CVar keys.
struct NameId {
    std::uint64_t value = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return value != 0u;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return valid();
    }

    [[nodiscard]] static constexpr NameId fromLiteral(std::string_view text) noexcept {
        if (text.empty()) {
            return NameId{0u};
        }
        const std::uint64_t h = hashString(text);
        return NameId{h == 0u ? 1u : h};
    }

    [[nodiscard]] static NameId fromString(std::string_view text) noexcept {
        return fromLiteral(text);
    }

    constexpr bool operator==(const NameId&) const noexcept = default;
    constexpr auto operator<=>(const NameId&) const noexcept = default;
};

// 128-bit persistent RFC 4122 v4 UUID for durable asset and scene references.
struct Uuid {
    std::array<std::uint8_t, 16> bytes{};

    [[nodiscard]] constexpr bool valid() const noexcept {
        for (const std::uint8_t b : bytes) {
            if (b != 0u) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return valid();
    }

    [[nodiscard]] static Uuid generate();
    [[nodiscard]] static std::expected<Uuid, Error> parse(std::string_view text);
    [[nodiscard]] std::string toString() const;

    constexpr bool operator==(const Uuid&) const noexcept = default;
    constexpr auto operator<=>(const Uuid&) const noexcept = default;
};

} // namespace ar::core

namespace std {

template <> struct hash<ar::core::NameId> {
    std::size_t operator()(ar::core::NameId id) const noexcept {
        return static_cast<std::size_t>(id.value);
    }
};

template <> struct hash<ar::core::Uuid> {
    std::size_t operator()(const ar::core::Uuid& uuid) const noexcept {
        std::uint64_t lo = 0u;
        std::uint64_t hi = 0u;
        for (std::size_t i = 0; i < 8; ++i) {
            lo = (lo << 8u) | uuid.bytes[i];
            hi = (hi << 8u) | uuid.bytes[i + 8];
        }
        return static_cast<std::size_t>(ar::core::combineHash64(lo, hi));
    }
};

} // namespace std
