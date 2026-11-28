#pragma once

#include <type_traits>

namespace ar::core {

template <typename Enum> struct EnableBitMaskOperators : std::false_type {};

template <typename Enum>
inline constexpr bool kEnableBitMaskOperators = EnableBitMaskOperators<Enum>::value;

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
[[nodiscard]] constexpr Enum operator|(Enum lhs, Enum rhs) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    return static_cast<Enum>(static_cast<Underlying>(lhs) | static_cast<Underlying>(rhs));
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
[[nodiscard]] constexpr Enum operator&(Enum lhs, Enum rhs) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    return static_cast<Enum>(static_cast<Underlying>(lhs) & static_cast<Underlying>(rhs));
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
[[nodiscard]] constexpr Enum operator^(Enum lhs, Enum rhs) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    return static_cast<Enum>(static_cast<Underlying>(lhs) ^ static_cast<Underlying>(rhs));
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
[[nodiscard]] constexpr Enum operator~(Enum value) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    return static_cast<Enum>(~static_cast<Underlying>(value));
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
constexpr Enum& operator|=(Enum& lhs, Enum rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
constexpr Enum& operator&=(Enum& lhs, Enum rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
constexpr Enum& operator^=(Enum& lhs, Enum rhs) noexcept {
    lhs = lhs ^ rhs;
    return lhs;
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
[[nodiscard]] constexpr bool hasAny(Enum value, Enum mask) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    return (static_cast<Underlying>(value) & static_cast<Underlying>(mask)) != 0;
}

template <typename Enum>
    requires(std::is_enum_v<Enum> && kEnableBitMaskOperators<Enum>)
[[nodiscard]] constexpr bool hasAll(Enum value, Enum mask) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    const auto maskBits = static_cast<Underlying>(mask);
    return (static_cast<Underlying>(value) & maskBits) == maskBits;
}

} // namespace ar::core

// Place at global scope after defining an enum class to enable ADL-friendly bitmask operators.
#define AR_ENABLE_BITMASK_OPERATORS(EnumType)                                                      \
    template <> struct ar::core::EnableBitMaskOperators<EnumType> : std::true_type {};             \
    using ar::core::operator|;                                                                     \
    using ar::core::operator&;                                                                     \
    using ar::core::operator^;                                                                     \
    using ar::core::operator~;                                                                     \
    using ar::core::operator|=;                                                                    \
    using ar::core::operator&=;                                                                    \
    using ar::core::operator^=;
