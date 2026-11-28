#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

namespace ar::core {

// Deterministic 64-bit mixing step (SplitMix64 avalanche finalizer).
[[nodiscard]] constexpr std::uint64_t mixHash64(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30u)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27u)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31u);
}

[[nodiscard]] constexpr std::uint64_t
combineHash64(std::uint64_t seed, std::uint64_t value) noexcept {
    return mixHash64(seed ^ (value + 0x9e3779b97f4a7c15ull + (seed << 6u) + (seed >> 2u)));
}

// Deterministic 64-bit hash for arbitrary byte sequences (FNV-1a + SplitMix64 finalizer).
[[nodiscard]] constexpr std::uint64_t
hashBytes(std::span<const std::byte> bytes, std::uint64_t seed = 0xcbf29ce484222325ull) noexcept {
    std::uint64_t h = seed;
    for (const std::byte b : bytes) {
        h ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(b));
        h *= 0x100000001b3ull;
    }
    return mixHash64(h);
}

[[nodiscard]] constexpr std::uint64_t
hashString(std::string_view text, std::uint64_t seed = 0xcbf29ce484222325ull) noexcept {
    std::uint64_t h = seed;
    for (const char ch : text) {
        h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
        h *= 0x100000001b3ull;
    }
    return mixHash64(h);
}

// Zero-allocation incremental 64-bit hash builder for canonical field-by-field hashing.
class HashBuilder {
public:
    constexpr explicit HashBuilder(std::uint64_t seed = 0xcbf29ce484222325ull) noexcept
        : m_state(seed) {}

    template <typename T>
        requires(std::is_integral_v<T> || std::is_enum_v<T>)
    constexpr HashBuilder& append(T value) noexcept {
        if constexpr (std::is_enum_v<T>) {
            return append(static_cast<std::underlying_type_t<T>>(value));
        } else {
            m_state = combineHash64(m_state, static_cast<std::uint64_t>(value));
            return *this;
        }
    }

    constexpr HashBuilder& append(float value) noexcept {
        // Normalize -0.0f to +0.0f so equivalent values hash identically.
        const float canonical = (value == 0.0F) ? 0.0F : value;
        m_state = combineHash64(
            m_state, static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(canonical)));
        return *this;
    }

    constexpr HashBuilder& append(double value) noexcept {
        const double canonical = (value == 0.0) ? 0.0 : value;
        m_state = combineHash64(m_state, std::bit_cast<std::uint64_t>(canonical));
        return *this;
    }

    constexpr HashBuilder& appendBytes(std::span<const std::byte> bytes) noexcept {
        m_state = combineHash64(m_state, static_cast<std::uint64_t>(bytes.size()));
        m_state = combineHash64(m_state, hashBytes(bytes));
        return *this;
    }

    constexpr HashBuilder& appendString(std::string_view text) noexcept {
        m_state = combineHash64(m_state, static_cast<std::uint64_t>(text.size()));
        m_state = combineHash64(m_state, hashString(text));
        return *this;
    }

    [[nodiscard]] constexpr std::uint64_t finish() const noexcept {
        return m_state;
    }

private:
    std::uint64_t m_state;
};

} // namespace ar::core
