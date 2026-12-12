#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string_view>
#include <variant>

#include "runtime/SceneOutline.h"

namespace ar::app {

enum class MaterialField {
    BaseColor,
    Metallic,
    Roughness,
    Emissive,
    NormalScale,
    OcclusionStrength,
    DoubleSided,
    AlphaMode,
    AlphaCutoff,
    UvScale,
    UvOffset,
};

enum class PropertyWidgetKind {
    ColorRgba,
    ColorRgbHdr,
    FloatSlider,
    BoolCheckbox,
    AlphaModeCombo,
    Vec2Drag,
};

struct MaterialPropertyDesc {
    MaterialField field = MaterialField::Roughness;
    std::string_view key;
    std::string_view label;
    PropertyWidgetKind widget = PropertyWidgetKind::FloatSlider;
    float minValue = 0.F;
    float maxValue = 1.F;
    float step = 0.01F;
    // Domain validation limits may be wider than UI slider bounds (e.g. normalScale [0, 4]).
    float domainMin = 0.F;
    float domainMax = 1.F;
};

// Complete fixed C++23 property table driving the Material Inspector.
// Preserves the confirmed interactive roughness range [0.04, 1.0].
inline constexpr std::array<MaterialPropertyDesc, 11> kMaterialProperties{{
    MaterialPropertyDesc{
        MaterialField::BaseColor,
        "base_color",
        "Base Color",
        PropertyWidgetKind::ColorRgba,
        0.F,
        1.F,
        0.01F,
        0.F,
        1.F,
    },
    MaterialPropertyDesc{
        MaterialField::Metallic,
        "metallic",
        "Metallic",
        PropertyWidgetKind::FloatSlider,
        0.F,
        1.F,
        0.01F,
        0.F,
        1.F,
    },
    MaterialPropertyDesc{
        MaterialField::Roughness,
        "roughness",
        "Roughness",
        PropertyWidgetKind::FloatSlider,
        0.04F,
        1.F,
        0.01F,
        0.04F,
        1.F,
    },
    MaterialPropertyDesc{
        MaterialField::Emissive,
        "emissive",
        "Emissive",
        PropertyWidgetKind::ColorRgbHdr,
        0.F,
        65504.F,
        0.05F,
        0.F,
        65504.F,
    },
    MaterialPropertyDesc{
        MaterialField::NormalScale,
        "normal_scale",
        "Normal Scale",
        PropertyWidgetKind::FloatSlider,
        0.F,
        2.F,
        0.01F,
        0.F,
        4.F,
    },
    MaterialPropertyDesc{
        MaterialField::OcclusionStrength,
        "occlusion_strength",
        "AO Strength",
        PropertyWidgetKind::FloatSlider,
        0.F,
        1.F,
        0.01F,
        0.F,
        1.F,
    },
    MaterialPropertyDesc{
        MaterialField::DoubleSided,
        "double_sided",
        "Double-Sided",
        PropertyWidgetKind::BoolCheckbox,
        0.F,
        1.F,
        1.F,
        0.F,
        1.F,
    },
    MaterialPropertyDesc{
        MaterialField::AlphaMode,
        "alpha_mode",
        "Alpha Mode",
        PropertyWidgetKind::AlphaModeCombo,
        0.F,
        1.F,
        1.F,
        0.F,
        1.F,
    },
    MaterialPropertyDesc{
        MaterialField::AlphaCutoff,
        "alpha_cutoff",
        "Alpha Cutoff",
        PropertyWidgetKind::FloatSlider,
        0.F,
        1.F,
        0.01F,
        0.F,
        std::numeric_limits<float>::max(),
    },
    MaterialPropertyDesc{
        MaterialField::UvScale,
        "uv_scale",
        "UV Scale",
        PropertyWidgetKind::Vec2Drag,
        0.05F,
        32.F,
        0.05F,
        0.001F,
        1024.F,
    },
    MaterialPropertyDesc{
        MaterialField::UvOffset,
        "uv_offset",
        "UV Offset",
        PropertyWidgetKind::Vec2Drag,
        -16.F,
        16.F,
        0.02F,
        -1024.F,
        1024.F,
    },
}};

using MaterialFieldValue = std::variant<
    bool,
    float,
    scene::AlphaMode,
    std::array<float, 2>,
    std::array<float, 3>,
    std::array<float, 4>>;

[[nodiscard]] constexpr const MaterialPropertyDesc*
findMaterialPropertyDesc(MaterialField field) noexcept {
    for (const auto& desc : kMaterialProperties) {
        if (desc.field == field) {
            return &desc;
        }
    }
    return nullptr;
}

[[nodiscard]] inline MaterialFieldValue
readMaterialField(const runtime::MaterialParameters& params, MaterialField field) noexcept {
    switch (field) {
    case MaterialField::BaseColor:
        return params.baseColorFactor;
    case MaterialField::Metallic:
        return params.metallicFactor;
    case MaterialField::Roughness:
        return params.roughnessFactor;
    case MaterialField::Emissive:
        return params.emissiveFactor;
    case MaterialField::NormalScale:
        return params.normalScale;
    case MaterialField::OcclusionStrength:
        return params.occlusionStrength;
    case MaterialField::DoubleSided:
        return params.doubleSided;
    case MaterialField::AlphaMode:
        return params.alphaMode;
    case MaterialField::AlphaCutoff:
        return params.alphaCutoff;
    case MaterialField::UvScale:
        return std::array<float, 2>{params.uvScaleOffset[0], params.uvScaleOffset[1]};
    case MaterialField::UvOffset:
        return std::array<float, 2>{params.uvScaleOffset[2], params.uvScaleOffset[3]};
    }
    return params.roughnessFactor;
}

[[nodiscard]] inline runtime::MaterialParameters writeMaterialField(
    runtime::MaterialParameters params,
    MaterialField field,
    const MaterialFieldValue& value) noexcept {
    switch (field) {
    case MaterialField::BaseColor:
        if (const auto* color = std::get_if<std::array<float, 4>>(&value)) {
            params.baseColorFactor = *color;
        }
        break;
    case MaterialField::Metallic:
        if (const auto* scalar = std::get_if<float>(&value)) {
            params.metallicFactor = *scalar;
        }
        break;
    case MaterialField::Roughness:
        if (const auto* scalar = std::get_if<float>(&value)) {
            params.roughnessFactor = *scalar;
        }
        break;
    case MaterialField::Emissive:
        if (const auto* color = std::get_if<std::array<float, 3>>(&value)) {
            params.emissiveFactor = *color;
        }
        break;
    case MaterialField::NormalScale:
        if (const auto* scalar = std::get_if<float>(&value)) {
            params.normalScale = *scalar;
        }
        break;
    case MaterialField::OcclusionStrength:
        if (const auto* scalar = std::get_if<float>(&value)) {
            params.occlusionStrength = *scalar;
        }
        break;
    case MaterialField::DoubleSided:
        if (const auto* flag = std::get_if<bool>(&value)) {
            params.doubleSided = *flag;
        }
        break;
    case MaterialField::AlphaMode:
        if (const auto* mode = std::get_if<scene::AlphaMode>(&value)) {
            params.alphaMode = *mode;
        }
        break;
    case MaterialField::AlphaCutoff:
        if (const auto* scalar = std::get_if<float>(&value)) {
            params.alphaCutoff = *scalar;
        }
        break;
    case MaterialField::UvScale:
        if (const auto* v2 = std::get_if<std::array<float, 2>>(&value)) {
            params.uvScaleOffset[0] = (*v2)[0];
            params.uvScaleOffset[1] = (*v2)[1];
        }
        break;
    case MaterialField::UvOffset:
        if (const auto* v2 = std::get_if<std::array<float, 2>>(&value)) {
            params.uvScaleOffset[2] = (*v2)[0];
            params.uvScaleOffset[3] = (*v2)[1];
        }
        break;
    }
    return params;
}

[[nodiscard]] inline bool
materialFieldEquals(const MaterialFieldValue& a, const MaterialFieldValue& b) noexcept {
    if (a.index() != b.index()) {
        return false;
    }
    constexpr float kEps = 1e-6F;
    if (const auto* ba = std::get_if<bool>(&a)) {
        return *ba == std::get<bool>(b);
    }
    if (const auto* fa = std::get_if<float>(&a)) {
        return std::abs(*fa - std::get<float>(b)) <= kEps;
    }
    if (const auto* ma = std::get_if<scene::AlphaMode>(&a)) {
        return *ma == std::get<scene::AlphaMode>(b);
    }
    if (const auto* v2a = std::get_if<std::array<float, 2>>(&a)) {
        const auto& v2b = std::get<std::array<float, 2>>(b);
        return std::abs((*v2a)[0] - v2b[0]) <= kEps && std::abs((*v2a)[1] - v2b[1]) <= kEps;
    }
    if (const auto* v3a = std::get_if<std::array<float, 3>>(&a)) {
        const auto& v3b = std::get<std::array<float, 3>>(b);
        return std::abs((*v3a)[0] - v3b[0]) <= kEps && std::abs((*v3a)[1] - v3b[1]) <= kEps &&
               std::abs((*v3a)[2] - v3b[2]) <= kEps;
    }
    if (const auto* ca = std::get_if<std::array<float, 4>>(&a)) {
        const auto& cb = std::get<std::array<float, 4>>(b);
        for (std::size_t i = 0u; i < 4u; ++i) {
            if (std::abs((*ca)[i] - cb[i]) > kEps) {
                return false;
            }
        }
        return true;
    }
    return false;
}

[[nodiscard]] inline bool
validateMaterialFieldValue(MaterialField field, const MaterialFieldValue& value) noexcept {
    const auto* desc = findMaterialPropertyDesc(field);
    if (desc == nullptr) {
        return false;
    }
    const auto inRange = [desc](float v) {
        return std::isfinite(v) && v >= desc->domainMin && v <= desc->domainMax;
    };
    switch (field) {
    case MaterialField::BaseColor: {
        const auto* color = std::get_if<std::array<float, 4>>(&value);
        return color != nullptr && std::ranges::all_of(*color, inRange);
    }
    case MaterialField::Emissive: {
        const auto* color = std::get_if<std::array<float, 3>>(&value);
        return color != nullptr && std::ranges::all_of(*color, inRange);
    }
    case MaterialField::Metallic:
    case MaterialField::Roughness:
    case MaterialField::NormalScale:
    case MaterialField::OcclusionStrength:
    case MaterialField::AlphaCutoff: {
        const auto* scalar = std::get_if<float>(&value);
        return scalar != nullptr && inRange(*scalar);
    }
    case MaterialField::DoubleSided:
        return std::holds_alternative<bool>(value);
    case MaterialField::AlphaMode: {
        const auto* mode = std::get_if<scene::AlphaMode>(&value);
        return mode != nullptr &&
               (*mode == scene::AlphaMode::Opaque || *mode == scene::AlphaMode::Mask ||
                *mode == scene::AlphaMode::Blend);
    }
    case MaterialField::UvScale: {
        const auto* v2 = std::get_if<std::array<float, 2>>(&value);
        return v2 != nullptr && std::ranges::all_of(*v2, inRange) && std::abs((*v2)[0]) > 1e-6F &&
               std::abs((*v2)[1]) > 1e-6F;
    }
    case MaterialField::UvOffset: {
        const auto* v2 = std::get_if<std::array<float, 2>>(&value);
        return v2 != nullptr && std::ranges::all_of(*v2, inRange);
    }
    }
    return false;
}

} // namespace ar::app
