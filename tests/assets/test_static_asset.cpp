#include "assets/StaticAssetCache.h"
#include "assets/AssetRequests.h"
#include "assets/AssetImporter.h"
#include "assets/AssetStore.h"
#include "core/JobSystem.h"
#include "render/scene/OpaqueMaterial.h"
#include "render/scene/StaticSceneDrawData.h"
#include "runtime/StaticSceneSession.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <string>
#include <string_view>
#include <tuple>

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

namespace {
namespace fs = std::filesystem;

struct Fixture {
    fs::path directory;

    explicit Fixture(const fs::path& output)
        : directory(
              output /
              ("static-gltf-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(directory / "assets/models");
    }

    ~Fixture() {
        std::error_code error;
        fs::remove_all(directory, error);
    }
};

template <typename T, std::size_t N>
void writeBytes(const fs::path& path, const std::array<T, N>& data, bool append = false) {
    std::ofstream out(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
    out.write(
        reinterpret_cast<const char*>(data.data()),
        static_cast<std::streamsize>(data.size() * sizeof(T)));
    REQUIRE(out.good());
}

void writeModel(
    const fs::path& path,
    std::string buffer = "quad.bin",
    std::string image = "colors.png",
    std::string node = R"({"mesh":0})",
    std::string positionOffset = "0",
    std::string_view material = R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}})",
    std::string_view materialRef = R"(,"material":0)",
    unsigned normalCount = 0) {
    std::ofstream out(path, std::ios::binary);
    out << R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[)" << node
        << R"(],"meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1)"
        << (normalCount ? R"(,"NORMAL":3)" : "") << "},"
        << R"("indices":2)" << materialRef << R"(,"mode":4}]}],"buffers":[{"uri":")" << buffer
        << R"(","byteLength":)" << (normalCount ? 140 : 92)
        << R"(}],"bufferViews":[{"buffer":0,"byteLength":48},)"
        << R"({"buffer":0,"byteOffset":48,"byteLength":32},{"buffer":0,"byteOffset":80,"byteLength":12})"
        << (normalCount ? R"(,{"buffer":0,"byteOffset":92,"byteLength":48})" : "") << "],"
        << R"("accessors":[{"bufferView":0,"byteOffset":)" << positionOffset
        << R"(,"componentType":5126,"count":4,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
        << R"({"bufferView":1,"componentType":5126,"count":4,"type":"VEC2"},)"
        << R"({"bufferView":2,"componentType":5123,"count":6,"type":"SCALAR"})";
    if (normalCount) {
        out << R"(,{"bufferView":3,"componentType":5126,"type":"VEC3","count":)" << normalCount
            << '}';
    }
    out << R"(],"materials":[)" << material << R"(],)"
        << R"("textures":[{"source":0}],"images":[{"uri":")" << image << R"("}]})";
    REQUIRE(out.good());
}

fs::path testOutput() {
#ifdef _WIN32
    wchar_t output[4096]{};
    std::size_t length = 0;
    REQUIRE(_wgetenv_s(&length, output, std::size(output), L"AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(length > 1);
#else
    const auto output = std::getenv("AR_TEST_OUTPUT_ROOT");
    REQUIRE(output != nullptr);
#endif
    return output;
}

void writeQuad(const fs::path& models) {
    // Two triangles share four vertices. PNG is a locally generated 2x1 RGBA red/blue fixture.
    const std::array positions{0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 1.F, 0.F, 0.F, 1.F, 0.F};
    const std::array uv{0.F, 0.F, 1.F, 0.F, 1.F, 1.F, 0.F, 1.F};
    const std::array<std::uint16_t, 6> indices{0, 1, 2, 0, 2, 3};
    constexpr std::array<unsigned char, 71> png{
        137, 80,  78, 71,  13,  10,  26,  10, 0,   0,   0,   13,  73, 72,  68,  82, 0,   0,
        0,   2,   0,  0,   0,   1,   8,   6,  0,   0,   0,   244, 34, 127, 138, 0,  0,   0,
        14,  73,  68, 65,  84,  120, 156, 99, 248, 207, 192, 0,   66, 255, 1,   15, 249, 3,
        253, 133, 17, 153, 118, 0,   0,   0,  0,   73,  69,  78,  68, 174, 66,  96, 130};
    writeBytes(models / "quad.bin", positions);
    writeBytes(models / "quad.bin", uv, true);
    writeBytes(models / "quad.bin", indices, true);
    writeBytes(models / "colors.png", png);
    writeModel(models / "quad.gltf");
}
} // namespace

TEST_CASE("Split assets preserve texture roles", "[assets-immutable-and-versions]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    writeModel(
        root / "models/quad.gltf",
        "quad.bin",
        "colors.png",
        R"({"mesh":0})",
        "0",
        R"({"pbrMetallicRoughness":{"baseColorFactor":[0.5,0.6,0.7,0.8],"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":0},"roughnessFactor":0.4,"metallicFactor":0.3},"normalTexture":{"index":0,"scale":0.7},"emissiveTexture":{"index":0},"emissiveFactor":[0.1,0.2,0.3],"occlusionTexture":{"index":0,"strength":0.9},"doubleSided":true,"alphaCutoff":0.3})");
    auto importer = AssetImporter::create(root);
    REQUIRE(importer);
    auto loaded = importer->loadMesh("models/quad.gltf");
    REQUIRE(loaded);
    const auto& bundle = **loaded;
    REQUIRE(bundle.mesh);
    REQUIRE(bundle.material);
    REQUIRE(bundle.textures.size() == 1);
    // NORMAL is absent: tangent generation expands the two flat-shaded triangles to six corners.
    CHECK(bundle.mesh->vertices.size() == 6);
    CHECK(bundle.mesh->indices.size() == 6);
    CHECK(bundle.mesh->boundsMax == std::array{1.F, 1.F, 0.F});
    CHECK(bundle.mesh->defaultMaterial == bundle.material->id);
    REQUIRE(bundle.material->baseColor);
    REQUIRE(bundle.material->metallicRoughness);
    CHECK(bundle.material->baseColor->texture == bundle.material->metallicRoughness->texture);
    CHECK(bundle.material->baseColor->texture == bundle.textures[0]->id);
    CHECK(bundle.material->baseColor->colorSpace == TextureColorSpace::Srgb);
    CHECK(bundle.material->metallicRoughness->colorSpace == TextureColorSpace::Linear);
    CHECK(bundle.material->roughnessFactor == Catch::Approx(0.4F));
    CHECK(bundle.material->metallicFactor == Catch::Approx(0.3F));
    CHECK(bundle.material->baseColorFactor == std::array{0.5F, 0.6F, 0.7F, 0.8F});
    REQUIRE(bundle.material->normal);
    REQUIRE(bundle.material->emissive);
    REQUIRE(bundle.material->occlusion);
    CHECK(bundle.material->normal->texture == bundle.textures[0]->id);
    CHECK(bundle.material->emissive->texture == bundle.textures[0]->id);
    CHECK(bundle.material->occlusion->texture == bundle.textures[0]->id);
    CHECK(bundle.material->normal->colorSpace == TextureColorSpace::Linear);
    CHECK(bundle.material->emissive->colorSpace == TextureColorSpace::Srgb);
    CHECK(bundle.material->occlusion->colorSpace == TextureColorSpace::Linear);
    CHECK(bundle.material->normalScale == Catch::Approx(0.7F));
    CHECK(bundle.material->emissiveFactor == std::array{0.1F, 0.2F, 0.3F});
    CHECK(bundle.material->occlusionStrength == Catch::Approx(0.9F));
    CHECK(bundle.material->doubleSided);
    CHECK(bundle.material->alphaMode == AlphaMode::Opaque);
    CHECK(bundle.material->alphaCutoff == Catch::Approx(0.3F));
    CHECK(bundle.material->uvScaleOffset == std::array{1.F, 1.F, 0.F, 0.F});
    CHECK(bundle.mesh->tangents.size() == 6);
    CHECK(bundle.textures[0]->rgba == std::vector<std::uint8_t>{255, 0, 0, 255, 0, 0, 255, 255});
    writeModel(
        root / "models/mask.gltf",
        "quad.bin",
        "colors.png",
        R"({"mesh":0})",
        "0",
        R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}},"alphaMode":"MASK","alphaCutoff":0.65})");
    auto masked = importer->loadMesh("models/mask.gltf");
    REQUIRE(masked);
    CHECK((*masked)->material->alphaMode == AlphaMode::Mask);
    CHECK((*masked)->material->alphaCutoff == Catch::Approx(0.65F));
    writeModel(
        root / "models/default.gltf", "quad.bin", "colors.png", R"({"mesh":0})", "0", "{}", "");
    auto defaults = importer->loadMesh("models/default.gltf");
    REQUIRE(defaults);
    CHECK((*defaults)->textures.empty());
    CHECK_FALSE((*defaults)->material->baseColor);
    CHECK((*defaults)->material->alphaMode == AlphaMode::Opaque);
    CHECK((*defaults)->material->alphaCutoff == Catch::Approx(0.5F));
    CHECK((*defaults)->material->baseColorFactor == std::array{1.F, 1.F, 1.F, 1.F});
}

TEST_CASE(
    "Asset versions publish atomically and unload invalidates late candidates",
    "[assets-immutable-and-versions]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    writeModel(root / "models/other.gltf");
    auto importer = AssetImporter::create(root);
    auto store = AssetStore::create(root, 2);
    REQUIRE(importer);
    REQUIRE(store);
    auto first = importer->loadMesh("models/quad.gltf");
    REQUIRE(first);
    const auto id = (*first)->mesh->id;
    auto v1 = (*store)->publishMesh(*first, 0);
    REQUIRE(v1);
    CHECK((*v1)->number == 1);
    auto other = importer->loadMesh("models/other.gltf");
    REQUIRE(other);
    auto vOther = (*store)->publishMesh(*other, 0);
    REQUIRE(vOther);
    CHECK((*v1)->assets->textures[0] == (*vOther)->assets->textures[0]);
    CHECK((*v1)->assets->mesh != (*vOther)->assets->mesh);
    writeModel(
        root / "models/quad.gltf",
        "quad.bin",
        "colors.png",
        R"({"mesh":0})",
        "0",
        R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0},"roughnessFactor":0.25}})");
    auto reloaded = importer->loadMesh("models/quad.gltf");
    REQUIRE(reloaded);
    auto v2 = (*store)->publishMesh(*reloaded, 1);
    REQUIRE(v2);
    CHECK((*v2)->number == 2);
    CHECK((*v2)->assets->material->roughnessFactor == Catch::Approx(0.25F));
    CHECK((*v1)->assets->material->roughnessFactor == 1.F);
    CHECK((*v2)->assets->textures[0] == (*v1)->assets->textures[0]);
    CHECK_FALSE((*store)->publishMesh(*first, 1));
    auto bad = std::make_shared<MeshAssetBundle>(**reloaded);
    bad->textures.clear();
    CHECK_FALSE((*store)->publishMesh(bad, 2));
    bad = std::make_shared<MeshAssetBundle>(**reloaded);
    bad->root = fixture.directory;
    CHECK_FALSE((*store)->publishMesh(bad, 2));
    // A real failed reload never reaches publication and cannot change the active version.
    writeModel(root / "models/quad.gltf", "missing.bin");
    CHECK_FALSE(importer->loadMesh("models/quad.gltf"));
    CHECK((*store)->currentMesh(id) == *v2);
    CHECK((*store)->revision(id) == 2);
    CHECK_FALSE(importer->loadMesh("../outside.gltf"));
    REQUIRE((*store)->unload(id));
    CHECK_FALSE((*store)->currentMesh(id));
    CHECK((*store)->revision(id) == 3);
    CHECK_FALSE((*store)->publishMesh(*reloaded, 2));
    auto v4 = (*store)->publishMesh(*reloaded, 3);
    REQUIRE(v4);
    CHECK((*v4)->number == 4);
    writeModel(root / "models/third.gltf");
    auto third = importer->loadMesh("models/third.gltf");
    REQUIRE(third);
    CHECK_FALSE((*store)->publishMesh(*third, 0));
    REQUIRE((*store)->unload(id));
    CHECK_FALSE((*store)->unload(id));
    CHECK_FALSE((*store)->publishMesh(*third, 0)); // Tombstone does not reset capacity or revision.
    (*store).reset();
    CHECK((*v1)->assets->textures[0]->rgba[0] == 255);
    CHECK((*v2)->assets->material->roughnessFactor == Catch::Approx(0.25F));
}

TEST_CASE(
    "Changed texture content makes a new immutable payload and environment versions retain old "
    "data",
    "[assets-immutable-and-versions]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto importer = AssetImporter::create(root);
    auto store = AssetStore::create(root);
    REQUIRE(importer);
    REQUIRE(store);
    auto loaded = importer->loadMesh("models/quad.gltf");
    REQUIRE(loaded);
    auto v1 = (*store)->publishMesh(*loaded, 0);
    REQUIRE(v1);
    // Prepared immutable candidate with changed bytes at the same logical texture identity.
    auto changed = std::make_shared<MeshAssetBundle>(**loaded);
    auto pixels = std::make_shared<TextureAsset>(*changed->textures[0]);
    pixels->rgba[0] = 42;
    changed->textures[0] = pixels;
    auto v2 = (*store)->publishMesh(changed, 1);
    REQUIRE(v2);
    CHECK((*v2)->assets->textures[0] != (*v1)->assets->textures[0]);
    CHECK((*v2)->assets->textures[0]->rgba[0] == 42);
    CHECK((*v1)->assets->textures[0]->rgba[0] == 255);
    {
        std::ofstream hdr(root / "small.hdr", std::ios::binary);
        hdr << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n";
        const std::array<unsigned char, 4> rgbe{128, 64, 32, 129};
        hdr.write(reinterpret_cast<const char*>(rgbe.data()), rgbe.size());
        REQUIRE(hdr.good());
    }
    auto environment = importer->loadEnvironment("small.hdr");
    REQUIRE(environment);
    CHECK((*environment)->image.rgb == std::vector<float>{1.F, 0.5F, 0.25F});
    auto env1 = (*store)->publishEnvironment(*environment, 0);
    REQUIRE(env1);
    CHECK((*env1)->number == 1);
    const auto id = (*environment)->id;
    auto invalidSize = std::make_shared<EnvironmentAsset>(**environment);
    invalidSize->image.width = UINT32_MAX;
    invalidSize->image.height = UINT32_MAX;
    CHECK_FALSE((*store)->publishEnvironment(invalidSize, 1));
    {
        std::ofstream corrupt(root / "small.hdr", std::ios::binary | std::ios::trunc);
        corrupt << "bad HDR";
    }
    CHECK_FALSE(importer->loadEnvironment("small.hdr"));
    CHECK((*store)->currentEnvironment(id) == *env1);
    CHECK_FALSE((*store)->publishEnvironment(*environment, 0));
    CHECK_FALSE(importer->loadEnvironment("../outside.hdr"));
    REQUIRE((*store)->unload(id));
    CHECK_FALSE((*store)->publishEnvironment(*environment, 1));
    auto env3 = (*store)->publishEnvironment(*environment, 2);
    REQUIRE(env3);
    CHECK((*env3)->number == 3);
    (*store).reset();
    CHECK((*env1)->asset->image.rgb[0] == 1.F);
}

TEST_CASE(
    "Asset request cache preserves published identity until explicit reload",
    "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs = ar::core::JobSystem::create({});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root});
    REQUIRE(service);
    auto first = (*service)->requestMesh("models/quad.gltf");
    REQUIRE(first);
    (*service)->pump();
    auto again = (*service)->requestMesh("models/quad.gltf");
    REQUIRE(again);
    CHECK((*service)->snapshot(*again)->jobId == 0);
    CHECK((*service)->snapshot(*again)->state == AssetRequestState::Pending);
    (*service)->pump();
    CHECK((*service)->snapshot(*again)->mesh == (*service)->snapshot(*first)->mesh);
    const auto original = (*service)->snapshot(*first)->meshVersion;
    REQUIRE(original);
    const auto id = original->assets->mesh->id;
    writeModel(root / "models/quad.gltf", "missing.bin");
    auto failed = (*service)->requestMesh("models/quad.gltf", {}, AssetLoadPolicy::Reload);
    REQUIRE(failed);
    (*service)->pump();
    CHECK((*service)->snapshot(*failed)->state == AssetRequestState::Failed);
    CHECK((*service)->publishedMesh(id) == original);
    writeModel(
        root / "models/quad.gltf",
        "quad.bin",
        "colors.png",
        R"({"mesh":0})",
        "0",
        R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0},"roughnessFactor":0.25}})");
    auto older = (*service)->requestMesh("models/quad.gltf", {}, AssetLoadPolicy::Reload);
    REQUIRE(older);
    writeModel(
        root / "models/quad.gltf",
        "quad.bin",
        "colors.png",
        R"({"mesh":0})",
        "0",
        R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0},"roughnessFactor":0.75}})");
    auto newer = (*service)->requestMesh("models/quad.gltf", {}, AssetLoadPolicy::Reload);
    REQUIRE(newer);
    CHECK((*service)->publishedMesh(id) == original);
    CHECK((*service)->pump() == 2);
    CHECK((*service)->snapshot(*older)->state == AssetRequestState::Stale);
    REQUIRE((*service)->snapshot(*newer)->state == AssetRequestState::CpuReady);
    const auto fresh = (*service)->snapshot(*newer)->meshVersion;
    REQUIRE(fresh);
    CHECK(fresh->number == 2);
    CHECK(fresh->assets->material->roughnessFactor == Catch::Approx(0.75F));
    CHECK(original->assets->material->roughnessFactor == 1.F);
    auto cached = (*service)->requestMesh("models/quad.gltf");
    REQUIRE(cached);
    auto wrongId = id;
    wrongId.subresource = 1;
    CHECK_FALSE((*service)->unload(wrongId));
    CHECK((*service)->snapshot(*cached)->state == AssetRequestState::Pending);
    auto pendingReload = (*service)->requestMesh("models/quad.gltf", {}, AssetLoadPolicy::Reload);
    REQUIRE(pendingReload);
    REQUIRE((*service)->unload(id));
    CHECK((*service)->snapshot(*cached)->state == AssetRequestState::Cancelled);
    CHECK((*service)->snapshot(*pendingReload)->state == AssetRequestState::Cancelled);
    CHECK((*service)->pump() == 0);
    CHECK_FALSE((*service)->publishedMesh(id));
    CHECK(original->assets->mesh->vertices.size() == 4);
    auto retry = (*service)->requestMesh("models/quad.gltf");
    REQUIRE(retry);
    (*service)->pump();
    REQUIRE((*service)->snapshot(*retry)->meshVersion);
    CHECK((*service)->snapshot(*retry)->meshVersion->number == 4);
    writeModel(root / "models/unpublished.gltf");
    auto expired = (*service)->requestMesh("models/unpublished.gltf", {3, 7, 1});
    REQUIRE(expired);
    (*service)->pump({4, {}});
    CHECK((*service)->snapshot(*expired)->state == AssetRequestState::Stale);
    CHECK_FALSE((*service)->publishedMesh({"models/unpublished.gltf", AssetKind::Mesh}));
}

namespace {
// Occupy the sole background worker before queuing real decoder work. Destructor always unblocks
// it before AssetRequests closes, including REQUIRE failures. No user assets or timing races.
class BackgroundBlock {
public:
    explicit BackgroundBlock(ar::core::JobSystem& jobs) : m_jobs(jobs) {
        auto task = jobs.submitTask<void>({}, [state = m_state](const ar::core::CancelToken&) {
            std::unique_lock lock(state->mutex);
            state->cv.wait_for(lock, std::chrono::seconds(5), [&] { return state->released; });
            return std::expected<void, ar::core::Error>{};
        });
        REQUIRE(task.has_value());
        m_task = std::move(*task);
    }
    ~BackgroundBlock() {
        unblock();
        m_jobs.wait(m_task.token());
    }
    void unblock() {
        {
            std::lock_guard lock(m_state->mutex);
            m_state->released = true;
        }
        m_state->cv.notify_all();
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        bool released = false;
    };
    std::shared_ptr<State> m_state = std::make_shared<State>();
    ar::core::JobSystem& m_jobs;
    ar::core::TaskHandle<void> m_task;
};

void awaitRequest(
    ar::assets::AssetRequests& requests,
    ar::assets::AssetRequestHandle handle,
    ar::assets::AssetPublicationContext context = {}) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (requests.snapshot(handle)->state == ar::assets::AssetRequestState::Pending &&
           std::chrono::steady_clock::now() < deadline) {
        requests.pump(context);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(requests.snapshot(handle)->state != ar::assets::AssetRequestState::Pending);
}
} // namespace

TEST_CASE(
    "Finished unsubscribed asset jobs release capacity without pump", "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs =
        ar::core::JobSystem::create({}); // Inline completion gives a deterministic terminal point.
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root, .maxJobs = 2});
    REQUIRE(service);
    for (unsigned i = 0; i < 8; ++i) {
        INFO("cancel/retry iteration " << i);
        auto request = (*service)->requestMesh("models/quad.gltf");
        REQUIRE(request);
        CHECK((*service)->snapshot(*request)->state == AssetRequestState::Pending);
        REQUIRE((*service)->release(*request)); // No pump between cancellations.
        CHECK_FALSE((*service)->snapshot(*request));
    }
    auto accepted = (*service)->requestMesh("models/quad.gltf");
    REQUIRE(accepted);
    (*service)->pump();
    REQUIRE((*service)->snapshot(*accepted)->state == AssetRequestState::CpuReady);
}

TEST_CASE("Reclaim never consumes a finished job with a live subscriber", "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs = ar::core::JobSystem::create({});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root, .maxJobs = 1});
    REQUIRE(service);
    auto pending = (*service)->requestMesh("models/quad.gltf", {7, 42, 9});
    REQUIRE(pending);
    CHECK_FALSE((*service)->requestMesh("models/quad.gltf", {}, AssetLoadPolicy::Reload));
    CHECK((*service)->snapshot(*pending)->state == AssetRequestState::Pending);
    CHECK_FALSE((*service)->publishedMesh({"models/quad.gltf", AssetKind::Mesh}));
    // Only the explicit context may publish or discard this still-subscribed result.
    (*service)->pump({8, {}});
    CHECK((*service)->snapshot(*pending)->state == AssetRequestState::Stale);
    CHECK_FALSE((*service)->snapshot(*pending)->meshVersion);
    CHECK_FALSE((*service)->publishedMesh({"models/quad.gltf", AssetKind::Mesh}));
}

TEST_CASE("Mesh and HDR share subscription and publication lifecycle", "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    {
        std::ofstream hdr(root / "small.hdr", std::ios::binary);
        hdr << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n";
        const std::array<unsigned char, 4> pixel{128, 64, 32, 129};
        hdr.write(reinterpret_cast<const char*>(pixel.data()), pixel.size());
        REQUIRE(hdr.good());
    }
    auto jobs = ar::core::JobSystem::create({.backgroundWorkerCount = 1});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root, .maxRequests = 2});
    REQUIRE(service);
    auto& requests = **service;
    BackgroundBlock block(**jobs);
    auto a = requests.requestEnvironment("small.hdr");
    auto b = requests.requestEnvironment("small.hdr");
    REQUIRE(a);
    REQUIRE(b);
    CHECK(requests.snapshot(*a)->kind == AssetKind::Environment);
    CHECK(requests.snapshot(*a)->jobId == requests.snapshot(*b)->jobId);
    CHECK_FALSE(requests.requestMesh("models/quad.gltf"));
    REQUIRE(requests.cancel(*a));
    block.unblock();
    awaitRequest(requests, *b);
    REQUIRE(requests.snapshot(*b)->state == AssetRequestState::CpuReady);
    auto old = requests.snapshot(*b)->environmentVersion;
    REQUIRE(old);
    CHECK(old->asset->image.rgb == std::vector<float>{1.F, 0.5F, 0.25F});
    CHECK_FALSE(requests.snapshot(*b)->meshVersion);
    REQUIRE(requests.release(*a));
    REQUIRE(requests.release(*b));
    auto cached = requests.requestEnvironment("small.hdr");
    REQUIRE(cached);
    CHECK(requests.snapshot(*cached)->jobId == 0);
    CHECK(requests.snapshot(*cached)->importMs == 0);
    CHECK(requests.snapshot(*cached)->state == AssetRequestState::Pending);
    {
        std::ofstream bad(root / "small.hdr", std::ios::binary | std::ios::trunc);
        bad << "not HDR";
    }
    auto failed = requests.requestEnvironment("small.hdr", {}, AssetLoadPolicy::Reload);
    REQUIRE(failed);
    awaitRequest(requests, *failed);
    CHECK(requests.snapshot(*failed)->state == AssetRequestState::Failed);
    CHECK(requests.snapshot(*cached)->environmentVersion == old);
    CHECK(requests.publishedEnvironment(old->asset->id) == old);
    REQUIRE(requests.release(*cached));
    REQUIRE(requests.release(*failed));
    auto pending = requests.requestEnvironment("small.hdr", {}, AssetLoadPolicy::Reload);
    REQUIRE(pending);
    // No explicit cancel or pump. Close must join this accepted request itself.
    requests.close();
    CHECK_FALSE(requests.snapshot(*pending));
    CHECK_FALSE(requests.publishedEnvironment(old->asset->id));
    CHECK(old->asset->image.rgb[0] == 1.F);
}

TEST_CASE("Rejected reload cannot supersede accepted background work", "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs = ar::core::JobSystem::create({.backgroundWorkerCount = 1});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root});
    REQUIRE(service);
    BackgroundBlock block(**jobs);
    auto first = (*service)->requestMesh("models/quad.gltf");
    REQUIRE(first);
    (*jobs)->stopAccepting();
    CHECK_FALSE((*service)->requestMesh("models/quad.gltf", {}, AssetLoadPolicy::Reload));
    block.unblock();
    awaitRequest(**service, *first);
    CHECK((*service)->snapshot(*first)->state == AssetRequestState::CpuReady);
}

TEST_CASE(
    "Asset subscribers share active decode but cancel independently", "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs = ar::core::JobSystem::create({.backgroundWorkerCount = 1});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root});
    REQUIRE(service);
    BackgroundBlock block(**jobs);
    auto& requests = **service;
    const auto a = requests.requestMesh("models/quad.gltf");
    const auto b = requests.requestMesh("models/../models/quad.gltf");
    REQUIRE(a);
    REQUIRE(b);
    CHECK(requests.snapshot(*a)->jobId == requests.snapshot(*b)->jobId);
    CHECK(requests.snapshot(*b)->reference == fs::path("models/quad.gltf"));
    REQUIRE(requests.cancel(*a));
    CHECK(requests.snapshot(*a)->state == AssetRequestState::Cancelled);
    CHECK(requests.snapshot(*b)->state == AssetRequestState::Pending);
    block.unblock();
    awaitRequest(requests, *b);
    const auto mesh = requests.snapshot(*b)->mesh;
    REQUIRE(mesh);
    CHECK(mesh->vertices.size() == 4);
    CHECK(requests.snapshot(*a)->state == AssetRequestState::Cancelled);
    REQUIRE(requests.release(*a));
    REQUIRE(requests.release(*b));
    CHECK_FALSE(requests.snapshot(*b));
    requests.close();
    CHECK(mesh->indices.size() == 6);
    CHECK_FALSE(requests.requestMesh("models/quad.gltf"));
}

TEST_CASE(
    "Cancelled jobs cannot be rejoined and request slots reject stale handles",
    "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs = ar::core::JobSystem::create({.backgroundWorkerCount = 1});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root, .maxRequests = 2, .maxJobs = 2});
    REQUIRE(service);
    auto& requests = **service;
    BackgroundBlock block(**jobs);
    const auto a = requests.requestMesh("models/quad.gltf");
    REQUIRE(a);
    const auto oldJob = requests.snapshot(*a)->jobId;
    REQUIRE(requests.release(*a));
    const auto b = requests.requestMesh("models/quad.gltf");
    REQUIRE(b);
    CHECK(*a != *b);
    CHECK(requests.snapshot(*b)->jobId != oldJob);
    CHECK_FALSE(requests.cancel(*a));
    CHECK_FALSE(requests.snapshot(*a));
    SECTION("late cancelled completion cannot overwrite a reused request slot") {
        block.unblock();
        awaitRequest(requests, *b);
        REQUIRE(requests.snapshot(*b)->state == AssetRequestState::CpuReady);
        CHECK(requests.snapshot(*b)->mesh->vertices.size() == 4);
        CHECK_FALSE(requests.snapshot(*a));
    }
    SECTION("cancelling work retains capacity and close does not require pump") {
        REQUIRE(requests.cancel(*b));
        CHECK_FALSE(requests.requestMesh("models/quad.gltf"));
        block.unblock();
        requests.close();
        CHECK_FALSE(requests.snapshot(*b));
    }
}

TEST_CASE(
    "CPU results publish only at pump and filter generation and edit sequence",
    "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs = ar::core::JobSystem::create({.backgroundWorkerCount = 1});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root});
    REQUIRE(service);
    auto& requests = **service;
    BackgroundBlock block(**jobs);
    const auto oldScene = requests.requestMesh("models/quad.gltf", {3, 10, 1});
    const auto oldEdit = requests.requestMesh("models/quad.gltf", {4, 10, 1});
    const auto currentEdit = requests.requestMesh("models/quad.gltf", {4, 10, 2});
    const auto deleted = requests.requestMesh("models/quad.gltf", {4, 11, 1});
    const auto other = requests.requestMesh("models/quad.gltf", {4, 12, 1});
    REQUIRE(oldScene);
    REQUIRE(oldEdit);
    REQUIRE(currentEdit);
    REQUIRE(deleted);
    REQUIRE(other);
    CHECK(requests.snapshot(*oldScene)->jobId == requests.snapshot(*currentEdit)->jobId);
    block.unblock();
    // Wait for a FIFO barrier on the background lane without pumping the asset service.
    auto after = (*jobs)->submitTask<void>(
        {}, [](const auto&) { return std::expected<void, ar::core::Error>{}; });
    REQUIRE(after);
    (*jobs)->wait(after->token());
    CHECK(requests.snapshot(*currentEdit)->state == AssetRequestState::Pending);
    const std::array revisions{AssetTargetRevision{10, 2}, AssetTargetRevision{12, 1}};
    CHECK(requests.pump({4, revisions}) == 5);
    CHECK(requests.snapshot(*oldScene)->state == AssetRequestState::Stale);
    CHECK(requests.snapshot(*oldEdit)->state == AssetRequestState::Stale);
    CHECK(requests.snapshot(*deleted)->state == AssetRequestState::Stale);
    REQUIRE(requests.snapshot(*currentEdit)->state == AssetRequestState::CpuReady);
    CHECK(requests.snapshot(*currentEdit)->mesh == requests.snapshot(*other)->mesh);
    CHECK_FALSE(requests.snapshot(*oldEdit)->mesh);
}

TEST_CASE(
    "Completed jobs detach, decode failure retries and stopped scheduler rejects cleanly",
    "[assets-static-gltf]") {
    using namespace ar::assets;
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    auto jobs = ar::core::JobSystem::create({});
    REQUIRE(jobs);
    auto service = AssetRequests::create(**jobs, {.root = root});
    REQUIRE(service);
    auto& requests = **service;
    auto a = requests.requestMesh("models/quad.gltf");
    auto b = requests.requestMesh("models/quad.gltf");
    REQUIRE(a);
    REQUIRE(b);
    CHECK(requests.snapshot(*a)->jobId != requests.snapshot(*b)->jobId);
    CHECK(requests.snapshot(*a)->state == AssetRequestState::Pending);
    CHECK(requests.pump() == 2);
    CHECK(requests.snapshot(*a)->state == AssetRequestState::CpuReady);
    CHECK(requests.snapshot(*b)->state == AssetRequestState::CpuReady);
    CHECK(requests.snapshot(*b)->meshVersion == requests.snapshot(*a)->meshVersion);
    CHECK_FALSE(requests.requestMesh("../outside.gltf"));
    CHECK_FALSE(requests.requestMesh("models/colors.png"));
    auto failed = requests.requestMesh("models/missing.gltf");
    REQUIRE(failed);
    requests.pump();
    CHECK(requests.snapshot(*failed)->state == AssetRequestState::Failed);
    REQUIRE(requests.snapshot(*failed)->error);
    CHECK(requests.snapshot(*failed)->error->stage == AssetStage::Read);
    writeModel(root / "models/missing.gltf");
    auto retry = requests.requestMesh("models/missing.gltf");
    REQUIRE(retry);
    requests.pump();
    CHECK(requests.snapshot(*retry)->state == AssetRequestState::CpuReady);
    (*jobs)->stopAccepting();
    CHECK_FALSE(requests.requestMesh("models/quad.gltf", {}, AssetLoadPolicy::Reload));
    CHECK(requests.pump() == 0);
}

TEST_CASE(
    "Static glTF resolves external files and only caches complete assets", "[assets-static-gltf]") {
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    const auto models = root / "models";
    writeQuad(models);
    ar::assets::StaticAssetCache cache(root);
    auto loaded = cache.load("models/quad.gltf");
    REQUIRE(loaded.has_value());
    CHECK((*loaded)->vertices.size() == 4);
    CHECK((*loaded)->vertices.at(2).position == std::array{1.F, 1.F, 0.F});
    CHECK((*loaded)->vertices.at(3).uv == std::array{0.F, 1.F});
    CHECK((*loaded)->indices == std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3});
    CHECK((*loaded)->width == 2);
    CHECK((*loaded)->height == 1);
    CHECK((*loaded)->rgba == std::vector<std::uint8_t>{255, 0, 0, 255, 0, 0, 255, 255});
    CHECK(cache.load("models/./quad.gltf").value() == *loaded);

    const auto bad = models / "retry.gltf";
    const std::string badRef = "models/retry.gltf";
    using ar::assets::AssetStage;
    for (const auto& [buffer, image, node, offset, stage] :
         {std::tuple{"../../outside.bin", "colors.png", R"({"mesh":0})", "0", AssetStage::Resolve},
          std::tuple{"quad.bin", "../../outside.png", R"({"mesh":0})", "0", AssetStage::Resolve},
          std::tuple{"missing.bin", "colors.png", R"({"mesh":0})", "0", AssetStage::Read},
          std::tuple{"quad.bin", "quad.png", R"({"mesh":0})", "0", AssetStage::Decode},
          std::tuple{
              "quad.bin",
              "colors.png",
              R"({"mesh":0,"translation":[1,0,0]})",
              "0",
              AssetStage::Geometry},
          std::tuple{"quad.bin", "colors.png", R"({"mesh":0})", "4", AssetStage::Geometry}}) {
        writeBytes(models / "quad.png", std::array{std::uint8_t{0}});
        writeModel(bad, buffer, image, node, offset);
        auto failure = cache.load(badRef);
        REQUIRE_FALSE(failure.has_value());
        CHECK(failure.error().stage == stage);
        CHECK_FALSE(failure.error().source.empty());
        CHECK_FALSE(failure.error().message.empty());
    }
    writeModel(bad);
    CHECK(cache.load(badRef).has_value());
}

TEST_CASE("Opaque glTF keeps factors and texture roles", "[assets-opaque-material]") {
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    const auto models = root / "models";
    writeQuad(models);
    using ar::assets::StaticMaterialMode;
    ar::assets::StaticAssetCache cache(root, StaticMaterialMode::Opaque);
    const auto missingTexture = models / "default.gltf";
    writeModel(missingTexture, "quad.bin", "missing.png", R"({"mesh":0})", "0", "{}");
    const auto defaults = cache.load("models/default.gltf");
    REQUIRE(defaults.has_value());
    CHECK((*defaults)->normals.empty());
    CHECK((*defaults)->material.baseColorFactor == std::array{1.F, 1.F, 1.F, 1.F});
    CHECK((*defaults)->material.metallicFactor == 1.F);
    CHECK((*defaults)->material.roughnessFactor == 1.F);
    CHECK_FALSE((*defaults)->material.metallicRoughness);
    CHECK((*defaults)->width == 1);
    CHECK((*defaults)->height == 1);
    CHECK((*defaults)->rgba == std::vector<std::uint8_t>{255, 255, 255, 255});
    CHECK((*defaults)->baseColorSource.empty());
    writeModel(
        models / "no-material.gltf", "quad.bin", "missing.png", R"({"mesh":0})", "0", "{}", "");
    const auto noMaterial = cache.load("models/no-material.gltf");
    REQUIRE(noMaterial.has_value());
    CHECK((*noMaterial)->rgba == (*defaults)->rgba);

    constexpr std::array normals{
        0.F, 0.6F, 0.8F, 0.F, 0.6F, 0.8F, 0.F, 0.6F, 0.8F, 0.F, 0.6F, 0.8F};
    writeBytes(models / "quad.bin", normals, true);
    writeModel(
        models / "normals.gltf",
        "quad.bin",
        "colors.png",
        R"({"mesh":0})",
        "0",
        "{}",
        R"(,"material":0)",
        4);
    const auto withNormals = cache.load("models/normals.gltf");
    REQUIRE(withNormals.has_value());
    REQUIRE((*withNormals)->normals.size() == 4);
    CHECK((*withNormals)->normals[0] == std::array{0.F, 0.6F, 0.8F});
    writeModel(
        models / "bad-normals.gltf",
        "quad.bin",
        "colors.png",
        R"({"mesh":0})",
        "0",
        "{}",
        R"(,"material":0)",
        3);
    const auto badNormals = cache.load("models/bad-normals.gltf");
    REQUIRE_FALSE(badNormals.has_value());
    CHECK(badNormals.error().stage == ar::assets::AssetStage::Geometry);

    // Non-endpoint RGB/alpha and distinct G/B detect color decoding and swapped channels.
    constexpr std::array<std::uint8_t, 70> png{
        137, 80, 78,  71, 13, 10,  26,  10, 0,   0,   0,  13,  73,  72,  68,  82,  0, 0,
        0,   1,  0,   0,  0,  1,   8,   6,  0,   0,   0,  31,  21,  196, 137, 0,   0, 0,
        13,  73, 68,  65, 84, 120, 156, 99, 104, 112, 56, 176, 0,   0,   4,   229, 2, 33,
        24,  57, 169, 78, 0,  0,   0,   0,  73,  69,  78, 68,  174, 66,  96,  130};
    writeBytes(models / "material.png", png);
    const auto explicitPath = models / "explicit.gltf";
    constexpr std::string_view material =
        R"({"pbrMetallicRoughness":{"baseColorFactor":[0.5,0.6,0.7,0.8],"metallicFactor":0.4,"roughnessFactor":0.7,"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":0}}})";
    writeModel(explicitPath, "quad.bin", "material.png", R"({"mesh":0})", "0", material);
    const auto mesh = cache.load("models/explicit.gltf");
    REQUIRE(mesh.has_value());
    const auto& values = (*mesh)->material;
    CHECK(values.baseColorFactor == std::array{0.5F, 0.6F, 0.7F, 0.8F});
    CHECK(values.metallicFactor == 0.4F);
    CHECK(values.roughnessFactor == 0.7F);
    REQUIRE(values.metallicRoughness);
    CHECK(values.metallicRoughness->width == 1);
    CHECK(values.metallicRoughness->height == 1);
    CHECK((*mesh)->rgba == std::vector<std::uint8_t>{128, 64, 192, 160});
    CHECK(values.metallicRoughness->rgba == (*mesh)->rgba);
    CHECK_FALSE((*mesh)->baseColorSource.empty());
    CHECK((*mesh)->baseColorSource == values.metallicRoughness->source);
    const auto texel = [](const std::vector<std::uint8_t>& px) {
        REQUIRE(px.size() == 4);
        return std::array{px[0], px[1], px[2], px[3]};
    };
    const auto evaluated = ar::render::evaluateOpaqueMaterial(
        values, texel((*mesh)->rgba), texel(values.metallicRoughness->rgba));
    CHECK(evaluated.baseColor[0] == Catch::Approx(0.10793025));
    CHECK(evaluated.baseColor[1] == Catch::Approx(0.03076168));
    CHECK(evaluated.baseColor[2] == Catch::Approx(0.36898059));
    CHECK(evaluated.baseColor[3] == Catch::Approx(0.50196078));
    CHECK(evaluated.metallic == Catch::Approx(0.30117647));
    CHECK(evaluated.roughness == Catch::Approx(0.17568627));
    const auto white = ar::render::evaluateOpaqueMaterial(values);
    CHECK(white.baseColor == values.baseColorFactor);
    CHECK(white.metallic == values.metallicFactor);
    CHECK(white.roughness == values.roughnessFactor);

    const auto bad = models / "bad-material.gltf";
    for (const auto invalid :
         {R"({"pbrMetallicRoughness":{"metallicFactor":1.2}})",
          R"({"pbrMetallicRoughness":{"baseColorFactor":[1,1,-0.5,1]}})",
          R"({"pbrMetallicRoughness":{"metallicRoughnessTexture":{"index":5}}})",
          R"({"alphaMode":"MASK","alphaCutoff":-0.1})",
          R"({"alphaMode":"OPAQUE","alphaCutoff":-0.25})"}) {
        writeModel(bad, "quad.bin", "material.png", R"({"mesh":0})", "0", invalid);
        const auto result = cache.load("models/bad-material.gltf");
        REQUIRE_FALSE(result.has_value());
        CHECK_FALSE(result.error().source.empty());
        CHECK_FALSE(result.error().message.empty());
    }
    // Valid glTF 2.0 BLEND material (T110).
    {
        const auto blendFile = models / "blend-material.gltf";
        writeModel(
            blendFile,
            "quad.bin",
            "material.png",
            R"({"mesh":0})",
            "0",
            R"({"alphaMode":"BLEND","doubleSided":true,"pbrMetallicRoughness":{"baseColorFactor":[0.2,0.6,1.0,0.4]}})");
        ar::assets::StaticAssetCache blendCache(root, ar::assets::StaticMaterialMode::Opaque);
        const auto loadedBlend = blendCache.load("models/blend-material.gltf");
        REQUIRE(loadedBlend.has_value());
        CHECK((*loadedBlend)->material.alphaMode == ar::assets::AlphaMode::Blend);
        CHECK((*loadedBlend)->material.doubleSided);
        CHECK((*loadedBlend)->material.baseColorFactor[3] == Catch::Approx(0.4F));
    }
    // Valid glTF 2.0 MASK materials: default cutoff (0.5), 0.0, and > 1.0 (minimum: 0.0).
    for (const auto& [jsonMat, expectedCutoff] : std::array<std::pair<const char*, float>, 3>{
             {{R"({"alphaMode":"MASK"})", 0.5F},
              {R"({"alphaMode":"MASK","alphaCutoff":0.0})", 0.0F},
              {R"({"alphaMode":"MASK","alphaCutoff":1.25})", 1.25F}}}) {
        const auto maskFile = models / "mask-material.gltf";
        writeModel(maskFile, "quad.bin", "material.png", R"({"mesh":0})", "0", jsonMat);
        ar::assets::StaticAssetCache maskCache(root, ar::assets::StaticMaterialMode::Opaque);
        const auto loadedMask = maskCache.load("models/mask-material.gltf");
        REQUIRE(loadedMask.has_value());
        CHECK((*loadedMask)->material.alphaMode == ar::assets::AlphaMode::Mask);
        CHECK((*loadedMask)->material.alphaCutoff == Catch::Approx(expectedCutoff));
    }
    writeModel(
        bad,
        "quad.bin",
        "missing.png",
        R"({"mesh":0})",
        "0",
        R"({"pbrMetallicRoughness":{"metallicRoughnessTexture":{"index":0}}})");
    CHECK_FALSE(cache.load("models/bad-material.gltf").has_value());
    writeModel(bad, "quad.bin", "material.png", R"({"mesh":0})", "0", material, R"(,"material":4)");
    CHECK_FALSE(cache.load("models/bad-material.gltf").has_value());
    ar::assets::StaticAssetCache legacy(root);
    writeModel(
        bad,
        "quad.bin",
        "material.png",
        R"({"mesh":0})",
        "0",
        R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":5}}})");
    REQUIRE(legacy.load("models/bad-material.gltf").has_value());
    CHECK_FALSE(cache.load("models/bad-material.gltf").has_value());
    writeModel(bad, "quad.bin", "material.png", R"({"mesh":0})", "0", material);
    CHECK(cache.load("models/bad-material.gltf").has_value());
}

TEST_CASE(
    "Static scene keeps the active input until a candidate fully loads",
    "[scene-static-roundtrip]") {
    const Fixture fixture(testOutput());
    const auto root = fixture.directory / "assets";
    writeQuad(root / "models");
    const auto source = fixture.directory / "source.json";
    const auto saved = fixture.directory / "saved.json";
    const auto camera =
        R"({"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.25,"far":40})";
    const auto objects =
        R"([{"id":9,"asset":"models/quad.gltf","position":[2,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]},{"id":3,"asset":"models/quad.gltf","position":[-2,0,0],"rotation":[0,0,0,1],"scale":[2,1,1]}])";
    const auto writeScene = [&](int version, std::string_view instances) {
        std::ofstream out(source);
        out << "{\"version\":" << version << ",\"camera\":" << camera
            << ",\"objects\":" << instances << '}';
        REQUIRE(out.good());
    };
    writeScene(1, objects);
    std::shared_ptr<const ar::render::StaticRenderInput> retained;
    {
        ar::runtime::StaticSceneSession session(root);
        REQUIRE(session.open(source).has_value());
        retained = session.input();
        REQUIRE(retained);
        REQUIRE(retained->draws.size() == 2);
        CHECK(retained->draws[0].objectId == 3);
        CHECK(retained->draws[1].objectId == 9);
        CHECK(retained->draws[0].mesh == retained->draws[1].mesh);
        CHECK(retained->draws[0].modelMatrix[0] == 2.F);
        CHECK(retained->draws[0].modelMatrix[12] == -2.F);
        CHECK(retained->draws[1].modelMatrix[12] == 2.F);
        CHECK(retained->camera.position[2] == 5.F);
        CHECK(retained->camera.nearPlane == 0.25F);
        REQUIRE(session.save(saved).has_value());
        REQUIRE(session.save(saved).has_value());
        REQUIRE(session.open(saved).has_value());
        const auto reopened = session.input();
        REQUIRE(reopened->draws.size() == 2);
        CHECK(reopened->camera == retained->camera);
        for (std::size_t i = 0; i < reopened->draws.size(); ++i) {
            CHECK(reopened->draws[i].objectId == retained->draws[i].objectId);
            CHECK(reopened->draws[i].modelMatrix == retained->draws[i].modelMatrix);
            CHECK(reopened->draws[i].mesh == retained->draws[i].mesh);
        }
        writeScene(99, objects);
        CHECK_FALSE(session.open(source).has_value());
        CHECK(session.input() == reopened);
        auto duplicate = std::string(objects);
        duplicate.replace(duplicate.find("\"id\":9") + 5, 1, "3");
        writeScene(1, duplicate);
        CHECK_FALSE(session.open(source).has_value());
        CHECK(session.input() == reopened);
        auto missing = std::string(objects);
        missing.replace(missing.find("quad.gltf"), 9, "missing.gltf");
        writeScene(1, missing);
        CHECK_FALSE(session.open(source).has_value());
        CHECK(session.input() == reopened);

        fs::create_directories(root / "models2");
        writeQuad(root / "models2");
        std::string manyInstances = "[";
        for (int i = 0; i < 64; ++i) {
            if (i > 0) {
                manyInstances += ',';
            }
            manyInstances += "{\"id\":" + std::to_string(i + 1) +
                             ",\"asset\":\"models/quad.gltf\",\"position\":[" + std::to_string(i) +
                             ",0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]},{\"id\":" +
                             std::to_string(i + 100) +
                             ",\"asset\":\"models2/quad.gltf\",\"position\":[" + std::to_string(i) +
                             ",2,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}";
        }
        manyInstances += ']';
        writeScene(1, manyInstances);
        REQUIRE(session.open(source).has_value());
        const auto deduped = session.input();
        REQUIRE(deduped);
        REQUIRE(deduped->draws.size() == 128);
        const auto firstQuad = deduped->draws[0].mesh;
        const auto secondQuad = deduped->draws[64].mesh;
        REQUIRE(firstQuad);
        REQUIRE(secondQuad);
        CHECK(firstQuad != secondQuad);
        for (std::size_t i = 0; i < 64; ++i) {
            CHECK(deduped->draws[i].objectId == i + 1);
            CHECK(deduped->draws[i].mesh == firstQuad);
            CHECK(deduped->draws[64 + i].objectId == i + 100);
            CHECK(deduped->draws[64 + i].mesh == secondQuad);
        }

        std::string failingTail = manyInstances;
        failingTail.pop_back();
        failingTail += ",{\"id\":999,\"asset\":\"models/missing.gltf\",\"position\":[0,0,0],"
                       "\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}]";
        writeScene(1, failingTail);
        const auto rejected = session.open(source);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().stage == ar::runtime::StaticSceneStage::Asset);
        CHECK(session.input() == deduped);

        writeScene(1, objects);
        const auto rejectedGeometry = session.open(
            source,
            [&](const ar::runtime::ScenePrepareView& view)
                -> std::expected<void, ar::runtime::StaticSceneError> {
                auto malformed = view.input;
                auto badMesh = std::make_shared<ar::assets::StaticMesh>(*malformed.draws[0].mesh);
                badMesh->indices.push_back(0);
                malformed.draws[0].mesh = std::move(badMesh);
                const auto packed = ar::render::packStaticSceneDrawData(malformed);
                if (!packed) {
                    return std::unexpected(
                        ar::runtime::StaticSceneError{
                            ar::runtime::StaticSceneStage::Asset, source, packed.error().message});
                }
                return {};
            });
        REQUIRE_FALSE(rejectedGeometry.has_value());
        CHECK(session.input() == deduped);
    }
    REQUIRE(retained->draws[0].mesh);
    CHECK(retained->draws[0].mesh->indices.size() == 6);
}
