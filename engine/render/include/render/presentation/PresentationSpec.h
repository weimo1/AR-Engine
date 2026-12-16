#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "render/frame/FrameOutput.h"
#include "render/scene/StaticRenderInput.h"
#include "render/View.h"

namespace ar::render {

enum class AttachmentFormat : std::uint32_t {
    Rgba8Unorm,
    Rgba16Sfloat,
    Rg8Unorm,
    D32Sfloat,
};

struct AttachmentProbeLayout {
    std::vector<std::array<float, 2>> normalizedCoords;
    std::uint32_t sampleStrideBytes = 0;
    // Offsets for: [0]=BaseColor, [1]=Normal, [2]=Material, [3]=Depth, [4]=Hdr, [5]=EmissiveAo.
    std::array<std::uint32_t, 6> attachmentByteOffsets{};
};

struct DisplayPushParams {
    float exposureEV = 0.F;
    bool swapchainIsSrgb = false;
    DebugViewMode viewMode = DebugViewMode::Final;
    float cameraNear = 0.1F;
    float cameraFar = 50.F;
};

struct DisplayPushData {
    std::array<std::byte, 24> bytes{};
    std::uint32_t size = 0;
};

using BuildDisplayPush = DisplayPushData (*)(const DisplayPushParams&) noexcept;

struct PresentationSpec {
    std::array<float, 4> clearColor{0.025F, 0.06F, 0.14F, 1.0F};
    AttachmentFormat depthFormat = AttachmentFormat::D32Sfloat;
    float depthClear = 0.F;
    bool depthReverseZ = true;
    std::array<AttachmentFormat, 4> gbufferFormats{
        AttachmentFormat::Rgba8Unorm,
        AttachmentFormat::Rgba16Sfloat,
        AttachmentFormat::Rg8Unorm,
        AttachmentFormat::Rgba16Sfloat};
    AttachmentFormat hdrFormat = AttachmentFormat::Rgba16Sfloat;
    float displayExposureEV = 0.F;
    BuildDisplayPush buildDisplayPush = nullptr;
    AttachmentProbeLayout probes{};
};

[[nodiscard]] AttachmentProbeLayout defaultGBufferProbeLayout();
[[nodiscard]] DisplayPushData packDisplayPushConstants(const DisplayPushParams& params) noexcept;
[[nodiscard]] PresentationSpec buildDeferredPresentationSpec(float exposureEV = 0.F);
[[nodiscard]] float halfToFloat(std::uint16_t bits) noexcept;
[[nodiscard]] std::vector<GBufferProbe> decodeGBufferProbes(
    const RawProbeCapture& raw,
    std::uint32_t width,
    std::uint32_t height,
    const StaticCamera* camera = nullptr);

} // namespace ar::render
