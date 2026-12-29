#pragma once
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <cstdint>
#include <system_error>
#include <catch2/catch_test_macros.hpp>
#include "core/Diagnostics.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Device.h"

#include "FrameGpu.h"

namespace {
namespace core = ar::core;
namespace rhi = ar::rhi;
namespace render = ar::render;
namespace gpu = ar::gpu;
namespace fs = std::filesystem;
inline render::RgTextureDesc
makeColor2D(std::uint32_t w, std::uint32_t h, std::uint32_t mips = 1u) {
    render::RgTextureDesc d{};
    d.type = rhi::ImageType::Image2D;
    d.format = rhi::Format::Rgba16Float;
    d.width = w;
    d.height = h;
    d.mipLevels = mips;
    return d;
}

inline render::RgTextureDesc makeDepth2D(std::uint32_t w, std::uint32_t h) {
    render::RgTextureDesc d{};
    d.type = rhi::ImageType::Image2D;
    d.format = rhi::Format::D32Sfloat;
    d.width = w;
    d.height = h;
    return d;
}

inline fs::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0u;
    if (::_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0 && buffer != nullptr) {
        fs::path root(buffer);
        std::free(buffer);
        return root;
    }
#if defined(AR_DEFAULT_TEST_OUTPUT_ROOT)
    return fs::path(AR_DEFAULT_TEST_OUTPUT_ROOT);
#else
    return fs::current_path() / "build" / "test-output";
#endif
}

inline bool diagHasValidationError(const core::DiagnosticSession& diag) {
    const auto snapshot = diag.recentEntries(core::LogLevel::Error, 0u);
    for (const auto& entry : snapshot.entries) {
        if (entry.eventId == "rhi.validation.error") {
            return true;
        }
    }
    return false;
}

struct RgGpuHarness {
    std::string runId;
    fs::path dir;
    std::unique_ptr<core::DiagnosticSession> diag;
    std::unique_ptr<rhi::Device> device;

    static RgGpuHarness open(const std::string& runName, rhi::BindingBackendPreference pref) {
        RgGpuHarness h;
        h.runId = runName;
        h.dir = testOutputRoot() / "render-graph-v2" / runName;
        std::error_code ec;
        fs::remove_all(h.dir, ec);
        fs::create_directories(h.dir);

        core::DiagnosticConfig dcfg{};
        dcfg.outputRoot = h.dir;
        dcfg.runId = runName;
        dcfg.minLevel = core::LogLevel::Info;

        core::RunSummaryIdentity id{};
        id.buildId = "render-graph-v2";
        id.inputHash = "render-graph-v2";
        id.configuration = "Test";
        id.source.revision = "test";
        id.source.dirty = false;

        auto opened = core::DiagnosticSession::create(std::move(dcfg), std::move(id));
        REQUIRE(opened.has_value());
        h.diag = std::move(*opened);

        rhi::DeviceDesc desc{};
        desc.requestedApi = (pref == rhi::BindingBackendPreference::DescriptorSet13)
                                ? rhi::kApiVersion1_3
                                : rhi::kApiVersion1_4;
        desc.bindingBackend = pref;
        desc.maxFramesInFlight = 2u;
        desc.enableValidation = true;

        auto dev = rhi::Device::create(desc, *h.diag);
        REQUIRE(dev.has_value());
        h.device = std::move(*dev);
        return h;
    }

    void closeAndVerifyClean() {
        if (device != nullptr) {
            const rhi::CloseResult cr = device->close();
            CHECK(cr.closed);
            CHECK(cr.resourcesReleased);
            CHECK(cr.residualResources.empty());
            CHECK(cr.errors.empty());
            device.reset();
        }
        if (diag != nullptr) {
            CHECK_FALSE(diagHasValidationError(*diag));
            core::RunSummaryInput input{};
            input.runId = runId;
            input.identity.buildId = "render-graph-v2";
            input.identity.inputHash = "render-graph-v2";
            input.identity.configuration = "Test";
            input.identity.source.revision = "test";
            input.identity.source.dirty = false;
            const auto finished = diag->finish(input);
            CHECK(finished.diagnosticsComplete);
            diag.reset();
        }
    }
};

} // namespace
