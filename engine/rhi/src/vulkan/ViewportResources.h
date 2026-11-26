#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>

#include <volk.h>

#include "core/Error.h"
#include "resources/StaticSceneDraw.h"
#include "rhi/PresentationGraph.h"
#include "rhi/PresentationSpec.h"

namespace ar::rhi::detail {

// Owns one generation of per-frame-slot scene rendering attachments (depth, GBuffer, HDR, and
// optional offscreen ViewportColor) plus Set-mode descriptor pools/sets. Held via shared_ptr by
// Presentation (active/retired) and in-flight Frame slots so old generations remain alive until
// every referencing GPU submission has completed.
struct ViewportResources {
    struct Slot {
        StaticSceneDraw::Attachment depth{};
        std::array<StaticSceneDraw::Attachment, 3> gbuffer{};
        StaticSceneDraw::Attachment hdr{};
        StaticSceneDraw::Attachment viewportColor{};
        PresentationStates graphStates{};
        VkDescriptorSet directSet = VK_NULL_HANDLE;
        VkDescriptorSet displaySet = VK_NULL_HANDLE;
    };

    struct CreateParams {
        VkDevice device = VK_NULL_HANDLE;
        StaticSceneDraw* staticScene = nullptr;
        VkExtent2D extent{};
        const PresentationSpec* spec = nullptr;
        bool enableGBuffer = false;
        bool enableLighting = false;
        bool enableEnvironment = false;
        bool enableShadow = false;
        bool enableScreenshot = false;
        bool heapMode = false;
        bool createViewportColor = false;
        VkFormat viewportColorFormat = VK_FORMAT_UNDEFINED;
        VkDescriptorSetLayout lightingSetLayout = VK_NULL_HANDLE;
        VkDescriptorSetLayout displaySetLayout = VK_NULL_HANDLE;
        const std::array<StaticSceneDraw::Attachment, 2>* shadowDepth = nullptr;
        const std::array<StaticSceneDraw::UniformBuffer, 2>* lightingFrames = nullptr;
        const StaticSceneDraw::Environment* environment = nullptr;
        bool environmentReady = false;
        std::uint64_t generation = 0u;
    };

    ViewportResources() = default;
    ~ViewportResources();

    ViewportResources(const ViewportResources&) = delete;
    ViewportResources& operator=(const ViewportResources&) = delete;

    [[nodiscard]] static std::expected<std::shared_ptr<ViewportResources>, core::Error>
    create(const CreateParams& params);

    void writeEnvironmentDescriptors(const StaticSceneDraw::Environment& environment) const;
    void destroy() noexcept;

    VkDevice device = VK_NULL_HANDLE;
    StaticSceneDraw* staticScene = nullptr;
    VkExtent2D extent{};
    VkFormat viewportColorFormat = VK_FORMAT_UNDEFINED;
    std::uint64_t generation = 0u;
    bool hasViewportColor = false;
    bool heapMode = false;
    VkDescriptorPool lightingPool = VK_NULL_HANDLE;
    std::array<Slot, 2> slots{};
};

} // namespace ar::rhi::detail
