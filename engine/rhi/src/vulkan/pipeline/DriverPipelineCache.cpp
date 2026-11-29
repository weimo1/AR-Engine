#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vulkan/pipeline/DriverPipelineCache.h"

#include <atomic>
#include <cstring>
#include <format>
#include <fstream>
#include <string>
#include <vector>

#include "core/Hash.h"
#include "vulkan/VulkanResult.h"

namespace ar::rhi::detail {

namespace {

std::atomic<std::uint64_t> gTempFileSeq{1u};

void emitCacheWarning(const VulkanDevice& vulkan, std::string message) noexcept {
    core::DiagnosticSession* diag = vulkan.diagnostics();
    if (diag == nullptr || !diag->enabled(core::LogLevel::Warning)) {
        return;
    }
    try {
        core::Event ev;
        ev.level = core::LogLevel::Warning;
        ev.module = "rhi";
        ev.eventId = "rhi.pipeline_cache.fallback";
        ev.message = std::move(message);
        ev.stage = core::ErrorStage::Capability;
        static_cast<void>(diag->emit(ev));
    } catch (...) {}
}

bool validateHeader(
    const DriverCacheHeader& hdr,
    const DeviceCaps& caps,
    std::size_t actualPayloadSize,
    std::uint64_t actualPayloadHash,
    std::string& outReason) {
    if (hdr.magic != std::array<char, 4>{'A', 'R', 'P', 'C'}) {
        outReason = "magic mismatch";
        return false;
    }
    if (hdr.schemaVersion != 1u) {
        outReason = std::format("unsupported schemaVersion {}", hdr.schemaVersion);
        return false;
    }
    if (hdr.bindingBackend != static_cast<std::uint32_t>(caps.bindingBackend)) {
        outReason = std::format(
            "bindingBackend mismatch (file={}, active={})",
            hdr.bindingBackend,
            static_cast<std::uint32_t>(caps.bindingBackend));
        return false;
    }
    if (hdr.vendorId != caps.vendorId || hdr.deviceId != caps.deviceId) {
        outReason = std::format(
            "GPU identity mismatch (file={:04x}:{:04x}, active={:04x}:{:04x})",
            hdr.vendorId,
            hdr.deviceId,
            caps.vendorId,
            caps.deviceId);
        return false;
    }
    if (hdr.driverVersion != caps.driverVersion) {
        outReason = std::format(
            "driverVersion mismatch (file={}, active={})", hdr.driverVersion, caps.driverVersion);
        return false;
    }
    if (hdr.pipelineCacheUuid != caps.pipelineCacheUuid) {
        outReason = "pipelineCacheUuid mismatch";
        return false;
    }
    if (hdr.payloadSize != static_cast<std::uint64_t>(actualPayloadSize)) {
        outReason = std::format(
            "payloadSize mismatch (header={}, file={})", hdr.payloadSize, actualPayloadSize);
        return false;
    }
    if (hdr.payloadHash64 != actualPayloadHash) {
        outReason = "payload hash checksum mismatch";
        return false;
    }
    return true;
}

bool atomicWriteCacheFile(
    const std::filesystem::path& dstPath,
    const DriverCacheHeader& header,
    std::span<const std::byte> payload) noexcept {
    try {
        std::error_code ec;
        if (dstPath.has_parent_path()) {
            std::filesystem::create_directories(dstPath.parent_path(), ec);
            if (ec) {
                return false;
            }
        }
        const std::uint64_t seq = gTempFileSeq.fetch_add(1u, std::memory_order_relaxed);
        const std::filesystem::path tmpPath =
            dstPath.parent_path() / std::format(
                                        "{}.{}.{}.tmp",
                                        dstPath.filename().string(),
                                        static_cast<std::uint64_t>(::GetCurrentProcessId()),
                                        seq);

        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out) {
                return false;
            }
            out.write(reinterpret_cast<const char*>(&header), sizeof(header));
            if (!payload.empty()) {
                out.write(
                    reinterpret_cast<const char*>(payload.data()),
                    static_cast<std::streamsize>(payload.size()));
            }
            out.flush();
            if (!out) {
                out.close();
                std::filesystem::remove(tmpPath, ec);
                return false;
            }
        }

        const std::wstring srcW = tmpPath.wstring();
        const std::wstring dstW = dstPath.wstring();
        if (::MoveFileExW(
                srcW.c_str(), dstW.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ==
            0) {
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

std::expected<std::unique_ptr<DriverPipelineCache>, core::Error> DriverPipelineCache::create(
    const VulkanDevice& vulkan, const std::filesystem::path& cacheDirectory) {
    auto instance = std::unique_ptr<DriverPipelineCache>(new DriverPipelineCache(vulkan));
    std::vector<std::byte> initialPayload;

    if (!cacheDirectory.empty()) {
        instance->m_status.persistenceEnabled = true;
        instance->m_filePath = cacheDirectory / kDriverPipelineCacheFilename;

        std::error_code ec;
        if (std::filesystem::is_regular_file(instance->m_filePath, ec) && !ec) {
            std::ifstream file(instance->m_filePath, std::ios::binary | std::ios::ate);
            if (!file) {
                instance->m_status.fellBackToEmpty = true;
                emitCacheWarning(
                    vulkan,
                    "unable to open persistent pipeline cache '" + instance->m_filePath.string() +
                        "'; falling back to empty VkPipelineCache");
            } else {
                const std::streamsize totalSize = file.tellg();
                if (totalSize < static_cast<std::streamsize>(sizeof(DriverCacheHeader))) {
                    instance->m_status.fellBackToEmpty = true;
                    emitCacheWarning(
                        vulkan,
                        std::format(
                            "persistent pipeline cache '{}' is truncated ({} bytes < 56B header); "
                            "falling back to empty VkPipelineCache",
                            instance->m_filePath.string(),
                            totalSize));
                } else {
                    file.seekg(0, std::ios::beg);
                    DriverCacheHeader header{};
                    const std::size_t payloadSize =
                        static_cast<std::size_t>(totalSize) - sizeof(DriverCacheHeader);
                    std::vector<std::byte> candidate(payloadSize);
                    bool readOk = static_cast<bool>(
                        file.read(reinterpret_cast<char*>(&header), sizeof(header)));
                    if (readOk && payloadSize > 0u) {
                        readOk = static_cast<bool>(file.read(
                            reinterpret_cast<char*>(candidate.data()),
                            static_cast<std::streamsize>(payloadSize)));
                    }
                    if (!readOk) {
                        instance->m_status.fellBackToEmpty = true;
                        emitCacheWarning(
                            vulkan,
                            "failed reading persistent pipeline cache '" +
                                instance->m_filePath.string() +
                                "'; falling back to empty VkPipelineCache");
                    } else {
                        const std::uint64_t actualHash = core::hashBytes(candidate);
                        std::string reason;
                        if (validateHeader(
                                header, vulkan.caps(), payloadSize, actualHash, reason)) {
                            initialPayload = std::move(candidate);
                            instance->m_status.loadedFromDisk = true;
                            instance->m_status.loadedPayloadBytes = initialPayload.size();
                        } else {
                            instance->m_status.fellBackToEmpty = true;
                            emitCacheWarning(
                                vulkan,
                                std::format(
                                    "persistent pipeline cache '{}' rejected ({}); falling back "
                                    "to empty VkPipelineCache",
                                    instance->m_filePath.string(),
                                    reason));
                        }
                    }
                }
            }
        }
    }

    const auto& tbl = vulkan.table();
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = initialPayload.size();
    ci.pInitialData = initialPayload.empty() ? nullptr : initialPayload.data();

    VkResult res = tbl.vkCreatePipelineCache(vulkan.vkDevice(), &ci, nullptr, &instance->m_cache);
    if (res != VK_SUCCESS && !initialPayload.empty()) {
        // Driver rejected the payload despite valid header -> fall back cleanly to an empty cache.
        instance->m_status.loadedFromDisk = false;
        instance->m_status.loadedPayloadBytes = 0u;
        instance->m_status.fellBackToEmpty = true;
        emitCacheWarning(
            vulkan,
            std::format(
                "vkCreatePipelineCache rejected cached payload ({}); falling back to empty "
                "VkPipelineCache",
                vkResultName(res)));
        ci.initialDataSize = 0u;
        ci.pInitialData = nullptr;
        res = tbl.vkCreatePipelineCache(vulkan.vkDevice(), &ci, nullptr, &instance->m_cache);
    }
    if (res != VK_SUCCESS) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "vkCreatePipelineCache failed: " + vkResultName(res),
                core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)}});
    }

    vulkan.setObjectName(
        VK_OBJECT_TYPE_PIPELINE_CACHE,
        reinterpret_cast<std::uint64_t>(instance->m_cache),
        "rhi.driverPipelineCache");
    return instance;
}

DriverPipelineCache::~DriverPipelineCache() {
    saveAndDestroy(false);
}

void DriverPipelineCache::saveAndDestroy(bool deviceLost) noexcept {
    if (m_closed) {
        return;
    }
    m_closed = true;

    if (deviceLost || m_vulkan == nullptr || m_vulkan->vkDevice() == VK_NULL_HANDLE ||
        m_cache == VK_NULL_HANDLE) {
        m_cache = VK_NULL_HANDLE;
        return;
    }

    const auto& tbl = m_vulkan->table();
    if (!m_filePath.empty() && tbl.vkGetPipelineCacheData != nullptr) {
        std::size_t dataSize = 0u;
        VkResult res =
            tbl.vkGetPipelineCacheData(m_vulkan->vkDevice(), m_cache, &dataSize, nullptr);
        if (res == VK_SUCCESS && dataSize > 0u) {
            std::vector<std::byte> payload(dataSize);
            res = tbl.vkGetPipelineCacheData(
                m_vulkan->vkDevice(), m_cache, &dataSize, payload.data());
            if (res == VK_SUCCESS || res == VK_INCOMPLETE) {
                payload.resize(dataSize);
                const DeviceCaps& caps = m_vulkan->caps();
                DriverCacheHeader header{};
                header.magic = {'A', 'R', 'P', 'C'};
                header.schemaVersion = 1u;
                header.bindingBackend = static_cast<std::uint32_t>(caps.bindingBackend);
                header.vendorId = caps.vendorId;
                header.deviceId = caps.deviceId;
                header.driverVersion = caps.driverVersion;
                header.pipelineCacheUuid = caps.pipelineCacheUuid;
                header.payloadSize = static_cast<std::uint64_t>(payload.size());
                header.payloadHash64 = core::hashBytes(payload);
                if (!atomicWriteCacheFile(m_filePath, header, payload)) {
                    emitCacheWarning(
                        *m_vulkan,
                        "failed writing persistent pipeline cache to '" + m_filePath.string() +
                            "' during Device::close()");
                }
            }
        }
    }

    if (tbl.vkDestroyPipelineCache != nullptr) {
        tbl.vkDestroyPipelineCache(m_vulkan->vkDevice(), m_cache, nullptr);
    }
    m_cache = VK_NULL_HANDLE;
}

} // namespace ar::rhi::detail
