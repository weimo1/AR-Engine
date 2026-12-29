#include "editor/app/config/RenderConfigSchema.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>

namespace ar::app {
namespace {

const std::array<RenderConfigKeyDescriptor, kRenderConfigKeyCount> kDescriptors = {{
    {"r.bloom.enabled",
     "Bloom",
     "Enable HDR multi-mip bloom pass (bool).",
     true,
     false,
     false,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.bloom.threshold",
     "Bloom",
     "HDR luminance threshold for bloom extraction (float, finite, >= 0).",
     false,
     false,
     true,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.bloom.intensity",
     "Bloom",
     "Additive bloom contribution strength (float, finite, >= 0).",
     false,
     false,
     true,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.bloom.knee",
     "Bloom",
     "Soft threshold knee width (float, [0, 1]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     1.0F},
    {"r.bloom.mipCount",
     "Bloom",
     "Number of bloom downsample/upsample mip levels (int, [1, 8]).",
     false,
     true,
     false,
     false,
     true,
     1,
     8,
     0.0F,
     0.0F},
    {"r.fxaa.enabled",
     "FXAA",
     "Enable post-tonemap FXAA edge antialiasing (bool, legacy fallback when r.aa.mode is unset).",
     true,
     false,
     false,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.aa.mode",
     "AntiAliasing",
     "Anti-aliasing mode (0 = Off, 1 = FXAA, 2 = Native TAA; overrides legacy r.fxaa.enabled).",
     false,
     true,
     false,
     false,
     true,
     0,
     2,
     0.0F,
     0.0F},
    {"r.gtao.enabled",
     "GTAO",
     "Enable spatial GTAO screen-space ambient occlusion (bool).",
     true,
     false,
     false,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.gtao.radiusMeters",
     "GTAO",
     "World-space GTAO sampling radius in meters (float, (0, 16]).",
     false,
     false,
     true,
     true,
     true,
     0,
     0,
     0.0F,
     16.0F},
    {"r.gtao.strength",
     "GTAO",
     "GTAO occlusion intensity multiplier (float, [0, 4]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     4.0F},
    {"r.gtao.falloff",
     "GTAO",
     "GTAO distance falloff ratio (float, [0, 1]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     1.0F},
    {"r.gtao.depthMips",
     "GTAO",
     "Use a prefiltered view-depth pyramid for GTAO samples.",
     true,
     false,
     false,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.gtao.sampling",
     "GTAO",
     "Sampling budget (0 = 4x4 per side, 1 = 3x3, 2 = 2x4).",
     false,
     true,
     false,
     false,
     true,
     0,
     2,
     0.0F,
     0.0F},
    {"r.tonemap.mode",
     "ToneMapping",
     "Tone mapping operator (0 = ACES, 1 = AgX, 2 = Reinhard, 3 = Khronos PBR Neutral).",
     false,
     true,
     false,
     false,
     true,
     0,
     3,
     0.0F,
     0.0F},
    {"r.shadow.mode",
     "Shadow",
     "Directional shadow mode (0 = Off, 1 = Single, 2 = 4-Cascade CSM).",
     false,
     true,
     false,
     false,
     true,
     0,
     2,
     0.0F,
     0.0F},
    {"r.shadow.splitMode",
     "Shadow",
     "CSM split distribution mode (0 = Fixed Practical Split, 1 = Adaptive Range SDSM).",
     false,
     true,
     false,
     false,
     true,
     0,
     1,
     0.0F,
     0.0F},
    {"r.shadow.adaptivePadding",
     "Shadow",
     "Adaptive range relative depth padding fraction (float, [0, 0.5]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     0.5F},
    {"r.shadow.adaptiveShrinkRate",
     "Shadow",
     "Adaptive range maximum per-frame shrink ratio after hysteresis (float, [0.001, 1.0]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.001F,
     1.0F},
    {"r.shadow.adaptiveHysteresis",
     "Shadow",
     "Adaptive range hysteresis hold frames before shrinking (int, [0, 60]).",
     false,
     true,
     false,
     false,
     true,
     0,
     60,
     0.0F,
     0.0F},
    {"r.shadow.resolution",
     "Shadow",
     "Directional shadow map resolution per layer in texels (int, [64, 4096]).",
     false,
     true,
     false,
     false,
     true,
     64,
     4096,
     0.0F,
     0.0F},
    {"r.shadow.distance",
     "Shadow",
     "Maximum CSM shadow coverage distance in world meters (float, (0, 10000]).",
     false,
     false,
     true,
     true,
     true,
     0,
     0,
     0.0F,
     10000.0F},
    {"r.shadow.splitLambda",
     "Shadow",
     "CSM practical split blend factor between uniform and logarithmic (float, [0, 1]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     1.0F},
    {"r.shadow.cascadeBlend",
     "Shadow",
     "CSM inter-cascade transition blend fraction (float, [0, 0.5]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     0.5F},
    {"r.shadow.normalBias",
     "Shadow",
     "CSM per-cascade normal offset bias in shadow texels (float, [0, 16]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     16.0F},
    {"r.shadow.depthBias",
     "Shadow",
     "Directional shadow receiver depth bias (float, [0, 0.05]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     0.05F},
    {"r.shadow.pcfRadius",
     "Shadow",
     "Directional shadow 3x3 PCF filter radius in texels (float, [0, 8]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     8.0F},
    {"r.occlusion.mode",
     "Occlusion",
     "Main-view occlusion culling mode (0 = FrustumOnly, 1 = DepthPrepass, 2 = HzbCurrentFrame, "
     "3 = HzbTwoPass).",
     false,
     true,
     false,
     false,
     true,
     0,
     3,
     0.0F,
     0.0F},
}};

} // namespace

const char* configValueSourceLabel(ConfigValueSource source) noexcept {
    switch (source) {
    case ConfigValueSource::FactoryDefault:
        return "Default";
    case ConfigValueSource::SceneBaseline:
        return "Scene";
    case ConfigValueSource::ProjectIni:
        return "Project";
    case ConfigValueSource::UserIni:
        return "User";
    case ConfigValueSource::SessionEdit:
        return "Unsaved";
    }
    return "Default";
}

const std::array<RenderConfigKeyDescriptor, kRenderConfigKeyCount>&
renderConfigKeyDescriptors() noexcept {
    return kDescriptors;
}

const RenderConfigKeyDescriptor* findRenderConfigDescriptor(std::string_view key) noexcept {
    for (const auto& desc : kDescriptors) {
        if (desc.key == key) {
            return &desc;
        }
    }
    return nullptr;
}

bool isManagedShadowKey(std::string_view key) noexcept {
    return key.starts_with("r.shadow.");
}

bool isManagedHzbKey(std::string_view key) noexcept {
    return key.starts_with("r.occlusion.");
}

render::PostProcessSettings sceneBaselinePostProcess(RenderConfigBaseline baseline) noexcept {
    render::PostProcessSettings pp{};
    if (baseline == RenderConfigBaseline::Showcase) {
        pp.bloom.enabled = true;
        pp.bloom.threshold = 1.25F;
        pp.bloom.intensity = 0.22F;
        pp.bloom.knee = 0.5F;
        pp.bloom.mipCount = 5u;
        pp.fxaa.enabled = true;
        pp.toneMapping.mode = render::ToneMapMode::ACES;
    }
    return pp;
}

render::DirectionalShadowSettings sceneBaselineShadow(RenderConfigBaseline /*baseline*/) noexcept {
    return render::DirectionalShadowSettings{};
}

render::HzbSettings sceneBaselineHzb(RenderConfigBaseline /*baseline*/) noexcept {
    return render::HzbSettings{};
}

core::CVarValue
readManagedPostProcessField(const render::PostProcessSettings& pp, std::string_view key) {
    if (key == "r.bloom.enabled") {
        return pp.bloom.enabled;
    }
    if (key == "r.bloom.threshold") {
        return pp.bloom.threshold;
    }
    if (key == "r.bloom.intensity") {
        return pp.bloom.intensity;
    }
    if (key == "r.bloom.knee") {
        return pp.bloom.knee;
    }
    if (key == "r.bloom.mipCount") {
        return static_cast<std::int32_t>(pp.bloom.mipCount);
    }
    if (key == "r.fxaa.enabled") {
        return pp.fxaa.enabled;
    }
    if (key == "r.aa.mode") {
        return static_cast<std::int32_t>(pp.resolvedAntiAliasingMode());
    }
    if (key == "r.gtao.enabled") {
        return pp.gtao.enabled;
    }
    if (key == "r.gtao.radiusMeters") {
        return pp.gtao.radiusMeters;
    }
    if (key == "r.gtao.strength") {
        return pp.gtao.strength;
    }
    if (key == "r.gtao.depthMips") {
        return pp.gtao.depthMips;
    }
    if (key == "r.gtao.sampling") {
        return static_cast<std::int32_t>(pp.gtao.sampling);
    }
    if (key == "r.tonemap.mode") {
        return static_cast<std::int32_t>(pp.toneMapping.mode);
    }
    return pp.gtao.falloff;
}

void writeManagedPostProcessField(
    render::PostProcessSettings& pp, std::string_view key, const core::CVarValue& value) {
    if (key == "r.bloom.enabled") {
        pp.bloom.enabled = std::get<bool>(value);
    } else if (key == "r.bloom.threshold") {
        pp.bloom.threshold = std::get<float>(value);
    } else if (key == "r.bloom.intensity") {
        pp.bloom.intensity = std::get<float>(value);
    } else if (key == "r.bloom.knee") {
        pp.bloom.knee = std::get<float>(value);
    } else if (key == "r.bloom.mipCount") {
        pp.bloom.mipCount = static_cast<std::uint32_t>(std::get<std::int32_t>(value));
    } else if (key == "r.fxaa.enabled") {
        pp.fxaa.enabled = std::get<bool>(value);
    } else if (key == "r.aa.mode") {
        const auto mode = static_cast<render::AntiAliasingMode>(std::get<std::int32_t>(value));
        pp.aaMode = mode;
        pp.fxaa.enabled = (mode == render::AntiAliasingMode::Fxaa);
    } else if (key == "r.gtao.enabled") {
        pp.gtao.enabled = std::get<bool>(value);
    } else if (key == "r.gtao.radiusMeters") {
        pp.gtao.radiusMeters = std::get<float>(value);
    } else if (key == "r.gtao.strength") {
        pp.gtao.strength = std::get<float>(value);
    } else if (key == "r.gtao.falloff") {
        pp.gtao.falloff = std::get<float>(value);
    } else if (key == "r.gtao.depthMips") {
        pp.gtao.depthMips = std::get<bool>(value);
    } else if (key == "r.gtao.sampling") {
        pp.gtao.sampling = static_cast<render::GtaoSampling>(std::get<std::int32_t>(value));
    } else if (key == "r.tonemap.mode") {
        pp.toneMapping.mode = static_cast<render::ToneMapMode>(std::get<std::int32_t>(value));
    }
}

core::CVarValue
readManagedShadowField(const render::DirectionalShadowSettings& shadow, std::string_view key) {
    if (key == "r.shadow.mode") {
        return static_cast<std::int32_t>(shadow.mode);
    }
    if (key == "r.shadow.splitMode") {
        return static_cast<std::int32_t>(shadow.splitMode);
    }
    if (key == "r.shadow.adaptivePadding") {
        return shadow.adaptiveRangePadding;
    }
    if (key == "r.shadow.adaptiveShrinkRate") {
        return shadow.adaptiveShrinkRate;
    }
    if (key == "r.shadow.adaptiveHysteresis") {
        return static_cast<std::int32_t>(shadow.adaptiveHysteresisFrames);
    }
    if (key == "r.shadow.resolution") {
        return static_cast<std::int32_t>(shadow.resolution);
    }
    if (key == "r.shadow.distance") {
        return shadow.maxDistance;
    }
    if (key == "r.shadow.splitLambda") {
        return shadow.splitLambda;
    }
    if (key == "r.shadow.cascadeBlend") {
        return shadow.cascadeBlendFraction;
    }
    if (key == "r.shadow.normalBias") {
        return shadow.csmNormalBiasTexels;
    }
    if (key == "r.shadow.depthBias") {
        return shadow.depthBias;
    }
    return shadow.pcfRadiusTexels;
}

void writeManagedShadowField(
    render::DirectionalShadowSettings& shadow, std::string_view key, const core::CVarValue& value) {
    if (key == "r.shadow.mode") {
        shadow.mode = static_cast<render::DirectionalShadowMode>(std::get<std::int32_t>(value));
    } else if (key == "r.shadow.splitMode") {
        shadow.splitMode = static_cast<render::ShadowSplitMode>(std::get<std::int32_t>(value));
    } else if (key == "r.shadow.adaptivePadding") {
        shadow.adaptiveRangePadding = std::get<float>(value);
    } else if (key == "r.shadow.adaptiveShrinkRate") {
        shadow.adaptiveShrinkRate = std::get<float>(value);
    } else if (key == "r.shadow.adaptiveHysteresis") {
        shadow.adaptiveHysteresisFrames = static_cast<std::uint32_t>(std::get<std::int32_t>(value));
    } else if (key == "r.shadow.resolution") {
        shadow.resolution = static_cast<std::uint32_t>(std::get<std::int32_t>(value));
    } else if (key == "r.shadow.distance") {
        shadow.maxDistance = std::get<float>(value);
    } else if (key == "r.shadow.splitLambda") {
        shadow.splitLambda = std::get<float>(value);
    } else if (key == "r.shadow.cascadeBlend") {
        shadow.cascadeBlendFraction = std::get<float>(value);
    } else if (key == "r.shadow.normalBias") {
        shadow.csmNormalBiasTexels = std::get<float>(value);
    } else if (key == "r.shadow.depthBias") {
        shadow.depthBias = std::get<float>(value);
    } else if (key == "r.shadow.pcfRadius") {
        shadow.pcfRadiusTexels = std::get<float>(value);
    }
}

core::CVarValue readManagedHzbField(const render::HzbSettings& hzb, std::string_view key) {
    if (key == "r.occlusion.mode") {
        return static_cast<std::int32_t>(hzb.cullingMode);
    }
    return static_cast<std::int32_t>(0);
}

void writeManagedHzbField(
    render::HzbSettings& hzb, std::string_view key, const core::CVarValue& value) {
    if (key == "r.occlusion.mode") {
        hzb.cullingMode = static_cast<render::OcclusionCullingMode>(std::get<std::int32_t>(value));
    }
}

bool cvarValuesEqual(const core::CVarValue& a, const core::CVarValue& b) noexcept {
    if (a.index() != b.index()) {
        return false;
    }
    if (const auto* fa = std::get_if<float>(&a)) {
        return *fa == std::get<float>(b);
    }
    return a == b;
}

std::expected<void, std::string>
validateRenderConfigValue(const RenderConfigKeyDescriptor& desc, const core::CVarValue& value) {
    if (desc.isBool) {
        if (!std::holds_alternative<bool>(value)) {
            return std::unexpected("expected bool value");
        }
        return {};
    }
    if (desc.isInt) {
        const auto* v = std::get_if<std::int32_t>(&value);
        if (!v) {
            return std::unexpected("expected int32 value");
        }
        if (*v < desc.minInt || (desc.hasMax && *v > desc.maxInt)) {
            return std::unexpected(
                "integer out of range [" + std::to_string(desc.minInt) + ", " +
                std::to_string(desc.maxInt) + "]");
        }
        return {};
    }
    const auto* v = std::get_if<float>(&value);
    if (!v || !std::isfinite(*v)) {
        return std::unexpected("float must be finite");
    }
    if (desc.floatMinExclusive ? !(*v > desc.minFloat) : !(*v >= desc.minFloat)) {
        return std::unexpected("float below minimum bound");
    }
    if (desc.hasMax && !(*v <= desc.maxFloat)) {
        return std::unexpected("float above maximum bound");
    }
    return {};
}

std::expected<core::CVarValue, std::string>
parseRenderConfigValue(const RenderConfigKeyDescriptor& desc, std::string_view text) {
    if (text.empty()) {
        return std::unexpected("empty value");
    }
    if (desc.isBool) {
        if (text == "true") {
            return core::CVarValue{true};
        }
        if (text == "false") {
            return core::CVarValue{false};
        }
        return std::unexpected("boolean must be 'true' or 'false'");
    }
    if (desc.isInt) {
        if (desc.key == "r.shadow.mode") {
            std::string lower;
            lower.reserve(text.size());
            for (unsigned char c : text) {
                lower.push_back(static_cast<char>(std::tolower(c)));
            }
            if (lower == "off") {
                return core::CVarValue{static_cast<std::int32_t>(0)};
            }
            if (lower == "single") {
                return core::CVarValue{static_cast<std::int32_t>(1)};
            }
            if (lower == "csm") {
                return core::CVarValue{static_cast<std::int32_t>(2)};
            }
        }
        if (desc.key == "r.shadow.splitMode") {
            std::string lower;
            lower.reserve(text.size());
            for (unsigned char c : text) {
                lower.push_back(static_cast<char>(std::tolower(c)));
            }
            if (lower == "fixed") {
                return core::CVarValue{static_cast<std::int32_t>(0)};
            }
            if (lower == "adaptive" || lower == "adaptiverange" || lower == "adaptive_range") {
                return core::CVarValue{static_cast<std::int32_t>(1)};
            }
        }
        std::int32_t parsed = 0;
        const char* begin = text.data();
        const char* end = text.data() + text.size();
        const auto [ptr, ec] = std::from_chars(begin, end, parsed);
        if (ec != std::errc{} || ptr != end) {
            return std::unexpected("invalid integer literal");
        }
        const core::CVarValue val{parsed};
        if (auto ok = validateRenderConfigValue(desc, val); !ok) {
            return std::unexpected(ok.error());
        }
        return val;
    }
    if (text.front() == '+' || text.front() == ' ' || text.front() == '\t') {
        return std::unexpected("invalid float literal");
    }
    float parsed = 0.0F;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, std::chars_format::general);
    if (ec != std::errc{} || ptr != end || !std::isfinite(parsed)) {
        return std::unexpected("invalid or non-finite float literal");
    }
    const core::CVarValue val{parsed};
    if (auto ok = validateRenderConfigValue(desc, val); !ok) {
        return std::unexpected(ok.error());
    }
    return val;
}

std::string formatRenderConfigValue(const core::CVarValue& value) {
    if (const auto* b = std::get_if<bool>(&value)) {
        return *b ? "true" : "false";
    }
    if (const auto* i = std::get_if<std::int32_t>(&value)) {
        return std::to_string(*i);
    }
    if (const auto* f = std::get_if<float>(&value)) {
        std::array<char, 64> buf{};
        const auto [ptr, ec] =
            std::to_chars(buf.data(), buf.data() + buf.size(), *f, std::chars_format::general);
        if (ec == std::errc{}) {
            return std::string(buf.data(), ptr);
        }
        return "0";
    }
    return std::get<std::string>(value);
}

} // namespace ar::app
