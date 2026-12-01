#pragma once
#include <filesystem>
#include <memory>
#include "render/RenderPipeline.h"
namespace ar::render {
// Device is borrowed and must outlive this object. Close Renderer before closing Device.
class Renderer {
public:
    static std::expected<std::unique_ptr<Renderer>, core::Error>
    create(rhi::Device& device, const std::filesystem::path& shaderDirectory);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    // Cold preparation, outside an active frame; caches one composition per output format.
    [[nodiscard]] std::expected<void, core::Error> prepareOutput(rhi::Format format);
    [[nodiscard]] std::expected<std::uint64_t, core::Error> prepareFrame();
    // Extension point for resource imports and custom passes; valid until next prepareFrame.
    [[nodiscard]] RenderGraph& graph() noexcept;
    [[nodiscard]] std::expected<RenderPipelineOutputs, core::Error>
    renderView(const ViewDesc& view, RenderPipelineInputs inputs);
    [[nodiscard]] std::expected<rhi::SyncPoint, core::Error>
    endFrame(rhi::Swapchain* swapchain = nullptr);
    void cancelFrame() noexcept;
    [[nodiscard]] std::expected<void, core::Error> close();

private:
    struct Impl;
    explicit Renderer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::render
