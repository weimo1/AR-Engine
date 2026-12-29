#include "core/Diagnostics.h"
#include "rhi/Buffer.h"
#include "rhi/BufferPool.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/ImagePool.h"
#include "rhi/Readback.h"
#include "rhi/SpanAllocator.h"
#include "rhi/Uploader.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/resources/AsyncUploader.h"
#include "vulkan/resources/FrameStagingRing.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

namespace {

namespace core = ar::core;
namespace rhi = ar::rhi;
namespace fs = std::filesystem;

fs::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0u;
    if (::_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0 && buffer != nullptr) {
        fs::path root(buffer);
        std::free(buffer);
        return root;
    }
#if defined(AR_DEFAULT_TEST_OUTPUT_ROOT)
    return fs::path(AR_DEFAULT_TEST_OUTPUT_ROOT);
#else
    return fs::current_path() / "build" / "test-output";
#endif
}

fs::path freshRunDir(const std::string& runId) {
    const fs::path dir = testOutputRoot() / "rhi-v2" / runId;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::unique_ptr<core::DiagnosticSession> makeDiag(const fs::path& dir, const std::string& runId) {
    core::DiagnosticConfig cfg;
    cfg.outputRoot = dir;
    cfg.runId = runId;
    cfg.minLevel = core::LogLevel::Info;

    core::RunSummaryIdentity id;
    id.buildId = "rhi-v2-p2c";
    id.inputHash = "rhi-v2-p2c";
    id.configuration = "Test";
    id.source.revision = "test";
    id.source.dirty = false;

    auto session = core::DiagnosticSession::create(std::move(cfg), std::move(id));
    REQUIRE(session);
    return std::move(*session);
}

void finishDiag(core::DiagnosticSession& diag, const std::string& runId) {
    core::RunSummaryInput input;
    input.runId = runId;
    input.identity.buildId = "rhi-v2-p2c";
    input.identity.inputHash = "rhi-v2-p2c";
    input.identity.configuration = "Test";
    input.identity.source.revision = "test";
    input.identity.source.dirty = false;
    const auto end = diag.finish(input);
    CHECK(end.diagnosticsComplete);
}

bool hasValidationError(const core::DiagnosticSession& diag) {
    const auto snapshot = diag.recentEntries(core::LogLevel::Error, 0u);
    for (const auto& entry : snapshot.entries) {
        if (entry.eventId == "rhi.validation.error") {
            return true;
        }
    }
    return false;
}

std::unique_ptr<rhi::Device> createDeviceWithRings(
    core::DiagnosticSession& diag,
    std::uint64_t stagingBytes = rhi::kDefaultStagingRingBytes,
    std::uint64_t asyncStaticBytes = rhi::kDefaultAsyncUploadStaticRingBytes) {
    rhi::DeviceDesc desc;
    desc.requestedApi = rhi::kApiVersion1_4;
    desc.bindingBackend = rhi::BindingBackendPreference::Auto;
    desc.maxFramesInFlight = 2u;
    desc.stagingRingBytes = stagingBytes;
    desc.asyncUploadStaticRingBytes = asyncStaticBytes;
    auto dev = rhi::Device::create(desc, diag);
    INFO((dev ? "" : dev.error().error.message));
    REQUIRE(dev);
    return std::move(*dev);
}

TEST_CASE(
    "P2c SpanAllocator aligned allocation, double-free rejection, and coalescing",
    "[rhi-span-allocator-coalesce]") {
    rhi::SpanAllocator alloc(1024u);
    CHECK(alloc.capacity() == 1024u);
    CHECK(alloc.freeBytes() == 1024u);
    CHECK(alloc.freeBlockCount() == 1u);
    CHECK(alloc.largestFreeBlock() == 1024u);

    CHECK_FALSE(alloc.allocate(0u, 16u));
    CHECK_FALSE(alloc.allocate(16u, 3u));
    CHECK_FALSE(alloc.allocate(2048u, 16u));

    auto s1 = alloc.allocate(100u, 16u);
    auto s2 = alloc.allocate(200u, 64u);
    auto s3 = alloc.allocate(128u, 16u);
    auto s4 = alloc.allocate(256u, 128u);
    REQUIRE(s1);
    REQUIRE(s2);
    REQUIRE(s3);
    REQUIRE(s4);
    CHECK((s1->offset % 16u) == 0u);
    CHECK((s2->offset % 64u) == 0u);
    CHECK((s3->offset % 16u) == 0u);
    CHECK((s4->offset % 128u) == 0u);
    CHECK(alloc.allocationCount() == 4u);

    REQUIRE(alloc.free(*s2));
    CHECK_FALSE(alloc.free(*s2));
    CHECK_FALSE(alloc.free(rhi::BufferSpan{s1->offset, s1->size + 1u}));

    REQUIRE(alloc.free(*s4));
    REQUIRE(alloc.free(*s3));
    REQUIRE(alloc.free(*s1));

    CHECK(alloc.usedBytes() == 0u);
    CHECK(alloc.freeBytes() == 1024u);
    CHECK(alloc.allocationCount() == 0u);
    CHECK(alloc.freeBlockCount() == 1u);
    CHECK(alloc.largestFreeBlock() == 1024u);

    auto full = alloc.allocate(1024u, 256u);
    REQUIRE(full);
    CHECK(full->offset == 0u);
    CHECK(full->size == 1024u);
    CHECK(alloc.freeBlockCount() == 0u);
    REQUIRE(alloc.free(*full));
    CHECK(alloc.freeBlockCount() == 1u);
}

TEST_CASE(
    "P2c TransientBufferPool and TransientImagePool reuse, HostVisible no-same-frame rule, and "
    "8-frame TTL eviction",
    "[rhi-transient-pool-reuse-and-ttl]") {
    const std::string runId = "rhi-transient-pool-reuse-and-ttl";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);
    auto dev = createDeviceWithRings(*diag);

    auto& tb = dev->transientBuffers();
    auto& ti = dev->transientImages();
    CHECK(tb.ttlFrames() == rhi::kTransientTtlFrames);
    CHECK(ti.ttlFrames() == rhi::kTransientTtlFrames);

    REQUIRE(dev->beginFrame());

    rhi::TransientImageRequest rtReq;
    rtReq.desc.type = rhi::ImageType::Image2D;
    rtReq.desc.format = rhi::Format::Rgba16Float;
    rtReq.desc.width = 128u;
    rtReq.desc.height = 128u;
    rtReq.desc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled;
    rtReq.desc.debugName = "TransientHdrA";
    rtReq.allowSameFrameReuse = true;

    auto imgA = ti.acquire(rtReq);
    REQUIRE(imgA);
    CHECK(ti.cacheMisses() == 1u);
    CHECK(ti.pooledCount() == 1u);
    ti.release(*imgA);

    rtReq.desc.debugName = "TransientHdrB_Reused";
    auto imgB = ti.acquire(rtReq);
    REQUIRE(imgB);
    CHECK(*imgB == *imgA);
    CHECK(ti.cacheHits() == 1u);
    ti.release(*imgB);

    rhi::TransientBufferRequest gpuBufReq;
    gpuBufReq.desc.size = 4096u;
    gpuBufReq.desc.usage = rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst;
    gpuBufReq.desc.memory = rhi::MemoryDomain::DeviceLocal;
    gpuBufReq.desc.debugName = "TransientGpuBufA";
    gpuBufReq.allowSameFrameReuse = true;

    auto gb1 = tb.acquire(gpuBufReq);
    REQUIRE(gb1);
    tb.release(*gb1);
    gpuBufReq.desc.debugName = "TransientGpuBufB";
    auto gb2 = tb.acquire(gpuBufReq);
    REQUIRE(gb2);
    CHECK(*gb2 == *gb1);
    tb.release(*gb2);

    rhi::TransientBufferRequest hostBufReq;
    hostBufReq.desc.size = 1024u;
    hostBufReq.desc.usage = rhi::BufferUsage::UniformBuffer;
    hostBufReq.desc.memory = rhi::MemoryDomain::CpuToGpu;
    hostBufReq.allowSameFrameReuse = true;

    auto hb1 = tb.acquire(hostBufReq);
    REQUIRE(hb1);
    tb.release(*hb1);
    auto hb2 = tb.acquire(hostBufReq);
    REQUIRE(hb2);
    CHECK(*hb2 != *hb1);
    tb.release(*hb2);

    auto f1Submit = dev->queues().submitEmptySignal(rhi::QueueType::Graphics);
    REQUIRE(f1Submit);
    dev->endFrame(*f1Submit);
    REQUIRE(dev->queues().wait(*f1Submit));

    for (std::uint64_t f = 2u; f <= 9u; ++f) {
        auto cur = dev->beginFrame();
        REQUIRE(cur);
        CHECK(*cur == f);
        CHECK(ti.pooledCount() == 1u);
        CHECK(tb.pooledCount() == 3u);
        auto sp = dev->queues().submitEmptySignal(rhi::QueueType::Graphics);
        REQUIRE(sp);
        dev->endFrame(*sp);
    }

    auto f10 = dev->beginFrame();
    REQUIRE(f10);
    CHECK(*f10 == 10u);
    CHECK(ti.pooledCount() == 0u);
    CHECK(ti.evictedCount() == 1u);
    CHECK(tb.pooledCount() == 0u);
    CHECK(tb.evictedCount() == 3u);

    const auto closed = dev->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

TEST_CASE(
    "P2c FrameStagingRing deterministic controlled wraparound with live in-flight region and GPU "
    "readback",
    "[rhi-staging-ring-wrap]") {
    const std::string runId = "rhi-staging-ring-wrap";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);
    // Compact 2048-byte ring: two 768B regions occupy [0..768) and [768..1536), leaving 512B tail.
    auto dev = createDeviceWithRings(*diag, 2048u, 4096u);

    auto& staging = dev->staging();
    CHECK(staging.capacityBytes() == 2048u);
    CHECK_FALSE(staging.allocate(4096u, 16u));

    auto dstA = dev->buffers().create(
        rhi::BufferDesc{
            .size = 768u,
            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::TransferSrc,
            .memory = rhi::MemoryDomain::DeviceLocal,
            .debugName = "WrapTargetA",
        });
    auto dstB = dev->buffers().create(
        rhi::BufferDesc{
            .size = 768u,
            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::TransferSrc,
            .memory = rhi::MemoryDomain::DeviceLocal,
            .debugName = "WrapTargetB",
        });
    REQUIRE(dstA);
    REQUIRE(dstB);

    auto makePattern = [](std::uint32_t seed) {
        std::vector<std::byte> out(768u);
        for (std::size_t i = 0u; i < out.size(); ++i) {
            out[i] = static_cast<std::byte>((i * 17u + seed * 31u + 5u) & 0xFFu);
        }
        return out;
    };

    // Deterministic controlled-completion wrap layout (independent of real GPU timing!):
    // Step 1: Fill [0..768) -> flush sp1; fill [768..1536) -> flush sp2.
    const auto pat1 = makePattern(1u);
    const auto pat2 = makePattern(2u);
    REQUIRE(staging.stageBufferCopy(*dstA, 0u, pat1));
    auto sp1 = staging.flushCopies();
    REQUIRE(sp1);
    REQUIRE(staging.stageBufferCopy(*dstB, 0u, pat2));
    auto sp2 = staging.flushCopies();
    REQUIRE(sp2);
    CHECK(sp2->value > sp1->value);
    CHECK(staging.usedBytes() == 1536u);

    // Step 2: Only 512B remains at tail and tail==0 (sp1 still considered in flight):
    // staging another 768B MUST be rejected to prevent overwriting [0..768)!
    CHECK_FALSE(staging.stageBufferCopy(*dstA, 0u, pat1));

    // Step 3: Wait for sp1 on GPU, then reclaim ONLY up to sp1.value so [768..1536) (sp2)
    // remains live in-flight while [0..768) becomes free -> tail=768, head=1536, suffix=512 < 768!
    REQUIRE(dev->queues().wait(*sp1));
    std::array<std::uint64_t, rhi::kMaxPhysicalQueues> onlySp1Done{};
    onlySp1Done[sp1->queueId] = sp1->value;
    staging.reclaimCompleted(onlySp1Done);
    CHECK(staging.usedBytes() == 768u);

    // Step 4: Now allocate 768B -> MUST wrap deterministically to offset 0 while [768..1536) stays
    // live!
    const std::uint64_t wrapsBefore = staging.wrapCount();
    const auto pat3 = makePattern(3u);
    auto wrappedAlloc = staging.allocate(768u, 16u);
    REQUIRE(wrappedAlloc);
    CHECK(wrappedAlloc->offset == 0u);
    CHECK(staging.wrapCount() == wrapsBefore + 1u);
    // Cannot allocate another 768B while [768..1536) is still in flight (head==768 == tail==768,
    // full!)
    CHECK_FALSE(staging.allocate(16u, 16u));

    auto sp3 = staging.flushCopies();
    REQUIRE(sp3);

    // Repeat controlled wrap twice more via stageBufferCopy so real wrapped GPU copies execute &
    // verify
    REQUIRE(dev->queues().wait(*sp2));
    std::array<std::uint64_t, rhi::kMaxPhysicalQueues> upToSp2{};
    upToSp2[sp2->queueId] = sp2->value;
    staging.reclaimCompleted(upToSp2);

    // Now [0..768) (sp3) is live, tail=1536, head=768? Wait: sp3 consumed 512+768=1280 bytes!
    // Reclaiming sp2 (768) frees [768..1536), leaving tail=1536, used=1280, head=768.
    // Free gap is [768..1536) = 768B! Stage pat4 into [768..1536) -> flush sp4 -> reclaim sp3 ->
    // tail=768, head=1536 -> next 768B wraps cleanly to offset 0 again!
    const auto pat4 = makePattern(4u);
    REQUIRE(staging.stageBufferCopy(*dstB, 0u, pat4));
    auto sp4 = staging.flushCopies();
    REQUIRE(sp4);

    REQUIRE(dev->queues().wait(*sp3));
    std::array<std::uint64_t, rhi::kMaxPhysicalQueues> upToSp3{};
    upToSp3[sp3->queueId] = sp3->value;
    staging.reclaimCompleted(upToSp3);

    const auto pat5 = makePattern(5u);
    REQUIRE(staging.stageBufferCopy(*dstA, 0u, pat5));
    CHECK(staging.wrapCount() >= wrapsBefore + 2u);
    auto sp5 = staging.flushCopies();
    REQUIRE(sp5);

    // Verify GPU readbacks of both buffers match exact latest wrapped patterns (zero corruption!)
    auto rbA = dev->readback().readbackBuffer(*dstA, 0u, pat5.size());
    auto rbB = dev->readback().readbackBuffer(*dstB, 0u, pat4.size());
    REQUIRE(rbA);
    REQUIRE(rbB);
    auto gotA = dev->readback().wait(*rbA);
    auto gotB = dev->readback().wait(*rbB);
    REQUIRE(gotA);
    REQUIRE(gotB);
    CHECK(*gotA == pat5);
    CHECK(*gotB == pat4);

    // Drain everything & confirm ring resets cleanly to 0 used bytes
    REQUIRE(dev->waitIdle());
    REQUIRE(dev->beginFrame());
    CHECK(staging.usedBytes() == 0u);

    REQUIRE(dev->buffers().destroy(*dstA));
    REQUIRE(dev->buffers().destroy(*dstB));
    const auto closed = dev->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

TEST_CASE(
    "P2c AsyncUploader QFOT subrange parity, partial image preserve, validation, and failure "
    "rollback",
    "[rhi-async-uploader-cross-queue-sync]") {
    const std::string runId = "rhi-async-uploader-cross-queue-sync";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);
    auto dev = createDeviceWithRings(*diag, 65536u, 4096u);

    auto& uploader = dev->uploader();
    CHECK(uploader.staticRingCapacityBytes() == 4096u);

    auto largeBuf = dev->buffers().create(
        rhi::BufferDesc{
            .size = 1024u,
            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::TransferSrc |
                     rhi::BufferUsage::StorageBuffer,
            .memory = rhi::MemoryDomain::DeviceLocal,
            .debugName = "AsyncPartialTargetBuf",
        });
    auto bigBuf = dev->buffers().create(
        rhi::BufferDesc{
            .size = 16384u,
            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::TransferSrc |
                     rhi::BufferUsage::StorageBuffer,
            .memory = rhi::MemoryDomain::DeviceLocal,
            .debugName = "AsyncBigDynamicBuf",
        });
    auto texImg = dev->images().create(
        rhi::ImageDesc{
            .type = rhi::ImageType::Image2D,
            .format = rhi::Format::Rgba8Unorm,
            .width = 16u,
            .height = 16u,
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .usage = rhi::ImageUsage::TransferDst | rhi::ImageUsage::TransferSrc |
                     rhi::ImageUsage::Sampled,
            .debugName = "AsyncUploadTex",
        });
    REQUIRE(largeBuf);
    REQUIRE(bigBuf);
    REQUIRE(texImg);

    // 1. Validation & RAII failure rollback checks BEFORE initializing texImg:
    //    - Wrong payload byte count rejected + staging reclaimed
    //    - Partial sub-rect upload to an UNDEFINED image rejected + staging reclaimed
    {
        std::vector<std::byte> wrongSize(12u, std::byte{0xAA});
        rhi::ImageUploadRegion fullReg;
        fullReg.imageExtent = rhi::Extent3D{16u, 16u, 1u};
        REQUIRE(uploader.enqueueImageUpload(*texImg, fullReg, wrongSize));
        auto badSizeRes = uploader.flush();
        REQUIRE_FALSE(badSizeRes);
        CHECK(badSizeRes.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(uploader.activeDynamicStagingCount() == 0u);
        CHECK(uploader.staticRingUsedBytes() == 0u);

        std::vector<std::byte> partialPatch(8u * 8u * 4u, std::byte{0x55});
        rhi::ImageUploadRegion partialOnUndef;
        partialOnUndef.imageOffset = rhi::Offset3D{4, 4, 0};
        partialOnUndef.imageExtent = rhi::Extent3D{8u, 8u, 1u};
        REQUIRE(uploader.enqueueImageUpload(*texImg, partialOnUndef, partialPatch));
        auto badUndefRes = uploader.flush();
        REQUIRE_FALSE(badUndefRes);
        CHECK(badUndefRes.error().category == core::ErrorCategory::InvalidState);
        CHECK(uploader.activeDynamicStagingCount() == 0u);
        CHECK(uploader.staticRingUsedBytes() == 0u);
    }

    // 2. Concurrent multi-thread enqueue: full buffer init (1024B) + oversized DynamicStaging
    // (16KiB)
    //    + full 16x16 texture init with solid background color (10, 20, 30, 255)
    std::vector<std::byte> baseBufData(1024u);
    for (std::size_t i = 0u; i < baseBufData.size(); ++i) {
        baseBufData[i] = static_cast<std::byte>((i * 7u + 3u) & 0xFFu);
    }
    std::vector<std::byte> bigData(16384u);
    for (std::size_t i = 0u; i < bigData.size(); ++i) {
        bigData[i] = static_cast<std::byte>((i * 29u + 11u) & 0xFFu);
    }
    std::vector<std::byte> baseTexData(16u * 16u * 4u);
    for (std::size_t p = 0u; p < 16u * 16u; ++p) {
        baseTexData[p * 4u + 0u] = std::byte{10};
        baseTexData[p * 4u + 1u] = std::byte{20};
        baseTexData[p * 4u + 2u] = std::byte{30};
        baseTexData[p * 4u + 3u] = std::byte{255};
    }

    std::expected<void, core::Error> r1, r2, r3;
    {
        std::jthread t1([&]() { r1 = uploader.enqueueBufferUpload(*largeBuf, 0u, baseBufData); });
        std::jthread t2([&]() { r2 = uploader.enqueueBufferUpload(*bigBuf, 0u, bigData); });
        std::jthread t3([&]() {
            rhi::ImageUploadRegion reg;
            reg.imageExtent = rhi::Extent3D{16u, 16u, 1u};
            reg.finalLayout = rhi::ImageLayout::ShaderReadOnly;
            reg.finalStage = rhi::PipelineStage::FragmentShader;
            reg.finalAccess = rhi::AccessFlags::ShaderSampledRead;
            r3 = uploader.enqueueImageUpload(*texImg, reg, baseTexData);
        });
    }
    REQUIRE(r1);
    REQUIRE(r2);
    REQUIRE(r3);

    auto batch1 = uploader.flush();
    INFO((batch1 ? "" : batch1.error().message));
    REQUIRE(batch1);
    CHECK(batch1->transferPoint.valid());
    CHECK(batch1->copyCount == 3u);
    CHECK(batch1->usedDynamicStaging);
    CHECK(batch1->bufferTransfers.size() == 2u);
    CHECK(batch1->imageTransfers.size() == 1u);

    if (batch1->needsQueueFamilyAcquire) {
        CHECK(
            dev->images().querySubresourceState(*texImg, rhi::ImageAspect::Color, 0u, 0u)->layout ==
            rhi::ImageLayout::Undefined);
    }
    auto acq1 = uploader.acquireOnGraphics(*batch1);
    INFO((acq1 ? "" : acq1.error().message));
    REQUIRE(acq1);
    CHECK(
        dev->images().querySubresourceState(*texImg, rhi::ImageAspect::Color, 0u, 0u)->layout ==
        rhi::ImageLayout::ShaderReadOnly);

    // Wait and reclaim batch 1 staging cleanly
    REQUIRE(dev->queues().wait(*acq1));
    REQUIRE(dev->beginFrame());

    // 3. Partial non-zero buffer slice upload [offset=256, size=128] +
    //    Partial center sub-rect image upload [(4,4), (8x8)] preserving outer background pixels!
    std::vector<std::byte> slicePatch(128u);
    for (std::size_t i = 0u; i < slicePatch.size(); ++i) {
        slicePatch[i] = static_cast<std::byte>((0xE0u + (i & 0x1Fu)) & 0xFFu);
    }
    std::vector<std::byte> centerPatch(8u * 8u * 4u);
    for (std::size_t p = 0u; p < 8u * 8u; ++p) {
        centerPatch[p * 4u + 0u] = std::byte{200};
        centerPatch[p * 4u + 1u] = std::byte{150};
        centerPatch[p * 4u + 2u] = std::byte{100};
        centerPatch[p * 4u + 3u] = std::byte{255};
    }

    rhi::ImageUploadRegion centerRegion;
    centerRegion.imageOffset = rhi::Offset3D{4, 4, 0};
    centerRegion.imageExtent = rhi::Extent3D{8u, 8u, 1u};
    centerRegion.finalLayout = rhi::ImageLayout::ShaderReadOnly;
    centerRegion.finalStage = rhi::PipelineStage::FragmentShader;
    centerRegion.finalAccess = rhi::AccessFlags::ShaderSampledRead;

    REQUIRE(uploader.enqueueBufferUpload(*largeBuf, 256u, slicePatch));
    REQUIRE(uploader.enqueueImageUpload(*texImg, centerRegion, centerPatch));

    auto batch2 = uploader.flush();
    INFO((batch2 ? "" : batch2.error().message));
    REQUIRE(batch2);
    REQUIRE(batch2->bufferTransfers.size() == 1u);
    // Handoff record MUST carry the exact non-zero subrange (not 0/VK_WHOLE_SIZE)!
    CHECK(batch2->bufferTransfers[0].offset == 256u);
    CHECK(batch2->bufferTransfers[0].size == 128u);
    CHECK(batch2->graphicsPoint.valid());

    auto acq2 = uploader.acquireOnGraphics(*batch2);
    REQUIRE(acq2);

    // Read back ENTIRE largeBuf, bigBuf, and texImg and assert byte/pixel preservation!
    auto rbLarge = dev->readback().readbackBuffer(*largeBuf, 0u, baseBufData.size());
    auto rbBig = dev->readback().readbackBuffer(*bigBuf, 0u, bigData.size());
    auto rbTex = dev->readback().readbackImage(*texImg);
    REQUIRE(rbLarge);
    REQUIRE(rbBig);
    REQUIRE(rbTex);

    auto outLarge = dev->readback().wait(*rbLarge);
    auto outBig = dev->readback().wait(*rbBig);
    auto outTex = dev->readback().wait(*rbTex);
    REQUIRE(outLarge);
    REQUIRE(outBig);
    REQUIRE(outTex);

    std::vector<std::byte> expectedLarge = baseBufData;
    std::copy(slicePatch.begin(), slicePatch.end(), expectedLarge.begin() + 256);
    CHECK(*outLarge == expectedLarge);
    CHECK(*outBig == bigData);

    REQUIRE(outTex->size() == 16u * 16u * 4u);
    bool allPixelsMatch = true;
    for (std::uint32_t y = 0u; y < 16u; ++y) {
        for (std::uint32_t x = 0u; x < 16u; ++x) {
            const bool insideCenter = (x >= 4u && x < 12u && y >= 4u && y < 12u);
            const std::size_t off = (static_cast<std::size_t>(y) * 16u + x) * 4u;
            const std::byte expR = insideCenter ? std::byte{200} : std::byte{10};
            const std::byte expG = insideCenter ? std::byte{150} : std::byte{20};
            const std::byte expB = insideCenter ? std::byte{100} : std::byte{30};
            const std::byte expA = std::byte{255};
            if ((*outTex)[off + 0u] != expR || (*outTex)[off + 1u] != expG ||
                (*outTex)[off + 2u] != expB || (*outTex)[off + 3u] != expA) {
                allPixelsMatch = false;
            }
        }
    }
    CHECK(allPixelsMatch);

    // 4. Inject a flush submit failure on a mixed StaticRing + DynamicStaging batch and verify
    //    zero leaked DynamicStaging allocations, reclaimed StaticRing bytes, and recovery on next
    //    batch!
    REQUIRE(dev->waitIdle());
    REQUIRE(dev->beginFrame());
    CHECK(uploader.activeDynamicStagingCount() == 0u);
    CHECK(uploader.staticRingUsedBytes() == 0u);

#ifdef AR_ENABLE_TEST_HOOKS
    REQUIRE(uploader.enqueueBufferUpload(*largeBuf, 0u, slicePatch));
    REQUIRE(uploader.enqueueBufferUpload(*bigBuf, 0u, bigData));
    CHECK(uploader.activeDynamicStagingCount() == 1u);
    CHECK(uploader.staticRingUsedBytes() >= slicePatch.size());

    ar::rhi::detail::RhiAccess::impl(uploader).failNextFlushSubmitOnce = true;
    auto failedBatch = uploader.flush();
    REQUIRE_FALSE(failedBatch);
    CHECK(uploader.activeDynamicStagingCount() == 0u);
    CHECK(uploader.staticRingUsedBytes() == 0u);

    // Very next batch must succeed and overwrite largeBuf[0..128) cleanly!
    std::vector<std::byte> recoveryPatch(128u, std::byte{0x7A});
    REQUIRE(uploader.enqueueBufferUpload(*largeBuf, 0u, recoveryPatch));
    auto recoveryBatch = uploader.flush();
    REQUIRE(recoveryBatch);
    auto recoveryAcq = uploader.acquireOnGraphics(*recoveryBatch);
    REQUIRE(recoveryAcq);
    auto rbRec = dev->readback().readbackBuffer(*largeBuf, 0u, 128u);
    REQUIRE(rbRec);
    auto outRec = dev->readback().wait(*rbRec);
    REQUIRE(outRec);
    CHECK(*outRec == recoveryPatch);
#endif

    REQUIRE(dev->waitIdle());
    REQUIRE(dev->beginFrame());
    CHECK(uploader.activeDynamicStagingCount() == 0u);
    CHECK(uploader.staticRingUsedBytes() == 0u);

    REQUIRE(dev->buffers().destroy(*largeBuf));
    REQUIRE(dev->buffers().destroy(*bigBuf));
    REQUIRE(dev->images().destroy(*texImg));
    const auto closed = dev->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

TEST_CASE(
    "P2c ReadbackChannel non-blocking poll with bounded timeout, wait, release, and invalid handle "
    "rejection",
    "[rhi-readback-async-poll]") {
    const std::string runId = "rhi-readback-async-poll";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);
    auto dev = createDeviceWithRings(*diag);

    auto& rb = dev->readback();
    CHECK_FALSE(rb.poll(rhi::ReadbackHandle{}));
    CHECK_FALSE(rb.wait(rhi::ReadbackHandle{}));

    auto buf = dev->buffers().create(
        rhi::BufferDesc{
            .size = 256u,
            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::TransferSrc,
            .memory = rhi::MemoryDomain::DeviceLocal,
            .debugName = "ReadbackSourceBuf",
        });
    REQUIRE(buf);

    std::vector<std::byte> input(256u);
    for (std::size_t i = 0u; i < input.size(); ++i) {
        input[i] = static_cast<std::byte>((i * 5u + 19u) & 0xFFu);
    }
    REQUIRE(dev->staging().stageBufferCopy(*buf, 0u, input));
    auto uploadPt = dev->staging().flushCopies();
    REQUIRE(uploadPt);

    // 1. Poll with explicit bounded wall-clock deadline (5s) rather than fixed yield count
    auto handle = rb.readbackBuffer(*buf, 64u, 128u);
    REQUIRE(handle);
    CHECK(rb.isPending(*handle));
    CHECK(rb.pendingCount() == 1u);

    std::optional<std::vector<std::byte>> polled;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        auto res = rb.poll(*handle);
        REQUIRE(res);
        if (res->has_value()) {
            polled = std::move(**res);
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    REQUIRE(polled.has_value());
    CHECK(polled->size() == 128u);
    CHECK(std::equal(polled->begin(), polled->end(), input.begin() + 64));

    // Handle invalidated immediately upon completion
    CHECK_FALSE(rb.isPending(*handle));
    CHECK(rb.pendingCount() == 0u);
    CHECK_FALSE(rb.poll(*handle));

    // 2. Explicit wait() with timeout verifies exact bytes directly
    auto waitHandle = rb.readbackBuffer(*buf, 0u, 256u);
    REQUIRE(waitHandle);
    auto waited = rb.wait(*waitHandle, 5'000'000'000ull);
    REQUIRE(waited);
    CHECK(*waited == input);
    CHECK_FALSE(rb.isPending(*waitHandle));

    // 3. Early release cancels cleanly without leaking
    auto cancelHandle = rb.readbackBuffer(*buf, 0u, 64u);
    REQUIRE(cancelHandle);
    CHECK(rb.pendingCount() == 1u);
    rb.release(*cancelHandle);
    CHECK(rb.pendingCount() == 0u);
    CHECK_FALSE(rb.isPending(*cancelHandle));

    REQUIRE(dev->buffers().destroy(*buf));
    const auto closed = dev->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

} // namespace

#ifdef AR_ENABLE_TEST_HOOKS
TEST_CASE("Upload enqueue failures restore only their reservation", "[rhi-staging-ring-wrap]") {
    const std::string runId = "upload-reservation-rollback";
    auto diag = makeDiag(freshRunDir(runId), runId);
    auto dev = createDeviceWithRings(*diag, 2048u, 2048u);
    auto dst = dev->buffers().create(
        rhi::BufferDesc{
            .size = 4096u,
            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::TransferSrc,
            .memory = rhi::MemoryDomain::DeviceLocal});
    REQUIRE(dst);
    std::vector<std::byte> bytes(768u, std::byte{42});
    auto& ring = dev->staging();
    auto& state = rhi::detail::RhiAccess::impl(ring);
    auto verifyFailure = [&] {
        const auto head = state.head, tail = state.tail, used = state.used,
                   pending = state.unsubmittedBytes, wraps = state.wrapCount;
        const auto copies = state.pendingCopies.size();
        for (bool registration : {false, true}) {
            state.failNextStageFlushOnce = !registration;
            state.failNextStageRegistrationOnce = registration;
            CHECK_FALSE(ring.stageBufferCopy(*dst, 0, bytes));
            CHECK(state.head == head);
            CHECK(state.tail == tail);
            CHECK(state.used == used);
            CHECK(state.unsubmittedBytes == pending);
            CHECK(state.wrapCount == wraps);
            CHECK(state.pendingCopies.size() == copies);
        }
    };
    verifyFailure();
    REQUIRE(ring.stageBufferCopy(*dst, 0, bytes));
    verifyFailure();
    auto first = ring.flushCopies();
    REQUIRE(first);
    REQUIRE(ring.stageBufferCopy(*dst, 768, bytes));
    auto second = ring.flushCopies();
    REQUIRE(second);
    REQUIRE(dev->queues().wait(*first));
    std::array<std::uint64_t, rhi::kMaxPhysicalQueues> completed{};
    completed[first->queueId] = first->value;
    ring.reclaimCompleted(completed);
    verifyFailure(); // suffix is too small: this reservation wraps.
    REQUIRE(ring.stageBufferCopy(*dst, 1536, bytes));
    auto third = ring.flushCopies();
    REQUIRE(third);
    auto rb = dev->readback().readbackBuffer(*dst, 0, bytes.size());
    REQUIRE(rb);
    auto got = dev->readback().wait(*rb);
    REQUIRE(got);
    CHECK(*got == bytes);
    REQUIRE(dev->waitIdle());
    REQUIRE(dev->beginFrame());

    auto& uploader = dev->uploader();
    auto& async = rhi::detail::RhiAccess::impl(uploader);
    const auto used = async.staticUsed;
    async.failNextStageFlushOnce = true;
    CHECK_FALSE(uploader.enqueueBufferUpload(
        *dst, 0, bytes, rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead));
    CHECK(async.staticUsed == used);
    CHECK(async.unsubmittedStaticBytes == 0);
    CHECK(async.queued.empty());
    auto image = dev->images().create(
        rhi::ImageDesc{
            .type = rhi::ImageType::Image2D,
            .format = rhi::Format::Rgba8Unorm,
            .width = 16,
            .height = 12,
            .usage = rhi::ImageUsage::TransferDst | rhi::ImageUsage::TransferSrc |
                     rhi::ImageUsage::Sampled});
    REQUIRE(image);
    rhi::ImageUploadRegion region;
    region.imageExtent = rhi::Extent3D{16, 12, 1};
    std::uint64_t asyncOffset = 2304;
    auto enqueueBuffer = [&] {
        return uploader.enqueueBufferUpload(
            *dst,
            asyncOffset,
            bytes,
            rhi::PipelineStage::AllCommands,
            rhi::AccessFlags::MemoryRead);
    };
    auto enqueueImage = [&] { return uploader.enqueueImageUpload(*image, region, bytes); };
    auto failAsync = [&](bool imageUpload, bool registration) {
        const auto head = async.staticHead, tail = async.staticTail, before = async.staticUsed,
                   pending = async.unsubmittedStaticBytes;
        const auto queued = async.queued.size(), active = async.activeDynamicCount.load(),
                   total = async.dynamicCount.load();
        async.failNextStageFlushOnce = !registration;
        async.failNextStageRegistrationOnce = registration;
        CHECK_FALSE((imageUpload ? enqueueImage() : enqueueBuffer()));
        CHECK(async.staticHead == head);
        CHECK(async.staticTail == tail);
        CHECK(async.staticUsed == before);
        CHECK(async.unsubmittedStaticBytes == pending);
        CHECK(async.queued.size() == queued);
        CHECK(async.activeDynamicCount.load() == active);
        CHECK(async.dynamicCount.load() == total);
    };
    for (bool imageUpload : {false, true}) {
        for (bool registration : {false, true}) {
            failAsync(imageUpload, registration);
        }
    }
    REQUIRE(enqueueBuffer()); // Prior queued work must survive every later failure.
    for (bool imageUpload : {false, true}) {
        for (bool registration : {false, true}) {
            failAsync(imageUpload, registration);
        }
    }
    auto batch1 = uploader.flush();
    REQUIRE(batch1);
    auto acquire1 = uploader.acquireOnGraphics(*batch1);
    REQUIRE(acquire1);
    asyncOffset = 3072;
    REQUIRE(enqueueBuffer());
    auto batch2 = uploader.flush();
    REQUIRE(batch2);
    auto acquire2 = uploader.acquireOnGraphics(*batch2);
    REQUIRE(acquire2);
    REQUIRE(dev->queues().wait(batch1->transferPoint));
    std::array<std::uint64_t, rhi::kMaxPhysicalQueues> asyncCompleted{};
    for (const auto point : {batch1->transferPoint, batch1->graphicsPoint}) {
        if (point.valid()) {
            REQUIRE(dev->queues().wait(point));
            asyncCompleted[point.queueId] = std::max(asyncCompleted[point.queueId], point.value);
        }
    }
    uploader.reclaimCompleted(asyncCompleted);
    for (bool imageUpload : {false, true}) {
        for (bool registration : {false, true}) {
            failAsync(imageUpload, registration); // wrap rollback
        }
    }
    REQUIRE(enqueueImage());
    auto batch3 = uploader.flush();
    REQUIRE(batch3);
    auto acquire3 = uploader.acquireOnGraphics(*batch3);
    REQUIRE(acquire3);
    REQUIRE(dev->waitIdle());
    REQUIRE(dev->beginFrame());
    // Dynamic staging has a separate allocation and must release it if queue registration fails.
    std::vector<std::byte> large(4096, std::byte{7});
    async.failNextStageRegistrationOnce = true;
    const auto active = async.activeDynamicCount.load();
    CHECK_FALSE(uploader.enqueueBufferUpload(
        *dst, 0, large, rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead));
    CHECK(async.activeDynamicCount.load() == active);
    CHECK(async.queued.empty());
    rb = dev->readback().readbackBuffer(*dst, 0, bytes.size());
    REQUIRE(rb);
    got = dev->readback().wait(*rb);
    REQUIRE(got);
    CHECK(*got == bytes);
    REQUIRE(dev->images().destroy(*image));
    REQUIRE(dev->buffers().destroy(*dst));
    auto closed = dev->close();
    CHECK(closed.resourcesReleased);
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}
#endif

TEST_CASE(
    "Same-frame pool reuse does not bypass a recorded submission",
    "[rhi-transient-pool-reuse-and-ttl]") {
    const std::string runId = "transient-submission-reuse";
    auto diag = makeDiag(freshRunDir(runId), runId);
    auto dev = createDeviceWithRings(*diag);
    REQUIRE(dev->beginFrame());
    auto& images = dev->transientImages();
    auto& buffers = dev->transientBuffers();
    rhi::TransientImageRequest ir{};
    ir.desc.format = rhi::Format::Rgba8Unorm;
    ir.desc.width = 4;
    ir.desc.height = 4;
    ir.desc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled;
    ir.allowSameFrameReuse = true;
    rhi::TransientBufferRequest br{};
    br.desc.size = 256;
    br.desc.usage = rhi::BufferUsage::StorageBuffer;
    br.desc.memory = rhi::MemoryDomain::DeviceLocal;
    br.allowSameFrameReuse = true;
    auto ia = images.acquire(ir);
    REQUIRE(ia);
    auto ba = buffers.acquire(br);
    REQUIRE(ba);
    auto point = dev->queues().submitEmptySignal(rhi::QueueType::Graphics);
    REQUIRE(point);
    images.release(*ia, *point);
    buffers.release(*ba, *point);
    // Pool completion snapshot has not advanced, even if the GPU finishes very quickly.
    auto ib = images.acquire(ir);
    REQUIRE(ib);
    auto bb = buffers.acquire(br);
    REQUIRE(bb);
    CHECK(*ia != *ib);
    CHECK(*ba != *bb);
    images.release(*ib);
    buffers.release(*bb);
    REQUIRE(dev->queues().wait(*point));
    auto closed = dev->close();
    CHECK(closed.resourcesReleased);
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}
