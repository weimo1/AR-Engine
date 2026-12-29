#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>
#include <spirv_reflect.h>

#include "BindlessSlots.h"
#include "FrameGpu.h"
#include "HzbOcclusionGpu.h"
#include "InstanceGpu.h"
#include "LightGpu.h"
#include "MaterialGpu.h"
#include "PushConstants.h"
#include "SdsmGpu.h"
#include "ShadowCascadeGpu.h"
#include "core/Hash.h"

namespace {

constexpr const char* kToolVersion = "ar_shader_reflect 1.1 (Khronos SPIRV-Reflect)";

struct ExpectedField {
    const char* name = nullptr;
    std::uint32_t offset = 0u;
    std::uint32_t size = 0u;
    std::uint32_t matrixStride = 0u; // non-zero for mat4 fields
};

struct ExpectedDto {
    const char* name = nullptr;
    std::uint32_t totalSize = 0u;
    std::vector<ExpectedField> fields;
};

#define AR_FIELD(Struct, Member)                                                                   \
    ExpectedField{                                                                                 \
        #Member,                                                                                   \
        static_cast<std::uint32_t>(offsetof(Struct, Member)),                                      \
        static_cast<std::uint32_t>(sizeof(Struct::Member)),                                        \
        0u}

#define AR_MAT4_FIELD(Struct, Member)                                                              \
    ExpectedField{                                                                                 \
        #Member,                                                                                   \
        static_cast<std::uint32_t>(offsetof(Struct, Member)),                                      \
        static_cast<std::uint32_t>(sizeof(Struct::Member)),                                        \
        16u}

std::unordered_map<std::string, ExpectedDto> buildSharedDtoRegistry() {
    using namespace ar::gpu;
    std::unordered_map<std::string, ExpectedDto> reg;

    reg["FrameGpu"] = ExpectedDto{
        "FrameGpu",
        static_cast<std::uint32_t>(sizeof(FrameGpu)),
        {
            AR_MAT4_FIELD(FrameGpu, view),
            AR_MAT4_FIELD(FrameGpu, proj),
            AR_MAT4_FIELD(FrameGpu, viewProj),
            AR_MAT4_FIELD(FrameGpu, invViewProj),
            AR_FIELD(FrameGpu, cameraPosAndTime),
            AR_FIELD(FrameGpu, viewportAndInvExtent),
            AR_FIELD(FrameGpu, nearFarAndFlags),
            AR_FIELD(FrameGpu, frameMeta),
        }};

    reg["InstanceGpu"] = ExpectedDto{
        "InstanceGpu",
        static_cast<std::uint32_t>(sizeof(InstanceGpu)),
        {
            AR_MAT4_FIELD(InstanceGpu, modelMatrix),
            AR_FIELD(InstanceGpu, normalColumn0),
            AR_FIELD(InstanceGpu, normalColumn1),
            AR_FIELD(InstanceGpu, normalColumn2),
            AR_FIELD(InstanceGpu, boundsMin),
            AR_FIELD(InstanceGpu, boundsMax),
            AR_FIELD(InstanceGpu, firstIndex),
            AR_FIELD(InstanceGpu, indexCount),
            AR_FIELD(InstanceGpu, vertexOffset),
            AR_FIELD(InstanceGpu, materialIndex),
        }};

    reg["MaterialGpu"] = ExpectedDto{
        "MaterialGpu",
        static_cast<std::uint32_t>(sizeof(MaterialGpu)),
        {
            AR_FIELD(MaterialGpu, baseColorFactor),
            AR_FIELD(MaterialGpu, emissiveFactorAndNormalScale),
            AR_FIELD(MaterialGpu, metallicRoughnessAoCutoff),
            AR_FIELD(MaterialGpu, uvScaleOffset),
            AR_FIELD(MaterialGpu, textureSlots0),
            AR_FIELD(MaterialGpu, textureSlots1),
            AR_FIELD(MaterialGpu, flagsAndMeta),
            AR_FIELD(MaterialGpu, reserved),
        }};

    reg["LightGpu"] = ExpectedDto{
        "LightGpu",
        static_cast<std::uint32_t>(sizeof(LightGpu)),
        {
            AR_FIELD(LightGpu, directionAndIntensity),
            AR_FIELD(LightGpu, colorAndShadowBias),
            AR_MAT4_FIELD(LightGpu, lightViewProj),
            AR_FIELD(LightGpu, shadowAndEnvSlots),
            AR_FIELD(LightGpu, envParams),
        }};

    reg["LocalLightGpu"] = ExpectedDto{
        "LocalLightGpu",
        static_cast<std::uint32_t>(sizeof(LocalLightGpu)),
        {
            AR_FIELD(LocalLightGpu, positionAndRange),
            AR_FIELD(LocalLightGpu, directionAndCosOuter),
            AR_FIELD(LocalLightGpu, colorAndIntensity),
            AR_FIELD(LocalLightGpu, cosInner),
            AR_FIELD(LocalLightGpu, kind),
            AR_FIELD(LocalLightGpu, enabled),
            AR_FIELD(LocalLightGpu, pad0),
        }};

    reg["ShadowCascadeGpu"] = ExpectedDto{
        "ShadowCascadeGpu",
        static_cast<std::uint32_t>(sizeof(ShadowCascadeGpu)),
        {
            AR_FIELD(ShadowCascadeGpu, meta),
            AR_FIELD(ShadowCascadeGpu, params),
            AR_MAT4_FIELD(ShadowCascadeGpu, lightViewProj),
            AR_FIELD(ShadowCascadeGpu, splitAndBias),
            AR_FIELD(ShadowCascadeGpu, texelAndBlend),
        }};
    reg["HzbOcclusionResultGpu"] = ExpectedDto{
        "HzbOcclusionResultGpu",
        static_cast<std::uint32_t>(sizeof(HzbOcclusionResultGpu)),
        {
            AR_FIELD(HzbOcclusionResultGpu, projectedRectPx),
            AR_FIELD(HzbOcclusionResultGpu, nearestDepth),
            AR_FIELD(HzbOcclusionResultGpu, furthestDepth),
            AR_FIELD(HzbOcclusionResultGpu, selectedMip),
            AR_FIELD(HzbOcclusionResultGpu, visibility),
            AR_FIELD(HzbOcclusionResultGpu, rejectReason),
            AR_FIELD(HzbOcclusionResultGpu, coveredTexelCount),
            AR_FIELD(HzbOcclusionResultGpu, pad0),
            AR_FIELD(HzbOcclusionResultGpu, pad1),
            AR_FIELD(HzbOcclusionResultGpu, texelBounds),
        }};
    reg["HzbOcclusionSummaryGpu"] = ExpectedDto{
        "HzbOcclusionSummaryGpu",
        static_cast<std::uint32_t>(sizeof(HzbOcclusionSummaryGpu)),
        {
            AR_FIELD(HzbOcclusionSummaryGpu, testedCount),
            AR_FIELD(HzbOcclusionSummaryGpu, occludedCount),
            AR_FIELD(HzbOcclusionSummaryGpu, visibleDepthCount),
            AR_FIELD(HzbOcclusionSummaryGpu, conservativeKeepCount),
        }};
    reg["HzbCullStatsGpu"] = ExpectedDto{
        "HzbCullStatsGpu",
        static_cast<std::uint32_t>(sizeof(HzbCullStatsGpu)),
        {
            AR_FIELD(HzbCullStatsGpu, totalInstances),
            AR_FIELD(HzbCullStatsGpu, frustumVisible),
            AR_FIELD(HzbCullStatsGpu, occlusionCulled),
            AR_FIELD(HzbCullStatsGpu, conservativeVisible),
            AR_FIELD(HzbCullStatsGpu, mainVisible),
            AR_FIELD(HzbCullStatsGpu, retested),
            AR_FIELD(HzbCullStatsGpu, recovered),
            AR_FIELD(HzbCullStatsGpu, finalVisible),
        }};
    reg["SceneDepthRangeGpu"] = ExpectedDto{
        "SceneDepthRangeGpu",
        static_cast<std::uint32_t>(sizeof(SceneDepthRangeGpu)),
        {
            AR_FIELD(SceneDepthRangeGpu, minDeviceZBits),
            AR_FIELD(SceneDepthRangeGpu, maxDeviceZBits),
            AR_FIELD(SceneDepthRangeGpu, validPixelCount),
            AR_FIELD(SceneDepthRangeGpu, flags),
        }};
    reg["ShadowRangeHistoryGpu"] = ExpectedDto{
        "ShadowRangeHistoryGpu",
        static_cast<std::uint32_t>(sizeof(ShadowRangeHistoryGpu)),
        {
            AR_FIELD(ShadowRangeHistoryGpu, effectiveRange),
            AR_FIELD(ShadowRangeHistoryGpu, meta),
        }};
    reg["SdsmReadbackStatsGpu"] = ExpectedDto{
        "SdsmReadbackStatsGpu",
        static_cast<std::uint32_t>(sizeof(SdsmReadbackStatsGpu)),
        {
            AR_FIELD(SdsmReadbackStatsGpu, rawAndEffectiveRange),
            AR_FIELD(SdsmReadbackStatsGpu, splitFar),
            AR_FIELD(SdsmReadbackStatsGpu, worldTexelSize),
            AR_FIELD(SdsmReadbackStatsGpu, meta),
        }};
    reg["CascadePrepareParamsGpu"] = ExpectedDto{
        "CascadePrepareParamsGpu",
        static_cast<std::uint32_t>(sizeof(CascadePrepareParamsGpu)),
        {
            AR_MAT4_FIELD(CascadePrepareParamsGpu, invView),
            AR_MAT4_FIELD(CascadePrepareParamsGpu, invUnjitteredProj),
            AR_MAT4_FIELD(CascadePrepareParamsGpu, lightBasisView),
            AR_MAT4_FIELD(CascadePrepareParamsGpu, invLightBasisView),
            AR_FIELD(CascadePrepareParamsGpu, lightDirAndSceneMaxZ),
            AR_FIELD(CascadePrepareParamsGpu, cameraClipAndShadow),
            AR_FIELD(CascadePrepareParamsGpu, biasAndFilter),
            AR_FIELD(CascadePrepareParamsGpu, adaptiveAndFade),
            AR_FIELD(CascadePrepareParamsGpu, transparentBounds),
            AR_FIELD(CascadePrepareParamsGpu, configMeta),
        }};

    reg["DisplayPushParams"] = ExpectedDto{
        "DisplayPushParams",
        static_cast<std::uint32_t>(sizeof(DisplayPushParams)),
        {
            AR_FIELD(DisplayPushParams, hdrImageSlot),
            AR_FIELD(DisplayPushParams, linearSamplerSlot),
            AR_FIELD(DisplayPushParams, debugMode),
            AR_FIELD(DisplayPushParams, flags),
            AR_FIELD(DisplayPushParams, exposureScale),
            AR_FIELD(DisplayPushParams, gamma),
            AR_FIELD(DisplayPushParams, pad0),
            AR_FIELD(DisplayPushParams, pad1),
        }};

    reg["ShadowCubePushParams"] = ExpectedDto{
        "ShadowCubePushParams",
        static_cast<std::uint32_t>(sizeof(ShadowCubePushParams)),
        {
            AR_FIELD(ShadowCubePushParams, shadowDepthSlot),
            AR_FIELD(ShadowCubePushParams, shadowSamplerSlot),
            AR_FIELD(ShadowCubePushParams, envCubeSlot),
            AR_FIELD(ShadowCubePushParams, envSamplerSlot),
            AR_FIELD(ShadowCubePushParams, refDepth),
            AR_FIELD(ShadowCubePushParams, envMip),
            AR_FIELD(ShadowCubePushParams, shadowWeight),
            AR_FIELD(ShadowCubePushParams, pad0),
            AR_FIELD(ShadowCubePushParams, sampleDirAndPad),
        }};

    reg["RenderShadowPushParams"] = ExpectedDto{
        "RenderShadowPushParams",
        static_cast<std::uint32_t>(sizeof(RenderShadowPushParams)),
        {AR_MAT4_FIELD(RenderShadowPushParams, lightViewProj),
         AR_FIELD(RenderShadowPushParams, instancesSlot),
         AR_FIELD(RenderShadowPushParams, materialsSlot),
         AR_FIELD(RenderShadowPushParams, samplerSlot),
         AR_FIELD(RenderShadowPushParams, flags),
         AR_FIELD(RenderShadowPushParams, cascadeBufferSlot),
         AR_FIELD(RenderShadowPushParams, cascadeIndex),
         AR_FIELD(RenderShadowPushParams, pad1),
         AR_FIELD(RenderShadowPushParams, pad2)}};
    reg["RenderSceneDepthRangePushParams"] = ExpectedDto{
        "RenderSceneDepthRangePushParams",
        static_cast<std::uint32_t>(sizeof(RenderSceneDepthRangePushParams)),
        {AR_FIELD(RenderSceneDepthRangePushParams, depthSlot),
         AR_FIELD(RenderSceneDepthRangePushParams, rangeBufferSlot),
         AR_FIELD(RenderSceneDepthRangePushParams, width),
         AR_FIELD(RenderSceneDepthRangePushParams, height),
         AR_FIELD(RenderSceneDepthRangePushParams, pad0),
         AR_FIELD(RenderSceneDepthRangePushParams, pad1),
         AR_FIELD(RenderSceneDepthRangePushParams, pad2),
         AR_FIELD(RenderSceneDepthRangePushParams, pad3)}};
    reg["RenderCascadePreparePushParams"] = ExpectedDto{
        "RenderCascadePreparePushParams",
        static_cast<std::uint32_t>(sizeof(RenderCascadePreparePushParams)),
        {AR_FIELD(RenderCascadePreparePushParams, paramsSlot),
         AR_FIELD(RenderCascadePreparePushParams, depthRangeSlot),
         AR_FIELD(RenderCascadePreparePushParams, prevHistorySlot),
         AR_FIELD(RenderCascadePreparePushParams, nextHistorySlot),
         AR_FIELD(RenderCascadePreparePushParams, outCascadeSlot),
         AR_FIELD(RenderCascadePreparePushParams, outFrameSlot0),
         AR_FIELD(RenderCascadePreparePushParams, outFrameSlot1),
         AR_FIELD(RenderCascadePreparePushParams, outFrameSlot2),
         AR_FIELD(RenderCascadePreparePushParams, outFrameSlot3),
         AR_FIELD(RenderCascadePreparePushParams, outStatsSlot),
         AR_FIELD(RenderCascadePreparePushParams, pad0),
         AR_FIELD(RenderCascadePreparePushParams, pad1)}};
    reg["RenderSdsmDebugVisPushParams"] = ExpectedDto{
        "RenderSdsmDebugVisPushParams",
        static_cast<std::uint32_t>(sizeof(RenderSdsmDebugVisPushParams)),
        {AR_FIELD(RenderSdsmDebugVisPushParams, depthSlot),
         AR_FIELD(RenderSdsmDebugVisPushParams, frameSlot),
         AR_FIELD(RenderSdsmDebugVisPushParams, activeCascadeSlot),
         AR_FIELD(RenderSdsmDebugVisPushParams, fixedCascadeSlot),
         AR_FIELD(RenderSdsmDebugVisPushParams, statsSlot),
         AR_FIELD(RenderSdsmDebugVisPushParams, outputSlot),
         AR_FIELD(RenderSdsmDebugVisPushParams, width),
         AR_FIELD(RenderSdsmDebugVisPushParams, height),
         AR_FIELD(RenderSdsmDebugVisPushParams, debugMode),
         AR_FIELD(RenderSdsmDebugVisPushParams, pad0),
         AR_FIELD(RenderSdsmDebugVisPushParams, pad1),
         AR_FIELD(RenderSdsmDebugVisPushParams, pad2)}};
    reg["RenderLightingPushParams"] = ExpectedDto{
        "RenderLightingPushParams",
        static_cast<std::uint32_t>(sizeof(RenderLightingPushParams)),
        {AR_FIELD(RenderLightingPushParams, baseSlot),
         AR_FIELD(RenderLightingPushParams, normalSlot),
         AR_FIELD(RenderLightingPushParams, materialSlot),
         AR_FIELD(RenderLightingPushParams, emissiveSlot),
         AR_FIELD(RenderLightingPushParams, depthSlot),
         AR_FIELD(RenderLightingPushParams, frameSlot),
         AR_FIELD(RenderLightingPushParams, lightSlot),
         AR_FIELD(RenderLightingPushParams, shadowSlot),
         AR_FIELD(RenderLightingPushParams, irradianceSlot),
         AR_FIELD(RenderLightingPushParams, specularSlot),
         AR_FIELD(RenderLightingPushParams, brdfSlot),
         AR_FIELD(RenderLightingPushParams, localLightsSlot),
         AR_FIELD(RenderLightingPushParams, linearSampler),
         AR_FIELD(RenderLightingPushParams, shadowSampler),
         AR_FIELD(RenderLightingPushParams, flags),
         AR_FIELD(RenderLightingPushParams, localLightCount),
         AR_FIELD(RenderLightingPushParams, depthBias),
         AR_FIELD(RenderLightingPushParams, pcfRadius),
         AR_FIELD(RenderLightingPushParams, environmentRotation),
         AR_FIELD(RenderLightingPushParams, gtaoSlot),
         AR_FIELD(RenderLightingPushParams, shadowCascadeSlot),
         AR_FIELD(RenderLightingPushParams, pad0),
         AR_FIELD(RenderLightingPushParams, pad1),
         AR_FIELD(RenderLightingPushParams, pad2)}};
    reg["RenderSkyboxPushParams"] = ExpectedDto{
        "RenderSkyboxPushParams",
        static_cast<std::uint32_t>(sizeof(RenderSkyboxPushParams)),
        {AR_FIELD(RenderSkyboxPushParams, depthSlot),
         AR_FIELD(RenderSkyboxPushParams, environmentSlot),
         AR_FIELD(RenderSkyboxPushParams, frameSlot),
         AR_FIELD(RenderSkyboxPushParams, samplerSlot),
         AR_FIELD(RenderSkyboxPushParams, intensity),
         AR_FIELD(RenderSkyboxPushParams, rotationRadians),
         AR_FIELD(RenderSkyboxPushParams, pad0),
         AR_FIELD(RenderSkyboxPushParams, pad1)}};
    reg["RenderMipPushParams"] = ExpectedDto{
        "RenderMipPushParams",
        static_cast<std::uint32_t>(sizeof(RenderMipPushParams)),
        {AR_FIELD(RenderMipPushParams, sourceSlot),
         AR_FIELD(RenderMipPushParams, destinationWidth),
         AR_FIELD(RenderMipPushParams, destinationHeight),
         AR_FIELD(RenderMipPushParams, pad0)}};
    reg["RenderTransparentPushParams"] = ExpectedDto{
        "RenderTransparentPushParams",
        static_cast<std::uint32_t>(sizeof(RenderTransparentPushParams)),
        {AR_FIELD(RenderTransparentPushParams, instancesSlot),
         AR_FIELD(RenderTransparentPushParams, materialsSlot),
         AR_FIELD(RenderTransparentPushParams, frameSlot),
         AR_FIELD(RenderTransparentPushParams, lightSlot),
         AR_FIELD(RenderTransparentPushParams, localLightsSlot),
         AR_FIELD(RenderTransparentPushParams, shadowSlot),
         AR_FIELD(RenderTransparentPushParams, irradianceSlot),
         AR_FIELD(RenderTransparentPushParams, specularSlot),
         AR_FIELD(RenderTransparentPushParams, brdfSlot),
         AR_FIELD(RenderTransparentPushParams, materialSampler),
         AR_FIELD(RenderTransparentPushParams, linearSampler),
         AR_FIELD(RenderTransparentPushParams, shadowSampler),
         AR_FIELD(RenderTransparentPushParams, flags),
         AR_FIELD(RenderTransparentPushParams, localLightCount),
         AR_FIELD(RenderTransparentPushParams, depthBias),
         AR_FIELD(RenderTransparentPushParams, pcfRadius),
         AR_FIELD(RenderTransparentPushParams, environmentRotation),
         AR_FIELD(RenderTransparentPushParams, shadowCascadeSlot),
         AR_FIELD(RenderTransparentPushParams, pad1),
         AR_FIELD(RenderTransparentPushParams, pad2)}};
    reg["RenderOitCompositePushParams"] = ExpectedDto{
        "RenderOitCompositePushParams",
        static_cast<std::uint32_t>(sizeof(RenderOitCompositePushParams)),
        {AR_FIELD(RenderOitCompositePushParams, accumSlot),
         AR_FIELD(RenderOitCompositePushParams, revealageSlot),
         AR_FIELD(RenderOitCompositePushParams, pad0),
         AR_FIELD(RenderOitCompositePushParams, pad1)}};
    reg["RenderTemporalHistoryDepthPushParams"] = ExpectedDto{
        "RenderTemporalHistoryDepthPushParams",
        static_cast<std::uint32_t>(sizeof(RenderTemporalHistoryDepthPushParams)),
        {AR_FIELD(RenderTemporalHistoryDepthPushParams, depthSlot),
         AR_FIELD(RenderTemporalHistoryDepthPushParams, frameSlot),
         AR_FIELD(RenderTemporalHistoryDepthPushParams, outputWidth),
         AR_FIELD(RenderTemporalHistoryDepthPushParams, outputHeight)}};
    reg["RenderTaaResolvePushParams"] = ExpectedDto{
        "RenderTaaResolvePushParams",
        static_cast<std::uint32_t>(sizeof(RenderTaaResolvePushParams)),
        {AR_FIELD(RenderTaaResolvePushParams, currentHdrSlot),
         AR_FIELD(RenderTaaResolvePushParams, currentDepthSlot),
         AR_FIELD(RenderTaaResolvePushParams, motionSlot),
         AR_FIELD(RenderTaaResolvePushParams, prevHdrSlot),
         AR_FIELD(RenderTaaResolvePushParams, prevDepthSlot),
         AR_FIELD(RenderTaaResolvePushParams, reactiveSlot),
         AR_FIELD(RenderTaaResolvePushParams, frameSlot),
         AR_FIELD(RenderTaaResolvePushParams, temporalViewSlot),
         AR_FIELD(RenderTaaResolvePushParams, linearSamplerSlot),
         AR_FIELD(RenderTaaResolvePushParams, outHdrSlot),
         AR_FIELD(RenderTaaResolvePushParams, outDepthSlot),
         AR_FIELD(RenderTaaResolvePushParams, outDebugSlot),
         AR_FIELD(RenderTaaResolvePushParams, outputWidth),
         AR_FIELD(RenderTaaResolvePushParams, outputHeight),
         AR_FIELD(RenderTaaResolvePushParams, modeFlags),
         AR_FIELD(RenderTaaResolvePushParams, historyAge),
         AR_FIELD(RenderTaaResolvePushParams, baseHistoryWeight),
         AR_FIELD(RenderTaaResolvePushParams, minHistoryWeight),
         AR_FIELD(RenderTaaResolvePushParams, varianceGamma),
         AR_FIELD(RenderTaaResolvePushParams, depthAbsTolerance),
         AR_FIELD(RenderTaaResolvePushParams, depthRelTolerance),
         AR_FIELD(RenderTaaResolvePushParams, velocityRejectScale),
         AR_FIELD(RenderTaaResolvePushParams, reactiveStrength),
         AR_FIELD(RenderTaaResolvePushParams, pad0)}};
    reg["RenderGtaoDepthPushParams"] = ExpectedDto{
        "RenderGtaoDepthPushParams",
        static_cast<std::uint32_t>(sizeof(RenderGtaoDepthPushParams)),
        {AR_FIELD(RenderGtaoDepthPushParams, sourceSlot),
         AR_FIELD(RenderGtaoDepthPushParams, frameSlot),
         AR_FIELD(RenderGtaoDepthPushParams, outputWidth),
         AR_FIELD(RenderGtaoDepthPushParams, outputHeight),
         AR_FIELD(RenderGtaoDepthPushParams, radiusMeters),
         AR_FIELD(RenderGtaoDepthPushParams, falloff),
         AR_FIELD(RenderGtaoDepthPushParams, level),
         AR_FIELD(RenderGtaoDepthPushParams, pad)}};
    reg["RenderGtaoDepthComputePushParams"] = ExpectedDto{
        "RenderGtaoDepthComputePushParams",
        static_cast<std::uint32_t>(sizeof(RenderGtaoDepthComputePushParams)),
        {AR_FIELD(RenderGtaoDepthComputePushParams, depthSlot),
         AR_FIELD(RenderGtaoDepthComputePushParams, frameSlot),
         AR_FIELD(RenderGtaoDepthComputePushParams, outMip0Slot),
         AR_FIELD(RenderGtaoDepthComputePushParams, outMip1Slot),
         AR_FIELD(RenderGtaoDepthComputePushParams, outMip2Slot),
         AR_FIELD(RenderGtaoDepthComputePushParams, outMip3Slot),
         AR_FIELD(RenderGtaoDepthComputePushParams, outMip4Slot),
         AR_FIELD(RenderGtaoDepthComputePushParams, levelCount),
         AR_FIELD(RenderGtaoDepthComputePushParams, fullWidth),
         AR_FIELD(RenderGtaoDepthComputePushParams, fullHeight),
         AR_FIELD(RenderGtaoDepthComputePushParams, radiusMeters),
         AR_FIELD(RenderGtaoDepthComputePushParams, falloff)}};
    reg["RenderGtaoPushParams"] = ExpectedDto{
        "RenderGtaoPushParams",
        static_cast<std::uint32_t>(sizeof(RenderGtaoPushParams)),
        {AR_FIELD(RenderGtaoPushParams, depthSlot),
         AR_FIELD(RenderGtaoPushParams, normalSlot),
         AR_FIELD(RenderGtaoPushParams, frameSlot),
         AR_FIELD(RenderGtaoPushParams, outputWidth),
         AR_FIELD(RenderGtaoPushParams, outputHeight),
         AR_FIELD(RenderGtaoPushParams, radiusMeters),
         AR_FIELD(RenderGtaoPushParams, strength),
         AR_FIELD(RenderGtaoPushParams, falloff),
         AR_FIELD(RenderGtaoPushParams, sliceCount),
         AR_FIELD(RenderGtaoPushParams, stepsPerSide),
         AR_FIELD(RenderGtaoPushParams, mipDepthSlot),
         AR_FIELD(RenderGtaoPushParams, maxDepthMip),
         AR_FIELD(RenderGtaoPushParams, smoothDepthLod),
         AR_FIELD(RenderGtaoPushParams, maxScreenRadiusPx),
         AR_FIELD(RenderGtaoPushParams, thicknessMode),
         AR_FIELD(RenderGtaoPushParams, thicknessHeuristic),
         AR_FIELD(RenderGtaoPushParams, outAoSlot),
         AR_FIELD(RenderGtaoPushParams, temporalPhase),
         AR_FIELD(RenderGtaoPushParams, temporalFlags),
         AR_FIELD(RenderGtaoPushParams, pad2)}};
    reg["RenderGtaoBlurPushParams"] = ExpectedDto{
        "RenderGtaoBlurPushParams",
        static_cast<std::uint32_t>(sizeof(RenderGtaoBlurPushParams)),
        {AR_FIELD(RenderGtaoBlurPushParams, rawAoSlot),
         AR_FIELD(RenderGtaoBlurPushParams, depthSlot),
         AR_FIELD(RenderGtaoBlurPushParams, normalSlot),
         AR_FIELD(RenderGtaoBlurPushParams, frameSlot),
         AR_FIELD(RenderGtaoBlurPushParams, outputWidth),
         AR_FIELD(RenderGtaoBlurPushParams, outputHeight),
         AR_FIELD(RenderGtaoBlurPushParams, outAoSlot),
         AR_FIELD(RenderGtaoBlurPushParams, pad0)}};
    reg["RenderGtaoTemporalPushParams"] = ExpectedDto{
        "RenderGtaoTemporalPushParams",
        static_cast<std::uint32_t>(sizeof(RenderGtaoTemporalPushParams)),
        {AR_FIELD(RenderGtaoTemporalPushParams, currentAoSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, currentDepthSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, motionSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, prevAoSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, prevDepthSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, frameSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, temporalViewSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, linearSamplerSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, outAoSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, outRefDepthSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, outDebugSlot),
         AR_FIELD(RenderGtaoTemporalPushParams, outputWidth),
         AR_FIELD(RenderGtaoTemporalPushParams, outputHeight),
         AR_FIELD(RenderGtaoTemporalPushParams, modeFlags),
         AR_FIELD(RenderGtaoTemporalPushParams, historyAge),
         AR_FIELD(RenderGtaoTemporalPushParams, baseHistoryWeight),
         AR_FIELD(RenderGtaoTemporalPushParams, minHistoryWeight),
         AR_FIELD(RenderGtaoTemporalPushParams, varianceGamma),
         AR_FIELD(RenderGtaoTemporalPushParams, depthAbsTolerance),
         AR_FIELD(RenderGtaoTemporalPushParams, depthRelTolerance),
         AR_FIELD(RenderGtaoTemporalPushParams, velocityRejectScale),
         AR_FIELD(RenderGtaoTemporalPushParams, pad0),
         AR_FIELD(RenderGtaoTemporalPushParams, pad1),
         AR_FIELD(RenderGtaoTemporalPushParams, pad2)}};
    reg["RenderSharpenPushParams"] = ExpectedDto{
        "RenderSharpenPushParams",
        static_cast<std::uint32_t>(sizeof(RenderSharpenPushParams)),
        {AR_FIELD(RenderSharpenPushParams, sourceSlot),
         AR_FIELD(RenderSharpenPushParams, outHdrSlot),
         AR_FIELD(RenderSharpenPushParams, outDebugSlot),
         AR_FIELD(RenderSharpenPushParams, outputWidth),
         AR_FIELD(RenderSharpenPushParams, outputHeight),
         AR_FIELD(RenderSharpenPushParams, modeFlags),
         AR_FIELD(RenderSharpenPushParams, strength),
         AR_FIELD(RenderSharpenPushParams, pad0)}};
    reg["RenderDisplayPushParams"] = ExpectedDto{
        "RenderDisplayPushParams",
        static_cast<std::uint32_t>(sizeof(RenderDisplayPushParams)),
        {AR_FIELD(RenderDisplayPushParams, sourceImageSlot),
         AR_FIELD(RenderDisplayPushParams, depthImageSlot),
         AR_FIELD(RenderDisplayPushParams, samplerSlot),
         AR_FIELD(RenderDisplayPushParams, viewMode),
         AR_FIELD(RenderDisplayPushParams, encodeSrgb),
         AR_FIELD(RenderDisplayPushParams, exposureEV),
         AR_FIELD(RenderDisplayPushParams, cameraNear),
         AR_FIELD(RenderDisplayPushParams, cameraFar),
         AR_FIELD(RenderDisplayPushParams, outputWidth),
         AR_FIELD(RenderDisplayPushParams, outputHeight),
         AR_FIELD(RenderDisplayPushParams, bloomImageSlot),
         AR_FIELD(RenderDisplayPushParams, toneMapMode),
         AR_FIELD(RenderDisplayPushParams, bloomIntensity),
         AR_FIELD(RenderDisplayPushParams, pad0),
         AR_FIELD(RenderDisplayPushParams, pad1),
         AR_FIELD(RenderDisplayPushParams, pad2)}};
    reg["RenderOverlayPushParams"] = ExpectedDto{
        "RenderOverlayPushParams",
        static_cast<std::uint32_t>(sizeof(RenderOverlayPushParams)),
        {AR_FIELD(RenderOverlayPushParams, scaleX),
         AR_FIELD(RenderOverlayPushParams, scaleY),
         AR_FIELD(RenderOverlayPushParams, translateX),
         AR_FIELD(RenderOverlayPushParams, translateY),
         AR_FIELD(RenderOverlayPushParams, flags),
         AR_FIELD(RenderOverlayPushParams, textureSlot),
         AR_FIELD(RenderOverlayPushParams, samplerSlot),
         AR_FIELD(RenderOverlayPushParams, pad0)}};
    reg["RenderCullPushParams"] = ExpectedDto{
        "RenderCullPushParams",
        static_cast<std::uint32_t>(sizeof(RenderCullPushParams)),
        {AR_FIELD(RenderCullPushParams, instancesSlot),
         AR_FIELD(RenderCullPushParams, frameSlot),
         AR_FIELD(RenderCullPushParams, commandsSlot),
         AR_FIELD(RenderCullPushParams, countsSlot),
         AR_FIELD(RenderCullPushParams, instanceCount),
         AR_FIELD(RenderCullPushParams, capacity),
         AR_FIELD(RenderCullPushParams, pad0),
         AR_FIELD(RenderCullPushParams, pad1)}};
    reg["RenderHzbCopyPushParams"] = ExpectedDto{
        "RenderHzbCopyPushParams",
        static_cast<std::uint32_t>(sizeof(RenderHzbCopyPushParams)),
        {AR_FIELD(RenderHzbCopyPushParams, depthSlot),
         AR_FIELD(RenderHzbCopyPushParams, dstSlot),
         AR_FIELD(RenderHzbCopyPushParams, width),
         AR_FIELD(RenderHzbCopyPushParams, height),
         AR_FIELD(RenderHzbCopyPushParams, modeFlags),
         AR_FIELD(RenderHzbCopyPushParams, pad0),
         AR_FIELD(RenderHzbCopyPushParams, pad1),
         AR_FIELD(RenderHzbCopyPushParams, pad2)}};
    reg["RenderHzbReducePushParams"] = ExpectedDto{
        "RenderHzbReducePushParams",
        static_cast<std::uint32_t>(sizeof(RenderHzbReducePushParams)),
        {AR_FIELD(RenderHzbReducePushParams, srcSlot),
         AR_FIELD(RenderHzbReducePushParams, dstSlot),
         AR_FIELD(RenderHzbReducePushParams, srcWidth),
         AR_FIELD(RenderHzbReducePushParams, srcHeight),
         AR_FIELD(RenderHzbReducePushParams, dstWidth),
         AR_FIELD(RenderHzbReducePushParams, dstHeight),
         AR_FIELD(RenderHzbReducePushParams, modeFlags),
         AR_FIELD(RenderHzbReducePushParams, pad0)}};
    reg["RenderHzbQueryPushParams"] = ExpectedDto{
        "RenderHzbQueryPushParams",
        static_cast<std::uint32_t>(sizeof(RenderHzbQueryPushParams)),
        {AR_FIELD(RenderHzbQueryPushParams, instancesSlot),
         AR_FIELD(RenderHzbQueryPushParams, frameSlot),
         AR_FIELD(RenderHzbQueryPushParams, hzbSlot),
         AR_FIELD(RenderHzbQueryPushParams, resultsSlot),
         AR_FIELD(RenderHzbQueryPushParams, summarySlot),
         AR_FIELD(RenderHzbQueryPushParams, instanceCount),
         AR_FIELD(RenderHzbQueryPushParams, fullWidth),
         AR_FIELD(RenderHzbQueryPushParams, fullHeight),
         AR_FIELD(RenderHzbQueryPushParams, mipCount),
         AR_FIELD(RenderHzbQueryPushParams, rectGuardPixels),
         AR_FIELD(RenderHzbQueryPushParams, depthBias),
         AR_FIELD(RenderHzbQueryPushParams, flags)}};
    reg["RenderHzbCullPushParams"] = ExpectedDto{
        "RenderHzbCullPushParams",
        static_cast<std::uint32_t>(sizeof(RenderHzbCullPushParams)),
        {AR_FIELD(RenderHzbCullPushParams, instancesSlot),
         AR_FIELD(RenderHzbCullPushParams, cullFrameSlot),
         AR_FIELD(RenderHzbCullPushParams, rasterFrameSlot),
         AR_FIELD(RenderHzbCullPushParams, hzbSlot),
         AR_FIELD(RenderHzbCullPushParams, commandsSlot),
         AR_FIELD(RenderHzbCullPushParams, countsSlot),
         AR_FIELD(RenderHzbCullPushParams, statsSlot),
         AR_FIELD(RenderHzbCullPushParams, diagResultsSlot),
         AR_FIELD(RenderHzbCullPushParams, instanceCount),
         AR_FIELD(RenderHzbCullPushParams, capacity),
         AR_FIELD(RenderHzbCullPushParams, fullWidth),
         AR_FIELD(RenderHzbCullPushParams, fullHeight),
         AR_FIELD(RenderHzbCullPushParams, mipCount),
         AR_FIELD(RenderHzbCullPushParams, rectGuardPixels),
         AR_FIELD(RenderHzbCullPushParams, depthBias),
         AR_FIELD(RenderHzbCullPushParams, flags)}};
    reg["RenderHzbTwoPassClassifyPushParams"] = ExpectedDto{
        "RenderHzbTwoPassClassifyPushParams",
        static_cast<std::uint32_t>(sizeof(RenderHzbTwoPassClassifyPushParams)),
        {AR_FIELD(RenderHzbTwoPassClassifyPushParams, instancesSlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, cullFrameSlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, prevSlotMapSlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, prevVisibilitySlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, mainCommandsSlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, mainCountsSlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, curVisibilitySlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, statsSlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, diagResultsSlot),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, instanceCount),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, capacity),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, prevVisibilityCount),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, flags),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, pad0),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, pad1),
         AR_FIELD(RenderHzbTwoPassClassifyPushParams, pad2)}};
    reg["RenderHzbTwoPassRetestPushParams"] = ExpectedDto{
        "RenderHzbTwoPassRetestPushParams",
        static_cast<std::uint32_t>(sizeof(RenderHzbTwoPassRetestPushParams)),
        {AR_FIELD(RenderHzbTwoPassRetestPushParams, instancesSlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, rasterFrameSlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, hzbSlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, finalCommandsSlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, finalCountsSlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, curVisibilitySlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, statsSlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, diagResultsSlot),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, instanceCount),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, capacity),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, fullWidth),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, fullHeight),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, mipCount),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, rectGuardPixels),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, depthBias),
         AR_FIELD(RenderHzbTwoPassRetestPushParams, flags)}};
    reg["RenderHzbDebugVisPushParams"] = ExpectedDto{
        "RenderHzbDebugVisPushParams",
        static_cast<std::uint32_t>(sizeof(RenderHzbDebugVisPushParams)),
        {AR_FIELD(RenderHzbDebugVisPushParams, hzbSlot),
         AR_FIELD(RenderHzbDebugVisPushParams, diagResultsSlot),
         AR_FIELD(RenderHzbDebugVisPushParams, outDebugSlot),
         AR_FIELD(RenderHzbDebugVisPushParams, outputWidth),
         AR_FIELD(RenderHzbDebugVisPushParams, outputHeight),
         AR_FIELD(RenderHzbDebugVisPushParams, mipLevel),
         AR_FIELD(RenderHzbDebugVisPushParams, mipCount),
         AR_FIELD(RenderHzbDebugVisPushParams, debugMode),
         AR_FIELD(RenderHzbDebugVisPushParams, instanceCount),
         AR_FIELD(RenderHzbDebugVisPushParams, inspectedInstance),
         AR_FIELD(RenderHzbDebugVisPushParams, pad0),
         AR_FIELD(RenderHzbDebugVisPushParams, pad1)}};
    reg["RenderGeometryPushParams"] = ExpectedDto{
        "RenderGeometryPushParams",
        static_cast<std::uint32_t>(sizeof(RenderGeometryPushParams)),
        {AR_FIELD(RenderGeometryPushParams, instancesSlot),
         AR_FIELD(RenderGeometryPushParams, materialsSlot),
         AR_FIELD(RenderGeometryPushParams, frameSlot),
         AR_FIELD(RenderGeometryPushParams, samplerSlot)}};
    reg["RenderGeometryMotionPushParams"] = ExpectedDto{
        "RenderGeometryMotionPushParams",
        static_cast<std::uint32_t>(sizeof(RenderGeometryMotionPushParams)),
        {AR_FIELD(RenderGeometryMotionPushParams, instancesSlot),
         AR_FIELD(RenderGeometryMotionPushParams, materialsSlot),
         AR_FIELD(RenderGeometryMotionPushParams, frameSlot),
         AR_FIELD(RenderGeometryMotionPushParams, samplerSlot),
         AR_FIELD(RenderGeometryMotionPushParams, temporalViewSlot),
         AR_FIELD(RenderGeometryMotionPushParams, prevTransformsSlot),
         AR_FIELD(RenderGeometryMotionPushParams, pad0),
         AR_FIELD(RenderGeometryMotionPushParams, pad1)}};
    reg["RenderBloomPushParams"] = ExpectedDto{
        "RenderBloomPushParams",
        static_cast<std::uint32_t>(sizeof(RenderBloomPushParams)),
        {AR_FIELD(RenderBloomPushParams, sourceSlot),
         AR_FIELD(RenderBloomPushParams, samplerSlot),
         AR_FIELD(RenderBloomPushParams, dstWidth),
         AR_FIELD(RenderBloomPushParams, dstHeight),
         AR_FIELD(RenderBloomPushParams, reserved),
         AR_FIELD(RenderBloomPushParams, threshold),
         AR_FIELD(RenderBloomPushParams, knee),
         AR_FIELD(RenderBloomPushParams, filterRadius)}};
    reg["RenderFxaaPushParams"] = ExpectedDto{
        "RenderFxaaPushParams",
        static_cast<std::uint32_t>(sizeof(RenderFxaaPushParams)),
        {AR_FIELD(RenderFxaaPushParams, sourceSlot),
         AR_FIELD(RenderFxaaPushParams, samplerSlot),
         AR_FIELD(RenderFxaaPushParams, outputWidth),
         AR_FIELD(RenderFxaaPushParams, outputHeight),
         AR_FIELD(RenderFxaaPushParams, contrastThreshold),
         AR_FIELD(RenderFxaaPushParams, relativeThreshold),
         AR_FIELD(RenderFxaaPushParams, subpixelQuality),
         AR_FIELD(RenderFxaaPushParams, inputIsLinear)}};
    reg["RenderShaderLabPushParams"] = ExpectedDto{
        "RenderShaderLabPushParams",
        static_cast<std::uint32_t>(sizeof(RenderShaderLabPushParams)),
        {AR_FIELD(RenderShaderLabPushParams, sourceSlot),
         AR_FIELD(RenderShaderLabPushParams, samplerSlot),
         AR_FIELD(RenderShaderLabPushParams, outputWidth),
         AR_FIELD(RenderShaderLabPushParams, outputHeight),
         AR_FIELD(RenderShaderLabPushParams, p0),
         AR_FIELD(RenderShaderLabPushParams, p1),
         AR_FIELD(RenderShaderLabPushParams, p2),
         AR_FIELD(RenderShaderLabPushParams, p3),
         AR_FIELD(RenderShaderLabPushParams, p4),
         AR_FIELD(RenderShaderLabPushParams, p5),
         AR_FIELD(RenderShaderLabPushParams, p6),
         AR_FIELD(RenderShaderLabPushParams, p7)}};
    return reg;
}

#undef AR_FIELD
#undef AR_MAT4_FIELD

std::string stageName(SpvReflectShaderStageFlagBits stage) {
    switch (stage) {
    case SPV_REFLECT_SHADER_STAGE_VERTEX_BIT:
        return "vertex";
    case SPV_REFLECT_SHADER_STAGE_FRAGMENT_BIT:
        return "fragment";
    case SPV_REFLECT_SHADER_STAGE_COMPUTE_BIT:
        return "compute";
    default:
        return "unknown";
    }
}

std::string descriptorTypeName(SpvReflectDescriptorType type) {
    switch (type) {
    case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER:
        return "sampler";
    case SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        return "combined_image_sampler";
    case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        return "sampled_image";
    case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        return "storage_image";
    case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        return "uniform_texel_buffer";
    case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        return "storage_texel_buffer";
    case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        return "uniform_buffer";
    case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        return "storage_buffer";
    case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        return "uniform_buffer_dynamic";
    case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
        return "storage_buffer_dynamic";
    case SPV_REFLECT_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        return "input_attachment";
    default:
        return "unknown";
    }
}

std::string scalarTypeName(const SpvReflectNumericTraits& num) {
    if (num.scalar.width == 0u) {
        return "unknown";
    }
    if (num.scalar.signedness == 0u && num.scalar.width == 32u) {
        return "float_or_uint";
    }
    return num.scalar.signedness != 0u ? "int" : "uint";
}

std::string formatHex64(std::uint64_t val) {
    return std::format("0x{:016x}", val);
}

void verifyDtoBlockRecursive(
    const SpvReflectBlockVariable& var,
    const std::unordered_map<std::string, ExpectedDto>& registry,
    std::vector<std::string>& errors,
    std::vector<nlohmann::json>& checkedDtos) {
    const char* typeName =
        (var.type_description != nullptr && var.type_description->type_name != nullptr)
            ? var.type_description->type_name
            : nullptr;

    // Also inspect struct_type_description when var is an array of structs (e.g., InstanceGpu[]).
    if (typeName == nullptr && var.type_description != nullptr &&
        var.type_description->struct_type_description != nullptr &&
        var.type_description->struct_type_description->type_name != nullptr) {
        typeName = var.type_description->struct_type_description->type_name;
    }

    if (typeName != nullptr) {
        if (const auto it = registry.find(typeName); it != registry.end()) {
            const ExpectedDto& expected = it->second;
            const bool isArray = var.array.dims_count > 0u;
            const std::uint32_t elemStride =
                isArray ? var.array.stride : (var.padded_size != 0u ? var.padded_size : var.size);

            bool ok = true;
            if (isArray && elemStride != expected.totalSize) {
                errors.push_back(
                    std::format(
                        "DTO '{}' array stride mismatch: SPIR-V={} vs C++ sizeof={}",
                        expected.name,
                        elemStride,
                        expected.totalSize));
                ok = false;
            } else if (
                !isArray && var.padded_size != 0u && var.padded_size != expected.totalSize &&
                var.size != expected.totalSize) {
                errors.push_back(
                    std::format(
                        "DTO '{}' size mismatch: SPIR-V size={} padded={} vs C++ sizeof={}",
                        expected.name,
                        var.size,
                        var.padded_size,
                        expected.totalSize));
                ok = false;
            }

            if (var.member_count != expected.fields.size()) {
                errors.push_back(
                    std::format(
                        "DTO '{}' member count mismatch: SPIR-V={} vs C++={}",
                        expected.name,
                        var.member_count,
                        expected.fields.size()));
                ok = false;
            } else {
                for (std::uint32_t i = 0u; i < var.member_count; ++i) {
                    const SpvReflectBlockVariable& m = var.members[i];
                    const ExpectedField& ef = expected.fields[i];
                    const std::uint32_t relOffset = m.offset;
                    if (relOffset != ef.offset) {
                        errors.push_back(
                            std::format(
                                "DTO '{}' member '{}' offset drift: SPIR-V={} vs C++={}",
                                expected.name,
                                ef.name,
                                relOffset,
                                ef.offset));
                        ok = false;
                    }
                    if (m.size != ef.size) {
                        errors.push_back(
                            std::format(
                                "DTO '{}' member '{}' size mismatch: SPIR-V={} vs C++={}",
                                expected.name,
                                ef.name,
                                m.size,
                                ef.size));
                        ok = false;
                    }
                    if (ef.matrixStride != 0u && m.numeric.matrix.stride != 0u &&
                        m.numeric.matrix.stride != ef.matrixStride) {
                        errors.push_back(
                            std::format(
                                "DTO '{}' matrix member '{}' stride mismatch: SPIR-V={} vs "
                                "expected={}",
                                expected.name,
                                ef.name,
                                m.numeric.matrix.stride,
                                ef.matrixStride));
                        ok = false;
                    }
                }
            }

            checkedDtos.push_back(
                nlohmann::json{
                    {"name", expected.name},
                    {"expected_size", expected.totalSize},
                    {"actual_stride", elemStride},
                    {"member_count", var.member_count},
                    {"matched", ok},
                });
            return;
        }
    }

    // Recurse into child members (e.g., SSBO wrapper block containing `InstanceGpu items[]` or
    // PushConstant wrapper containing `DisplayPushParams params`).
    for (std::uint32_t i = 0u; i < var.member_count; ++i) {
        verifyDtoBlockRecursive(var.members[i], registry, errors, checkedDtos);
    }
}

struct BindingRecord {
    std::uint32_t set = 0u;
    std::uint32_t binding = 0u;
    std::uint32_t descriptorType = 0u;
    std::string typeName;
    std::uint32_t count = 0u;
    bool runtimeArray = false;
    bool accessed = false;
    std::string name;
};

struct VertexInputRecord {
    std::uint32_t location = 0u;
    std::uint32_t format = 0u;
    std::string name;
};

struct FragmentOutputRecord {
    std::uint32_t location = 0u;
    std::uint32_t format = 0u;
    std::string scalarType;
    std::string name;
};

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path spvPath;
    std::filesystem::path dtoSpvPath;
    std::filesystem::path outMetaPath;
    std::string shaderId;
    std::uint32_t maxPushBytes = ar::gpu::kMaxPushConstantsBytes;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--version") {
            std::cout << kToolVersion << '\n';
            return 0;
        }
        if (arg == "--spv" && i + 1 < argc) {
            spvPath = argv[++i];
        } else if (arg == "--dto-spv" && i + 1 < argc) {
            dtoSpvPath = argv[++i];
        } else if (arg == "--out-meta" && i + 1 < argc) {
            outMetaPath = argv[++i];
        } else if (arg == "--id" && i + 1 < argc) {
            shaderId = argv[++i];
        } else if (arg == "--max-push-bytes" && i + 1 < argc) {
            maxPushBytes = static_cast<std::uint32_t>(std::stoul(argv[++i]));
        } else {
            std::cerr << "ar_shader_reflect: unknown argument: " << arg << '\n';
            return 2;
        }
    }

    if (spvPath.empty()) {
        std::cerr << "ar_shader_reflect: missing required --spv <path>\n";
        return 2;
    }
    if (shaderId.empty()) {
        shaderId = spvPath.stem().string();
    }

    std::ifstream file(spvPath, std::ios::binary | std::ios::ate);
    if (!file) {
        std::cerr << "ar_shader_reflect: failed to open SPIR-V file: " << spvPath.string() << '\n';
        return 1;
    }
    const std::streamsize byteSize = file.tellg();
    if (byteSize <= 0 || (byteSize % 4) != 0) {
        std::cerr << "ar_shader_reflect: invalid SPIR-V size (" << byteSize
                  << " bytes): " << spvPath.string() << '\n';
        return 1;
    }
    file.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<std::size_t>(byteSize));
    if (!file.read(reinterpret_cast<char*>(bytes.data()), byteSize)) {
        std::cerr << "ar_shader_reflect: failed to read SPIR-V file: " << spvPath.string() << '\n';
        return 1;
    }

    SpvReflectShaderModule mod{};
    SpvReflectResult r = spvReflectCreateShaderModule(bytes.size(), bytes.data(), &mod);
    if (r != SPV_REFLECT_RESULT_SUCCESS) {
        std::cerr << "ar_shader_reflect: spvReflectCreateShaderModule failed ("
                  << static_cast<int>(r) << ") for " << shaderId << '\n';
        return 1;
    }
    struct ModuleGuard {
        SpvReflectShaderModule* m = nullptr;
        ~ModuleGuard() {
            if (m != nullptr) {
                spvReflectDestroyShaderModule(m);
            }
        }
    } modGuard{&mod};

    const auto dtoRegistry = buildSharedDtoRegistry();
    std::vector<std::string> errors;
    std::vector<nlohmann::json> checkedDtos;

    const std::string stage = stageName(mod.shader_stage);
    const std::string entry = mod.entry_point_name != nullptr ? mod.entry_point_name : "main";
    std::array<std::uint32_t, 3> localSize{0u, 0u, 0u};
    if (mod.shader_stage == SPV_REFLECT_SHADER_STAGE_COMPUTE_BIT && mod.entry_point_count > 0u) {
        localSize = {
            mod.entry_points[0].local_size.x,
            mod.entry_points[0].local_size.y,
            mod.entry_points[0].local_size.z};
    }

    // 1. Descriptor bindings + shared DTO checks
    std::uint32_t bindCount = 0u;
    r = spvReflectEnumerateDescriptorBindings(&mod, &bindCount, nullptr);
    if (r != SPV_REFLECT_RESULT_SUCCESS) {
        std::cerr << "ar_shader_reflect: enumerate bindings failed\n";
        return 1;
    }
    std::vector<SpvReflectDescriptorBinding*> rawBindings(bindCount);
    if (bindCount > 0u) {
        r = spvReflectEnumerateDescriptorBindings(&mod, &bindCount, rawBindings.data());
        if (r != SPV_REFLECT_RESULT_SUCCESS) {
            std::cerr << "ar_shader_reflect: enumerate bindings data failed\n";
            return 1;
        }
    }

    std::vector<BindingRecord> bindings;
    bindings.reserve(rawBindings.size());
    for (const SpvReflectDescriptorBinding* b : rawBindings) {
        if (b == nullptr) {
            continue;
        }
        bool isRuntime = false;
        if (b->array.dims_count > 0u && b->array.dims[0] == SPV_REFLECT_ARRAY_DIM_RUNTIME) {
            isRuntime = true;
        }
        bindings.push_back(
            BindingRecord{
                b->set,
                b->binding,
                static_cast<std::uint32_t>(b->descriptor_type),
                descriptorTypeName(b->descriptor_type),
                b->count,
                isRuntime,
                b->accessed != 0u,
                b->name != nullptr ? b->name : ""});

        if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
            b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            verifyDtoBlockRecursive(b->block, dtoRegistry, errors, checkedDtos);
        }
    }
    std::ranges::sort(bindings, [](const BindingRecord& a, const BindingRecord& b) {
        if (a.set != b.set) {
            return a.set < b.set;
        }
        if (a.binding != b.binding) {
            return a.binding < b.binding;
        }
        return a.descriptorType < b.descriptorType;
    });

    // 2. Push constants + 128B guard + DTO check
    std::uint32_t pushCount = 0u;
    r = spvReflectEnumeratePushConstantBlocks(&mod, &pushCount, nullptr);
    if (r != SPV_REFLECT_RESULT_SUCCESS) {
        std::cerr << "ar_shader_reflect: enumerate push constants failed\n";
        return 1;
    }
    std::vector<SpvReflectBlockVariable*> rawPush(pushCount);
    if (pushCount > 0u) {
        r = spvReflectEnumeratePushConstantBlocks(&mod, &pushCount, rawPush.data());
        if (r != SPV_REFLECT_RESULT_SUCCESS) {
            std::cerr << "ar_shader_reflect: enumerate push constants data failed\n";
            return 1;
        }
    }
    std::uint32_t pushBytes = 0u;
    for (const SpvReflectBlockVariable* p : rawPush) {
        if (p == nullptr) {
            continue;
        }
        const std::uint32_t blockSize = p->padded_size != 0u ? p->padded_size : p->size;
        const std::uint32_t endByte = p->offset + blockSize;
        pushBytes = (std::max)(pushBytes, endByte);
        verifyDtoBlockRecursive(*p, dtoRegistry, errors, checkedDtos);
    }
    if (pushBytes > maxPushBytes) {
        errors.push_back(
            std::format(
                "shader '{}' push constant range ({} bytes) exceeds budget ({} bytes)",
                shaderId,
                pushBytes,
                maxPushBytes));
    }

    // 2b. Optional debug-info SPIR-V companion for optimized (-O) builds whose OpName instructions
    //     were stripped by spirv-opt: ensures shared DTO offset/stride checks run identically in
    //     Debug and RelWithDebInfo without bloating shipped -O SPIR-V binaries.
    if (!dtoSpvPath.empty()) {
        std::ifstream dtoFile(dtoSpvPath, std::ios::binary | std::ios::ate);
        if (!dtoFile) {
            std::cerr << "ar_shader_reflect: failed to open --dto-spv file: " << dtoSpvPath.string()
                      << '\n';
            return 1;
        }
        const std::streamsize dtoSize = dtoFile.tellg();
        if (dtoSize <= 0 || (dtoSize % 4) != 0) {
            std::cerr << "ar_shader_reflect: invalid --dto-spv size: " << dtoSpvPath.string()
                      << '\n';
            return 1;
        }
        dtoFile.seekg(0, std::ios::beg);
        std::vector<std::byte> dtoBytes(static_cast<std::size_t>(dtoSize));
        if (!dtoFile.read(reinterpret_cast<char*>(dtoBytes.data()), dtoSize)) {
            std::cerr << "ar_shader_reflect: failed reading --dto-spv file: " << dtoSpvPath.string()
                      << '\n';
            return 1;
        }
        SpvReflectShaderModule dtoMod{};
        const SpvReflectResult dr =
            spvReflectCreateShaderModule(dtoBytes.size(), dtoBytes.data(), &dtoMod);
        if (dr != SPV_REFLECT_RESULT_SUCCESS) {
            std::cerr << "ar_shader_reflect: spvReflectCreateShaderModule(--dto-spv) failed\n";
            return 1;
        }
        ModuleGuard dtoGuard{&dtoMod};
        checkedDtos.clear();

        std::uint32_t dBindCount = 0u;
        if (spvReflectEnumerateDescriptorBindings(&dtoMod, &dBindCount, nullptr) ==
                SPV_REFLECT_RESULT_SUCCESS &&
            dBindCount > 0u) {
            std::vector<SpvReflectDescriptorBinding*> dBinds(dBindCount);
            if (spvReflectEnumerateDescriptorBindings(&dtoMod, &dBindCount, dBinds.data()) ==
                SPV_REFLECT_RESULT_SUCCESS) {
                for (const SpvReflectDescriptorBinding* b : dBinds) {
                    if (b == nullptr) {
                        continue;
                    }
                    if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                        b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                        verifyDtoBlockRecursive(b->block, dtoRegistry, errors, checkedDtos);
                    }
                }
            }
        }
        std::uint32_t dPushCount = 0u;
        if (spvReflectEnumeratePushConstantBlocks(&dtoMod, &dPushCount, nullptr) ==
                SPV_REFLECT_RESULT_SUCCESS &&
            dPushCount > 0u) {
            std::vector<SpvReflectBlockVariable*> dPush(dPushCount);
            if (spvReflectEnumeratePushConstantBlocks(&dtoMod, &dPushCount, dPush.data()) ==
                SPV_REFLECT_RESULT_SUCCESS) {
                for (const SpvReflectBlockVariable* p : dPush) {
                    if (p != nullptr) {
                        verifyDtoBlockRecursive(*p, dtoRegistry, errors, checkedDtos);
                    }
                }
            }
        }
    }

    // 3. Stage inputs (Vertex)
    std::vector<VertexInputRecord> vertexInputs;
    if (mod.shader_stage == SPV_REFLECT_SHADER_STAGE_VERTEX_BIT) {
        std::uint32_t inCount = 0u;
        if (spvReflectEnumerateInputVariables(&mod, &inCount, nullptr) ==
                SPV_REFLECT_RESULT_SUCCESS &&
            inCount > 0u) {
            std::vector<SpvReflectInterfaceVariable*> rawIn(inCount);
            if (spvReflectEnumerateInputVariables(&mod, &inCount, rawIn.data()) ==
                SPV_REFLECT_RESULT_SUCCESS) {
                for (const SpvReflectInterfaceVariable* v : rawIn) {
                    if (v != nullptr && v->built_in < 0) {
                        vertexInputs.push_back(
                            VertexInputRecord{
                                v->location,
                                static_cast<std::uint32_t>(v->format),
                                v->name != nullptr ? v->name : ""});
                    }
                }
            }
        }
        std::ranges::sort(vertexInputs, {}, &VertexInputRecord::location);
    }

    // 4. Stage outputs (Fragment)
    std::vector<FragmentOutputRecord> fragmentOutputs;
    if (mod.shader_stage == SPV_REFLECT_SHADER_STAGE_FRAGMENT_BIT) {
        std::uint32_t outCount = 0u;
        if (spvReflectEnumerateOutputVariables(&mod, &outCount, nullptr) ==
                SPV_REFLECT_RESULT_SUCCESS &&
            outCount > 0u) {
            std::vector<SpvReflectInterfaceVariable*> rawOut(outCount);
            if (spvReflectEnumerateOutputVariables(&mod, &outCount, rawOut.data()) ==
                SPV_REFLECT_RESULT_SUCCESS) {
                for (const SpvReflectInterfaceVariable* v : rawOut) {
                    if (v != nullptr && v->built_in < 0) {
                        fragmentOutputs.push_back(
                            FragmentOutputRecord{
                                v->location,
                                static_cast<std::uint32_t>(v->format),
                                scalarTypeName(v->numeric),
                                v->name != nullptr ? v->name : ""});
                    }
                }
            }
        }
        std::ranges::sort(fragmentOutputs, {}, &FragmentOutputRecord::location);
    }

    // 5. Specialization constants
    std::vector<std::uint32_t> specConstantIds;
    {
        std::uint32_t specCount = 0u;
        if (spvReflectEnumerateSpecializationConstants(&mod, &specCount, nullptr) ==
                SPV_REFLECT_RESULT_SUCCESS &&
            specCount > 0u) {
            std::vector<SpvReflectSpecializationConstant*> rawSpecs(specCount);
            if (spvReflectEnumerateSpecializationConstants(&mod, &specCount, rawSpecs.data()) ==
                SPV_REFLECT_RESULT_SUCCESS) {
                for (const SpvReflectSpecializationConstant* sc : rawSpecs) {
                    if (sc != nullptr) {
                        specConstantIds.push_back(sc->constant_id);
                    }
                }
            }
        }
        std::ranges::sort(specConstantIds);
        const auto dup = std::ranges::unique(specConstantIds);
        specConstantIds.erase(dup.begin(), dup.end());
    }

    if (!errors.empty()) {
        for (const auto& msg : errors) {
            std::cerr << "ar_shader_reflect: ERROR: " << msg << '\n';
        }
        return 1;
    }

    // 6. Compute canonical interfaceHash64 & contentHash64
    const std::uint64_t spirvHash64 = ar::core::hashBytes(bytes);
    ar::core::HashBuilder ih;
    ih.appendString(stage);
    ih.appendString(entry);
    ih.append(pushBytes);
    ih.append(static_cast<std::uint32_t>(fragmentOutputs.size()));
    ih.append(localSize[0]);
    ih.append(localSize[1]);
    ih.append(localSize[2]);
    ih.append(static_cast<std::uint32_t>(bindings.size()));
    for (const auto& b : bindings) {
        ih.append(b.set);
        ih.append(b.binding);
        ih.append(b.descriptorType);
        ih.append(b.count);
        ih.append(static_cast<std::uint8_t>(b.runtimeArray));
    }
    ih.append(static_cast<std::uint32_t>(specConstantIds.size()));
    for (const std::uint32_t cid : specConstantIds) {
        ih.append(cid);
    }
    ih.append(static_cast<std::uint32_t>(vertexInputs.size()));
    for (const auto& vi : vertexInputs) {
        ih.append(vi.location);
        ih.append(vi.format);
    }
    const std::uint64_t interfaceHash64 = ih.finish();

    nlohmann::json jBindings = nlohmann::json::array();
    for (const auto& b : bindings) {
        jBindings.push_back({
            {"set", b.set},
            {"binding", b.binding},
            {"type", b.typeName},
            {"vk_descriptor_type", b.descriptorType},
            {"count", b.count},
            {"runtime_array", b.runtimeArray},
            {"accessed", b.accessed},
            {"name", b.name},
        });
    }
    nlohmann::json jInputs = nlohmann::json::array();
    for (const auto& vi : vertexInputs) {
        jInputs.push_back({{"location", vi.location}, {"format", vi.format}, {"name", vi.name}});
    }
    nlohmann::json jOutputs = nlohmann::json::array();
    for (const auto& fo : fragmentOutputs) {
        jOutputs.push_back({
            {"location", fo.location},
            {"format", fo.format},
            {"scalar_type", fo.scalarType},
            {"name", fo.name},
        });
    }

    nlohmann::json meta{
        {"schema_version", 1},
        {"id", shaderId},
        {"stage", stage},
        {"entry", entry},
        {"content_hash64", formatHex64(spirvHash64)},
        {"interface_hash64", formatHex64(interfaceHash64)},
        {"push_constant_bytes", pushBytes},
        {"color_output_count", static_cast<std::uint32_t>(fragmentOutputs.size())},
        {"local_size", localSize},
        {"spec_constant_ids", specConstantIds},
        {"bindings", jBindings},
        {"vertex_inputs", jInputs},
        {"fragment_outputs", jOutputs},
        {"dto_checks", checkedDtos},
    };

    const std::string dumped = meta.dump(2) + "\n";
    if (!outMetaPath.empty()) {
        std::filesystem::create_directories(outMetaPath.parent_path());
        std::ofstream out(outMetaPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            std::cerr << "ar_shader_reflect: failed to open output .armeta: "
                      << outMetaPath.string() << '\n';
            return 1;
        }
        out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        if (!out) {
            std::cerr << "ar_shader_reflect: failed writing output .armeta: "
                      << outMetaPath.string() << '\n';
            return 1;
        }
    } else {
        std::cout << dumped;
    }
    return 0;
}
