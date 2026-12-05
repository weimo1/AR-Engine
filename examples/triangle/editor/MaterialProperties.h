#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string_view>
#include <variant>

#include "runtime/SceneOutline.h"

namespace ar::app {

enum class MaterialField {
    BaseColor,
    Roughness,
};

enum class PropertyWidgetKind {
    ColorRgba,
    FloatSlider,
};

struct MaterialPropertyDesc {
    MaterialField field = MaterialField::Roughness;
    std::string_view key;
    std::string_view label;
    PropertyWidgetKind widget = PropertyWidgetKind::FloatSlider;
    float minValue = 0.F;
    float maxValue = 1.F;
    float step = 0.01F;
};

// Fixed C++23 property table for migrated material Inspector fields.
// Preserves the confirmed interactive roughness range [0.04, 1.0].
inline constexpr std::array<MaterialPropertyDesc, 2> kMaterialProperties{{
    MaterialPropertyDesc{
        MaterialField::BaseColor,
        "base_color",
        "Base Color",
        PropertyWidgetKind::ColorRgba,
        0.F,
        1.F,
        0.01F,
    },
    MaterialPropertyDesc{
        MaterialField::Roughness,
        "roughness",
        "Roughness",
        PropertyWidgetKind::FloatSlider,
        0.04F,
        1.F,
        0.01F,
    },
}};

using MaterialFieldValue = std::variant<float, std::array<float, 4>>;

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
    case MaterialField::Roughness:
        return params.roughnessFactor;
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
    case MaterialField::Roughness:
        if (const auto* scalar = std::get_if<float>(&value)) {
            params.roughnessFactor = *scalar;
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
    if (const auto* fa = std::get_if<float>(&a)) {
        return std::abs(*fa - std::get<float>(b)) <= kEps;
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
    switch (field) {
    case MaterialField::BaseColor: {
        const auto* color = std::get_if<std::array<float, 4>>(&value);
        if (color == nullptr) {
            return false;
        }
        return std::ranges::all_of(*color, [desc](float c) {
            return std::isfinite(c) && c >= desc->minValue && c <= desc->maxValue;
        });
    }
    case MaterialField::Roughness: {
        const auto* scalar = std::get_if<float>(&value);
        if (scalar == nullptr) {
            return false;
        }
        return std::isfinite(*scalar) && *scalar >= desc->minValue && *scalar <= desc->maxValue;
    }
    }
    return false;
}

} // namespace ar::app
