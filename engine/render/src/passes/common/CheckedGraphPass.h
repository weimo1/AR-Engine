#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <type_traits>
#include <utility>

#include "core/Error.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"

namespace ar::render {

namespace detail {

[[nodiscard]] inline std::expected<std::uint16_t, core::Error>
finalizeCheckedPass(const RenderGraph& graph, RgName name, std::uint16_t passId, const char* kind) {
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    if (passId == kInvalidRgResourceId) {
        std::string message;
        if (!name.label.empty()) {
            message.append(name.label);
            message.push_back(' ');
        }
        message.append("failed to register ");
        message.append(kind);
        message.append(" pass in RenderGraph");
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                std::move(message)});
    }
    return passId;
}

} // namespace detail

template <typename PassData, typename SetupFn, typename RecordFn>
    requires std::is_default_constructible_v<PassData> &&
             std::is_invocable_v<SetupFn&, RasterPassBuilder&, PassData&> &&
             std::is_invocable_v<RecordFn&, RasterContext&, const PassData&>
[[nodiscard]] std::expected<std::uint16_t, core::Error> addCheckedRasterPass(
    RenderGraph& graph,
    RgName name,
    SetupFn&& setup,
    RecordFn&& record,
    RgPassFlags flags = RgPassFlags::None) {
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    const std::uint16_t passId = graph.addRasterPass<PassData>(
        name, std::forward<SetupFn>(setup), std::forward<RecordFn>(record), flags);
    return detail::finalizeCheckedPass(graph, name, passId, "raster");
}

template <typename PassData, typename SetupFn, typename RecordFn>
    requires std::is_default_constructible_v<PassData> &&
             std::is_invocable_v<SetupFn&, ComputePassBuilder&, PassData&> &&
             std::is_invocable_v<RecordFn&, ComputeContext&, const PassData&>
[[nodiscard]] std::expected<std::uint16_t, core::Error> addCheckedComputePass(
    RenderGraph& graph,
    RgName name,
    SetupFn&& setup,
    RecordFn&& record,
    RgPassFlags flags = RgPassFlags::None) {
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    const std::uint16_t passId = graph.addComputePass<PassData>(
        name, std::forward<SetupFn>(setup), std::forward<RecordFn>(record), flags);
    return detail::finalizeCheckedPass(graph, name, passId, "compute");
}

template <typename PassData, typename SetupFn, typename RecordFn>
    requires std::is_default_constructible_v<PassData> &&
             std::is_invocable_v<SetupFn&, TransferPassBuilder&, PassData&> &&
             std::is_invocable_v<RecordFn&, TransferContext&, const PassData&>
[[nodiscard]] std::expected<std::uint16_t, core::Error> addCheckedTransferPass(
    RenderGraph& graph,
    RgName name,
    SetupFn&& setup,
    RecordFn&& record,
    RgPassFlags flags = RgPassFlags::None) {
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    const std::uint16_t passId = graph.addTransferPass<PassData>(
        name, std::forward<SetupFn>(setup), std::forward<RecordFn>(record), flags);
    return detail::finalizeCheckedPass(graph, name, passId, "transfer");
}

} // namespace ar::render
