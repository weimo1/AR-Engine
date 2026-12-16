#pragma once

#include <cstdint>
#include <expected>
#include <memory>

#include "core/Error.h"
#include "render/lighting/EnvironmentUpload.h"
#include "render/graph/RenderGraph.h"
#include "render/frame/RenderPipelineTypes.h"

namespace ar::rhi {
class Device;
} // namespace ar::rhi

namespace ar::render {

// Immutable GPU snapshot of baked IBL cubemaps, BRDF LUT, and optional dedicated skybox cubemap.
// Device is borrowed and must outlive this snapshot; upload failures leave prior snapshots intact.
class EnvironmentResources {
public:
    static std::expected<std::shared_ptr<EnvironmentResources>, core::Error>
    create(rhi::Device& device, const EnvironmentUpload& upload);
    ~EnvironmentResources();

    EnvironmentResources(const EnvironmentResources&) = delete;
    EnvironmentResources& operator=(const EnvironmentResources&) = delete;

    [[nodiscard]] std::uint32_t specularMipCount() const noexcept;
    [[nodiscard]] LightingEnvironmentInputs
    importLighting(RenderGraph& graph, float rotationRadians) const;
    [[nodiscard]] RgTexture importSkybox(RenderGraph& graph) const;

private:
    struct Impl;
    explicit EnvironmentResources(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::render
