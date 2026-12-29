#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "core/CVar.h"
#include "render/View.h"

namespace ar::app {

enum class RenderConfigBaseline : std::uint8_t {
    Standard = 0u,
    Showcase = 1u,
};

enum class ConfigValueSource : std::uint8_t {
    FactoryDefault = 0u,
    SceneBaseline = 1u,
    ProjectIni = 2u,
    UserIni = 3u,
    SessionEdit = 4u,
};

[[nodiscard]] const char* configValueSourceLabel(ConfigValueSource source) noexcept;

struct RenderConfigKeyDescriptor {
    std::string_view key;
    std::string_view section;
    std::string_view description;
    bool isBool = false;
    bool isInt = false;
    bool isFloat = false;
    bool floatMinExclusive = false;
    bool hasMax = false;
    std::int32_t minInt = 0;
    std::int32_t maxInt = 0;
    float minFloat = 0.0F;
    float maxFloat = 0.0F;
};

inline constexpr std::size_t kRenderConfigKeyCount = 27u;

[[nodiscard]] const std::array<RenderConfigKeyDescriptor, kRenderConfigKeyCount>&
renderConfigKeyDescriptors() noexcept;

[[nodiscard]] const RenderConfigKeyDescriptor*
findRenderConfigDescriptor(std::string_view key) noexcept;

[[nodiscard]] bool isManagedShadowKey(std::string_view key) noexcept;
[[nodiscard]] bool isManagedHzbKey(std::string_view key) noexcept;

[[nodiscard]] render::PostProcessSettings
sceneBaselinePostProcess(RenderConfigBaseline baseline) noexcept;

[[nodiscard]] render::DirectionalShadowSettings
sceneBaselineShadow(RenderConfigBaseline baseline) noexcept;

[[nodiscard]] render::HzbSettings sceneBaselineHzb(RenderConfigBaseline baseline) noexcept;

[[nodiscard]] core::CVarValue
readManagedPostProcessField(const render::PostProcessSettings& pp, std::string_view key);

void writeManagedPostProcessField(
    render::PostProcessSettings& pp, std::string_view key, const core::CVarValue& value);

[[nodiscard]] core::CVarValue
readManagedShadowField(const render::DirectionalShadowSettings& shadow, std::string_view key);

void writeManagedShadowField(
    render::DirectionalShadowSettings& shadow, std::string_view key, const core::CVarValue& value);

[[nodiscard]] core::CVarValue
readManagedHzbField(const render::HzbSettings& hzb, std::string_view key);

void writeManagedHzbField(
    render::HzbSettings& hzb, std::string_view key, const core::CVarValue& value);

[[nodiscard]] bool cvarValuesEqual(const core::CVarValue& a, const core::CVarValue& b) noexcept;

[[nodiscard]] std::expected<void, std::string>
validateRenderConfigValue(const RenderConfigKeyDescriptor& desc, const core::CVarValue& value);

[[nodiscard]] std::expected<core::CVarValue, std::string>
parseRenderConfigValue(const RenderConfigKeyDescriptor& desc, std::string_view text);

[[nodiscard]] std::string formatRenderConfigValue(const core::CVarValue& value);

} // namespace ar::app
