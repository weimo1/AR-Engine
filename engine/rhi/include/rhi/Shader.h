#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include "core/Error.h"
#include "core/Uuid.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

using ShaderId = core::NameId;

struct ShaderMeta {
    ShaderId id{};
    ShaderStage stage = ShaderStage::Vertex;
    std::uint64_t contentHash64 = 0u;
    std::uint32_t pushConstantBytes = 0u;
    std::uint32_t colorOutputCount = 0u;
    std::array<std::uint32_t, 3> localSize{1u, 1u, 1u};
    std::uint64_t interfaceHash64 = 0u;
    std::string entryPoint = "main";
};

// Device-owned SPIR-V shader module registry. Phase 3 extends this with manifest loading,
// build-time SPIR-V reflection validation, and transactional hot reload.
// Threading: device owner thread only.
class ShaderLibrary {
public:
    struct Impl;

    ~ShaderLibrary();

    ShaderLibrary(const ShaderLibrary&) = delete;
    ShaderLibrary& operator=(const ShaderLibrary&) = delete;
    ShaderLibrary(ShaderLibrary&&) = delete;
    ShaderLibrary& operator=(ShaderLibrary&&) = delete;

    [[nodiscard]] std::expected<ShaderHandle, core::Error>
    createFromSpirv(std::span<const std::uint32_t> spirv, const ShaderMeta& meta);

    [[nodiscard]] std::expected<ShaderHandle, core::Error>
    createFromFile(const std::filesystem::path& spvPath, const ShaderMeta& meta);

    [[nodiscard]] const ShaderMeta* findMeta(ShaderHandle handle) const noexcept;

    void destroy(ShaderHandle handle);

    [[nodiscard]] std::size_t liveCount() const noexcept;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

private:
    explicit ShaderLibrary(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
