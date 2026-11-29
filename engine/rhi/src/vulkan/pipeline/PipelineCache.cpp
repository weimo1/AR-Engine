#include "vulkan/pipeline/PipelineCache.h"

#include <algorithm>
#include <bit>
#include <vector>

#include "core/Hash.h"
#include "vulkan/VulkanResult.h"
#include "vulkan/binding/BindingSystem.h"
#include "vulkan/pipeline/ShaderLibrary.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

constexpr std::uint32_t kPipelineKeySchemaVersion = 1u;

core::Error pipeError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult res) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(res)};
}

VkPrimitiveTopology toVkTopology(PrimitiveTopology topo) noexcept {
    switch (topo) {
    case PrimitiveTopology::TriangleList:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case PrimitiveTopology::TriangleStrip:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case PrimitiveTopology::LineList:
        return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case PrimitiveTopology::PointList:
        return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

VkCullModeFlags toVkCullMode(CullMode mode) noexcept {
    switch (mode) {
    case CullMode::None:
        return VK_CULL_MODE_NONE;
    case CullMode::Front:
        return VK_CULL_MODE_FRONT_BIT;
    case CullMode::Back:
        return VK_CULL_MODE_BACK_BIT;
    }
    return VK_CULL_MODE_BACK_BIT;
}

VkFrontFace toVkFrontFace(FrontFace face) noexcept {
    return face == FrontFace::Clockwise ? VK_FRONT_FACE_CLOCKWISE
                                        : VK_FRONT_FACE_COUNTER_CLOCKWISE;
}

VkPolygonMode toVkPolygonMode(PolygonMode mode) noexcept {
    return mode == PolygonMode::Line ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
}

VkBlendFactor toVkBlendFactor(BlendFactor f) noexcept {
    switch (f) {
    case BlendFactor::Zero:
        return VK_BLEND_FACTOR_ZERO;
    case BlendFactor::One:
        return VK_BLEND_FACTOR_ONE;
    case BlendFactor::SrcAlpha:
        return VK_BLEND_FACTOR_SRC_ALPHA;
    case BlendFactor::OneMinusSrcAlpha:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case BlendFactor::DstAlpha:
        return VK_BLEND_FACTOR_DST_ALPHA;
    case BlendFactor::OneMinusDstAlpha:
        return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case BlendFactor::SrcColor:
        return VK_BLEND_FACTOR_SRC_COLOR;
    case BlendFactor::OneMinusSrcColor:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    }
    return VK_BLEND_FACTOR_ONE;
}

VkBlendOp toVkBlendOp(BlendOp op) noexcept {
    switch (op) {
    case BlendOp::Add:
        return VK_BLEND_OP_ADD;
    case BlendOp::Subtract:
        return VK_BLEND_OP_SUBTRACT;
    case BlendOp::ReverseSubtract:
        return VK_BLEND_OP_REVERSE_SUBTRACT;
    case BlendOp::Min:
        return VK_BLEND_OP_MIN;
    case BlendOp::Max:
        return VK_BLEND_OP_MAX;
    }
    return VK_BLEND_OP_ADD;
}

std::vector<SpecializationEntry> normalizeSpecs(std::span<const SpecializationEntry> src) {
    std::vector<SpecializationEntry> out(src.begin(), src.end());
    std::ranges::sort(out, {}, &SpecializationEntry::constantId);
    return out;
}

void hashSpecs(core::HashBuilder& hb, std::span<const SpecializationEntry> specs) {
    hb.append(static_cast<std::uint32_t>(specs.size()));
    for (const auto& s : specs) {
        hb.append(s.constantId);
        hb.append(s.valueBits);
    }
}

struct BuiltSpecialization {
    std::vector<VkSpecializationMapEntry> mapEntries;
    std::vector<std::uint32_t> dataWords;
    VkSpecializationInfo info{};

    const VkSpecializationInfo* build(std::span<const SpecializationEntry> specs) {
        if (specs.empty()) {
            return nullptr;
        }
        mapEntries.clear();
        dataWords.clear();
        mapEntries.reserve(specs.size());
        dataWords.reserve(specs.size());
        for (std::size_t i = 0u; i < specs.size(); ++i) {
            mapEntries.push_back(VkSpecializationMapEntry{
                specs[i].constantId,
                static_cast<std::uint32_t>(i * sizeof(std::uint32_t)),
                sizeof(std::uint32_t)});
            dataWords.push_back(specs[i].valueBits);
        }
        info.mapEntryCount = static_cast<std::uint32_t>(mapEntries.size());
        info.pMapEntries = mapEntries.data();
        info.dataSize = dataWords.size() * sizeof(std::uint32_t);
        info.pData = dataWords.data();
        return &info;
    }
};

std::uint64_t hashComputeKey(const PipelineCache::Impl::CanonicalComputeKey& k) {
    core::HashBuilder hb;
    hb.append(kPipelineKeySchemaVersion);
    hb.append(std::uint8_t{1u});
    hb.append(k.layoutHash);
    hb.append(k.shaderContentHash);
    hb.appendString(k.entryPoint);
    hashSpecs(hb, k.specs);
    return hb.finish();
}

std::uint64_t hashGraphicsKey(const PipelineCache::Impl::CanonicalGraphicsKey& k) {
    core::HashBuilder hb;
    hb.append(kPipelineKeySchemaVersion);
    hb.append(std::uint8_t{2u});
    hb.append(k.layoutHash);
    hb.append(k.vertContentHash);
    hb.appendString(k.vertEntry);
    hb.append(k.fragContentHash);
    hb.appendString(k.fragEntry);
    hashSpecs(hb, k.vertSpecs);
    hashSpecs(hb, k.fragSpecs);
    hb.append(static_cast<std::uint32_t>(k.vertexInput.bindings.size()));
    for (const auto& b : k.vertexInput.bindings) {
        hb.append(b.binding);
        hb.append(b.stride);
        hb.append(static_cast<std::uint8_t>(b.inputRate));
    }
    hb.append(static_cast<std::uint32_t>(k.vertexInput.attributes.size()));
    for (const auto& a : k.vertexInput.attributes) {
        hb.append(a.location);
        hb.append(a.binding);
        hb.append(static_cast<std::uint16_t>(a.format));
        hb.append(a.offset);
    }
    hb.append(static_cast<std::uint8_t>(k.topology));
    hb.append(static_cast<std::uint8_t>(k.raster.cullMode));
    hb.append(static_cast<std::uint8_t>(k.raster.frontFace));
    hb.append(static_cast<std::uint8_t>(k.raster.polygonMode));
    hb.append(static_cast<std::uint8_t>(k.raster.depthClampEnable));
    hb.append(static_cast<std::uint8_t>(k.raster.depthBiasEnable));
    hb.append(static_cast<std::uint8_t>(k.raster.dynamicDepthBias));
    hb.append(std::bit_cast<std::uint32_t>(k.raster.depthBiasConstantFactor));
    hb.append(std::bit_cast<std::uint32_t>(k.raster.depthBiasSlopeFactor));
    hb.append(static_cast<std::uint8_t>(k.depthStencil.depthTestEnable));
    hb.append(static_cast<std::uint8_t>(k.depthStencil.depthWriteEnable));
    hb.append(static_cast<std::uint8_t>(k.depthStencil.depthCompare));
    hb.append(k.colorFormatCount);
    for (std::uint32_t i = 0u; i < k.colorFormatCount; ++i) {
        hb.append(static_cast<std::uint16_t>(k.colorFormats[i]));
        const auto& bl = k.colorBlends[i];
        hb.append(static_cast<std::uint8_t>(bl.enable));
        hb.append(static_cast<std::uint8_t>(bl.srcColor));
        hb.append(static_cast<std::uint8_t>(bl.dstColor));
        hb.append(static_cast<std::uint8_t>(bl.colorOp));
        hb.append(static_cast<std::uint8_t>(bl.srcAlpha));
        hb.append(static_cast<std::uint8_t>(bl.dstAlpha));
        hb.append(static_cast<std::uint8_t>(bl.alphaOp));
        hb.append(bl.colorWriteMask);
    }
    hb.append(static_cast<std::uint16_t>(k.depthFormat));
    hb.append(static_cast<std::uint16_t>(k.stencilFormat));
    hb.append(static_cast<std::uint8_t>(k.samples));
    hb.append(k.viewMask);
    return hb.finish();
}

} // namespace

std::unique_ptr<PipelineCache> PipelineCache::Impl::create(
    const detail::VulkanDevice& vulkan,
    RetireQueue& retireQueue,
    BindingSystem& binding,
    ShaderLibrary& shaders) {
    auto impl = std::make_unique<Impl>();
    impl->vulkan = &vulkan;
    impl->retireQueue = &retireQueue;
    impl->binding = &binding;
    impl->shaders = &shaders;
    return std::unique_ptr<PipelineCache>(new PipelineCache(std::move(impl)));
}

std::optional<ResolvedPipeline> PipelineCache::Impl::resolve(PipelineHandle handle) const noexcept {
    ownerThread.assertOwnerThread();
    const Entry* e = pool.tryGet(handle);
    if (e == nullptr) {
        return std::nullopt;
    }
    return ResolvedPipeline{e->pipeline, e->bindPoint, e->retireId};
}

void PipelineCache::Impl::destroyAll() noexcept {
    pool.forEach([this](PipelineHandle, Entry& e) {
        if (e.retireId != kInvalidRetireRecordId && retireQueue != nullptr) {
            retireQueue->retire(e.retireId);
        }
    });
    pool.clear();
    computeBuckets.clear();
    graphicsBuckets.clear();
}

PipelineCache::PipelineCache(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

PipelineCache::~PipelineCache() {
    if (m_impl != nullptr) {
        m_impl->destroyAll();
    }
}

std::expected<PipelineHandle, core::Error>
PipelineCache::getOrCreateComputePipeline(const ComputePipelineDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    const auto shader = m_impl->shaders->impl().resolve(desc.computeShader);
    if (!shader || shader->meta.stage != ShaderStage::Compute) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ComputePipelineDesc requires a valid Compute ShaderHandle"));
    }
    const std::uint32_t maxPush = m_impl->binding->limits().maxPushDataBytes;
    if (shader->meta.pushConstantBytes > maxPush) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "compute shader pushConstantBytes exceeds device binding maxPushDataBytes"));
    }

    Impl::CanonicalComputeKey key{};
    key.layoutHash = m_impl->binding->impl().backendLayoutHash();
    key.shaderContentHash = shader->meta.contentHash64;
    key.entryPoint = shader->meta.entryPoint;
    key.specs = normalizeSpecs(desc.specs);
    const std::uint64_t h = hashComputeKey(key);

    if (const auto it = m_impl->computeBuckets.find(h); it != m_impl->computeBuckets.end()) {
        for (const PipelineHandle existing : it->second) {
            if (const Impl::Entry* e = m_impl->pool.tryGet(existing);
                e != nullptr && e->isCompute && e->computeKey == key) {
                return existing;
            }
        }
    }

    const bool useHeap = m_impl->binding->backend() == BindingBackend::DescriptorHeap14;
    const auto heapMappings = m_impl->binding->impl().heapMappings();

    VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT};
    mappingInfo.mappingCount = static_cast<std::uint32_t>(heapMappings.size());
    mappingInfo.pMappings = heapMappings.data();

    VkPipelineCreateFlags2CreateInfo flags2{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
    flags2.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

    BuiltSpecialization builtSpec;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.pNext = useHeap ? &flags2 : nullptr;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.pNext = useHeap ? &mappingInfo : nullptr;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = shader->module;
    ci.stage.pName = shader->meta.entryPoint.c_str();
    ci.stage.pSpecializationInfo = builtSpec.build(key.specs);
    ci.layout = useHeap ? VK_NULL_HANDLE : m_impl->binding->impl().pipelineLayout();

    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult res = m_impl->vulkan->table().vkCreateComputePipelines(
        m_impl->vulkan->vkDevice(), VK_NULL_HANDLE, 1u, &ci, nullptr, &pipeline);
    if (res != VK_SUCCESS) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateComputePipelines failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    if (!desc.debugName.empty()) {
        m_impl->vulkan->setObjectName(
            VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<std::uint64_t>(pipeline), desc.debugName);
    }

    VkDevice vkDev = m_impl->vulkan->vkDevice();
    PFN_vkDestroyPipeline destroyFn = m_impl->vulkan->table().vkDestroyPipeline;
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::Pipeline,
        [vkDev, destroyFn, pipeline]() noexcept { destroyFn(vkDev, pipeline, nullptr); });

    Impl::Entry entry{};
    entry.pipeline = pipeline;
    entry.bindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
    entry.retireId = retireId;
    entry.keyHash = h;
    entry.isCompute = true;
    entry.computeKey = std::move(key);

    const PipelineHandle handle = m_impl->pool.create(std::move(entry));
    if (!handle.valid()) {
        m_impl->retireQueue->retire(retireId);
        return std::unexpected(pipeError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "PipelineCache slot pool exhausted"));
    }
    m_impl->computeBuckets[h].push_back(handle);
    return handle;
}

std::expected<PipelineHandle, core::Error>
PipelineCache::getOrCreateGraphicsPipeline(const GraphicsPipelineDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    if (desc.colorFormatCount > kMaxColorAttachments) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "GraphicsPipelineDesc::colorFormatCount exceeds kMaxColorAttachments"));
    }

    const auto vert = m_impl->shaders->impl().resolve(desc.vertexShader);
    if (!vert || vert->meta.stage != ShaderStage::Vertex) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "GraphicsPipelineDesc requires a valid Vertex ShaderHandle"));
    }
    std::optional<ResolvedShader> frag;
    if (desc.fragmentShader.valid()) {
        frag = m_impl->shaders->impl().resolve(desc.fragmentShader);
        if (!frag || frag->meta.stage != ShaderStage::Fragment) {
            return std::unexpected(pipeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GraphicsPipelineDesc fragmentShader is invalid or not a Fragment shader"));
        }
        if (frag->meta.colorOutputCount > desc.colorFormatCount) {
            return std::unexpected(pipeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "fragment shader colorOutputCount exceeds GraphicsPipelineDesc::colorFormatCount"));
        }
    }

    const std::uint32_t maxPush = m_impl->binding->limits().maxPushDataBytes;
    if (vert->meta.pushConstantBytes > maxPush ||
        (frag.has_value() && frag->meta.pushConstantBytes > maxPush)) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "graphics shader pushConstantBytes exceeds device binding maxPushDataBytes"));
    }

    Impl::CanonicalGraphicsKey key{};
    key.layoutHash = m_impl->binding->impl().backendLayoutHash();
    key.vertContentHash = vert->meta.contentHash64;
    key.vertEntry = vert->meta.entryPoint;
    key.vertSpecs = normalizeSpecs(desc.vertexSpecs);
    if (frag.has_value()) {
        key.fragContentHash = frag->meta.contentHash64;
        key.fragEntry = frag->meta.entryPoint;
        key.fragSpecs = normalizeSpecs(desc.fragmentSpecs);
    }
    key.vertexInput = desc.vertexInput;
    key.topology = desc.topology;
    key.raster = desc.raster;
    key.depthStencil = desc.depthStencil;
    key.colorFormatCount = desc.colorFormatCount;
    for (std::uint32_t i = 0u; i < desc.colorFormatCount; ++i) {
        key.colorFormats[i] = desc.colorFormats[i];
        key.colorBlends[i] = desc.colorBlends[i];
    }
    key.depthFormat = desc.depthFormat;
    key.stencilFormat = desc.stencilFormat;
    key.samples = desc.samples;
    key.viewMask = desc.viewMask;
    const std::uint64_t h = hashGraphicsKey(key);

    if (const auto it = m_impl->graphicsBuckets.find(h); it != m_impl->graphicsBuckets.end()) {
        for (const PipelineHandle existing : it->second) {
            if (const Impl::Entry* e = m_impl->pool.tryGet(existing);
                e != nullptr && !e->isCompute && e->graphicsKey == key) {
                return existing;
            }
        }
    }

    const bool useHeap = m_impl->binding->backend() == BindingBackend::DescriptorHeap14;
    const auto heapMappings = m_impl->binding->impl().heapMappings();

    VkShaderDescriptorSetAndBindingMappingInfoEXT vertMapping{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT};
    vertMapping.mappingCount = static_cast<std::uint32_t>(heapMappings.size());
    vertMapping.pMappings = heapMappings.data();

    VkShaderDescriptorSetAndBindingMappingInfoEXT fragMapping = vertMapping;

    BuiltSpecialization vertSpec;
    BuiltSpecialization fragSpec;
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    stages.reserve(frag.has_value() ? 2u : 1u);

    VkPipelineShaderStageCreateInfo vsStage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    vsStage.pNext = useHeap ? &vertMapping : nullptr;
    vsStage.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vsStage.module = vert->module;
    vsStage.pName = vert->meta.entryPoint.c_str();
    vsStage.pSpecializationInfo = vertSpec.build(key.vertSpecs);
    stages.push_back(vsStage);

    if (frag.has_value()) {
        VkPipelineShaderStageCreateInfo fsStage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        fsStage.pNext = useHeap ? &fragMapping : nullptr;
        fsStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        fsStage.module = frag->module;
        fsStage.pName = frag->meta.entryPoint.c_str();
        fsStage.pSpecializationInfo = fragSpec.build(key.fragSpecs);
        stages.push_back(fsStage);
    }

    std::vector<VkVertexInputBindingDescription> vkBindings;
    vkBindings.reserve(desc.vertexInput.bindings.size());
    for (const auto& b : desc.vertexInput.bindings) {
        vkBindings.push_back(VkVertexInputBindingDescription{
            b.binding,
            b.stride,
            b.inputRate == VertexInputRate::PerInstance ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                        : VK_VERTEX_INPUT_RATE_VERTEX});
    }
    std::vector<VkVertexInputAttributeDescription> vkAttrs;
    vkAttrs.reserve(desc.vertexInput.attributes.size());
    for (const auto& a : desc.vertexInput.attributes) {
        vkAttrs.push_back(VkVertexInputAttributeDescription{
            a.location, a.binding, detail::toVkFormat(a.format), a.offset});
    }

    VkPipelineVertexInputStateCreateInfo vertexInput{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = static_cast<std::uint32_t>(vkBindings.size());
    vertexInput.pVertexBindingDescriptions = vkBindings.data();
    vertexInput.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(vkAttrs.size());
    vertexInput.pVertexAttributeDescriptions = vkAttrs.data();

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = toVkTopology(desc.topology);

    VkPipelineViewportStateCreateInfo viewportState{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1u;
    viewportState.scissorCount = 1u;

    VkPipelineRasterizationStateCreateInfo rasterState{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterState.depthClampEnable = desc.raster.depthClampEnable ? VK_TRUE : VK_FALSE;
    rasterState.polygonMode = toVkPolygonMode(desc.raster.polygonMode);
    rasterState.cullMode = toVkCullMode(desc.raster.cullMode);
    rasterState.frontFace = toVkFrontFace(desc.raster.frontFace);
    rasterState.depthBiasEnable = desc.raster.depthBiasEnable ? VK_TRUE : VK_FALSE;
    rasterState.depthBiasConstantFactor = desc.raster.depthBiasConstantFactor;
    rasterState.depthBiasSlopeFactor = desc.raster.depthBiasSlopeFactor;
    rasterState.lineWidth = 1.0F;

    VkPipelineMultisampleStateCreateInfo msState{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    msState.rasterizationSamples = detail::toVkSampleCount(desc.samples);

    VkPipelineDepthStencilStateCreateInfo dsState{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsState.depthTestEnable = desc.depthStencil.depthTestEnable ? VK_TRUE : VK_FALSE;
    dsState.depthWriteEnable = desc.depthStencil.depthWriteEnable ? VK_TRUE : VK_FALSE;
    dsState.depthCompareOp = detail::toVkCompareOp(desc.depthStencil.depthCompare);

    std::array<VkFormat, kMaxColorAttachments> vkColorFormats{};
    std::array<VkPipelineColorBlendAttachmentState, kMaxColorAttachments> vkBlends{};
    for (std::uint32_t i = 0u; i < desc.colorFormatCount; ++i) {
        vkColorFormats[i] = detail::toVkFormat(desc.colorFormats[i]);
        const BlendState& bl = desc.colorBlends[i];
        vkBlends[i].blendEnable = bl.enable ? VK_TRUE : VK_FALSE;
        vkBlends[i].srcColorBlendFactor = toVkBlendFactor(bl.srcColor);
        vkBlends[i].dstColorBlendFactor = toVkBlendFactor(bl.dstColor);
        vkBlends[i].colorBlendOp = toVkBlendOp(bl.colorOp);
        vkBlends[i].srcAlphaBlendFactor = toVkBlendFactor(bl.srcAlpha);
        vkBlends[i].dstAlphaBlendFactor = toVkBlendFactor(bl.dstAlpha);
        vkBlends[i].alphaBlendOp = toVkBlendOp(bl.alphaOp);
        vkBlends[i].colorWriteMask = bl.colorWriteMask;
    }

    VkPipelineColorBlendStateCreateInfo blendState{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blendState.attachmentCount = desc.colorFormatCount;
    blendState.pAttachments = desc.colorFormatCount > 0u ? vkBlends.data() : nullptr;

    std::vector<VkDynamicState> dynStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    if (desc.raster.dynamicDepthBias) {
        dynStates.push_back(VK_DYNAMIC_STATE_DEPTH_BIAS);
    }
    VkPipelineDynamicStateCreateInfo dynamicState{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = static_cast<std::uint32_t>(dynStates.size());
    dynamicState.pDynamicStates = dynStates.data();

    VkPipelineRenderingCreateInfo renderingInfo{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    renderingInfo.viewMask = desc.viewMask;
    renderingInfo.colorAttachmentCount = desc.colorFormatCount;
    renderingInfo.pColorAttachmentFormats =
        desc.colorFormatCount > 0u ? vkColorFormats.data() : nullptr;
    renderingInfo.depthAttachmentFormat = detail::toVkFormat(desc.depthFormat);
    renderingInfo.stencilAttachmentFormat = detail::toVkFormat(desc.stencilFormat);

    VkPipelineCreateFlags2CreateInfo flags2{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
    flags2.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
    if (useHeap) {
        renderingInfo.pNext = &flags2;
    }

    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.pNext = &renderingInfo;
    ci.stageCount = static_cast<std::uint32_t>(stages.size());
    ci.pStages = stages.data();
    ci.pVertexInputState = &vertexInput;
    ci.pInputAssemblyState = &inputAssembly;
    ci.pViewportState = &viewportState;
    ci.pRasterizationState = &rasterState;
    ci.pMultisampleState = &msState;
    ci.pDepthStencilState = &dsState;
    ci.pColorBlendState = &blendState;
    ci.pDynamicState = &dynamicState;
    ci.layout = useHeap ? VK_NULL_HANDLE : m_impl->binding->impl().pipelineLayout();

    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult res = m_impl->vulkan->table().vkCreateGraphicsPipelines(
        m_impl->vulkan->vkDevice(), VK_NULL_HANDLE, 1u, &ci, nullptr, &pipeline);
    if (res != VK_SUCCESS) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateGraphicsPipelines failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    if (!desc.debugName.empty()) {
        m_impl->vulkan->setObjectName(
            VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<std::uint64_t>(pipeline), desc.debugName);
    }

    VkDevice vkDev = m_impl->vulkan->vkDevice();
    PFN_vkDestroyPipeline destroyFn = m_impl->vulkan->table().vkDestroyPipeline;
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::Pipeline,
        [vkDev, destroyFn, pipeline]() noexcept { destroyFn(vkDev, pipeline, nullptr); });

    Impl::Entry entry{};
    entry.pipeline = pipeline;
    entry.bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    entry.retireId = retireId;
    entry.keyHash = h;
    entry.isCompute = false;
    entry.graphicsKey = std::move(key);

    const PipelineHandle handle = m_impl->pool.create(std::move(entry));
    if (!handle.valid()) {
        m_impl->retireQueue->retire(retireId);
        return std::unexpected(pipeError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "PipelineCache slot pool exhausted"));
    }
    m_impl->graphicsBuckets[h].push_back(handle);
    return handle;
}

void PipelineCache::destroy(PipelineHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* e = m_impl->pool.tryGet(handle);
    if (e == nullptr) {
        return;
    }
    const RetireRecordId retireId = e->retireId;
    const std::uint64_t h = e->keyHash;
    const bool isCompute = e->isCompute;
    static_cast<void>(m_impl->pool.destroy(handle));

    auto& buckets = isCompute ? m_impl->computeBuckets : m_impl->graphicsBuckets;
    if (const auto it = buckets.find(h); it != buckets.end()) {
        std::erase(it->second, handle);
        if (it->second.empty()) {
            buckets.erase(it);
        }
    }
    if (retireId != kInvalidRetireRecordId) {
        m_impl->retireQueue->retire(retireId);
    }
}

std::size_t PipelineCache::cachedPipelineCount() const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->pool.size();
}

} // namespace ar::rhi
