#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/Error.h"
#include "core/Uuid.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

using ShaderId = core::NameId;

enum class ShaderBindingType : std::uint8_t {
    Unknown = 0u,
    Sampler,
    CombinedImageSampler,
    SampledImage,
    StorageImage,
    UniformTexelBuffer,
    StorageTexelBuffer,
    UniformBuffer,
    StorageBuffer,
    UniformBufferDynamic,
    StorageBufferDynamic,
    InputAttachment,
};

struct ShaderBindingDesc {
    std::uint32_t set = 0u;
    std::uint32_t binding = 0u;
    ShaderBindingType type = ShaderBindingType::Unknown;
    std::uint32_t count = 1u;
    bool runtimeArray = false;
    bool accessed = true;
    std::string name;

    bool operator==(const ShaderBindingDesc&) const noexcept = default;
};

struct ShaderVertexInputDesc {
    std::uint32_t location = 0u;
    std::uint32_t vkFormat = 0u;
    std::string name;

    bool operator==(const ShaderVertexInputDesc&) const noexcept = default;
};

struct ShaderMeta {
    ShaderId id{};
    std::string debugId;
    ShaderStage stage = ShaderStage::Vertex;
    std::uint64_t contentHash64 = 0u;
    std::uint32_t pushConstantBytes = 0u;
    std::uint32_t colorOutputCount = 0u;
    std::array<std::uint32_t, 3> localSize{1u, 1u, 1u};
    std::uint64_t interfaceHash64 = 0u;
    std::string entryPoint = "main";
    std::vector<ShaderBindingDesc> bindings;
    std::vector<ShaderVertexInputDesc> vertexInputs;
    std::vector<std::uint32_t> specConstantIds;
};

struct LoadedShaderSource {
    ShaderHandle handle{};
    std::string debugId;
    std::filesystem::path spvPath;
    std::filesystem::path metaPath;
};

// Device-owned SPIR-V shader module registry supporting manifest-driven lazy loading, build-time
// .armeta reflection parsing, and transactional reload coordination with PipelineCache.
// Threading: device owner thread only.
class ShaderLibrary {
public:
    struct Impl;

    ~ShaderLibrary();

    ShaderLibrary(const ShaderLibrary&) = delete;
    ShaderLibrary& operator=(const ShaderLibrary&) = delete;
    ShaderLibrary(ShaderLibrary&&) = delete;
    ShaderLibrary& operator=(ShaderLibrary&&) = delete;

    // Parses shader-manifest.json (accepts either a directory containing shader-manifest.json or a
    // direct manifest file path) and indexes entries for lazy getOrLoad().
    [[nodiscard]] std::expected<std::size_t, core::Error>
    loadManifest(const std::filesystem::path& shaderDirOrManifest);

    // Lazily loads, validates (.spv + .armeta), creates, and caches a shader module by ShaderId.
    [[nodiscard]] std::expected<ShaderHandle, core::Error> getOrLoad(ShaderId id);
    [[nodiscard]] std::expected<ShaderHandle, core::Error> getOrLoad(std::string_view idName);

    [[nodiscard]] bool hasManifestEntry(ShaderId id) const noexcept;
    [[nodiscard]] std::size_t manifestEntryCount() const noexcept;

    [[nodiscard]] static std::expected<ShaderMeta, core::Error>
    parseMetaFile(const std::filesystem::path& metaPath);

    [[nodiscard]] std::expected<ShaderHandle, core::Error>
    createFromSpirv(std::span<const std::uint32_t> spirv, const ShaderMeta& meta);

    [[nodiscard]] std::expected<ShaderHandle, core::Error>
    createFromFile(const std::filesystem::path& spvPath, const ShaderMeta& meta);

    [[nodiscard]] const ShaderMeta* findMeta(ShaderHandle handle) const noexcept;

    [[nodiscard]] std::vector<LoadedShaderSource> loadedSources() const;

    void destroy(ShaderHandle handle);

    [[nodiscard]] std::size_t liveCount() const noexcept;

private:
    friend struct detail::RhiAccess;

    explicit ShaderLibrary(std::unique_ptr<Impl> impl) noexcept;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
