#include "vulkan/pipeline/ShaderLibrary.h"

#include <cstring>
#include <fstream>
#include <vector>

#include "core/Hash.h"
#include "vulkan/VulkanResult.h"

namespace ar::rhi {

namespace {

constexpr std::uint32_t kSpirvMagic = 0x07230203u;

core::Error shaderError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

bool isSingleShaderStage(ShaderStage stage) noexcept {
    return stage == ShaderStage::Vertex || stage == ShaderStage::Fragment ||
           stage == ShaderStage::Compute;
}

} // namespace

std::unique_ptr<ShaderLibrary>
ShaderLibrary::Impl::create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue) {
    auto impl = std::make_unique<Impl>();
    impl->vulkan = &vulkan;
    impl->retireQueue = &retireQueue;
    return std::unique_ptr<ShaderLibrary>(new ShaderLibrary(std::move(impl)));
}

std::optional<ResolvedShader> ShaderLibrary::Impl::resolve(ShaderHandle handle) const noexcept {
    ownerThread.assertOwnerThread();
    const Entry* e = pool.tryGet(handle);
    if (e == nullptr) {
        return std::nullopt;
    }
    return ResolvedShader{e->module, e->meta, e->retireId};
}

void ShaderLibrary::Impl::destroyAll() noexcept {
    pool.forEach([this](ShaderHandle, Entry& e) {
        if (e.retireId != kInvalidRetireRecordId && retireQueue != nullptr) {
            retireQueue->retire(e.retireId);
        }
    });
    pool.clear();
}

ShaderLibrary::ShaderLibrary(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

ShaderLibrary::~ShaderLibrary() {
    if (m_impl != nullptr) {
        m_impl->destroyAll();
    }
}

std::expected<ShaderHandle, core::Error>
ShaderLibrary::createFromSpirv(std::span<const std::uint32_t> spirv, const ShaderMeta& meta) {
    m_impl->ownerThread.assertOwnerThread();
    if (spirv.size() < 5u || spirv[0] != kSpirvMagic) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SPIR-V buffer is empty, truncated, or missing SPIR-V magic word"));
    }
    if (!isSingleShaderStage(meta.stage)) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ShaderMeta::stage must be a single stage (Vertex, Fragment, or Compute)"));
    }
    if (meta.entryPoint.empty()) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ShaderMeta::entryPoint must be non-empty"));
    }

    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = spirv.size_bytes();
    ci.pCode = spirv.data();

    VkShaderModule module = VK_NULL_HANDLE;
    const VkResult res = m_impl->vulkan->table().vkCreateShaderModule(
        m_impl->vulkan->vkDevice(), &ci, nullptr, &module);
    if (res != VK_SUCCESS) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateShaderModule failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    ShaderMeta storedMeta = meta;
    if (storedMeta.contentHash64 == 0u) {
        storedMeta.contentHash64 = core::hashBytes(std::as_bytes(spirv));
    }

    VkDevice vkDev = m_impl->vulkan->vkDevice();
    PFN_vkDestroyShaderModule destroyFn = m_impl->vulkan->table().vkDestroyShaderModule;
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::ShaderModule,
        [vkDev, destroyFn, module]() noexcept { destroyFn(vkDev, module, nullptr); });

    const ShaderHandle handle =
        m_impl->pool.create(Impl::Entry{module, std::move(storedMeta), retireId});
    if (!handle.valid()) {
        m_impl->retireQueue->retire(retireId);
        return std::unexpected(shaderError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "ShaderLibrary slot pool exhausted"));
    }
    return handle;
}

std::expected<ShaderHandle, core::Error>
ShaderLibrary::createFromFile(const std::filesystem::path& spvPath, const ShaderMeta& meta) {
    std::ifstream file(spvPath, std::ios::binary | std::ios::ate);
    if (!file) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unable to open SPIR-V file: " + spvPath.string()));
    }
    const std::streamsize byteSize = file.tellg();
    if (byteSize <= 0 || (byteSize % 4) != 0) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SPIR-V file size is zero or not 4-byte aligned: " + spvPath.string()));
    }
    file.seekg(0, std::ios::beg);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(byteSize) / 4u);
    if (!file.read(reinterpret_cast<char*>(words.data()), byteSize)) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "failed reading SPIR-V file: " + spvPath.string()));
    }
    return createFromSpirv(words, meta);
}

const ShaderMeta* ShaderLibrary::findMeta(ShaderHandle handle) const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::Entry* e = m_impl->pool.tryGet(handle);
    return e != nullptr ? &e->meta : nullptr;
}

void ShaderLibrary::destroy(ShaderHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* e = m_impl->pool.tryGet(handle);
    if (e == nullptr) {
        return;
    }
    const RetireRecordId retireId = e->retireId;
    static_cast<void>(m_impl->pool.destroy(handle));
    if (retireId != kInvalidRetireRecordId) {
        m_impl->retireQueue->retire(retireId);
    }
}

std::size_t ShaderLibrary::liveCount() const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->pool.size();
}

} // namespace ar::rhi
