#include "render/Renderer.h"
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>
#include "FrameGpu.h"
#include "core/Memory.h"
namespace ar::render {
namespace {
std::unexpected<core::Error> stateError(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidState, core::ErrorStage::Validation, message});
}
bool finite(const glm::mat4& matrix) {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (!std::isfinite(matrix[c][r])) {
                return false;
            }
        }
    }
    return true;
}
} // namespace
struct Renderer::Impl {
    struct ViewBuffers {
        rhi::Device& device;
        rhi::BufferHandle frame{}, shadow{};
        explicit ViewBuffers(rhi::Device& owner) : device(owner) {}
        ~ViewBuffers() {
            if (frame.valid()) {
                static_cast<void>(device.buffers().destroy(frame));
            }
            if (shadow.valid()) {
                static_cast<void>(device.buffers().destroy(shadow));
            }
        }
    };
    struct Slot {
        core::FrameLinearArena arena;
        std::unique_ptr<rhi::CommandContext> command;
        std::vector<std::unique_ptr<ViewBuffers>> views;
        std::size_t usedViews = 0;
        rhi::SyncPoint submitted{};
    };
    rhi::Device& device;
    // Graph callbacks must die before their arenas. Member destruction follows reverse order.
    std::vector<std::unique_ptr<Slot>> slots;
    RenderGraph graph;
    TransientBindingCache bindings;
    std::array<std::unique_ptr<RenderPipeline>, rhi::kFormatCount> pipelines{};
    Slot* current = nullptr;
    std::uint64_t frameIndex = 0;
    bool active = false, closed = false;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    explicit Impl(rhi::Device& owner) : device(owner) {}
};
Renderer::Renderer(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}
Renderer::~Renderer() {
    // RHI retirement protects submitted records even if a queue wait fails.
    // Owner must keep Device alive through this destruction and close Device afterwards.
    static_cast<void>(close());
}
std::expected<std::unique_ptr<Renderer>, core::Error>
Renderer::create(rhi::Device& device, const std::filesystem::path& shaders) {
    if (device.isClosed()) {
        return stateError("Renderer requires a live Device");
    }
    if (auto loaded = device.shaders().loadManifest(shaders); !loaded) {
        return std::unexpected(loaded.error());
    }
    auto impl = std::make_unique<Impl>(device);
    for (std::uint32_t i = 0; i < device.frameClock().maxFramesInFlight(); ++i) {
        auto slot = std::make_unique<Impl::Slot>();
        auto command = device.createCommandContext();
        if (!command) {
            return std::unexpected(command.error());
        }
        slot->command = std::move(*command);
        impl->slots.push_back(std::move(slot));
    }
    return std::unique_ptr<Renderer>(new Renderer(std::move(impl)));
}
std::expected<void, core::Error> Renderer::prepareOutput(rhi::Format format) {
    if (m_impl->active || m_impl->closed) {
        return stateError("Renderer output preparation requires an idle live renderer");
    }
    const auto index = static_cast<std::size_t>(format);
    if (index >= m_impl->pipelines.size() || format == rhi::Format::Undefined) {
        return stateError("Renderer invalid output format");
    }
    if (m_impl->pipelines[index]) {
        return {};
    }
    auto pipeline = std::make_unique<RenderPipeline>();
    PassPrepareContext context(m_impl->device);
    if (auto ready = pipeline->prepare(context, format); !ready) {
        pipeline->release(m_impl->device.binding());
        return std::unexpected(ready.error());
    }
    m_impl->pipelines[index] = std::move(pipeline);
    return {};
}
std::expected<std::uint64_t, core::Error> Renderer::prepareFrame() {
    if (m_impl->active || m_impl->closed) {
        return stateError("Renderer frame already active or closed");
    }
    auto frame = m_impl->device.beginFrame();
    if (!frame) {
        return std::unexpected(frame.error());
    }
    m_impl->frameIndex = *frame;
    m_impl->current = m_impl->slots[m_impl->device.frameClock().currentFrameSlot()].get();
    auto& slot = *m_impl->current;
    slot.usedViews = 0;
    m_impl->graph.clear();
    slot.arena.reset();
    m_impl->graph.reset(slot.arena);
    m_impl->active = true;
    return *frame;
}
RenderGraph& Renderer::graph() noexcept {
    return m_impl->graph;
}
std::expected<RenderPipelineOutputs, core::Error>
Renderer::renderView(const ViewDesc& view, RenderPipelineInputs inputs) {
    if (!m_impl->active || m_impl->closed) {
        return stateError("Renderer requires an active frame");
    }
    const auto format = static_cast<std::size_t>(view.output.format);
    if (format >= m_impl->pipelines.size() || !m_impl->pipelines[format]) {
        return stateError("Renderer output format must be prepared before the frame");
    }
    const auto image = m_impl->device.images().info(view.output.image);
    if (!image || image->format != view.output.format || image->width != view.output.extent.width ||
        image->height != view.output.extent.height || !finite(view.camera.view) ||
        !finite(view.camera.proj) || !finite(view.camera.viewProj) ||
        !finite(view.camera.invViewProj) || !std::isfinite(view.camera.position.x) ||
        !std::isfinite(view.camera.position.y) || !std::isfinite(view.camera.position.z) ||
        !std::isfinite(view.config.exposureEV)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Renderer invalid output image or camera"});
    }
    auto& slot = *m_impl->current;
    if (slot.usedViews == slot.views.size()) {
        auto buffers = std::make_unique<Impl::ViewBuffers>(m_impl->device);
        auto frame = m_impl->device.buffers().create(
            {sizeof(gpu::FrameGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        if (!frame) {
            return std::unexpected(frame.error());
        }
        buffers->frame = *frame;
        auto shadow = m_impl->device.buffers().create(
            {sizeof(gpu::FrameGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        if (!shadow) {
            return std::unexpected(shadow.error());
        }
        buffers->shadow = *shadow;
        slot.views.push_back(std::move(buffers));
    }
    auto& buffers = *slot.views[slot.usedViews++];
    gpu::FrameGpu frame{};
    frame.view = view.camera.view;
    frame.proj = view.camera.proj;
    frame.viewProj = view.camera.viewProj;
    frame.invViewProj = view.camera.invViewProj;
    frame.cameraPosAndTime = glm::vec4(
        view.camera.position,
        std::chrono::duration<float>(std::chrono::steady_clock::now() - m_impl->start).count());
    frame.viewportAndInvExtent = {
        float(view.renderExtent.width),
        float(view.renderExtent.height),
        view.renderExtent.width ? 1.F / float(view.renderExtent.width) : 0.F,
        view.renderExtent.height ? 1.F / float(view.renderExtent.height) : 0.F};
    frame.nearFarAndFlags = {
        view.camera.nearPlane,
        view.camera.farPlane,
        view.camera.reverseZ ? 1.F : 0.F,
        view.config.exposureEV};
    frame.frameMeta = {
        static_cast<std::uint32_t>(m_impl->frameIndex),
        static_cast<std::uint32_t>(view.config.debugView),
        0,
        0};
    if (auto written =
            m_impl->device.buffers().write(buffers.frame, 0, std::as_bytes(std::span{&frame, 1u}));
        !written) {
        return std::unexpected(written.error());
    }
    const RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
    inputs.geometry.frame =
        m_impl->graph.importBuffer("FrameView", m_impl->device.buffers(), buffers.frame, host);
    if (view.config.enableShadows) {
        gpu::FrameGpu lightFrame{};
        std::memcpy(
            &lightFrame.viewProj,
            inputs.shadowView.lightViewProj.data(),
            sizeof(lightFrame.viewProj));
        if (auto written = m_impl->device.buffers().write(
                buffers.shadow, 0, std::as_bytes(std::span{&lightFrame, 1u}));
            !written) {
            return std::unexpected(written.error());
        }
        inputs.shadowFrame = m_impl->graph.importBuffer(
            "ShadowView", m_impl->device.buffers(), buffers.shadow, host);
    }
    auto output = m_impl->graph.importTexture(
        "ViewOutput", m_impl->device.images(), view.output.image, view.output.finalLayout);
    return m_impl->pipelines[format]->addToGraph(m_impl->graph, view, inputs, output);
}
std::expected<rhi::SyncPoint, core::Error> Renderer::endFrame(rhi::Swapchain* swapchain) {
    if (!m_impl->active || m_impl->closed) {
        return stateError("Renderer has no active frame");
    }
    if (auto compiled = m_impl->graph.compile(); !compiled) {
        cancelFrame();
        return std::unexpected(compiled.error());
    }
    auto submitted = m_impl->graph.executeAndSubmit(
        m_impl->device, *m_impl->current->command, m_impl->bindings, {}, swapchain);
    if (!submitted) {
        cancelFrame();
        return std::unexpected(submitted.error());
    }
    m_impl->current->submitted = *submitted;
    m_impl->device.endFrame(*submitted);
    m_impl->active = false;
    return *submitted;
}
void Renderer::cancelFrame() noexcept {
    if (m_impl->active) {
        m_impl->graph.clear();
        m_impl->device.endFrame({});
        m_impl->active = false;
    }
}
std::expected<void, core::Error> Renderer::close() {
    if (m_impl->closed) {
        return {};
    }
    cancelFrame();
    for (auto& slot : m_impl->slots) {
        if (slot->submitted.valid()) {
            if (auto waited = m_impl->device.queues().wait(slot->submitted); !waited) {
                return std::unexpected(waited.error());
            }
        }
    }
    m_impl->graph.clear();
    m_impl->bindings.clear(m_impl->device.binding());
    for (auto& pipeline : m_impl->pipelines) {
        if (pipeline) {
            pipeline->release(m_impl->device.binding());
            pipeline.reset();
        }
    }
    for (auto& slot : m_impl->slots) {
        slot->command.reset();
        slot->views.clear();
    }
    m_impl->closed = true;
    return {};
}
} // namespace ar::render
