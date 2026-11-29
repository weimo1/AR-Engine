#pragma once

namespace ar::rhi::detail {

// Internal RHI access gate: only translation units under engine/rhi/src/vulkan/ (and internal
// white-box tests that explicitly include this private header) may unwrap opaque Impl pointers.
// Public callers (ar_render, ar_runtime, examples) cannot call impl() at compile time.
struct RhiAccess {
    template <typename T> [[nodiscard]] static auto& impl(T& object) noexcept {
        return object.impl();
    }

    template <typename T> [[nodiscard]] static const auto& impl(const T& object) noexcept {
        return object.impl();
    }
};

} // namespace ar::rhi::detail
