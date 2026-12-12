#include "vulkan/pipeline/PipelineCache.h"

#include <algorithm>
#include <array>
#include <vector>

#include "vulkan/VulkanResult.h"
#include "vulkan/binding/BindingSystem.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/pipeline/ShaderLibrary.h"
#include "vulkan/pipeline/ShaderValidator.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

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
    return face == FrontFace::Clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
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
            mapEntries.push_back(
                VkSpecializationMapEntry{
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

} // namespace

std::unique_ptr<PipelineCache> PipelineCache::Impl::create(
    const detail::VulkanDevice& vulkan,
    RetireQueue& retireQueue,
    BindingSystem& binding,
    ShaderLibrary& shaders,
    const detail::DriverPipelineCache* driverCache) {
    auto impl = std::make_unique<Impl>();
    impl->vulkan = &vulkan;
    impl->retireQueue = &retireQueue;
    impl->binding = &binding;
    impl->shaders = &shaders;
    impl->driverCache = driverCache;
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

std::expected<VkPipeline, core::Error> PipelineCache::Impl::buildComputeVkPipeline(
    VkShaderModule shaderModule,
    const ShaderMeta& shaderMeta,
    std::span<const SpecializationEntry> sortedSpecs,
    std::string_view debugName) const {
    const bool useHeap = binding->backend() == BindingBackend::DescriptorHeap14;
    const auto heapMappings = detail::RhiAccess::impl(*binding).heapMappings();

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
    ci.stage.module = shaderModule;
    ci.stage.pName = shaderMeta.entryPoint.c_str();
    ci.stage.pSpecializationInfo = builtSpec.build(sortedSpecs);
    ci.layout = useHeap ? VK_NULL_HANDLE : detail::RhiAccess::impl(*binding).pipelineLayout();

    const VkPipelineCache vkCache =
        driverCache != nullptr ? driverCache->vkCache() : VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult res = vulkan->table().vkCreateComputePipelines(
        vulkan->vkDevice(), vkCache, 1u, &ci, nullptr, &pipeline);
    if (res != VK_SUCCESS) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateComputePipelines failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    if (!debugName.empty()) {
        vulkan->setObjectName(
            VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<std::uint64_t>(pipeline), debugName);
    }
    return pipeline;
}

std::expected<VkPipeline, core::Error> PipelineCache::Impl::buildGraphicsVkPipeline(
    VkShaderModule vertModule,
    const ShaderMeta& vertMeta,
    VkShaderModule fragModule,
    const ShaderMeta* fragMeta,
    const GraphicsPipelineDesc& desc,
    std::span<const SpecializationEntry> sortedVertSpecs,
    std::span<const SpecializationEntry> sortedFragSpecs,
    std::string_view debugName) const {
    const bool useHeap = binding->backend() == BindingBackend::DescriptorHeap14;
    const auto heapMappings = detail::RhiAccess::impl(*binding).heapMappings();

    VkShaderDescriptorSetAndBindingMappingInfoEXT vertMapping{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT};
    vertMapping.mappingCount = static_cast<std::uint32_t>(heapMappings.size());
    vertMapping.pMappings = heapMappings.data();

    VkShaderDescriptorSetAndBindingMappingInfoEXT fragMapping = vertMapping;

    BuiltSpecialization vertSpec;
    BuiltSpecialization fragSpec;
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    stages.reserve(fragMeta != nullptr ? 2u : 1u);

    VkPipelineShaderStageCreateInfo vsStage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    vsStage.pNext = useHeap ? &vertMapping : nullptr;
    vsStage.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vsStage.module = vertModule;
    vsStage.pName = vertMeta.entryPoint.c_str();
    vsStage.pSpecializationInfo = vertSpec.build(sortedVertSpecs);
    stages.push_back(vsStage);

    if (fragMeta != nullptr && fragModule != VK_NULL_HANDLE) {
        VkPipelineShaderStageCreateInfo fsStage{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        fsStage.pNext = useHeap ? &fragMapping : nullptr;
        fsStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        fsStage.module = fragModule;
        fsStage.pName = fragMeta->entryPoint.c_str();
        fsStage.pSpecializationInfo = fragSpec.build(sortedFragSpecs);
        stages.push_back(fsStage);
    }

    std::vector<VkVertexInputBindingDescription> vkBindings;
    vkBindings.reserve(desc.vertexInput.bindings.size());
    for (const auto& b : desc.vertexInput.bindings) {
        vkBindings.push_back(
            VkVertexInputBindingDescription{
                b.binding,
                b.stride,
                b.inputRate == VertexInputRate::PerInstance ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                            : VK_VERTEX_INPUT_RATE_VERTEX});
    }
    std::vector<VkVertexInputAttributeDescription> vkAttrs;
    vkAttrs.reserve(desc.vertexInput.attributes.size());
    for (const auto& a : desc.vertexInput.attributes) {
        vkAttrs.push_back(
            VkVertexInputAttributeDescription{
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
        if (i > 0u && !(desc.colorBlends[i] == desc.colorBlends[0]) &&
            !vulkan->caps().supportsIndependentBlend) {
            return std::unexpected(pipeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                "Graphics pipeline requires Vulkan independentBlend feature for differing "
                "per-attachment blend states"));
        }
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
    ci.layout = useHeap ? VK_NULL_HANDLE : detail::RhiAccess::impl(*binding).pipelineLayout();

    const VkPipelineCache vkCache =
        driverCache != nullptr ? driverCache->vkCache() : VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult res = vulkan->table().vkCreateGraphicsPipelines(
        vulkan->vkDevice(), vkCache, 1u, &ci, nullptr, &pipeline);
    if (res != VK_SUCCESS) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateGraphicsPipelines failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    if (!debugName.empty()) {
        vulkan->setObjectName(
            VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<std::uint64_t>(pipeline), debugName);
    }
    return pipeline;
}

std::expected<PipelineCache::Impl::PreparedShaderReload, core::Error>
PipelineCache::Impl::prepareShaderReload(
    ShaderHandle targetShader, VkShaderModule candidateModule, const ShaderMeta& candidateMeta) {
    ownerThread.assertOwnerThread();
    PreparedShaderReload prepared;
    std::vector<PipelineHandle> dependents;
    pool.forEach([&](PipelineHandle handle, const Entry& e) {
        if ((e.isCompute && e.computeShader == targetShader) ||
            (!e.isCompute &&
             (e.vertexShader == targetShader || e.fragmentShader == targetShader))) {
            dependents.push_back(handle);
        }
    });

    const std::uint64_t layoutHash = detail::RhiAccess::impl(*binding).backendLayoutHash();

    for (const PipelineHandle handle : dependents) {
        const Entry* entry = pool.tryGet(handle);
        if (entry == nullptr) {
            continue;
        }
        PreparedPipelineSwap swap{};
        swap.handle = handle;
        swap.isCompute = entry->isCompute;

        if (entry->isCompute) {
            if (auto ok = detail::ShaderValidator::validateCompute(candidateMeta, *binding); !ok) {
                discardPreparedReload(prepared);
                return std::unexpected(std::move(ok.error()));
            }
            swap.newComputeKey = detail::buildCanonicalComputeKey(
                layoutHash,
                candidateMeta.contentHash64,
                candidateMeta.entryPoint,
                entry->computeDesc.specs);
            swap.newKeyHash = detail::hashComputeKey(swap.newComputeKey);

            auto built = buildComputeVkPipeline(
                candidateModule, candidateMeta, swap.newComputeKey.specs, entry->ownedDebugName);
            if (!built) {
                discardPreparedReload(prepared);
                return std::unexpected(std::move(built.error()));
            }
            swap.newPipeline = *built;
        } else {
            VkShaderModule vertMod = VK_NULL_HANDLE;
            ShaderMeta vertMeta{};
            if (entry->vertexShader == targetShader) {
                vertMod = candidateModule;
                vertMeta = candidateMeta;
            } else {
                const auto resolved =
                    detail::RhiAccess::impl(*shaders).resolve(entry->vertexShader);
                if (!resolved) {
                    discardPreparedReload(prepared);
                    return std::unexpected(pipeError(
                        core::ErrorCategory::InvalidState,
                        core::ErrorStage::Validation,
                        "dependent graphics pipeline references a destroyed vertex shader"));
                }
                vertMod = resolved->module;
                vertMeta = resolved->meta;
            }

            VkShaderModule fragMod = VK_NULL_HANDLE;
            std::optional<ShaderMeta> fragMeta;
            if (entry->fragmentShader.valid()) {
                if (entry->fragmentShader == targetShader) {
                    fragMod = candidateModule;
                    fragMeta = candidateMeta;
                } else {
                    const auto resolved =
                        detail::RhiAccess::impl(*shaders).resolve(entry->fragmentShader);
                    if (!resolved) {
                        discardPreparedReload(prepared);
                        return std::unexpected(pipeError(
                            core::ErrorCategory::InvalidState,
                            core::ErrorStage::Validation,
                            "dependent graphics pipeline references a destroyed fragment shader"));
                    }
                    fragMod = resolved->module;
                    fragMeta = resolved->meta;
                }
            }

            if (auto ok = detail::ShaderValidator::validateGraphics(
                    vertMeta,
                    fragMeta.has_value() ? &(*fragMeta) : nullptr,
                    entry->graphicsDesc,
                    *binding);
                !ok) {
                discardPreparedReload(prepared);
                return std::unexpected(std::move(ok.error()));
            }

            swap.newGraphicsKey = detail::buildCanonicalGraphicsKey(
                layoutHash,
                vertMeta.contentHash64,
                vertMeta.entryPoint,
                fragMeta.has_value() ? fragMeta->contentHash64 : 0u,
                fragMeta.has_value() ? std::string_view(fragMeta->entryPoint) : std::string_view{},
                entry->graphicsDesc);
            swap.newKeyHash = detail::hashGraphicsKey(swap.newGraphicsKey);

            auto built = buildGraphicsVkPipeline(
                vertMod,
                vertMeta,
                fragMod,
                fragMeta.has_value() ? &(*fragMeta) : nullptr,
                entry->graphicsDesc,
                swap.newGraphicsKey.vertSpecs,
                swap.newGraphicsKey.fragSpecs,
                entry->ownedDebugName);
            if (!built) {
                discardPreparedReload(prepared);
                return std::unexpected(std::move(built.error()));
            }
            swap.newPipeline = *built;
        }
        prepared.swaps.push_back(std::move(swap));
    }

    return prepared;
}

void PipelineCache::Impl::discardPreparedReload(PreparedShaderReload& prepared) const noexcept {
    if (vulkan != nullptr && vulkan->vkDevice() != VK_NULL_HANDLE &&
        vulkan->table().vkDestroyPipeline != nullptr) {
        for (auto& swap : prepared.swaps) {
            if (swap.newPipeline != VK_NULL_HANDLE) {
                vulkan->table().vkDestroyPipeline(vulkan->vkDevice(), swap.newPipeline, nullptr);
                swap.newPipeline = VK_NULL_HANDLE;
            }
        }
    }
    prepared.swaps.clear();
}

std::size_t PipelineCache::Impl::commitShaderReload(PreparedShaderReload&& prepared) {
    ownerThread.assertOwnerThread();
    std::size_t swapped = 0u;
    VkDevice vkDev = vulkan->vkDevice();
    PFN_vkDestroyPipeline destroyFn = vulkan->table().vkDestroyPipeline;

    for (auto& swap : prepared.swaps) {
        Entry* entry = pool.tryGet(swap.handle);
        if (entry == nullptr) {
            if (swap.newPipeline != VK_NULL_HANDLE) {
                destroyFn(vkDev, swap.newPipeline, nullptr);
            }
            continue;
        }

        auto& buckets = entry->isCompute ? computeBuckets : graphicsBuckets;
        if (const auto it = buckets.find(entry->keyHash); it != buckets.end()) {
            std::erase(it->second, swap.handle);
            if (it->second.empty()) {
                buckets.erase(it);
            }
        }

        VkPipeline newPipe = swap.newPipeline;
        const RetireRecordId newRetireId = retireQueue->track(
            RetireResourceKind::Pipeline,
            [vkDev, destroyFn, newPipe]() noexcept { destroyFn(vkDev, newPipe, nullptr); });

        const RetireRecordId oldRetireId = entry->retireId;
        entry->pipeline = newPipe;
        entry->retireId = newRetireId;
        entry->keyHash = swap.newKeyHash;
        if (entry->isCompute) {
            entry->computeKey = std::move(swap.newComputeKey);
        } else {
            entry->graphicsKey = std::move(swap.newGraphicsKey);
        }
        buckets[entry->keyHash].push_back(swap.handle);
        swap.newPipeline = VK_NULL_HANDLE;

        if (oldRetireId != kInvalidRetireRecordId) {
            retireQueue->retire(oldRetireId);
        }
        ++swapped;
    }

    prepared.swaps.clear();
    return swapped;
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
    const auto shader = detail::RhiAccess::impl(*m_impl->shaders).resolve(desc.computeShader);
    if (!shader) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ComputePipelineDesc requires a valid Compute ShaderHandle"));
    }
    if (auto ok = detail::ShaderValidator::validateCompute(shader->meta, *m_impl->binding); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    auto key = detail::buildCanonicalComputeKey(
        detail::RhiAccess::impl(*m_impl->binding).backendLayoutHash(),
        shader->meta.contentHash64,
        shader->meta.entryPoint,
        desc.specs);
    const std::uint64_t h = detail::hashComputeKey(key);

    if (const auto it = m_impl->computeBuckets.find(h); it != m_impl->computeBuckets.end()) {
        for (const PipelineHandle existing : it->second) {
            if (const Impl::Entry* e = m_impl->pool.tryGet(existing);
                e != nullptr && e->isCompute && e->computeKey == key) {
                ++m_impl->hitCount;
                return existing;
            }
        }
    }

    ++m_impl->missCount;
    auto built =
        m_impl->buildComputeVkPipeline(shader->module, shader->meta, key.specs, desc.debugName);
    if (!built) {
        return std::unexpected(std::move(built.error()));
    }
    VkPipeline pipeline = *built;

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
    entry.computeShader = desc.computeShader;
    entry.computeDesc = desc;
    entry.ownedDebugName = std::string(desc.debugName);
    entry.computeDesc.debugName = {};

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
    const auto vert = detail::RhiAccess::impl(*m_impl->shaders).resolve(desc.vertexShader);
    if (!vert) {
        return std::unexpected(pipeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "GraphicsPipelineDesc requires a valid Vertex ShaderHandle"));
    }
    std::optional<ResolvedShader> frag;
    if (desc.fragmentShader.valid()) {
        frag = detail::RhiAccess::impl(*m_impl->shaders).resolve(desc.fragmentShader);
        if (!frag) {
            return std::unexpected(pipeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GraphicsPipelineDesc fragmentShader handle is invalid or destroyed"));
        }
    }

    if (auto ok = detail::ShaderValidator::validateGraphics(
            vert->meta, frag.has_value() ? &frag->meta : nullptr, desc, *m_impl->binding);
        !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    auto key = detail::buildCanonicalGraphicsKey(
        detail::RhiAccess::impl(*m_impl->binding).backendLayoutHash(),
        vert->meta.contentHash64,
        vert->meta.entryPoint,
        frag.has_value() ? frag->meta.contentHash64 : 0u,
        frag.has_value() ? std::string_view(frag->meta.entryPoint) : std::string_view{},
        desc);
    const std::uint64_t h = detail::hashGraphicsKey(key);

    if (const auto it = m_impl->graphicsBuckets.find(h); it != m_impl->graphicsBuckets.end()) {
        for (const PipelineHandle existing : it->second) {
            if (const Impl::Entry* e = m_impl->pool.tryGet(existing);
                e != nullptr && !e->isCompute && e->graphicsKey == key) {
                ++m_impl->hitCount;
                return existing;
            }
        }
    }

    ++m_impl->missCount;
    auto built = m_impl->buildGraphicsVkPipeline(
        vert->module,
        vert->meta,
        frag.has_value() ? frag->module : VK_NULL_HANDLE,
        frag.has_value() ? &frag->meta : nullptr,
        desc,
        key.vertSpecs,
        key.fragSpecs,
        desc.debugName);
    if (!built) {
        return std::unexpected(std::move(built.error()));
    }
    VkPipeline pipeline = *built;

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
    entry.vertexShader = desc.vertexShader;
    entry.fragmentShader = desc.fragmentShader;
    entry.graphicsDesc = desc;
    entry.ownedDebugName = std::string(desc.debugName);
    entry.graphicsDesc.debugName = {};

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

std::expected<std::size_t, core::Error> PipelineCache::prewarm(
    std::span<const GraphicsPipelineDesc> graphicsDescs,
    std::span<const ComputePipelineDesc> computeDescs) {
    m_impl->ownerThread.assertOwnerThread();
    const std::uint64_t missesBefore = m_impl->missCount;
    for (const auto& gd : graphicsDescs) {
        if (auto p = getOrCreateGraphicsPipeline(gd); !p) {
            return std::unexpected(std::move(p.error()));
        }
    }
    for (const auto& cd : computeDescs) {
        if (auto p = getOrCreateComputePipeline(cd); !p) {
            return std::unexpected(std::move(p.error()));
        }
    }
    return static_cast<std::size_t>(m_impl->missCount - missesBefore);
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

std::uint64_t PipelineCache::cacheHits() const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->hitCount;
}

std::uint64_t PipelineCache::cacheMisses() const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->missCount;
}

DriverCacheStatus PipelineCache::driverCacheStatus() const noexcept {
    m_impl->ownerThread.assertOwnerThread();
    return m_impl->driverCache != nullptr ? m_impl->driverCache->status() : DriverCacheStatus{};
}

} // namespace ar::rhi
