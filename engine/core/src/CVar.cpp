#include "core/CVar.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <utility>

namespace ar::core {

struct CVarRegistry::Impl {
    struct Entry {
        std::string description;
        CVarFlags flags = CVarFlags::None;
        CVarValue value{false};
        CVarValue defaultValue{false};
        std::int32_t minInt = 0;
        std::int32_t maxInt = 0;
        float minFloat = 0.0F;
        float maxFloat = 0.0F;
    };

    std::map<std::string, Entry, std::less<>> entries;
    std::uint64_t revision = 0u;
};

namespace {

Error makeCVarError(ErrorCategory category, std::string message) {
    return Error{category, ErrorStage::Validation, std::move(message), std::nullopt};
}

Error movedFromCVarError() {
    return makeCVarError(ErrorCategory::InvalidState, "CVarRegistry has been moved from");
}

} // namespace

CVarRegistry::CVarRegistry() : m_impl(std::make_unique<Impl>()) {}
CVarRegistry::~CVarRegistry() = default;
CVarRegistry::CVarRegistry(CVarRegistry&&) noexcept = default;
CVarRegistry& CVarRegistry::operator=(CVarRegistry&&) noexcept = default;

std::expected<void, Error> CVarRegistry::registerBool(
    std::string_view name, bool defaultValue, std::string_view description, CVarFlags flags) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    if (name.empty()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "CVar name is empty"));
    }
    if (m_impl->entries.find(name) != m_impl->entries.end()) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidState, "CVar already registered: " + std::string(name)));
    }
    Impl::Entry entry{};
    entry.description = std::string(description);
    entry.flags = flags;
    entry.value = defaultValue;
    entry.defaultValue = defaultValue;
    m_impl->entries.emplace(std::string(name), std::move(entry));
    return {};
}

std::expected<void, Error> CVarRegistry::registerInt(
    std::string_view name,
    std::int32_t defaultValue,
    std::int32_t minValue,
    std::int32_t maxValue,
    std::string_view description,
    CVarFlags flags) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    if (name.empty() || minValue > maxValue) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "invalid int CVar name or bounds"));
    }
    if (m_impl->entries.find(name) != m_impl->entries.end()) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidState, "CVar already registered: " + std::string(name)));
    }
    const std::int32_t clamped = std::clamp(defaultValue, minValue, maxValue);
    Impl::Entry entry{};
    entry.description = std::string(description);
    entry.flags = flags;
    entry.value = clamped;
    entry.defaultValue = clamped;
    entry.minInt = minValue;
    entry.maxInt = maxValue;
    m_impl->entries.emplace(std::string(name), std::move(entry));
    return {};
}

std::expected<void, Error> CVarRegistry::registerFloat(
    std::string_view name,
    float defaultValue,
    float minValue,
    float maxValue,
    std::string_view description,
    CVarFlags flags) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    if (name.empty() || !std::isfinite(defaultValue) || !std::isfinite(minValue) ||
        !std::isfinite(maxValue) || minValue > maxValue) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "invalid float CVar name or bounds"));
    }
    if (m_impl->entries.find(name) != m_impl->entries.end()) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidState, "CVar already registered: " + std::string(name)));
    }
    const float clamped = std::clamp(defaultValue, minValue, maxValue);
    Impl::Entry entry{};
    entry.description = std::string(description);
    entry.flags = flags;
    entry.value = clamped;
    entry.defaultValue = clamped;
    entry.minFloat = minValue;
    entry.maxFloat = maxValue;
    m_impl->entries.emplace(std::string(name), std::move(entry));
    return {};
}

std::expected<void, Error> CVarRegistry::registerString(
    std::string_view name,
    std::string defaultValue,
    std::string_view description,
    CVarFlags flags) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    if (name.empty()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "CVar name is empty"));
    }
    if (m_impl->entries.find(name) != m_impl->entries.end()) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidState, "CVar already registered: " + std::string(name)));
    }
    Impl::Entry entry{};
    entry.description = std::string(description);
    entry.flags = flags;
    entry.value = defaultValue;
    entry.defaultValue = std::move(defaultValue);
    m_impl->entries.emplace(std::string(name), std::move(entry));
    return {};
}

std::expected<bool, Error> CVarRegistry::getBool(std::string_view name) const {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    const auto* ptr = std::get_if<bool>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments,
            "CVar type mismatch (not bool): " + std::string(name)));
    }
    return *ptr;
}

std::expected<std::int32_t, Error> CVarRegistry::getInt(std::string_view name) const {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    const auto* ptr = std::get_if<std::int32_t>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments, "CVar type mismatch (not int): " + std::string(name)));
    }
    return *ptr;
}

std::expected<float, Error> CVarRegistry::getFloat(std::string_view name) const {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    const auto* ptr = std::get_if<float>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments,
            "CVar type mismatch (not float): " + std::string(name)));
    }
    return *ptr;
}

std::expected<std::string, Error> CVarRegistry::getString(std::string_view name) const {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    const auto* ptr = std::get_if<std::string>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments,
            "CVar type mismatch (not string): " + std::string(name)));
    }
    return *ptr;
}

std::expected<void, Error> CVarRegistry::setBool(std::string_view name, bool value) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    if (hasAny(it->second.flags, CVarFlags::ReadOnly)) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidState, "CVar is read-only: " + std::string(name)));
    }
    auto* ptr = std::get_if<bool>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments,
            "CVar type mismatch (not bool): " + std::string(name)));
    }
    if (*ptr != value) {
        *ptr = value;
        ++m_impl->revision;
    }
    return {};
}

std::expected<void, Error> CVarRegistry::setInt(std::string_view name, std::int32_t value) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    if (hasAny(it->second.flags, CVarFlags::ReadOnly)) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidState, "CVar is read-only: " + std::string(name)));
    }
    auto* ptr = std::get_if<std::int32_t>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments, "CVar type mismatch (not int): " + std::string(name)));
    }
    const std::int32_t clamped = std::clamp(value, it->second.minInt, it->second.maxInt);
    if (*ptr != clamped) {
        *ptr = clamped;
        ++m_impl->revision;
    }
    return {};
}

std::expected<void, Error> CVarRegistry::setFloat(std::string_view name, float value) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    if (!std::isfinite(value)) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "CVar float value must be finite"));
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    if (hasAny(it->second.flags, CVarFlags::ReadOnly)) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidState, "CVar is read-only: " + std::string(name)));
    }
    auto* ptr = std::get_if<float>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments,
            "CVar type mismatch (not float): " + std::string(name)));
    }
    const float clamped = std::clamp(value, it->second.minFloat, it->second.maxFloat);
    if (*ptr != clamped) {
        *ptr = clamped;
        ++m_impl->revision;
    }
    return {};
}

std::expected<void, Error> CVarRegistry::setString(std::string_view name, std::string value) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    if (hasAny(it->second.flags, CVarFlags::ReadOnly)) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidState, "CVar is read-only: " + std::string(name)));
    }
    auto* ptr = std::get_if<std::string>(&it->second.value);
    if (ptr == nullptr) {
        return std::unexpected(makeCVarError(
            ErrorCategory::InvalidArguments,
            "CVar type mismatch (not string): " + std::string(name)));
    }
    if (*ptr != value) {
        *ptr = std::move(value);
        ++m_impl->revision;
    }
    return {};
}

std::expected<void, Error> CVarRegistry::reset(std::string_view name) {
    if (m_impl == nullptr) {
        return std::unexpected(movedFromCVarError());
    }
    const auto it = m_impl->entries.find(name);
    if (it == m_impl->entries.end()) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidArguments, "unknown CVar: " + std::string(name)));
    }
    if (hasAny(it->second.flags, CVarFlags::ReadOnly)) {
        return std::unexpected(
            makeCVarError(ErrorCategory::InvalidState, "CVar is read-only: " + std::string(name)));
    }
    if (it->second.value != it->second.defaultValue) {
        it->second.value = it->second.defaultValue;
        ++m_impl->revision;
    }
    return {};
}

std::uint64_t CVarRegistry::revision() const noexcept {
    return m_impl != nullptr ? m_impl->revision : 0u;
}

void CVarRegistry::forEach(const std::function<void(const CVarInfo&)>& visitor) const {
    if (!visitor || m_impl == nullptr) {
        return;
    }
    for (const auto& [name, entry] : m_impl->entries) {
        visitor(CVarInfo{name, entry.description, entry.flags, entry.value, entry.defaultValue});
    }
}

} // namespace ar::core
