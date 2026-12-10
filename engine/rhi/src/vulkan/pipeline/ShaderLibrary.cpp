#include "vulkan/pipeline/ShaderLibrary.h"

#include <charconv>
#include <cstring>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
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

std::optional<ShaderStage> parseStageString(std::string_view s) noexcept {
    if (s == "vertex") {
        return ShaderStage::Vertex;
    }
    if (s == "fragment") {
        return ShaderStage::Fragment;
    }
    if (s == "compute") {
        return ShaderStage::Compute;
    }
    return std::nullopt;
}

ShaderBindingType parseBindingTypeString(std::string_view s) noexcept {
    if (s == "sampler") {
        return ShaderBindingType::Sampler;
    }
    if (s == "combined_image_sampler") {
        return ShaderBindingType::CombinedImageSampler;
    }
    if (s == "sampled_image") {
        return ShaderBindingType::SampledImage;
    }
    if (s == "storage_image") {
        return ShaderBindingType::StorageImage;
    }
    if (s == "uniform_texel_buffer") {
        return ShaderBindingType::UniformTexelBuffer;
    }
    if (s == "storage_texel_buffer") {
        return ShaderBindingType::StorageTexelBuffer;
    }
    if (s == "uniform_buffer") {
        return ShaderBindingType::UniformBuffer;
    }
    if (s == "storage_buffer") {
        return ShaderBindingType::StorageBuffer;
    }
    if (s == "uniform_buffer_dynamic") {
        return ShaderBindingType::UniformBufferDynamic;
    }
    if (s == "storage_buffer_dynamic") {
        return ShaderBindingType::StorageBufferDynamic;
    }
    if (s == "input_attachment") {
        return ShaderBindingType::InputAttachment;
    }
    return ShaderBindingType::Unknown;
}

std::optional<std::uint64_t> parseHex64(std::string_view text) noexcept {
    if (text.size() >= 2u && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text.remove_prefix(2u);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0u;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::expected<std::vector<std::uint32_t>, core::Error>
readSpirvWords(const std::filesystem::path& spvPath) {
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
    return words;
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

std::expected<ShaderLibrary::Impl::ReloadCandidate, core::Error>
ShaderLibrary::Impl::createCandidate(
    std::span<const std::uint32_t> spirv, const ShaderMeta& meta) const {
    ownerThread.assertOwnerThread();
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
    const VkResult res =
        vulkan->table().vkCreateShaderModule(vulkan->vkDevice(), &ci, nullptr, &module);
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
    if (!storedMeta.debugId.empty()) {
        vulkan->setObjectName(
            VK_OBJECT_TYPE_SHADER_MODULE,
            reinterpret_cast<std::uint64_t>(module),
            storedMeta.debugId);
    }
    return ReloadCandidate{module, std::move(storedMeta)};
}

void ShaderLibrary::Impl::discardCandidate(ReloadCandidate& candidate) const noexcept {
    if (candidate.module != VK_NULL_HANDLE && vulkan != nullptr &&
        vulkan->vkDevice() != VK_NULL_HANDLE && vulkan->table().vkDestroyShaderModule != nullptr) {
        vulkan->table().vkDestroyShaderModule(vulkan->vkDevice(), candidate.module, nullptr);
    }
    candidate.module = VK_NULL_HANDLE;
}

std::expected<void, core::Error>
ShaderLibrary::Impl::commitCandidate(ShaderHandle target, ReloadCandidate&& candidate) {
    ownerThread.assertOwnerThread();
    Entry* entry = pool.tryGet(target);
    if (entry == nullptr) {
        discardCandidate(candidate);
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ShaderLibrary::commitCandidate target ShaderHandle is invalid"));
    }

    VkDevice vkDev = vulkan->vkDevice();
    PFN_vkDestroyShaderModule destroyFn = vulkan->table().vkDestroyShaderModule;
    VkShaderModule newModule = candidate.module;
    const RetireRecordId newRetireId = retireQueue->track(
        RetireResourceKind::ShaderModule,
        [vkDev, destroyFn, newModule]() noexcept { destroyFn(vkDev, newModule, nullptr); });

    const RetireRecordId oldRetireId = entry->retireId;
    entry->module = newModule;
    entry->meta = std::move(candidate.meta);
    entry->retireId = newRetireId;
    candidate.module = VK_NULL_HANDLE;

    if (oldRetireId != kInvalidRetireRecordId) {
        retireQueue->retire(oldRetireId);
    }
    return {};
}

void ShaderLibrary::Impl::destroyAll() noexcept {
    pool.forEach([this](ShaderHandle, Entry& e) {
        if (e.retireId != kInvalidRetireRecordId && retireQueue != nullptr) {
            retireQueue->retire(e.retireId);
        }
    });
    pool.clear();
    loadedById.clear();
    manifestById.clear();
}

ShaderLibrary::ShaderLibrary(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

ShaderLibrary::~ShaderLibrary() {
    if (m_impl != nullptr) {
        m_impl->destroyAll();
    }
}

std::expected<ShaderMeta, core::Error>
ShaderLibrary::parseMetaFile(const std::filesystem::path& metaPath) {
    std::ifstream file(metaPath, std::ios::binary);
    if (!file) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unable to open .armeta file: " + metaPath.string()));
    }
    nlohmann::json doc;
    try {
        file >> doc;
    } catch (const std::exception& ex) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            std::format("failed to parse .armeta JSON '{}': {}", metaPath.string(), ex.what())));
    }

    if (!doc.is_object() || doc.value("schema_version", 0) != 1) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unsupported or missing schema_version in .armeta: " + metaPath.string()));
    }

    ShaderMeta meta{};
    meta.debugId = doc.value("id", std::string{});
    if (!meta.debugId.empty()) {
        meta.id = ShaderId::fromString(meta.debugId);
    }
    const std::string stageStr = doc.value("stage", std::string{});
    const auto parsedStage = parseStageString(stageStr);
    if (!parsedStage.has_value()) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            std::format("invalid stage '{}' in .armeta '{}'", stageStr, metaPath.string())));
    }
    meta.stage = *parsedStage;
    meta.entryPoint = doc.value("entry", std::string{"main"});
    meta.pushConstantBytes = doc.value("push_constant_bytes", 0u);
    meta.colorOutputCount = doc.value("color_output_count", 0u);

    if (const auto it = doc.find("content_hash64"); it != doc.end() && it->is_string()) {
        if (const auto h = parseHex64(it->get<std::string>())) {
            meta.contentHash64 = *h;
        }
    }
    if (const auto it = doc.find("interface_hash64"); it != doc.end() && it->is_string()) {
        if (const auto h = parseHex64(it->get<std::string>())) {
            meta.interfaceHash64 = *h;
        }
    }
    if (const auto it = doc.find("local_size");
        it != doc.end() && it->is_array() && it->size() == 3u) {
        meta.localSize = {
            (*it)[0].get<std::uint32_t>(),
            (*it)[1].get<std::uint32_t>(),
            (*it)[2].get<std::uint32_t>()};
    }
    if (const auto it = doc.find("spec_constant_ids"); it != doc.end() && it->is_array()) {
        meta.specConstantIds.reserve(it->size());
        for (const auto& cid : *it) {
            if (cid.is_number_unsigned()) {
                meta.specConstantIds.push_back(cid.get<std::uint32_t>());
            }
        }
    }
    if (const auto it = doc.find("bindings"); it != doc.end() && it->is_array()) {
        meta.bindings.reserve(it->size());
        for (const auto& jb : *it) {
            if (!jb.is_object()) {
                continue;
            }
            ShaderBindingDesc desc{};
            desc.set = jb.value("set", 0u);
            desc.binding = jb.value("binding", 0u);
            desc.type = parseBindingTypeString(jb.value("type", std::string{}));
            desc.count = jb.value("count", 0u);
            desc.runtimeArray = jb.value("runtime_array", false);
            desc.accessed = jb.value("accessed", true);
            desc.name = jb.value("name", std::string{});
            meta.bindings.push_back(std::move(desc));
        }
    }
    if (const auto it = doc.find("vertex_inputs"); it != doc.end() && it->is_array()) {
        meta.vertexInputs.reserve(it->size());
        for (const auto& jv : *it) {
            if (!jv.is_object()) {
                continue;
            }
            ShaderVertexInputDesc vi{};
            vi.location = jv.value("location", 0u);
            vi.vkFormat = jv.value("format", 0u);
            vi.name = jv.value("name", std::string{});
            meta.vertexInputs.push_back(std::move(vi));
        }
    }

    return meta;
}

std::expected<std::size_t, core::Error>
ShaderLibrary::loadManifest(const std::filesystem::path& shaderDirOrManifest) {
    m_impl->ownerThread.assertOwnerThread();

    std::filesystem::path manifestPath = shaderDirOrManifest;
    std::error_code pathError;
    const bool directory = std::filesystem::is_directory(manifestPath, pathError);
    if (pathError && pathError != std::errc::no_such_file_or_directory &&
        pathError != std::errc::not_a_directory) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unable to inspect shader manifest path: " + pathError.message()));
    }
    if (directory) {
        manifestPath /= "shader-manifest.json";
    }
    std::ifstream file(manifestPath, std::ios::binary);
    if (!file) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unable to open shader manifest: " + manifestPath.string()));
    }

    nlohmann::json doc;
    try {
        file >> doc;
    } catch (const std::exception& ex) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            std::format(
                "failed parsing shader manifest '{}': {}", manifestPath.string(), ex.what())));
    }

    if (!doc.is_object() || doc.value("schema_version", 0) != 1 || !doc.contains("shaders") ||
        !doc["shaders"].is_array()) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid shader manifest schema: " + manifestPath.string()));
    }

    const std::filesystem::path baseDir = manifestPath.parent_path();
    std::unordered_map<std::uint64_t, Impl::ManifestRecord> parsed;
    for (const auto& item : doc["shaders"]) {
        if (!item.is_object()) {
            continue;
        }
        const std::string idStr = item.value("id", std::string{});
        const std::string stageStr = item.value("stage", std::string{});
        const auto stage = parseStageString(stageStr);
        if (idStr.empty() || !stage.has_value()) {
            return std::unexpected(shaderError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                std::format(
                    "invalid shader manifest entry (id='{}', stage='{}')", idStr, stageStr)));
        }

        Impl::ManifestRecord rec{};
        rec.id = ShaderId::fromString(idStr);
        rec.debugId = idStr;
        rec.stage = *stage;
        rec.entryPoint = item.value("entry", std::string{"main"});
        rec.spvPath = baseDir / (idStr + ".spv");
        if (const auto mfIt = item.find("meta_file"); mfIt != item.end() && mfIt->is_string()) {
            rec.metaPath = baseDir / mfIt->get<std::string>();
            rec.requireMeta = true;
        } else {
            const std::filesystem::path candidate = baseDir / (idStr + ".armeta");
            pathError.clear();
            const bool hasMeta = std::filesystem::is_regular_file(candidate, pathError);
            if (pathError && pathError != std::errc::no_such_file_or_directory &&
                pathError != std::errc::not_a_directory) {
                return std::unexpected(shaderError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "unable to inspect shader metadata: " + pathError.message()));
            }
            if (hasMeta) {
                rec.metaPath = candidate;
            }
        }
        parsed[rec.id.value] = std::move(rec);
    }

    m_impl->manifestById = std::move(parsed);
    return m_impl->manifestById.size();
}

std::expected<ShaderHandle, core::Error> ShaderLibrary::getOrLoad(ShaderId id) {
    m_impl->ownerThread.assertOwnerThread();
    if (!id.valid()) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ShaderLibrary::getOrLoad called with invalid ShaderId"));
    }

    if (const auto it = m_impl->loadedById.find(id.value); it != m_impl->loadedById.end()) {
        if (m_impl->pool.tryGet(it->second) != nullptr) {
            return it->second;
        }
        m_impl->loadedById.erase(it);
    }

    const auto manIt = m_impl->manifestById.find(id.value);
    if (manIt == m_impl->manifestById.end()) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            std::format(
                "ShaderLibrary::getOrLoad: ShaderId 0x{:016x} not found in loaded manifest",
                id.value)));
    }
    const Impl::ManifestRecord& rec = manIt->second;

    auto words = readSpirvWords(rec.spvPath);
    if (!words) {
        return std::unexpected(std::move(words.error()));
    }

    ShaderMeta meta{};
    if (!rec.metaPath.empty()) {
        auto parsedMeta = parseMetaFile(rec.metaPath);
        if (!parsedMeta) {
            if (rec.requireMeta) {
                return std::unexpected(std::move(parsedMeta.error()));
            }
        } else {
            meta = std::move(*parsedMeta);
            const std::uint64_t actualHash = core::hashBytes(std::as_bytes(std::span{*words}));
            if (meta.contentHash64 != 0u && meta.contentHash64 != actualHash) {
                return std::unexpected(shaderError(
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    std::format(
                        "shader '{}' SPIR-V content_hash64 mismatch vs .armeta (spv=0x{:016x}, "
                        "meta=0x{:016x})",
                        rec.debugId,
                        actualHash,
                        meta.contentHash64)));
            }
        }
    }

    if (!meta.id.valid()) {
        meta.id = rec.id;
    }
    if (meta.debugId.empty()) {
        meta.debugId = rec.debugId;
    }
    if (meta.entryPoint.empty()) {
        meta.entryPoint = rec.entryPoint;
    }
    if (rec.metaPath.empty()) {
        meta.stage = rec.stage;
    }

    auto created = createFromSpirv(*words, meta);
    if (!created) {
        return std::unexpected(std::move(created.error()));
    }
    m_impl->loadedById[id.value] = *created;
    return *created;
}

std::expected<ShaderHandle, core::Error> ShaderLibrary::getOrLoad(std::string_view idName) {
    if (idName.empty()) {
        return std::unexpected(shaderError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ShaderLibrary::getOrLoad called with empty shader id string"));
    }
    return getOrLoad(ShaderId::fromString(idName));
}

bool ShaderLibrary::hasManifestEntry(ShaderId id) const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->manifestById.contains(id.value);
}

std::size_t ShaderLibrary::manifestEntryCount() const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->manifestById.size();
}

std::expected<ShaderHandle, core::Error>
ShaderLibrary::createFromSpirv(std::span<const std::uint32_t> spirv, const ShaderMeta& meta) {
    m_impl->ownerThread.assertOwnerThread();
    auto cand = m_impl->createCandidate(spirv, meta);
    if (!cand) {
        return std::unexpected(std::move(cand.error()));
    }

    VkDevice vkDev = m_impl->vulkan->vkDevice();
    PFN_vkDestroyShaderModule destroyFn = m_impl->vulkan->table().vkDestroyShaderModule;
    VkShaderModule module = cand->module;
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::ShaderModule,
        [vkDev, destroyFn, module]() noexcept { destroyFn(vkDev, module, nullptr); });

    const ShaderHandle handle =
        m_impl->pool.create(Impl::Entry{module, std::move(cand->meta), retireId});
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
    auto words = readSpirvWords(spvPath);
    if (!words) {
        return std::unexpected(std::move(words.error()));
    }
    return createFromSpirv(*words, meta);
}

const ShaderMeta* ShaderLibrary::findMeta(ShaderHandle handle) const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::Entry* e = m_impl->pool.tryGet(handle);
    return e != nullptr ? &e->meta : nullptr;
}

std::vector<LoadedShaderSource> ShaderLibrary::loadedSources() const {
    m_impl->ownerThread.assertOwnerThread();
    std::vector<LoadedShaderSource> out;
    out.reserve(m_impl->loadedById.size());
    for (const auto& [idValue, handle] : m_impl->loadedById) {
        if (m_impl->pool.tryGet(handle) == nullptr) {
            continue;
        }
        const auto manIt = m_impl->manifestById.find(idValue);
        if (manIt == m_impl->manifestById.end() || manIt->second.spvPath.empty()) {
            continue;
        }
        LoadedShaderSource src{};
        src.handle = handle;
        src.debugId = manIt->second.debugId;
        src.spvPath = manIt->second.spvPath;
        src.metaPath = manIt->second.metaPath;
        out.push_back(std::move(src));
    }
    return out;
}

void ShaderLibrary::destroy(ShaderHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* e = m_impl->pool.tryGet(handle);
    if (e == nullptr) {
        return;
    }
    const RetireRecordId retireId = e->retireId;
    const std::uint64_t idVal = e->meta.id.value;
    static_cast<void>(m_impl->pool.destroy(handle));
    if (idVal != 0u) {
        if (const auto it = m_impl->loadedById.find(idVal);
            it != m_impl->loadedById.end() && it->second == handle) {
            m_impl->loadedById.erase(it);
        }
    }
    if (retireId != kInvalidRetireRecordId) {
        m_impl->retireQueue->retire(retireId);
    }
}

std::size_t ShaderLibrary::liveCount() const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->pool.size();
}

} // namespace ar::rhi
