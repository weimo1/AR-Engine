#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

#include "core/BitFlags.h"
#include "core/Error.h"

namespace ar::core {

enum class CVarFlags : std::uint32_t {
    None = 0u,
    ReadOnly = 1u << 0u,
    RequiresReload = 1u << 1u,
    EditorVisible = 1u << 2u,
};

using CVarValue = std::variant<bool, std::int32_t, float, std::string>;

struct CVarInfo {
    std::string name;
    std::string description;
    CVarFlags flags = CVarFlags::None;
    CVarValue value{false};
    CVarValue defaultValue{false};
};

// Explicitly owned runtime configuration variable registry (zero global singletons).
class CVarRegistry {
public:
    CVarRegistry();
    ~CVarRegistry();

    CVarRegistry(const CVarRegistry&) = delete;
    CVarRegistry& operator=(const CVarRegistry&) = delete;
    CVarRegistry(CVarRegistry&&) noexcept;
    CVarRegistry& operator=(CVarRegistry&&) noexcept;

    [[nodiscard]] std::expected<void, Error> registerBool(
        std::string_view name,
        bool defaultValue,
        std::string_view description = {},
        CVarFlags flags = CVarFlags::None);

    [[nodiscard]] std::expected<void, Error> registerInt(
        std::string_view name,
        std::int32_t defaultValue,
        std::int32_t minValue,
        std::int32_t maxValue,
        std::string_view description = {},
        CVarFlags flags = CVarFlags::None);

    [[nodiscard]] std::expected<void, Error> registerFloat(
        std::string_view name,
        float defaultValue,
        float minValue,
        float maxValue,
        std::string_view description = {},
        CVarFlags flags = CVarFlags::None);

    [[nodiscard]] std::expected<void, Error> registerString(
        std::string_view name,
        std::string defaultValue,
        std::string_view description = {},
        CVarFlags flags = CVarFlags::None);

    [[nodiscard]] std::expected<bool, Error> getBool(std::string_view name) const;
    [[nodiscard]] std::expected<std::int32_t, Error> getInt(std::string_view name) const;
    [[nodiscard]] std::expected<float, Error> getFloat(std::string_view name) const;
    [[nodiscard]] std::expected<std::string, Error> getString(std::string_view name) const;

    [[nodiscard]] std::expected<void, Error> setBool(std::string_view name, bool value);
    [[nodiscard]] std::expected<void, Error> setInt(std::string_view name, std::int32_t value);
    [[nodiscard]] std::expected<void, Error> setFloat(std::string_view name, float value);
    [[nodiscard]] std::expected<void, Error> setString(std::string_view name, std::string value);
    [[nodiscard]] std::expected<void, Error> reset(std::string_view name);

    [[nodiscard]] std::uint64_t revision() const noexcept;
    void forEach(const std::function<void(const CVarInfo&)>& visitor) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::core

AR_ENABLE_BITMASK_OPERATORS(ar::core::CVarFlags)
