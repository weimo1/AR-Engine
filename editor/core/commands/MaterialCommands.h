#pragma once

#include "editor/core/CommandService.h"

#include <cstdint>
#include <string>

namespace ar::app {

class MaterialEditCmd final : public IMaterialCommand {
public:
    MaterialEditCmd(
        std::uint64_t sceneGeneration,
        std::uint64_t objectId,
        std::uint32_t materialId,
        runtime::MaterialEditScope scope,
        runtime::MaterialParameters before,
        runtime::MaterialParameters after,
        std::string label = "Edit Material",
        bool wasInstanceOverride = true);

    [[nodiscard]] std::string_view label() const noexcept override {
        return m_label;
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

    void onMaterialIdsRemapped(
        std::span<const std::pair<std::uint64_t, std::uint32_t>> remapped) noexcept override;

private:
    [[nodiscard]] std::expected<void, core::Error>
    executeMaterial(MaterialCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error> undoMaterial(MaterialCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error> applyParams(
        MaterialCommandView view,
        const runtime::MaterialParameters& params,
        runtime::MaterialEditScope scope);

    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    std::uint32_t m_materialId = 0u;
    runtime::MaterialEditScope m_scope = runtime::MaterialEditScope::SharedMaterial;
    runtime::MaterialParameters m_before{};
    runtime::MaterialParameters m_after{};
    std::string m_label;
    bool m_wasInstanceOverride = true;
};

// Complete semantic snapshot shared by Inspector drags and CPU regression tests.
[[nodiscard]] PreviewTransaction makeMaterialPreview(
    const runtime::MaterialSnapshot& initial,
    runtime::MaterialEditScope scope,
    const runtime::MaterialParameters& latest,
    std::string key,
    std::string label);

} // namespace ar::app
