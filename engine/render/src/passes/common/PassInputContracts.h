#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Types.h"

namespace ar::render {

[[nodiscard]] core::Error makeContractError(
    std::string_view passName,
    std::string_view fieldName,
    std::string_view expected,
    std::string_view actual);

[[nodiscard]] std::expected<void, core::Error>
requireNonEmptyExtent(std::string_view passName, std::string_view fieldName, rhi::Extent2D extent);

[[nodiscard]] std::expected<void, core::Error>
requireFinite(std::string_view passName, std::string_view fieldName, float value);

[[nodiscard]] std::expected<void, core::Error>
requireNonNegativeFinite(std::string_view passName, std::string_view fieldName, float value);

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireImage2D(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    rhi::Format expectedFormat,
    std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
    bool requireSingleMip = true);

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireDepth2DArray(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    std::uint32_t minArrayLayers = 1u,
    std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
    bool requireSingleMip = true);

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireColor2D(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture,
    std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
    bool requireSingleMip = true);

[[nodiscard]] std::expected<RgTextureDesc, core::Error> requireColorCube(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgTexture texture);

[[nodiscard]] std::expected<std::uint64_t, core::Error> requireBufferBytes(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t minBytes);

[[nodiscard]] std::expected<std::uint64_t, core::Error> requireBufferElementsRaw(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t elementCount,
    std::uint64_t elementBytes);

template <typename T>
[[nodiscard]] std::expected<std::uint64_t, core::Error> requireBufferElements(
    const RenderGraph& graph,
    std::string_view passName,
    std::string_view fieldName,
    RgBuffer buffer,
    std::uint64_t elementCount = 1u) {
    return requireBufferElementsRaw(graph, passName, fieldName, buffer, elementCount, sizeof(T));
}

struct Image2DRequirement {
    rhi::Format format = rhi::Format::Undefined;
    std::optional<rhi::Extent2D> extent{};
    bool requireSingleMip = true;
};

// Lightweight short-circuiting validator for multi-input passes.
// Preserves the first validation error, skips subsequent checks once failed, and performs zero
// heap allocations on the success path.
class PassInputValidator {
public:
    PassInputValidator(const RenderGraph& graph, std::string_view passName) noexcept
        : m_graph(graph), m_passName(passName) {}

    [[nodiscard]] bool ok() const noexcept {
        return !m_error.has_value();
    }

    [[nodiscard]] std::expected<void, core::Error> finish() && {
        if (m_error) {
            return std::unexpected(std::move(*m_error));
        }
        return {};
    }

    PassInputValidator& nonEmptyExtent(std::string_view fieldName, rhi::Extent2D extent) {
        if (!m_error) {
            capture(requireNonEmptyExtent(m_passName, fieldName, extent));
        }
        return *this;
    }

    PassInputValidator& finite(std::string_view fieldName, float value) {
        if (!m_error) {
            capture(requireFinite(m_passName, fieldName, value));
        }
        return *this;
    }

    PassInputValidator& nonNegativeFinite(std::string_view fieldName, float value) {
        if (!m_error) {
            capture(requireNonNegativeFinite(m_passName, fieldName, value));
        }
        return *this;
    }

    PassInputValidator& image2D(
        std::string_view fieldName,
        RgTexture texture,
        const Image2DRequirement& req,
        RgTextureDesc* outDesc = nullptr) {
        return image2D(fieldName, texture, req.format, req.extent, req.requireSingleMip, outDesc);
    }

    PassInputValidator& image2D(
        std::string_view fieldName,
        RgTexture texture,
        rhi::Format expectedFormat,
        std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
        bool requireSingleMip = true,
        RgTextureDesc* outDesc = nullptr) {
        if (!m_error) {
            auto desc = requireImage2D(
                m_graph,
                m_passName,
                fieldName,
                texture,
                expectedFormat,
                expectedExtent,
                requireSingleMip);
            if (!desc) {
                m_error = std::move(desc.error());
            } else if (outDesc != nullptr) {
                *outDesc = *desc;
            }
        }
        return *this;
    }

    PassInputValidator& color2D(
        std::string_view fieldName,
        RgTexture texture,
        std::optional<rhi::Extent2D> expectedExtent = std::nullopt,
        bool requireSingleMip = true) {
        if (!m_error) {
            capture(requireColor2D(
                m_graph, m_passName, fieldName, texture, expectedExtent, requireSingleMip));
        }
        return *this;
    }

    PassInputValidator& colorCube(std::string_view fieldName, RgTexture texture) {
        if (!m_error) {
            capture(requireColorCube(m_graph, m_passName, fieldName, texture));
        }
        return *this;
    }

    PassInputValidator&
    bufferBytes(std::string_view fieldName, RgBuffer buffer, std::uint64_t minBytes) {
        if (!m_error) {
            capture(requireBufferBytes(m_graph, m_passName, fieldName, buffer, minBytes));
        }
        return *this;
    }

    template <typename T>
    PassInputValidator&
    bufferElements(std::string_view fieldName, RgBuffer buffer, std::uint64_t elementCount = 1u) {
        if (!m_error) {
            capture(requireBufferElements<T>(m_graph, m_passName, fieldName, buffer, elementCount));
        }
        return *this;
    }

    PassInputValidator& require(
        bool condition,
        std::string_view fieldName,
        std::string_view expected,
        std::string_view actual) {
        if (!m_error && !condition) {
            m_error = makeContractError(m_passName, fieldName, expected, actual);
        }
        return *this;
    }

private:
    template <typename T> void capture(std::expected<T, core::Error>&& res) {
        if (!res) {
            m_error = std::move(res.error());
        }
    }

    const RenderGraph& m_graph;
    std::string_view m_passName;
    std::optional<core::Error> m_error;
};

} // namespace ar::render
