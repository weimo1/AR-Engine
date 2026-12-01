#pragma once
#include <memory>
#include "render/ScenePasses.h"
#include "render/StaticRenderInput.h"
namespace ar::render {
struct SceneGeometryViews {
    SceneGeometryInputs main{}, casters{};
};
// Transitional T77 immutable GPU scene snapshot (to be replaced by Phase 5a RenderWorld sub-pools).
// Device is borrowed; candidate upload failure cannot modify the previously published scene.
class SceneResources {
public:
    static std::expected<std::shared_ptr<SceneResources>, core::Error> create(
        rhi::Device& device,
        const StaticRenderInput& input,
        std::shared_ptr<const SceneResources> previous = {});
    ~SceneResources();
    [[nodiscard]] std::span<const gpu::InstanceGpu> instances(bool casters = false) const noexcept;
    [[nodiscard]] std::span<const std::uint64_t> objectIds() const noexcept;
    [[nodiscard]] SceneGeometryViews import(
        RenderGraph& graph,
        std::span<const SceneDrawCommand> mainDraws,
        std::span<const SceneDrawCommand> shadowDraws,
        std::uint32_t capacity) const;

private:
    struct Impl;
    explicit SceneResources(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::render
