#pragma once

#include <expected>

#include "core/Error.h"
#include "rhi/Binding.h"
#include "rhi/Pipeline.h"
#include "rhi/Shader.h"

namespace ar::rhi::detail {

// Validates reflected ShaderMeta against the active Global Bindless Set 0 contract, push-constant
// budget, stage compatibility, fragment attachment count, and vertex input attribute locations
// BEFORE any vkCreate*Pipelines call reaches the driver.
class ShaderValidator {
public:
    [[nodiscard]] static std::expected<void, core::Error>
    validateShaderBindings(const ShaderMeta& meta, const BindingSystem& binding);

    [[nodiscard]] static std::expected<void, core::Error>
    validateCompute(const ShaderMeta& computeMeta, const BindingSystem& binding);

    [[nodiscard]] static std::expected<void, core::Error> validateGraphics(
        const ShaderMeta& vertMeta,
        const ShaderMeta* fragMeta,
        const GraphicsPipelineDesc& desc,
        const BindingSystem& binding);
};

} // namespace ar::rhi::detail
