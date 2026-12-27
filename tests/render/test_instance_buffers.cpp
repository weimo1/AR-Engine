#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include "world/InstanceBuffers.h"
#include "render/RenderWorld.h"
#include "world/MeshPool.h"
#include "world/MaterialPool.h"
#include "assets/StaticAssetCache.h"
#include <limits>
#include "rhi/Device.h"
#include "RenderTestHooks.h"

using namespace ar;
namespace {
gpu::InstanceGpu row(float x) {
    gpu::InstanceGpu v{};
    v.modelMatrix = glm::mat4{1.F};
    v.modelMatrix[3].x = x;
    v.boundsMin = {-1, -1, -1, 0};
    v.boundsMax = {1, 1, 1, 0};
    return v;
}
struct Harness {
    std::unique_ptr<core::DiagnosticSession> diagnostics;
    std::unique_ptr<rhi::Device> device;
    core::RunSummaryIdentity identity{};
    std::string runId;
    Harness(rhi::BindingBackendPreference backend, const char* name) {
        core::DiagnosticConfig config{};
        config.outputRoot = std::filesystem::path{AR_TEST_SHADER_DIR}.parent_path().parent_path() /
                            "test-output" / "instance-buffers" / name /
                            (backend == rhi::BindingBackendPreference::Auto ? "heap" : "set");
        runId = core::Uuid::generate().toString();
        config.runId = runId;
        identity.buildId = name;
        identity.inputHash = name;
        identity.configuration = "Test";
        identity.source.revision = "test";
        auto opened = core::DiagnosticSession::create(config, identity);
        REQUIRE(opened);
        diagnostics = std::move(*opened);
        rhi::DeviceDesc desc{};
        desc.bindingBackend = backend;
        desc.requestedApi = backend == rhi::BindingBackendPreference::Auto ? rhi::kApiVersion1_4
                                                                           : rhi::kApiVersion1_3;
        auto made = rhi::Device::create(desc, *diagnostics);
        REQUIRE(made);
        device = std::move(*made);
        CHECK(
            device->binding().backend() == (backend == rhi::BindingBackendPreference::Auto
                                                ? rhi::BindingBackend::DescriptorHeap14
                                                : rhi::BindingBackend::DescriptorSet13));
    }
    void close() {
        auto result = device->close();
        CHECK(result.closed);
        CHECK(result.resourcesReleased);
        CHECK(result.errors.empty());
        CHECK(result.residualResources.empty());
        for (const auto& entry : diagnostics->recentEntries(core::LogLevel::Error, 0).entries) {
            CHECK(entry.eventId != "rhi.validation.error");
        }
        core::RunSummaryInput input{};
        input.runId = runId;
        input.identity = identity;
        CHECK(diagnostics->finish(input).diagnosticsComplete);
    }
};
std::vector<gpu::InstanceGpu>
read(Harness& h, render::InstanceBuffers& buffers, std::uint32_t slot) {
    auto v = buffers.view(slot);
    REQUIRE(v);
    auto target = h.device->buffers().create(
        {std::max<std::uint64_t>(160, 160ull * v->instanceCount),
         rhi::BufferUsage::TransferDst,
         rhi::MemoryDomain::GpuToCpu});
    REQUIRE(target);
    auto cmd = h.device->createCommandContext();
    REQUIRE(cmd);
    REQUIRE((*cmd)->begin());
    rhi::BufferBarrier before{
        v->buffer,
        0,
        rhi::kWholeSize,
        rhi::PipelineStage::AllCommands,
        rhi::AccessFlags::MemoryRead | rhi::AccessFlags::MemoryWrite,
        rhi::PipelineStage::Copy,
        rhi::AccessFlags::TransferRead};
    (*cmd)->barrier({&before, 1}, {});
    std::vector<gpu::InstanceGpu> values(v->instanceCount);
    if (!values.empty()) {
        rhi::BufferCopyRegion region{0, 0, values.size() * 160ull};
        (*cmd)->copyBuffer(v->buffer, *target, {&region, 1});
    }
    rhi::BufferBarrier after{
        *target,
        0,
        rhi::kWholeSize,
        rhi::PipelineStage::Copy,
        rhi::AccessFlags::TransferWrite,
        rhi::PipelineStage::Host,
        rhi::AccessFlags::HostRead};
    (*cmd)->barrier({&after, 1}, {});
    auto point = (*cmd)->submit();
    REQUIRE(point);
    REQUIRE(buffers.recordUse(slot, *point));
    REQUIRE(h.device->queues().wait(*point));
    if (!values.empty()) {
        REQUIRE(h.device->buffers().read(*target, 0, std::as_writable_bytes(std::span(values))));
    }
    REQUIRE(h.device->buffers().destroy(*target));
    return values;
}
} // namespace
TEST_CASE(
    "GPU instance slots upload dirty ranges and retry failed growth",
    "[render-world-dirty-slot-partial-upload]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "partial");
        auto table = render::InstanceTable::create(2);
        REQUIRE(table);
        REQUIRE((*table)->upsert(1, row(1)));
        REQUIRE((*table)->upsert(2, row(2)));
        auto buffers = render::InstanceBuffers::create(*h.device, **table);
        REQUIRE(buffers);
        auto update = [&](std::uint32_t slot) {
            auto c = h.device->queues().refreshCompletedValues();
            REQUIRE(c);
            return (*buffers)->update(slot, *c);
        };
        auto first = update(0);
        REQUIRE(first);
        CHECK(first->fullUpload);
        CHECK(first->uploadedBytes == 320);
        REQUIRE(h.device->queues().wait(first->ready));
        auto original = first->view.buffer;
        REQUIRE(update(1));
        REQUIRE(h.device->queues().waitIdle());
        REQUIRE((*table)->upsert(1, row(3)));
        auto partial = update(0);
        REQUIRE(partial);
        CHECK_FALSE(partial->fullUpload);
        CHECK(partial->uploadedBytes == 160);
        auto values = read(h, **buffers, 0);
        CHECK(values[0].modelMatrix[3].x == 3);
        CHECK(values[1].modelMatrix[3].x == 2);
        auto slow = read(h, **buffers, 1);
        CHECK(slow[0].modelMatrix[3].x == 1);
        REQUIRE((*table)->upsert(3, row(4)));
        const auto liveBeforeFailure = h.device->buffers().liveCount();
        render::detail::failNextInstanceSubmitForTesting();
        auto failed = update(0);
        CHECK_FALSE(failed);
        CHECK(h.device->buffers().liveCount() == liveBeforeFailure);
        CHECK((*buffers)->view(0)->buffer == original);
        CHECK((*buffers)->view(0)->instanceCount == 2);
        auto retry = update(0);
        REQUIRE(retry);
        CHECK(retry->fullUpload);
        CHECK(retry->uploadedBytes == 480);
        CHECK(retry->view.capacity == 4);
        CHECK(retry->view.buffer != original);
        CHECK_FALSE(h.device->buffers().isValid(original));
        values = read(h, **buffers, 0);
        REQUIRE(values.size() == 3);
        CHECK(values[2].modelMatrix[3].x == 4);
        auto clean = update(0);
        REQUIRE(clean);
        CHECK(clean->uploadedBytes == 0);
        CHECK_FALSE(clean->ready.valid());
        REQUIRE((*table)->erase(*(*table)->find(3)));
        auto erased = update(0);
        REQUIRE(erased);
        CHECK(erased->uploadedBytes == 0);
        CHECK(erased->view.instanceCount == 2);
        REQUIRE(h.device->queues().waitIdle());
        buffers->reset();
        h.close();
    }
}
TEST_CASE(
    "GPU instance slots protect submitted consumers and independently catch up",
    "[render-world-multiframe-no-hazard]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "multiframe");
        auto table = render::InstanceTable::create(2);
        REQUIRE(table);
        REQUIRE((*table)->upsert(1, row(1)));
        auto buffers = render::InstanceBuffers::create(*h.device, **table);
        REQUIRE(buffers);
        std::array<std::uint64_t, rhi::kMaxPhysicalQueues> stale{};
        auto a = (*buffers)->update(0, stale);
        REQUIRE(a);
        REQUIRE((*table)->upsert(1, row(2)));
        CHECK_FALSE((*buffers)->update(0, stale));
        auto b = (*buffers)->update(1, stale);
        REQUIRE(b);
        auto old = read(h, **buffers, 0), newer = read(h, **buffers, 1);
        CHECK(old[0].modelMatrix[3].x == 1);
        CHECK(newer[0].modelMatrix[3].x == 2);
        CHECK_FALSE((*buffers)->update(0, stale));
        auto c = h.device->queues().refreshCompletedValues();
        REQUIRE(c);
        render::detail::failNextInstanceSubmitForTesting();
        CHECK_FALSE((*buffers)->update(0, *c));
        old = read(h, **buffers, 0);
        CHECK(old[0].modelMatrix[3].x == 1);
        c = h.device->queues().refreshCompletedValues();
        REQUIRE(c);
        auto retry = (*buffers)->update(0, *c);
        REQUIRE(retry);
        CHECK(retry->uploadedBytes == 160);
        old = read(h, **buffers, 0);
        CHECK(old[0].modelMatrix[3].x == 2);
        CHECK_FALSE((*buffers)->update(2, *c));
        CHECK_FALSE((*buffers)->recordUse(0, {}));
        REQUIRE((*table)->clear());
        c = h.device->queues().refreshCompletedValues();
        REQUIRE(c);
        auto empty = (*buffers)->update(0, *c);
        REQUIRE(empty);
        CHECK(empty->view.instanceCount == 0);
        CHECK(empty->uploadedBytes == 0);
        REQUIRE(h.device->queues().wait(empty->ready));
        buffers->reset();
        h.close();
    }
}

namespace {
std::shared_ptr<assets::StaticMesh> triangle(std::uint8_t color = 64) {
    auto mesh = std::make_shared<assets::StaticMesh>();
    mesh->vertices = {{{-.5F, -.5F, 0}, {0, 0}}, {{.5F, -.5F, 0}, {1, 0}}, {{0, .5F, 0}, {.5F, 1}}};
    mesh->indices = {0, 1, 2};
    mesh->width = 1;
    mesh->height = 1;
    mesh->rgba = {color, 128, 192, 255};
    mesh->material.metallicRoughness = assets::TexturePixels{1, 1, mesh->rgba, {}};
    return mesh;
}
std::vector<std::byte>
readBytes(Harness& h, rhi::BufferHandle buffer, std::uint64_t offset, std::uint64_t bytes) {
    auto ticket = h.device->readback().readbackBuffer(buffer, offset, bytes);
    REQUIRE(ticket);
    auto data = h.device->readback().wait(*ticket);
    REQUIRE(data);
    return *data;
}
} // namespace
TEST_CASE(
    "Mesh pool shares immutable versions and rolls back failed ranges",
    "[render-world-mesh-pool-reuse]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "mesh-pool");
        auto pool = render::MeshPool::create(*h.device, 6, 6);
        REQUIRE(pool);
        auto source = triangle();
        auto id = core::Uuid::generate();
        auto first = (*pool)->acquire(id, 1, source);
        REQUIRE(first);
        auto again = (*pool)->acquire(id, 1, source);
        REQUIRE(again);
        CHECK(*again == *first);
        CHECK((*pool)->uploadedBytes() == 3 * 48 + 3 * 4);
        CHECK((*pool)->meshCount() == 1);
        CHECK_FALSE((*pool)->acquire(id, 1, triangle()));
        render::detail::failNextMeshUploadForTesting();
        CHECK_FALSE((*pool)->acquire(id, 2, source));
        CHECK((*pool)->meshCount() == 1);
        auto second = (*pool)->acquire(id, 2, source);
        REQUIRE(second);
        CHECK((*second)->range().firstIndex == 3);
        CHECK((*second)->range().vertexOffset == 3);
        CHECK((*first)->range().firstIndex == 0);
        CHECK((*first)->range().vertexOffset == 0);
        auto bytes = readBytes(h, (*second)->indices(), 0, 24);
        const std::array<std::uint32_t, 6> expected{0, 1, 2, 0, 1, 2};
        CHECK(std::memcmp(bytes.data(), expected.data(), 24) == 0);
        auto vertexBytes = readBytes(h, (*second)->vertices(), 3 * 48, 3 * 48);
        std::array<float, 3> position{};
        std::memcpy(position.data(), vertexBytes.data(), 12);
        CHECK(position == std::array<float, 3>{-.5F, -.5F, 0});
        CHECK_FALSE((*pool)->acquire(id, 3, source));
        CHECK((*pool)->meshCount() == 2);
        CHECK((*pool)->uploadedBytes() == 2 * (3 * 48 + 3 * 4));
        auto bad = triangle();
        bad->indices[0] = 9;
        CHECK_FALSE((*pool)->acquire(core::Uuid::generate(), 1, bad));
        auto lease = *first;
        auto vbo = lease->vertices();
        pool->reset();
        CHECK(h.device->buffers().isValid(vbo));
        first->reset();
        again->reset();
        second->reset();
        lease.reset();
        h.close();
    }
}
TEST_CASE(
    "Material pool versions retain textures and isolate overrides",
    "[render-world-material-slot-versions]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "material-pool");
        auto pool = render::MaterialPool::create(*h.device, 2);
        REQUIRE(pool);
        CHECK_FALSE(render::MaterialPool::create(*h.device, 0));
        REQUIRE((*pool)->view(0));
        CHECK_FALSE((*pool)->view(0)->buffer.valid());
        CHECK_FALSE((*pool)->view(2));
        CHECK_FALSE((*pool)->recordUse(0, {}));
        auto cpuFork = (*pool)->fork();
        REQUIRE(cpuFork);
        CHECK_FALSE((*cpuFork)->view(0)->buffer.valid());
        cpuFork->reset();
        render::StaticDrawMaterial desc{};
        desc.source = triangle();
        REQUIRE((*pool)->upsert(10, desc));
        auto overrideIndex = (*pool)->clone(10, 20);
        REQUIRE(overrideIndex);
        CHECK(*overrideIndex == 1);
        CHECK((*pool)->textureUploadBytes() == 8);
        auto update = [&](std::uint32_t slot) {
            auto completed = h.device->queues().refreshCompletedValues();
            REQUIRE(completed);
            return (*pool)->update(slot, *completed);
        };
        REQUIRE(update(0));
        REQUIRE(update(1));
        REQUIRE(h.device->queues().waitIdle());
        REQUIRE((*pool)->view(1)->images.size() == 2);
        auto oldImage = (*pool)->view(1)->images[0];
        CHECK(h.device->images().info(oldImage)->format == rhi::Format::Rgba8Srgb);
        CHECK(
            h.device->images().info((*pool)->view(1)->images[1])->format ==
            rhi::Format::Rgba8Unorm);
        desc.roughnessFactor = .25F;
        REQUIRE((*pool)->upsert(10, desc));
        auto partial = update(0);
        REQUIRE(partial);
        CHECK(partial->uploadedBytes == 128);
        auto bytes = readBytes(h, partial->view.buffer, 0, 256);
        std::array<gpu::MaterialGpu, 2> values{};
        std::memcpy(values.data(), bytes.data(), 256);
        CHECK(values[0].metallicRoughnessAoCutoff.y == .25F);
        CHECK(values[1].metallicRoughnessAoCutoff.y == 1);
        auto slow = readBytes(h, (*pool)->view(1)->buffer, 0, 128);
        std::memcpy(&values[0], slow.data(), 128);
        CHECK(values[0].metallicRoughnessAoCutoff.y == 1);
        CHECK((*pool)->textureUploadBytes() == 8);
        desc.source = triangle(240);
        render::detail::failNextMaterialTextureUploadForTesting();
        CHECK_FALSE((*pool)->upsert(10, desc));
        CHECK((*pool)->read(10)->metallicRoughnessAoCutoff.y == .25F);
        REQUIRE((*pool)->upsert(10, desc));
        REQUIRE((*pool)->upsert(20, desc));
        render::detail::failNextMaterialSubmitForTesting();
        CHECK_FALSE(update(0));
        CHECK((*pool)->view(0)->images[0] == oldImage);
        REQUIRE(update(0));
        CHECK(h.device->images().isValid(oldImage));
        auto old = h.device->readback().readbackImage(oldImage);
        REQUIRE(old);
        auto pixels = h.device->readback().wait(*old);
        REQUIRE(pixels);
        CHECK(std::to_integer<int>((*pixels)[0]) == 64);
        REQUIRE(update(1));
        CHECK_FALSE(h.device->images().isValid(oldImage));
        auto next = (*pool)->view(1)->images[0];
        auto ticket = h.device->readback().readbackImage(next);
        REQUIRE(ticket);
        pixels = h.device->readback().wait(*ticket);
        REQUIRE(pixels);
        CHECK(std::to_integer<int>((*pixels)[0]) == 240);
        CHECK((*pool)->textureUploadBytes() == 16);
        {
            auto mipPool = render::MaterialPool::create(*h.device, 2);
            REQUIRE(mipPool);
            auto mesh = triangle();
            mesh->width = 17;
            mesh->height = 9;
            mesh->rgba.assign(17 * 9 * 4, 255);
            mesh->material.metallicRoughness.reset();
            auto textured = desc;
            textured.source = mesh;
            REQUIRE((*mipPool)->upsert(1, textured));
            auto snapshot = (*mipPool)->snapshot();
            REQUIRE(snapshot->images().size() == 1);
            const auto info = h.device->images().info(snapshot->images().front());
            REQUIRE(info);
            CHECK(info->mipLevels == 5);
            CHECK((*mipPool)->textureUploadBytes() == (17 * 9 + 8 * 4 + 4 * 2 + 2 + 1) * 4);
            REQUIRE(h.device->queues().waitIdle());
        }
        REQUIRE(h.device->queues().waitIdle());
        CHECK(update(0)->uploadedBytes == 0);
        auto oldBuffer = (*pool)->view(0)->buffer;
        REQUIRE((*pool)->clone(10, 30));
        render::detail::failNextMaterialSubmitForTesting();
        CHECK_FALSE(update(0));
        CHECK((*pool)->view(0)->buffer == oldBuffer);
        CHECK((*pool)->view(0)->materialCount == 2);
        auto grown = update(0);
        REQUIRE(grown);
        CHECK(grown->fullUpload);
        CHECK(grown->uploadedBytes == 384);
        CHECK(grown->view.capacity == 4);
        REQUIRE(h.device->queues().wait(grown->ready));
        desc.roughnessFactor = std::numeric_limits<float>::quiet_NaN();
        CHECK_FALSE((*pool)->upsert(10, desc));
        desc.roughnessFactor = 0.5F;
        // Strict glTF 2.0 alphaCutoff & AlphaMode validation (zero silent fallback).
        desc.alphaMode = render::AlphaMode::Mask;
        desc.alphaCutoff = 1.25F;
        REQUIRE((*pool)->upsert(10, desc));
        CHECK((*pool)->read(10)->flagsAndMeta.y == gpu::kAlphaModeMask);
        CHECK((*pool)->read(10)->metallicRoughnessAoCutoff.w == 1.25F);
        desc.alphaCutoff = -0.01F;
        CHECK_FALSE((*pool)->upsert(10, desc));
        desc.alphaCutoff = std::numeric_limits<float>::quiet_NaN();
        CHECK_FALSE((*pool)->upsert(10, desc));
        desc.alphaCutoff = 0.5F;
        desc.alphaMode = render::AlphaMode::Blend;
        REQUIRE((*pool)->upsert(10, desc));
        CHECK((*pool)->read(10)->flagsAndMeta.y == gpu::kAlphaModeBlend);
        desc.alphaMode = static_cast<render::AlphaMode>(99u);
        CHECK_FALSE((*pool)->upsert(10, desc));
        desc.alphaMode = render::AlphaMode::Mask;
        CHECK_FALSE((*pool)->clone(10, 20));
        CHECK_FALSE((*pool)->upsert(0, desc));
        pool->reset();
        h.close();
    }
}

TEST_CASE(
    "World submits all pools together and keeps frozen captures",
    "[render-world-env-transactional-swap]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "world");
        {
            render::StaticRenderInput input{};
            auto source = triangle();
            for (std::uint64_t id = 1; id <= 2; ++id) {
                render::StaticDraw d{};
                d.objectId = id;
                d.mesh = source;
                d.castShadows = id == 1;
                d.materialId = 7;
                d.materialOverride = render::MaterialOverride{};
                glm::mat4 model{1.F};
                std::memcpy(d.modelMatrix.data(), &model, 64);
                input.draws.push_back(d);
            }
            auto original = render::RenderWorld::create(*h.device, input);
            REQUIRE(original);
            render::PackedLightGpu light{};
            auto prepare = [&](auto& world, std::uint32_t slot) {
                auto done = h.device->queues().refreshCompletedValues();
                REQUIRE(done);
                return world->prepareFrame(slot, light, *done);
            };
            auto first = prepare(*original, 0);
            REQUIRE(first);
            (*original)->cancelFrame();
            REQUIRE((*original)->waitForSlot(0));
            auto slow = prepare(*original, 1);
            REQUIRE(slow);
            (*original)->cancelFrame();
            REQUIRE((*original)->waitForSlot(1));
            auto handle = (*original)->findInstance(1);
            auto frozen = (*original)->snapshot();
            input.draws[0].modelMatrix[12] = .25F;
            for (auto& d : input.draws) {
                d.materialOverride->roughnessFactor = .3F;
            }
            auto edited = render::RenderWorld::create(*h.device, input, *original);
            REQUIRE(edited);
            CHECK((*edited)->findInstance(1) == handle);
            CHECK((*edited)->candidateUploads().geometryBytes == 0);
            CHECK((*edited)->candidateUploads().textureBytes == 0);
            render::detail::failNextWorldAfterMaterialForTesting();
            CHECK_FALSE(prepare(*edited, 0));
            auto old = (*edited)->publishedFrame(0);
            REQUIRE(old);
            CHECK(old->scene == frozen);
            auto before = readBytes(h, old->mainInstances, 0, 160);
            gpu::InstanceGpu v{};
            std::memcpy(&v, before.data(), 160);
            CHECK(v.modelMatrix[3].x == 0);
            auto mat = readBytes(h, old->materials, 0, 128);
            gpu::MaterialGpu m{};
            std::memcpy(&m, mat.data(), 128);
            CHECK(m.metallicRoughnessAoCutoff.y == 1);
            auto retry = prepare(*edited, 0);
            REQUIRE(retry);
            CHECK(retry->uploaded.mainInstanceBytes == 160);
            CHECK(retry->uploaded.shadowInstanceBytes == 160);
            CHECK(retry->uploaded.materialBytes == 128);
            CHECK(retry->uploaded.lightBytes == 0);
            CHECK_FALSE(render::RenderWorld::create(*h.device, input, *edited));
            auto point = h.device->queues().submitEmptySignal(rhi::QueueType::Graphics);
            REQUIRE(point);
            (*edited)->onSubmitted(*point);
            REQUIRE(h.device->queues().wait(*point));
            auto data = readBytes(h, retry->mainInstances, 0, 160);
            std::memcpy(&v, data.data(), 160);
            CHECK(v.modelMatrix[3].x == .25F);
            data = readBytes(h, slow->mainInstances, 0, 160);
            std::memcpy(&v, data.data(), 160);
            CHECK(v.modelMatrix[3].x == 0);
            CHECK(frozen->instances()[0].modelMatrix[3].x == 0);
            auto oldBranch = prepare(*original, 0);
            REQUIRE(oldBranch);
            (*original)->cancelFrame();
            REQUIRE(h.device->queues().wait(oldBranch->ready));
            data = readBytes(h, oldBranch->mainInstances, 0, 160);
            std::memcpy(&v, data.data(), 160);
            CHECK(v.modelMatrix[3].x == 0);
            retry = prepare(*edited, 0);
            REQUIRE(retry);
            (*edited)->cancelFrame();
            REQUIRE(h.device->queues().wait(retry->ready));
            std::array<std::uint16_t, 24> cube{};
            cube.fill(0x3800);
            std::array<std::uint16_t, 2> lut{0x3800, 0x3800};
            render::EnvironmentUpload env{};
            env.diffuseExtent = env.specularExtent = env.specularMipCount = env.brdfExtent = 1;
            env.diffuse = cube;
            env.specular = cube;
            env.brdf = lut;
            REQUIRE((*edited)->replaceEnvironment(env));
            auto environment = (*edited)->environment();
            REQUIRE(environment);
            render::detail::failNextEnvironmentUploadForTesting();
            CHECK_FALSE((*edited)->replaceEnvironment(env));
            CHECK((*edited)->environment() == environment);
            auto stable = prepare(*edited, 0);
            REQUIRE(stable);
            CHECK(stable->environment == environment);
            CHECK(stable->uploaded.mainInstanceBytes == 0);
            CHECK(stable->uploaded.materialBytes == 0);
            (*edited)->cancelFrame();
            auto bad = input;
            bad.draws[0].mesh.reset();
            CHECK_FALSE(render::RenderWorld::create(*h.device, bad, *edited));
            REQUIRE(h.device->queues().waitIdle());
        }
        h.close();
    }
}

TEST_CASE("Sibling mesh candidates never overwrite each other", "[render-world-mesh-pool-reuse]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "mesh-forks");
        {
            auto base = render::MeshPool::create(*h.device, 9, 9);
            REQUIRE(base);
            auto first = (*base)->acquire(core::Uuid::generate(), 1, triangle());
            REQUIRE(first);
            auto left = (*base)->fork();
            auto right = (*base)->fork();
            REQUIRE(left);
            REQUIRE(right);
            auto a = triangle();
            a->vertices[0].position[0] = .25F;
            auto b = triangle();
            b->vertices[0].position[0] = .75F;
            auto la = (*left)->acquire(core::Uuid::generate(), 1, a);
            REQUIRE(la);
            auto before = readBytes(h, (*la)->vertices(), (*la)->range().vertexOffset * 48, 144);
            auto lb = (*right)->acquire(core::Uuid::generate(), 1, b);
            REQUIRE(lb);
            CHECK((*la)->range().vertexOffset != (*lb)->range().vertexOffset);
            CHECK((*la)->range().firstIndex != (*lb)->range().firstIndex);
            CHECK(readBytes(h, (*la)->vertices(), (*la)->range().vertexOffset * 48, 144) == before);
        }
        h.close();
    }
}

TEST_CASE(
    "World delta preserves slow slots and rolls back invalid edits",
    "[render-world-env-transactional-swap]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "world-delta");
        {
            render::StaticRenderInput input{};
            const auto mesh = triangle();
            for (std::uint64_t id = 1; id <= 2; ++id) {
                render::StaticDraw draw{};
                draw.objectId = id;
                draw.mesh = mesh;
                draw.materialId = 7;
                draw.materialOverride = render::MaterialOverride{};
                glm::mat4 model{1.F};
                std::memcpy(draw.modelMatrix.data(), &model, 64);
                input.draws.push_back(draw);
            }
            auto world = render::RenderWorld::create(*h.device, input);
            REQUIRE(world);
            render::PackedLightGpu light{};
            auto prepare = [&](std::uint32_t slot) {
                REQUIRE((*world)->waitForSlot(slot));
                auto done = h.device->queues().refreshCompletedValues();
                REQUIRE(done);
                return (*world)->prepareFrame(slot, light, *done);
            };
            auto first = prepare(0);
            REQUIRE(first);
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0));
            auto slow = prepare(1);
            REQUIRE(slow);
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(1));
            const auto frozen = (*world)->snapshot();
            auto handle = (*world)->findInstance(1);
            render::StaticSceneDelta edit{};
            edit.upserts = {input.draws[0]};
            edit.upserts[0].modelMatrix[12] = .25F;
            REQUIRE((*world)->supportsDelta(edit));
            REQUIRE((*world)->applyDelta(edit));
            CHECK((*world)->findInstance(1) == handle);
            CHECK((*world)->candidateUploads().geometryBytes == 0);
            CHECK((*world)->candidateUploads().textureBytes == 0);
            auto updated = prepare(0);
            REQUIRE(updated);
            CHECK(updated->uploaded.mainInstanceBytes == 160);
            CHECK(updated->uploaded.shadowInstanceBytes == 160);
            CHECK(updated->uploaded.materialBytes == 0);
            CHECK_FALSE((*world)->applyDelta(edit)); // Reject edits during a prepared world frame.
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0));
            auto bytes = readBytes(h, updated->mainInstances, 0, 160);
            gpu::InstanceGpu row{};
            std::memcpy(&row, bytes.data(), 160);
            CHECK(row.modelMatrix[3].x == .25F);
            bytes = readBytes(h, slow->mainInstances, 0, 160);
            std::memcpy(&row, bytes.data(), 160);
            CHECK(row.modelMatrix[3].x == 0);
            CHECK(frozen->instances()[0].modelMatrix[3].x == 0);
            // Repeating identical instance data must not copy either dense stream.
            const auto beforeReplay = (*world)->snapshot();
            REQUIRE((*world)->applyDelta(edit));
            const auto accepted = (*world)->snapshot();
            CHECK(accepted->instances().data() == beforeReplay->instances().data());
            CHECK(accepted->instances(true).data() == beforeReplay->instances(true).data());
            CHECK(accepted->objectIds().data() == beforeReplay->objectIds().data());
            auto invalid = edit;
            invalid.upserts[0].modelMatrix.fill(0);
            CHECK_FALSE((*world)->applyDelta(invalid));
            CHECK((*world)->snapshot() == accepted);
            render::detail::failNextSceneUploadForTesting();
            edit.upserts[0].modelMatrix[12] = .5F;
            CHECK_FALSE((*world)->applyDelta(edit));
            CHECK((*world)->snapshot() == accepted);
            REQUIRE((*world)->applyDelta(edit));
            render::StaticSceneDelta hidden{};
            hidden.removed = {1};
            REQUIRE((*world)->applyDelta(hidden));
            CHECK_FALSE((*world)->findInstance(1));
            REQUIRE((*world)->supportsDelta(edit));
            REQUIRE((*world)->applyDelta(edit));
            CHECK((*world)->findInstance(1) != handle);
            auto restored = prepare(0);
            REQUIRE(restored);
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0));
            CHECK(restored->uploaded.materialBytes == 0);
            edit.upserts = input.draws;
            for (auto& draw : edit.upserts) {
                draw.materialOverride->roughnessFactor = .25F;
            }
            REQUIRE((*world)->applyDelta(edit));
            auto material = prepare(0);
            REQUIRE(material);
            CHECK(material->uploaded.materialBytes == 128);
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0));
            auto unknown = edit;
            unknown.upserts[0].mesh = triangle();
            CHECK_FALSE((*world)->supportsDelta(unknown));
            CHECK_FALSE((*world)->applyDelta(unknown));
        }
        h.close();
    }
}

TEST_CASE(
    "RenderWorld local light slots handle 0->64->0->1 transitions, capacity rejection, and "
    "rollback",
    "[render-world-env-transactional-swap]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "world-local-lights");
        {
            render::StaticRenderInput input{};
            render::StaticDraw draw{};
            draw.objectId = 1u;
            draw.mesh = triangle();
            draw.materialId = 7u;
            glm::mat4 model{1.F};
            std::memcpy(draw.modelMatrix.data(), &model, 64u);
            input.draws.push_back(draw);

            auto world = render::RenderWorld::create(*h.device, input);
            REQUIRE(world);
            render::PackedLightGpu dirLight{};
            auto prepare = [&](std::uint32_t slot) {
                REQUIRE((*world)->waitForSlot(slot));
                auto done = h.device->queues().refreshCompletedValues();
                REQUIRE(done);
                return (*world)->prepareFrame(slot, dirLight, *done);
            };

            // Start at 0 lights (128B directional light uploaded on initial slot fill).
            auto f0 = prepare(0u);
            REQUIRE(f0);
            CHECK(f0->localLightCount == 0u);
            CHECK_FALSE(f0->localLights.valid());
            CHECK(f0->uploaded.lightBytes == 128u);
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0u));

            // 0 -> 64 lights via delta with zero mesh/texture uploads.
            std::vector<render::LocalLight> lights64;
            lights64.reserve(render::kMaxLocalLights);
            for (std::uint32_t i = 0u; i < render::kMaxLocalLights; ++i) {
                render::LocalLight l{};
                l.objectId = 100u + i;
                l.kind =
                    (i % 2u == 0u) ? render::LocalLightKind::Point : render::LocalLightKind::Spot;
                l.worldPosition = {float(i), 2.F, -1.F};
                l.worldDirection = {0.F, -1.F, 0.F};
                l.color = {1.F, 0.5F, 0.25F};
                l.intensity = 10.F + float(i);
                l.range = 8.F;
                l.innerConeRadians = 0.25F;
                l.outerConeRadians = 0.50F;
                lights64.push_back(l);
            }
            render::StaticSceneDelta d64{};
            d64.localLights = lights64;
            REQUIRE((*world)->supportsDelta(d64));
            const auto beforeLights = (*world)->snapshot();
            REQUIRE_FALSE(beforeLights->instances().empty());
            REQUIRE((*world)->applyDelta(d64));
            const auto afterLights = (*world)->snapshot();
            CHECK(beforeLights->localLights().empty());
            CHECK(afterLights->localLights().size() == render::kMaxLocalLights);
            CHECK(afterLights->instances().data() == beforeLights->instances().data());
            CHECK(afterLights->objectIds().data() == beforeLights->objectIds().data());
            CHECK((*world)->candidateUploads().geometryBytes == 0u);
            CHECK((*world)->candidateUploads().textureBytes == 0u);
            CHECK((*world)->localLights().size() == render::kMaxLocalLights);

            auto f64Slot0 = prepare(0u);
            REQUIRE(f64Slot0);
            CHECK(f64Slot0->localLightCount == render::kMaxLocalLights);
            CHECK(f64Slot0->localLights.valid());
            CHECK(
                f64Slot0->uploaded.lightBytes ==
                render::kMaxLocalLights * sizeof(gpu::LocalLightGpu));
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0u));

            // Read back first and last LocalLightGpu rows from slot 0 buffer.
            auto raw64 = readBytes(
                h, f64Slot0->localLights, 0u, render::kMaxLocalLights * sizeof(gpu::LocalLightGpu));
            gpu::LocalLightGpu firstGpu{}, lastGpu{};
            std::memcpy(&firstGpu, raw64.data(), sizeof(firstGpu));
            std::memcpy(
                &lastGpu,
                raw64.data() + (render::kMaxLocalLights - 1u) * sizeof(gpu::LocalLightGpu),
                sizeof(lastGpu));
            CHECK(firstGpu.positionAndRange.x == 0.F);
            CHECK(firstGpu.colorAndIntensity.w == 10.F);
            CHECK(lastGpu.positionAndRange.x == 63.F);
            CHECK(lastGpu.colorAndIntensity.w == 73.F);
            CHECK(lastGpu.kind == gpu::kLocalLightKindSpot);

            // Also upload 64 lights to slow slot 1.
            auto f64Slot1 = prepare(1u);
            REQUIRE(f64Slot1);
            CHECK(f64Slot1->localLightCount == render::kMaxLocalLights);
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(1u));

            // Reject 65 lights cleanly without mutating committed 64 lights.
            auto lights65 = lights64;
            render::LocalLight extra = lights64.front();
            extra.objectId = 999u;
            lights65.push_back(extra);
            render::StaticSceneDelta d65{};
            d65.localLights = lights65;
            CHECK_FALSE((*world)->applyDelta(d65));
            CHECK((*world)->localLights().size() == render::kMaxLocalLights);

            // 64 -> 0 transition.
            render::StaticSceneDelta d0{};
            d0.localLights = std::vector<render::LocalLight>{};
            REQUIRE((*world)->applyDelta(d0));
            CHECK((*world)->localLights().empty());
            auto fZero = prepare(0u);
            REQUIRE(fZero);
            CHECK(fZero->localLightCount == 0u);
            CHECK_FALSE(fZero->localLights.valid());
            CHECK(fZero->uploaded.lightBytes == 0u);
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0u));

            // 0 -> 1 transition with injected prepareFrame failure rollback check.
            render::StaticSceneDelta d1{};
            render::LocalLight single = lights64.front();
            single.worldPosition = {4.5F, 1.5F, -2.5F};
            single.intensity = 99.F;
            d1.localLights = std::vector<render::LocalLight>{single};
            REQUIRE((*world)->applyDelta(d1));
            render::detail::failNextWorldAfterMaterialForTesting();
            CHECK_FALSE(prepare(0u).has_value());
            // Retrying slot 0 succeeds cleanly after rollback!
            auto fOne = prepare(0u);
            REQUIRE(fOne);
            CHECK(fOne->localLightCount == 1u);
            CHECK(fOne->localLights.valid());
            CHECK(fOne->uploaded.lightBytes == sizeof(gpu::LocalLightGpu));
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0u));

            auto rawOne = readBytes(h, fOne->localLights, 0u, sizeof(gpu::LocalLightGpu));
            gpu::LocalLightGpu oneGpu{};
            std::memcpy(&oneGpu, rawOne.data(), sizeof(oneGpu));
            CHECK(oneGpu.positionAndRange.x == 4.5F);
            CHECK(oneGpu.colorAndIntensity.w == 99.F);

            // Slow slot 1 still preserves its untouched 64-light GPU buffer.
            auto rawSlow = readBytes(h, f64Slot1->localLights, 0u, sizeof(gpu::LocalLightGpu));
            gpu::LocalLightGpu slowGpu{};
            std::memcpy(&slowGpu, rawSlow.data(), sizeof(slowGpu));
            CHECK(slowGpu.positionAndRange.x == 0.F);
            CHECK(slowGpu.colorAndIntensity.w == 10.F);
        }
        h.close();
    }
}

TEST_CASE(
    "RenderWorld supports pure-transparent scenes, dynamic Opaque/Mask/Blend reclassification, "
    "handle invalidation, and rollback",
    "[render-world-env-transactional-swap]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        Harness h(backend, "world-transparent-buckets");
        {
            const auto mesh = triangle();
            auto makeDraw =
                [&](std::uint64_t id, float x, bool castShadows, render::AlphaMode mode) {
                    render::StaticDraw d{};
                    d.objectId = id;
                    d.mesh = mesh;
                    d.castShadows = castShadows;
                    d.materialId = 10u;
                    render::MaterialOverride ov{};
                    ov.alphaMode = mode;
                    ov.baseColorFactor = {1.F, 0.5F, 0.25F, 0.5F};
                    d.materialOverride = ov;
                    glm::mat4 model{1.F};
                    model[3].x = x;
                    std::memcpy(d.modelMatrix.data(), &model, 64u);
                    return d;
                };

            // 1. Pure-transparent scene (Opaque=0, Mask=0, Blend=2): hasScene() is true and
            // transparent stream populates cleanly while main/casters stay empty.
            render::StaticRenderInput pureBlendInput{};
            pureBlendInput.draws.push_back(makeDraw(101u, 0.F, true, render::AlphaMode::Blend));
            pureBlendInput.draws.push_back(makeDraw(102u, 2.F, false, render::AlphaMode::Blend));
            auto pureWorld = render::RenderWorld::create(*h.device, pureBlendInput);
            REQUIRE(pureWorld);
            CHECK((*pureWorld)->hasScene());
            CHECK((*pureWorld)->instances(false).empty());
            CHECK((*pureWorld)->instances(true).empty());
            CHECK((*pureWorld)->maskShadowInstances().empty());
            CHECK((*pureWorld)->transparentInstances().size() == 2u);
            CHECK_FALSE((*pureWorld)->findInstance(101u).has_value());
            REQUIRE((*pureWorld)->findTransparentInstance(101u).has_value());
            const auto ref101 = (*pureWorld)->findAnyInstance(101u);
            REQUIRE(ref101.has_value());
            CHECK(ref101->bucket == render::RenderInstanceBucket::Transparent);
            {
                REQUIRE((*pureWorld)->waitForSlot(0u));
                auto done = h.device->queues().refreshCompletedValues();
                REQUIRE(done);
                auto frame = (*pureWorld)->prepareFrame(0u, render::PackedLightGpu{}, *done);
                REQUIRE(frame);
                CHECK(frame->transparentCount == 2u);
                CHECK(frame->transparentInstances.valid());
                CHECK(frame->uploaded.transparentInstanceBytes == 2u * sizeof(gpu::InstanceGpu));
                (*pureWorld)->cancelFrame();
                REQUIRE((*pureWorld)->waitForSlot(0u));
            }
            pureWorld->reset();

            // 2. Shared-material transactional reclassification across Opaque -> Mask -> Blend ->
            // Opaque with sibling castShadows=false and hidden sibling preservation.
            render::StaticRenderInput sharedInput{};
            sharedInput.draws.push_back(makeDraw(1u, 0.F, true, render::AlphaMode::Opaque));
            sharedInput.draws.push_back(makeDraw(2u, 2.F, false, render::AlphaMode::Opaque));
            sharedInput.draws.push_back(makeDraw(3u, 4.F, true, render::AlphaMode::Opaque));
            auto world = render::RenderWorld::create(*h.device, sharedInput);
            REQUIRE(world);
            const auto origMainHandle1 = (*world)->findInstance(1u);
            const auto origMainHandle2 = (*world)->findInstance(2u);
            REQUIRE(origMainHandle1.has_value());
            REQUIRE(origMainHandle2.has_value());

            // Hide sibling #3 first.
            render::StaticSceneDelta hide3{};
            hide3.removed = {3u};
            REQUIRE((*world)->applyDelta(hide3));
            CHECK((*world)->instances(false).size() == 2u);
            CHECK((*world)->instances(true).size() == 1u);
            CHECK_FALSE((*world)->findAnyInstance(3u).has_value());

            // Moving a non-caster changes the main records only. Retain both snapshots.
            const auto beforeMove = (*world)->snapshot();
            REQUIRE(beforeMove->instances(true).size() == 1u);
            render::StaticSceneDelta moveSibling{};
            moveSibling.upserts = {makeDraw(2u, 2.5F, false, render::AlphaMode::Opaque)};
            REQUIRE((*world)->applyDelta(moveSibling));
            const auto afterMove = (*world)->snapshot();
            CHECK(afterMove->instances().data() != beforeMove->instances().data());
            CHECK(afterMove->instances(true).data() == beforeMove->instances(true).data());
            REQUIRE(afterMove->objectIds().size() == afterMove->instances().size());
            REQUIRE(afterMove->objectIds().size() == 2u);
            for (std::size_t i = 0; i < afterMove->objectIds().size(); ++i) {
                const auto id = afterMove->objectIds()[i];
                CHECK(id == beforeMove->objectIds()[i]);
                if (id == 2u) {
                    CHECK(beforeMove->instances()[i].modelMatrix[3].x == 2.F);
                    CHECK(afterMove->instances()[i].modelMatrix[3].x == 2.5F);
                }
            }

            // Edit ONLY #1 shared material Opaque -> Mask: #1 moves to maskCasters, #2 stays in
            // main (no shadow), #3 stays hidden.
            render::StaticSceneDelta toMask{};
            toMask.upserts = {makeDraw(1u, 0.F, true, render::AlphaMode::Mask)};
            REQUIRE((*world)->applyDelta(toMask));
            CHECK((*world)->instances(false).size() == 2u);
            CHECK((*world)->instances(true).empty());
            CHECK((*world)->maskShadowInstances().size() == 1u);
            CHECK((*world)->transparentInstances().empty());
            CHECK_FALSE((*world)->findAnyInstance(3u).has_value());

            // Edit ONLY #1 shared material Mask -> Blend: BOTH #1 and untouched #2 migrate to
            // transparent, old main handles become invalid, #3 stays hidden, shadow casters empty.
            render::StaticSceneDelta toBlend{};
            toBlend.upserts = {makeDraw(1u, 0.F, true, render::AlphaMode::Blend)};
            REQUIRE((*world)->applyDelta(toBlend));
            CHECK((*world)->instances(false).empty());
            CHECK((*world)->instances(true).empty());
            CHECK((*world)->maskShadowInstances().empty());
            CHECK((*world)->transparentInstances().size() == 2u);
            CHECK_FALSE((*world)->findInstance(1u).has_value());
            CHECK_FALSE((*world)->findInstance(2u).has_value());
            CHECK((*world)->findTransparentInstance(1u).has_value());
            CHECK((*world)->findTransparentInstance(2u).has_value());
            CHECK_FALSE((*world)->findAnyInstance(3u).has_value());

            // P1 regression: edit shared material back to Opaque via sibling #2 (which was NOT
            // directly edited when #1 switched to Blend). Both #1 and #2 must return to main
            // (#1 back in casters, #2 stays out of casters), #3 stays hidden, transparent empties!
            render::StaticSceneDelta restoreViaB{};
            restoreViaB.upserts = {makeDraw(2u, 2.F, false, render::AlphaMode::Opaque)};
            REQUIRE((*world)->applyDelta(restoreViaB));
            CHECK((*world)->instances(false).size() == 2u);
            CHECK((*world)->instances(true).size() == 1u);
            CHECK((*world)->maskShadowInstances().empty());
            CHECK((*world)->transparentInstances().empty());
            CHECK((*world)->findInstance(1u).has_value());
            CHECK((*world)->findInstance(2u).has_value());
            CHECK_FALSE((*world)->findTransparentInstance(1u).has_value());
            CHECK_FALSE((*world)->findTransparentInstance(2u).has_value());
            CHECK_FALSE((*world)->findAnyInstance(3u).has_value());

            // Switch back to Blend via #1 so #1 & #2 return to transparent and hidden #3 syncs.
            REQUIRE((*world)->applyDelta(toBlend));
            CHECK((*world)->transparentInstances().size() == 2u);
            CHECK((*world)->instances(false).empty());

            // Inject candidate failure during Blend -> Opaque via sibling #2: authoritative state
            // and sibling bindings must roll back cleanly (still Blend).
            const auto snapAtBlend = (*world)->snapshot();
            render::detail::failNextSceneUploadForTesting();
            CHECK_FALSE((*world)->applyDelta(restoreViaB));
            CHECK((*world)->snapshot() == snapAtBlend);
            CHECK((*world)->transparentInstances().size() == 2u);

            // Restore hidden #3 while shared material is Blend -> lands in transparent!
            render::StaticSceneDelta restore3{};
            restore3.upserts = {makeDraw(3u, 4.F, true, render::AlphaMode::Blend)};
            REQUIRE((*world)->applyDelta(restore3));
            CHECK((*world)->transparentInstances().size() == 3u);
            CHECK((*world)->findTransparentInstance(3u).has_value());

            // Reclassify Blend -> Opaque via #3 alone: all 3 return to main with fresh main
            // handles, #1 & #3 return to opaque casters, #2 stays out of casters, transparent
            // becomes empty!
            render::StaticSceneDelta toOpaqueVia3{};
            toOpaqueVia3.upserts = {makeDraw(3u, 4.F, true, render::AlphaMode::Opaque)};
            REQUIRE((*world)->applyDelta(toOpaqueVia3));
            CHECK((*world)->instances(false).size() == 3u);
            CHECK((*world)->instances(true).size() == 2u);
            CHECK((*world)->maskShadowInstances().empty());
            CHECK((*world)->transparentInstances().empty());
            CHECK_FALSE((*world)->findTransparentInstance(1u).has_value());
            const auto newMainHandle1 = (*world)->findInstance(1u);
            REQUIRE(newMainHandle1.has_value());
            CHECK(*newMainHandle1 != *origMainHandle1);

            REQUIRE((*world)->waitForSlot(0u));
            auto done = h.device->queues().refreshCompletedValues();
            REQUIRE(done);
            auto frame = (*world)->prepareFrame(0u, render::PackedLightGpu{}, *done);
            REQUIRE(frame);
            CHECK(frame->transparentCount == 0u);
            CHECK_FALSE(frame->transparentInstances.valid());
            (*world)->cancelFrame();
            REQUIRE((*world)->waitForSlot(0u));
        }
        h.close();
    }
}

namespace {
auto editDrawFactory() {
    auto mesh = std::make_shared<assets::StaticMesh>();
    mesh->vertices = {
        assets::StaticVertex{{-0.5F, -0.5F, 0.F}, {0.F, 0.F}},
        assets::StaticVertex{{0.5F, -0.5F, 0.F}, {1.F, 0.F}},
        assets::StaticVertex{{0.F, 0.5F, 0.F}, {0.5F, 1.F}},
    };
    mesh->indices = {0u, 1u, 2u};
    mesh->normals = {{0.F, 0.F, 1.F}, {0.F, 0.F, 1.F}, {0.F, 0.F, 1.F}};
    mesh->tangents = {{1.F, 0.F, 0.F, 1.F}, {1.F, 0.F, 0.F, 1.F}, {1.F, 0.F, 0.F, 1.F}};
    mesh->width = 1u;
    mesh->height = 1u;
    mesh->rgba = {200u, 200u, 200u, 255u};

    return [mesh](
               std::uint64_t id,
               float x,
               bool castShadow,
               std::uint32_t matId,
               render::AlphaMode mode,
               float rough = 0.5F) {
        render::StaticDraw d{};
        d.objectId = id;
        d.modelMatrix = {
            1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, x, 0.F, 0.F, 1.F};
        d.mesh = mesh;
        d.castShadows = castShadow;
        d.materialId = matId;
        render::MaterialOverride ov{};
        ov.roughnessFactor = rough;
        ov.alphaMode = mode;
        d.materialOverride = ov;
        return d;
    };
}
} // namespace
TEST_CASE(
    "N5 RenderWorld edit cost instrumentation measures idle, single-drag, subtree, shared "
    "material, and transparency reclassification accurately",
    "[render-world-dirty-slot-partial-upload][render-world-multiframe-no-hazard]") {
    Harness h(rhi::BindingBackendPreference::Auto, "n5-edit-cost");
    {
        auto makeDraw = editDrawFactory();
        render::StaticRenderInput input{};
        input.camera.position = {0.F, 1.F, 6.F};
        input.camera.orientation = {0.F, 0.F, 0.F, 1.F};
        input.camera.verticalFovRadians = 0.7853982F;
        input.camera.nearPlane = 0.1F;
        input.camera.farPlane = 100.F;
        // 16 opaque casters (mat 1), 4 mask casters (mat 2), 4 transparent (mat 3).
        for (std::uint64_t i = 1u; i <= 16u; ++i) {
            input.draws.push_back(
                makeDraw(i, static_cast<float>(i), true, 1u, render::AlphaMode::Opaque));
        }
        for (std::uint64_t i = 17u; i <= 20u; ++i) {
            input.draws.push_back(
                makeDraw(i, static_cast<float>(i), true, 2u, render::AlphaMode::Mask));
        }
        for (std::uint64_t i = 21u; i <= 24u; ++i) {
            input.draws.push_back(
                makeDraw(i, static_cast<float>(i), false, 3u, render::AlphaMode::Blend));
        }

        auto world = render::RenderWorld::create(*h.device, input);
        REQUIRE(world.has_value());

        // Warm up frame slot 0 so subsequent edits report true incremental upload bytes.
        auto done = h.device->queues().refreshCompletedValues();
        REQUIRE(done);
        auto warmup = (*world)->prepareFrame(0u, render::PackedLightGpu{}, *done);
        REQUIRE(warmup);
        (*world)->onSubmitted(warmup->ready);
        REQUIRE((*world)->waitForSlot(0u));

        // 1. Idle (no-op delta): zero forks, zero copy bytes, zero snapshot allocs, zero uploads.
        REQUIRE((*world)->applyDelta(render::StaticSceneDelta{}));
        const auto idleCost = (*world)->lastEditCost();
        CHECK(idleCost.totalBindings == 24u);
        CHECK(idleCost.forkedStreamCount == 0u);
        CHECK(idleCost.candidateTableCopyBytes == 0u);
        CHECK(idleCost.frozenSnapshotAllocatedBytes == 0u);
        CHECK(idleCost.applyCpuMicroseconds >= 0.0);

        // 2. Continuous single opaque caster drag (with warmup + median/P95 samples):
        // ONLY main & casters fork; maskCasters, transparent, and materials are NEVER copied;
        // slot 0 uploads exactly 1 InstanceGpu row per stream; old snapshot remains untouched.
        const auto snapBeforeDrag = (*world)->snapshot();
        std::vector<double> dragSamplesUs;
        for (int iter = 0; iter < 15; ++iter) {
            render::StaticSceneDelta moveOne{};
            moveOne.upserts = {makeDraw(
                1u,
                1.F + 0.1F * static_cast<float>(iter + 1),
                true,
                1u,
                render::AlphaMode::Opaque)};
            REQUIRE((*world)->applyDelta(moveOne));
            const auto cost = (*world)->lastEditCost();
            CHECK(cost.forkedMain);
            CHECK(cost.forkedCasters);
            CHECK_FALSE(cost.forkedMaskCasters);
            CHECK_FALSE(cost.forkedTransparent);
            CHECK_FALSE(cost.forkedMaterials);
            CHECK(cost.forkedStreamCount == 2u);
            CHECK(cost.candidateTableCopyBytes > 0u);
            CHECK(cost.frozenSnapshotAllocatedBytes > 0u);
            if (iter >= 5) {
                dragSamplesUs.push_back(cost.applyCpuMicroseconds);
            }
        }
        std::ranges::sort(dragSamplesUs);
        const double medianUs = dragSamplesUs[dragSamplesUs.size() / 2u];
        const double p95Us = dragSamplesUs[(dragSamplesUs.size() * 95u) / 100u];
        CHECK(std::isfinite(medianUs));
        CHECK(std::isfinite(p95Us));
        CHECK(p95Us >= medianUs);
        // Old snapshot preserved pre-drag position of object #1.
        CHECK(snapBeforeDrag->instances(false)[0].modelMatrix[3].x == 1.F);
        done = h.device->queues().refreshCompletedValues();
        REQUIRE(done);
        auto dragFrame = (*world)->prepareFrame(0u, render::PackedLightGpu{}, *done);
        REQUIRE(dragFrame);
        CHECK(dragFrame->uploaded.mainInstanceBytes == sizeof(gpu::InstanceGpu));
        CHECK(dragFrame->uploaded.shadowInstanceBytes == sizeof(gpu::InstanceGpu));
        CHECK(dragFrame->uploaded.transparentInstanceBytes == 0u);
        CHECK(dragFrame->uploaded.materialBytes == 0u);
        (*world)->onSubmitted(dragFrame->ready);
        REQUIRE((*world)->waitForSlot(0u));

        // 3. Parent driving a 4-node subtree: uploads scale to 4 rows.
        render::StaticSceneDelta moveSubtree{};
        for (std::uint64_t id = 2u; id <= 5u; ++id) {
            moveSubtree.upserts.push_back(
                makeDraw(id, static_cast<float>(id) + 3.F, true, 1u, render::AlphaMode::Opaque));
        }
        REQUIRE((*world)->applyDelta(moveSubtree));
        const auto subCost = (*world)->lastEditCost();
        CHECK(subCost.requestedUpserts == 4u);
        CHECK(subCost.forkedStreamCount == 2u);
        done = h.device->queues().refreshCompletedValues();
        REQUIRE(done);
        auto subFrame = (*world)->prepareFrame(0u, render::PackedLightGpu{}, *done);
        REQUIRE(subFrame);
        CHECK(subFrame->uploaded.mainInstanceBytes == 4u * sizeof(gpu::InstanceGpu));
        (*world)->onSubmitted(subFrame->ready);
        REQUIRE((*world)->waitForSlot(0u));

        // 4. Shared material edit on mat 1 via object #1 -> forks materials & syncs 15 siblings.
        render::StaticSceneDelta matEdit{};
        matEdit.upserts = {makeDraw(1u, 2.5F, true, 1u, render::AlphaMode::Opaque, 0.85F)};
        REQUIRE((*world)->applyDelta(matEdit));
        const auto matCost = (*world)->lastEditCost();
        CHECK(matCost.forkedMaterials);
        CHECK(matCost.syncedMaterialSiblings == 15u);

        // 5. Transparency reclassification (Opaque -> Blend on mat 1) -> forks main, casters,
        // transparent, and materials; moves all 16 opaque nodes to transparent.
        render::StaticSceneDelta reclass{};
        reclass.upserts = {makeDraw(1u, 2.5F, true, 1u, render::AlphaMode::Blend, 0.85F)};
        REQUIRE((*world)->applyDelta(reclass));
        const auto reclassCost = (*world)->lastEditCost();
        CHECK(reclassCost.forkedMain);
        CHECK(reclassCost.forkedCasters);
        CHECK(reclassCost.forkedTransparent);
        CHECK(reclassCost.forkedMaterials);
        CHECK((*world)->transparentInstances().size() == 20u);
        CHECK((*world)->instances(false).size() == 4u);
    }
    h.close();
}

TEST_CASE("T134 single caster edit wall time", "[.t134][gpu]") {
    Harness h(rhi::BindingBackendPreference::Auto, "t134-edit");
    auto makeDraw = editDrawFactory();
    for (const unsigned count : {24u, 1024u, 4096u}) {
        render::StaticRenderInput input{};
        input.camera.position = {0.F, 1.F, 6.F};
        input.camera.orientation = {0.F, 0.F, 0.F, 1.F};
        input.camera.verticalFovRadians = 0.7853982F;
        input.camera.nearPlane = 0.1F;
        input.camera.farPlane = 100.F;

        for (unsigned i = 1; i <= count; ++i) {
            input.draws.push_back(makeDraw(i, float(i), true, 1u, render::AlphaMode::Opaque));
        }
        auto world = render::RenderWorld::create(*h.device, input);
        REQUIRE(world);
        auto upload = [&] {
            auto done = h.device->queues().refreshCompletedValues();
            REQUIRE(done);
            auto frame = (*world)->prepareFrame(0u, render::PackedLightGpu{}, *done);
            REQUIRE(frame);
            (*world)->onSubmitted(frame->ready);
            REQUIRE((*world)->waitForSlot(0u));
            return frame->uploaded;
        };
        (void)upload();
        const auto frozen = (*world)->snapshot();
        std::array<double, 100> samples{};
        using Clock = std::chrono::steady_clock;
        constexpr std::size_t warm = 10;
        for (std::size_t i = 0; i < warm + samples.size(); ++i) {
            render::StaticSceneDelta delta{};
            delta.upserts = {
                makeDraw(1u, 2.F + 0.01F * float(i), true, 1u, render::AlphaMode::Opaque)};
            const auto start = Clock::now();
            auto result = (*world)->applyDelta(delta);
            const auto elapsed = Clock::now() - start;
            REQUIRE(result);
            if (i >= warm) {
                samples[i - warm] = std::chrono::duration<double, std::micro>(elapsed).count();
            }
        }
        REQUIRE(frozen->instances(false)[0].modelMatrix[3].x == 1.F);
        const auto cost = (*world)->lastEditCost();
        const auto bytes = upload();
        REQUIRE(bytes.mainInstanceBytes == sizeof(gpu::InstanceGpu));
        REQUIRE(bytes.shadowInstanceBytes == sizeof(gpu::InstanceGpu));
        std::ranges::sort(samples);
        std::printf(
            "rows=%u median_us=%.2f p95_us=%.2f tables=%llu snapshot=%llu upload=%llu\n",
            count,
            (samples[49] + samples[50]) * 0.5,
            samples[94],
            static_cast<unsigned long long>(cost.candidateTableCopyBytes),
            static_cast<unsigned long long>(cost.frozenSnapshotAllocatedBytes),
            static_cast<unsigned long long>(bytes.mainInstanceBytes + bytes.shadowInstanceBytes));
    }
    h.close();
}
