#pragma once

#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <type_traits>

namespace ar::core {

template <typename Tag>
concept HandleTag = requires {
    { Tag::kTagId } -> std::convertible_to<std::uint8_t>;
};

// 8-byte strongly typed generational handle: tag(8b) | index(24b, 1-based) | generation(32b).
// Owner-scoped runtime identity; never serialize Handle<Tag> to disk (use NodeId/Uuid/AssetRef).
template <HandleTag Tag> struct Handle {
    static constexpr std::uint32_t kMaxIndex = 0x00FFFFFFu;
    static constexpr std::uint64_t kIndexMask = 0x00FFFFFFull;
    static constexpr std::uint64_t kGenerationMask = 0xFFFFFFFFull;

    std::uint64_t raw = 0u;

    [[nodiscard]] static constexpr Handle
    make(std::uint32_t index, std::uint32_t generation) noexcept {
        if (index == 0u || index > kMaxIndex || generation == 0u) {
            return Handle{0u};
        }
        const std::uint64_t packed =
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(Tag::kTagId)) << 56u) |
            ((static_cast<std::uint64_t>(index) & kIndexMask) << 32u) |
            (static_cast<std::uint64_t>(generation) & kGenerationMask);
        return Handle{packed};
    }

    [[nodiscard]] constexpr bool valid() const noexcept {
        return raw != 0u && index() != 0u && generation() != 0u;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return valid();
    }

    [[nodiscard]] constexpr std::uint8_t tag() const noexcept {
        return static_cast<std::uint8_t>((raw >> 56u) & 0xFFull);
    }

    [[nodiscard]] constexpr std::uint32_t index() const noexcept {
        return static_cast<std::uint32_t>((raw >> 32u) & kIndexMask);
    }

    [[nodiscard]] constexpr std::uint32_t generation() const noexcept {
        return static_cast<std::uint32_t>(raw & kGenerationMask);
    }

    constexpr bool operator==(const Handle&) const noexcept = default;
    constexpr auto operator<=>(const Handle&) const noexcept = default;
};

} // namespace ar::core

namespace std {

template <ar::core::HandleTag Tag> struct hash<ar::core::Handle<Tag>> {
    std::size_t operator()(ar::core::Handle<Tag> h) const noexcept {
        return static_cast<std::size_t>(h.raw);
    }
};

} // namespace std
