#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <type_traits>

#include "core/BitFlags.h"
#include "core/Error.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/Handles.h"
#include "rhi/Uploader.h"

namespace ar::rhi {

// Transfer-source-only typed slice backed by FrameStagingRing (TransferSrc usage only).
// Explicitly separated from FrameDataSlice<T> so staging memory can never be misbound as a UBO or
// SSBO; intended solely as a source range for copyBuffer / copyBufferToImage commands.
template <typename T>
    requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
struct StagedBufferSlice {
    BufferHandle stagingBuffer{};
    std::uint64_t offset = 0u;
    std::uint64_t size = sizeof(T);
    std::uint64_t frameIndex = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return stagingBuffer.valid() && size >= sizeof(T);
    }
};

// Shader-bindable typed per-frame data slice guaranteed to reference a validated UBO/SSBO buffer
// subrange. Device address and bindless BindingInfo are derived exclusively from BufferStore and
// BindingSystem rather than untrusted caller-supplied integers.
template <typename T>
    requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
struct FrameDataSlice {
    BufferHandle buffer{};
    std::uint64_t offset = 0u;
    std::uint64_t size = sizeof(T);
    std::uint64_t frameIndex = 0u;
    std::uint64_t deviceAddress = 0u;
    BufferUsage usage = BufferUsage::None;
    std::optional<BindingInfo> binding;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return buffer.valid() && size >= sizeof(T) &&
               core::hasAny(usage, BufferUsage::UniformBuffer | BufferUsage::StorageBuffer);
    }

    [[nodiscard]] constexpr bool hasBinding() const noexcept {
        return binding.has_value() && binding->valid();
    }

    [[nodiscard]] constexpr BufferView bufferView() const noexcept {
        return BufferView{buffer, offset, size};
    }
};

// Allocates aligned space in FrameStagingRing, writes `value`, flushes non-coherent staging memory,
// and returns a transfer-source-only StagedBufferSlice<T> (NOT shader-bindable).
template <typename T>
    requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
[[nodiscard]] inline std::expected<StagedBufferSlice<T>, core::Error> writeStagingSlice(
    BufferStore& buffers,
    FrameStagingRing& staging,
    const T& value,
    std::uint64_t frameIndex,
    std::uint64_t alignment = 16u) {
    auto alloc = staging.allocate(sizeof(T), alignment);
    if (!alloc) {
        return std::unexpected(std::move(alloc.error()));
    }
    std::memcpy(alloc->mapped.data(), &value, sizeof(T));
    if (auto flushed = buffers.flush(alloc->stagingBuffer, alloc->offset, sizeof(T)); !flushed) {
        return std::unexpected(std::move(flushed.error()));
    }
    return StagedBufferSlice<T>{alloc->stagingBuffer, alloc->offset, sizeof(T), frameIndex};
}

// Writes `value` directly into a host-mapped shader-bindable UBO/SSBO buffer (CpuToGpu), flushes
// non-coherent memory via BufferStore::write(), and derives deviceAddress authoritatively from
// BufferStore::info(). Rejects non-mapped or TransferSrc-only staging buffers.
template <typename T>
    requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
[[nodiscard]] inline std::expected<FrameDataSlice<T>, core::Error> writeFrameData(
    BufferStore& buffers,
    BufferHandle dstBuffer,
    std::uint64_t dstOffset,
    const T& value,
    std::uint64_t frameIndex) {
    const auto info = buffers.info(dstBuffer);
    if (!info.has_value()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "writeFrameData requires a live destination BufferHandle"});
    }
    if (!info->hostMapped) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "writeFrameData requires a host-mapped CpuToGpu UBO/SSBO buffer (use "
                "stageFrameData "
                "for DeviceLocal buffers)"});
    }
    const BufferUsage shaderUsage =
        info->usage & (BufferUsage::UniformBuffer | BufferUsage::StorageBuffer);
    if (shaderUsage == BufferUsage::None) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "writeFrameData destination buffer must include UniformBuffer or StorageBuffer "
                "usage"});
    }
    if (dstOffset > info->size || sizeof(T) > info->size - dstOffset) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "writeFrameData range exceeds destination buffer size"});
    }
    // BufferStore::write copies bytes AND flushes non-coherent allocations via vmaFlushAllocation.
    if (auto written = buffers.write(dstBuffer, dstOffset, std::as_bytes(std::span{&value, 1u}));
        !written) {
        return std::unexpected(std::move(written.error()));
    }

    FrameDataSlice<T> slice;
    slice.buffer = dstBuffer;
    slice.offset = dstOffset;
    slice.size = sizeof(T);
    slice.frameIndex = frameIndex;
    slice.deviceAddress = info->deviceAddress != 0u ? (info->deviceAddress + dstOffset) : 0u;
    slice.usage = shaderUsage;
    return slice;
}

// Stages a typed payload copy into a shader-bindable GPU UBO/SSBO buffer via FrameStagingRing,
// validating UniformBuffer/StorageBuffer + TransferDst usage and deriving deviceAddress
// authoritatively from BufferStore::info().
template <typename T>
    requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
[[nodiscard]] inline std::expected<FrameDataSlice<T>, core::Error> stageFrameData(
    const BufferStore& buffers,
    FrameStagingRing& staging,
    BufferHandle dstBuffer,
    std::uint64_t dstOffset,
    const T& value,
    std::uint64_t frameIndex) {
    const auto info = buffers.info(dstBuffer);
    if (!info.has_value()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "stageFrameData requires a live destination BufferHandle"});
    }
    const BufferUsage shaderUsage =
        info->usage & (BufferUsage::UniformBuffer | BufferUsage::StorageBuffer);
    if (shaderUsage == BufferUsage::None) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "stageFrameData destination buffer must include UniformBuffer or StorageBuffer "
                "usage"});
    }
    if (!core::hasAny(info->usage, BufferUsage::TransferDst)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "stageFrameData destination buffer must include TransferDst usage"});
    }
    if (dstOffset > info->size || sizeof(T) > info->size - dstOffset) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "stageFrameData range exceeds destination buffer size"});
    }
    if (auto staged =
            staging.stageBufferCopy(dstBuffer, dstOffset, std::as_bytes(std::span{&value, 1u}));
        !staged) {
        return std::unexpected(std::move(staged.error()));
    }

    FrameDataSlice<T> slice;
    slice.buffer = dstBuffer;
    slice.offset = dstOffset;
    slice.size = sizeof(T);
    slice.frameIndex = frameIndex;
    slice.deviceAddress = info->deviceAddress != 0u ? (info->deviceAddress + dstOffset) : 0u;
    slice.usage = shaderUsage;
    return slice;
}

// Registers a validated FrameDataSlice<T> in BindingSystem as a UniformBuffer descriptor and
// records the authoritative BindingInfo directly on the slice.
template <typename T>
    requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
[[nodiscard]] inline std::expected<BindingInfo, core::Error>
bindFrameDataUniform(BindingSystem& binding, FrameDataSlice<T>& slice) {
    if (!slice.valid() || !core::hasAny(slice.usage, BufferUsage::UniformBuffer)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "bindFrameDataUniform requires a valid FrameDataSlice with UniformBuffer usage"});
    }
    auto registered = binding.registerUniformBuffer(slice.buffer, slice.offset, slice.size);
    if (!registered) {
        return std::unexpected(std::move(registered.error()));
    }
    slice.binding = *registered;
    return *registered;
}

// Registers a validated FrameDataSlice<T> in BindingSystem as a StorageBuffer descriptor and
// records the authoritative BindingInfo directly on the slice.
template <typename T>
    requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
[[nodiscard]] inline std::expected<BindingInfo, core::Error>
bindFrameDataStorage(BindingSystem& binding, FrameDataSlice<T>& slice) {
    if (!slice.valid() || !core::hasAny(slice.usage, BufferUsage::StorageBuffer)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "bindFrameDataStorage requires a valid FrameDataSlice with StorageBuffer usage"});
    }
    auto registered = binding.registerStorageBuffer(slice.buffer, slice.offset, slice.size);
    if (!registered) {
        return std::unexpected(std::move(registered.error()));
    }
    slice.binding = *registered;
    return *registered;
}

} // namespace ar::rhi
