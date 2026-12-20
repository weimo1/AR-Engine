#include "render/lighting/DirectionalShadow.h"
#include "render/scene/StaticSceneDrawData.h"
#include "support/render/StaticSceneRenderer.h"
#include "render/scene/StaticSceneVisibility.h"
#include "SceneAssetLoader.h"
#include "SceneCoordinator.h"
#include "runtime/StaticSceneSession.h"
#include "scene/StaticScene.h"
#include "assets/StaticAssetCache.h"
#include "core/JobSystem.h"
#include <atomic>
#include <thread>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <numbers>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace {

namespace fs = std::filesystem;

fs::path testOutputRoot() {
#ifdef _WIN32
    wchar_t output[4096]{};
    std::size_t length = 0;
    REQUIRE(_wgetenv_s(&length, output, std::size(output), L"AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(length > 1);
    return output;
#else
    const auto* output = std::getenv("AR_TEST_OUTPUT_ROOT");
    REQUIRE(output != nullptr);
    return output;
#endif
}

struct TempDir {
    fs::path path;

    explicit TempDir(const fs::path& root)
        : path(
              root /
              ("scene-hierarchy-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void writeText(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(out.good());
}

ar::render::StaticDraw findDraw(const ar::render::StaticRenderInput& input, std::uint64_t id) {
    const ar::render::StaticDraw* found = nullptr;
    for (const auto& draw : input.draws) {
        if (draw.objectId == id) {
            found = &draw;
            break;
        }
    }
    REQUIRE(found != nullptr);
    return *found;
}

} // namespace

TEST_CASE(
    "Hierarchical scene v1 migration, parent edits, culling/shadow propagation, and cycle "
    "rejection",
    "[scene-hierarchy-and-migration]") {
    const TempDir temp(testOutputRoot());

    SECTION(
        "v1 showroom migrates to root nodes, parent edits propagate to culling and shadows, and v2 "
        "round-trips") {
        const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
        const fs::path sceneFile = showroomDir / "scene.json";
        const fs::path assetsDir = showroomDir / "assets";

        ar::runtime::StaticSceneSession session(assetsDir, true);
        REQUIRE(session.open(sceneFile).has_value());
        REQUIRE(session.scene() != nullptr);
        CHECK(session.scene()->sourceVersion() == 1);

        // v1 objects migrate as root nodes with stable uint64_t IDs and default visibility/shadows.
        const auto nodesBefore = session.scene()->nodes();
        REQUIRE(nodesBefore.size() == 14u);
        for (const auto& node : nodesBefore) {
            CHECK(node.parentId == ar::scene::kNoParent);
            REQUIRE(node.mesh.has_value());
            CHECK(node.mesh->visible);
            CHECK(node.mesh->castShadows);
        }

        // Baseline child (ID 101) world position and shadow bounds.
        const auto childBefore = session.scene()->worldMatrix(101u);
        REQUIRE(childBefore.has_value());
        const auto boundsBefore = ar::render::computeSceneWorldBounds(*session.input());
        REQUIRE(boundsBefore.has_value());
        const auto light =
            session.input()->directionalLight.value_or(ar::render::defaultDirectionalLight());
        const auto shadowBefore = ar::render::buildDirectionalShadowView(*boundsBefore, light);
        REQUIRE(shadowBefore.has_value());

        // Reparent 101 under pillar 3 with KeepWorld: world matrix MUST remain unchanged!
        REQUIRE(session.setNodeParent(101u, 3u, ar::scene::ReparentMode::KeepWorld).has_value());
        const auto childAfterKeepWorld = session.scene()->worldMatrix(101u);
        REQUIRE(childAfterKeepWorld.has_value());
        for (std::size_t i = 0; i < 16u; ++i) {
            CHECK((*childAfterKeepWorld)[i] == Catch::Approx((*childBefore)[i]).margin(1e-4F));
        }

        // Reparent 102 under pillar 3 (identity rotation, non-unit scale) with KeepLocal:
        // world translation becomes M_parent * localPosition = parent.pos + parent.scale *
        // child.pos.
        const auto parentNode = session.scene()->findNode(3u);
        const auto child102Before = session.scene()->findNode(102u);
        REQUIRE(parentNode.has_value());
        REQUIRE(child102Before.has_value());
        REQUIRE(session.setNodeParent(102u, 3u, ar::scene::ReparentMode::KeepLocal).has_value());
        const auto child102AfterKeepLocal = session.scene()->worldMatrix(102u);
        REQUIRE(child102AfterKeepLocal.has_value());
        for (std::size_t axis = 0; axis < 3u; ++axis) {
            const float expected = parentNode->localTransform.position[axis] +
                                   parentNode->localTransform.scale[axis] *
                                       child102Before->localTransform.position[axis];
            CHECK((*child102AfterKeepLocal)[12u + axis] == Catch::Approx(expected).margin(1e-4F));
        }

        // Now move parent 3 far off to (+80, 0, 0): both children 101 & 102 move with it,
        // updating rendered StaticDraw matrices, CPU frustum visibility, and directional shadows!
        ar::scene::Transform movedParent = parentNode->localTransform;
        movedParent.position[0] += 80.F;
        REQUIRE(session.setNodeTransform(3u, movedParent).has_value());

        const auto draw3 = findDraw(*session.input(), 3u);
        const auto draw101 = findDraw(*session.input(), 101u);
        CHECK(draw3.modelMatrix[12] == Catch::Approx(movedParent.position[0]).margin(1e-4F));
        CHECK(draw101.modelMatrix[12] == Catch::Approx((*childBefore)[12] + 80.F).margin(1e-3F));

        // Verify CPU frustum culling reflects the moved subtree leaving the camera view.
        const auto packedMoved = ar::render::packStaticSceneDrawData(*session.input());
        REQUIRE(packedMoved.has_value());
        const auto cullInstances = ar::render::buildCpuCullInstances(*packedMoved);
        const auto frameView = ar::render::buildFrameView(session.input()->camera, true);
        REQUIRE(frameView.has_value());
        std::vector<ar::render::IndexedIndirectDrawCommand> commands(cullInstances.size());
        const auto cullRes = ar::render::cullStaticSceneCpu(
            cullInstances, frameView->clipFromWorld, 9.F / 16.F, commands);
        // Moved parent (3) and its two children (101, 102) are now far outside the frustum.
        CHECK(cullRes.visibleCount <= 11u);

        // Verify directional shadow bounds and lightViewProj expanded with the moved subtree.
        const auto boundsAfter = ar::render::computeSceneWorldBounds(*session.input());
        REQUIRE(boundsAfter.has_value());
        CHECK(boundsAfter->max[0] > boundsBefore->max[0] + 60.F);
        const auto shadowAfter = ar::render::buildDirectionalShadowView(*boundsAfter, light);
        REQUIRE(shadowAfter.has_value());
        CHECK(shadowAfter->lightViewProj != shadowBefore->lightViewProj);

        // Toggle visibility / shadow flags on 101: invisible removes from draws; visible+noShadow
        // keeps draw with castShadows=false.
        REQUIRE(session.setNodeVisibility(101u, false, false).has_value());
        CHECK(session.input()->draws.size() == 13u);
        REQUIRE(session.setNodeVisibility(101u, true, false).has_value());
        CHECK(session.input()->draws.size() == 14u);
        CHECK_FALSE(findDraw(*session.input(), 101u).castShadows);
        const auto packedNoShadow = ar::render::packStaticSceneDrawData(*session.input());
        REQUIRE(packedNoShadow.has_value());
        bool saw101NoShadow = false;
        for (const auto& inst : packedNoShadow->instances) {
            if (inst.objectId == 101u) {
                CHECK_FALSE(inst.castShadows);
                saw101NoShadow = true;
            } else {
                CHECK(inst.castShadows);
            }
        }
        CHECK(saw101NoShadow);

        // Save as v2 and reopen cleanly into a fresh session: hierarchy, IDs, flags & world
        // matrices match.
        const fs::path savedV2 = temp.path / "showroom_v2.json";
        REQUIRE(session.save(savedV2).has_value());

        ar::runtime::StaticSceneSession reopened(assetsDir, true);
        REQUIRE(reopened.open(savedV2).has_value());
        REQUIRE(reopened.scene() != nullptr);
        CHECK(reopened.scene()->sourceVersion() == 2);
        const auto r101 = reopened.scene()->findNode(101u);
        REQUIRE(r101.has_value());
        CHECK(r101->parentId == 3u);
        REQUIRE(r101->mesh.has_value());
        CHECK(r101->mesh->visible);
        CHECK_FALSE(r101->mesh->castShadows);
        const auto children3 = reopened.scene()->childrenOf(3u);
        REQUIRE(children3 == std::vector<std::uint64_t>({101u, 102u}));
        const auto rDraw101 = findDraw(*reopened.input(), 101u);
        for (std::size_t i = 0; i < 16u; ++i) {
            CHECK(rDraw101.modelMatrix[i] == Catch::Approx(draw101.modelMatrix[i]).margin(1e-4F));
        }
    }

    SECTION(
        "v2 loader and runtime reparent reject cycles, self-parents, missing parents, and bad "
        "transforms") {
        const std::string cameraJson =
            R"({"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.1,"far":100})";

        // 1. Self-parent cycle in v2 JSON is rejected.
        const fs::path selfCycle = temp.path / "self_cycle.json";
        writeText(
            selfCycle,
            "{\"version\":2,\"camera\":" + cameraJson +
                ",\"objects\":[{\"id\":1,\"parent\":1,\"name\":\"self\","
                "\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}]}");
        CHECK_FALSE(ar::scene::StaticScene::load(selfCycle).has_value());

        // 2. Multi-node cycle (1 -> 2 -> 3 -> 1) in v2 JSON is rejected.
        const fs::path multiCycle = temp.path / "multi_cycle.json";
        writeText(
            multiCycle,
            "{\"version\":2,\"camera\":" + cameraJson +
                ",\"objects\":["
                "{\"id\":1,\"parent\":3,\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,"
                "1]},"
                "{\"id\":2,\"parent\":1,\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,"
                "1]},"
                "{\"id\":3,\"parent\":2,\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,"
                "1]}]}");
        CHECK_FALSE(ar::scene::StaticScene::load(multiCycle).has_value());

        // 3. Dangling parent ID in v2 JSON is rejected.
        const fs::path danglingParent = temp.path / "dangling_parent.json";
        writeText(
            danglingParent,
            "{\"version\":2,\"camera\":" + cameraJson +
                ",\"objects\":[{\"id\":1,\"parent\":999,"
                "\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}]}");
        CHECK_FALSE(ar::scene::StaticScene::load(danglingParent).has_value());

        // 4. Valid v2 with transform-only group node + child: live setParent rejects self/ancestor
        // cycle & missing parent.
        const fs::path validV2 = temp.path / "valid_group_v2.json";
        writeText(
            validV2,
            "{\"version\":2,\"camera\":" + cameraJson +
                ",\"objects\":["
                "{\"id\":10,\"name\":\"RigGroup\",\"position\":[1,2,3],\"rotation\":[0,0,0,1],"
                "\"scale\":[1,1,1]},"
                "{\"id\":20,\"parent\":10,\"name\":\"ChildGroup\",\"position\":[4,0,0],"
                "\"rotation\":[0,0,0,1],\"scale\":[1,1,1]},"
                "{\"id\":30,\"parent\":20,\"name\":\"LeafGroup\",\"position\":[0,5,0],\"rotation\":"
                "[0,0,0,1],\"scale\":[1,1,1]}]}");
        auto loaded = ar::scene::StaticScene::load(validV2);
        REQUIRE(loaded.has_value());
        CHECK(loaded->sourceVersion() == 2);
        const auto leafWorld = loaded->worldMatrix(30u);
        REQUIRE(leafWorld.has_value());
        CHECK((*leafWorld)[12] == Catch::Approx(5.F));
        CHECK((*leafWorld)[13] == Catch::Approx(7.F));
        CHECK((*leafWorld)[14] == Catch::Approx(3.F));

        // Cycle & invalid parent mutations fail cleanly without corrupting hierarchy.
        CHECK_FALSE(loaded->setParent(10u, 10u).has_value());
        CHECK_FALSE(loaded->setParent(10u, 30u).has_value());
        CHECK_FALSE(loaded->setParent(10u, 999u).has_value());
        CHECK_FALSE(loaded->setParent(999u, 10u).has_value());
        CHECK(loaded->findNode(10u)->parentId == ar::scene::kNoParent);

        // Non-unit quaternion and non-finite transform are rejected.
        CHECK_FALSE(
            loaded->setLocalTransform(10u, {{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 0.F}, {1.F, 1.F, 1.F}})
                .has_value());
        CHECK_FALSE(loaded
                        ->setLocalTransform(
                            10u,
                            {{std::numeric_limits<float>::quiet_NaN(), 0.F, 0.F},
                             {0.F, 0.F, 0.F, 1.F},
                             {1.F, 1.F, 1.F}})
                        .has_value());

        // Singular parent (zero scale) rejects KeepWorld reparenting cleanly.
        REQUIRE(
            loaded->setLocalTransform(20u, {{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {0.F, 0.F, 0.F}})
                .has_value());
        CHECK_FALSE(loaded->setParent(30u, 20u, ar::scene::ReparentMode::KeepWorld).has_value());
    }

    SECTION("deep hierarchy chains evaluate iteratively up to limit and reject overflow") {
        const std::string cameraJson =
            R"({"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.1,"far":100})";
        const auto makeChainJson = [&](std::size_t nodeCount, bool addExtraRoot) {
            std::string json;
            json.reserve(nodeCount * 110u + 256u);
            json += "{\"version\":2,\"camera\":";
            json += cameraJson;
            json += ",\"objects\":[";
            for (std::size_t i = 1u; i <= nodeCount; ++i) {
                if (i > 1u) {
                    json += ',';
                }
                json += "{\"id\":";
                json += std::to_string(i);
                if (i > 1u) {
                    json += ",\"parent\":";
                    json += std::to_string(i - 1u);
                }
                json += ",\"position\":[1,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}";
            }
            if (addExtraRoot) {
                json += ",{\"id\":999999,\"position\":[1,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,"
                        "1,1]}";
            }
            json += "]}";
            return json;
        };

        // Exact limit: kMaxHierarchyDepth + 1 nodes (root at depth 0, leaf at kMaxHierarchyDepth).
        const std::size_t maxChainNodes = ar::scene::kMaxHierarchyDepth + 1u;
        const fs::path maxChainFile = temp.path / "chain_at_limit.json";
        writeText(maxChainFile, makeChainJson(maxChainNodes, true));
        auto atLimit = ar::scene::StaticScene::load(maxChainFile);
        REQUIRE(atLimit.has_value());
        const auto leafWorld = atLimit->worldMatrix(static_cast<std::uint64_t>(maxChainNodes));
        REQUIRE(leafWorld.has_value());
        CHECK((*leafWorld)[12] == Catch::Approx(static_cast<float>(maxChainNodes)).margin(1e-2F));

        // Reparenting under the leaf at max depth must fail cleanly without mutating the node.
        const auto overReparent =
            atLimit->setParent(999999u, static_cast<std::uint64_t>(maxChainNodes));
        REQUIRE_FALSE(overReparent.has_value());
        CHECK(overReparent.error().stage == ar::scene::FileStage::Validate);
        CHECK(atLimit->findNode(999999u)->parentId == ar::scene::kNoParent);

        // Adding a new child under the leaf at max depth must also fail cleanly (same rule as
        // setParent) without mutating node count or children.
        const std::size_t countBeforeAdd = atLimit->nodes().size();
        ar::scene::SceneNode overDepthChild{};
        overDepthChild.parentId = static_cast<std::uint64_t>(maxChainNodes);
        overDepthChild.name = "TooDeepChild";
        const auto overAdd = atLimit->addNode(overDepthChild);
        REQUIRE_FALSE(overAdd.has_value());
        CHECK(overAdd.error().stage == ar::scene::FileStage::Validate);
        CHECK(atLimit->nodes().size() == countBeforeAdd);
        CHECK(atLimit->childrenOf(static_cast<std::uint64_t>(maxChainNodes)).empty());

        // Automatic ID generation must reject UINT64_MAX wrap-around instead of producing 0.
        const fs::path maxIdFile = temp.path / "max_uint64_id.json";
        writeText(
            maxIdFile,
            "{\"version\":2,\"camera\":" + cameraJson +
                ",\"objects\":[{\"id\":18446744073709551615,\"name\":\"MaxId\","
                "\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}]}");
        auto maxIdScene = ar::scene::StaticScene::load(maxIdFile);
        REQUIRE(maxIdScene.has_value());
        ar::scene::SceneNode autoNode{};
        autoNode.name = "AutoOverflow";
        const auto overflowAdd = maxIdScene->addNode(autoNode);
        REQUIRE_FALSE(overflowAdd.has_value());
        CHECK(overflowAdd.error().stage == ar::scene::FileStage::Validate);
        CHECK(maxIdScene->nodes().size() == 1u);
        CHECK_FALSE(maxIdScene->findNode(0u).has_value());

        // Reparenting under depth (kMaxHierarchyDepth - 1) puts 999999 at exact kMaxHierarchyDepth.
        REQUIRE(atLimit->setParent(999999u, static_cast<std::uint64_t>(maxChainNodes - 1u))
                    .has_value());
        const auto extraWorld = atLimit->worldMatrix(999999u);
        REQUIRE(extraWorld.has_value());
        CHECK((*extraWorld)[12] == Catch::Approx(static_cast<float>(maxChainNodes)).margin(1e-2F));

        // One level over the limit is rejected cleanly with FileStage::Validate.
        const fs::path overLimitFile = temp.path / "chain_over_limit.json";
        writeText(overLimitFile, makeChainJson(maxChainNodes + 1u, false));
        const auto overLimit = ar::scene::StaticScene::load(overLimitFile);
        REQUIRE_FALSE(overLimit.has_value());
        CHECK(overLimit.error().stage == ar::scene::FileStage::Validate);

        // Deep 5000-node chain is rejected cleanly without stack overflow.
        const fs::path veryDeepFile = temp.path / "chain_5000.json";
        writeText(veryDeepFile, makeChainJson(5000u, false));
        const auto veryDeep = ar::scene::StaticScene::load(veryDeepFile);
        REQUIRE_FALSE(veryDeep.has_value());
        CHECK(veryDeep.error().stage == ar::scene::FileStage::Validate);
    }
}

TEST_CASE(
    "Scene change snapshots survive delayed consumption and hierarchy edits",
    "[scene-hierarchy-and-migration]") {
    using namespace ar::scene;
    const TempDir temp(testOutputRoot());
    const auto file = temp.path / "dirty.json";
    writeText(
        file,
        R"({"version":2,"camera":{"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.1,"far":100},"objects":[
      {"id":10,"position":[1,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]},
      {"id":20,"parent":10,"asset":"child.gltf","position":[2,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]},
      {"id":30,"parent":20,"position":[3,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]},
      {"id":40,"position":[9,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]}]})");
    auto loaded = StaticScene::load(file);
    REQUIRE(loaded);
    auto& scene = *loaded;
    auto initial = scene.prepareChanges();
    REQUIRE(initial);
    REQUIRE(initial->entries().size() == 4);
    CHECK(initial->entries()[0].node.id == 10);
    CHECK((initial->entries()[0].flags & SceneChangeFlags::Added) != SceneChangeFlags::None);
    auto other = StaticScene::load(file);
    REQUIRE(other);
    CHECK_FALSE(other->acknowledgeChanges(*initial));
    REQUIRE(scene.acknowledgeChanges(*initial));
    CHECK(scene.prepareChanges()->entries().empty());
    auto parent = scene.findNode(10)->localTransform;
    parent.position[0] = 5;
    REQUIRE(scene.setLocalTransform(10, parent));
    REQUIRE(scene.worldMatrix(30)); // Cache reads must not consume notifications.
    auto moved = scene.prepareChanges();
    REQUIRE(moved);
    REQUIRE(moved->entries().size() == 3);
    CHECK(moved->entries()[1].worldMatrix[12] == 7);
    CHECK(moved->entries()[2].worldMatrix[12] == 10);
    CHECK((moved->entries()[0].flags & SceneChangeFlags::LocalTransform) != SceneChangeFlags::None);
    CHECK((moved->entries()[1].flags & SceneChangeFlags::LocalTransform) == SceneChangeFlags::None);
    CHECK(scene.prepareChanges()->revision() == moved->revision()); // Abandon and retry.
    auto child = scene.findNode(20)->localTransform;
    child.position[0] = 4;
    REQUIRE(scene.setLocalTransform(20, child));
    REQUIRE(scene.acknowledgeChanges(*moved));
    CHECK(moved->entries()[1].worldMatrix[12] == 7); // Owning snapshot stayed frozen.
    auto remaining = scene.prepareChanges();
    REQUIRE(remaining);
    REQUIRE(remaining->entries().size() == 2);
    CHECK(remaining->entries()[0].node.id == 20);
    CHECK(remaining->entries()[0].worldMatrix[12] == 9);
    CHECK_FALSE(scene.acknowledgeChanges(*initial));
    auto transfer = std::move(*remaining);
    CHECK_FALSE(scene.acknowledgeChanges(*remaining));
    REQUIRE(scene.acknowledgeChanges(transfer));
    auto baseline = scene.prepareChanges()->revision();
    REQUIRE(scene.setLocalTransform(20, child));
    CHECK_FALSE(scene.setParent(10, 30));
    CHECK_FALSE(scene.setLocalTransform(999, child));
    CHECK(scene.prepareChanges()->revision() == baseline);
    const auto before = *scene.worldMatrix(20);
    REQUIRE(scene.setParent(20, 40, ReparentMode::KeepWorld));
    CHECK(scene.childrenOf(10).empty());
    CHECK(scene.childrenOf(40) == std::vector<std::uint64_t>{20});
    REQUIRE(scene.setName(20, "renamed"));
    REQUIRE(scene.setMeshVisibility(20, false, false));
    const auto metaRevision = scene.prepareChanges()->revision();
    REQUIRE(scene.setName(20, "renamed"));
    REQUIRE(scene.setMeshVisibility(20, false, false));
    CHECK(scene.prepareChanges()->revision() == metaRevision);
    auto metadata = scene.prepareChanges();
    REQUIRE(metadata);
    REQUIRE(metadata->entries().size() == 2);
    const auto& changed = metadata->entries()[0];
    CHECK((changed.flags & SceneChangeFlags::Name) != SceneChangeFlags::None);
    CHECK((changed.flags & SceneChangeFlags::Visibility) != SceneChangeFlags::None);
    for (std::size_t i = 0; i < 16; ++i) {
        CHECK(changed.worldMatrix[i] == Catch::Approx(before[i]));
    }
    StaticScene relocated = std::move(scene);
    REQUIRE(relocated.acknowledgeChanges(*metadata));
    CHECK(relocated.prepareChanges()->entries().empty());
    const auto saved = temp.path / "saved.json";
    REQUIRE(relocated.save(saved));
    auto reopened = StaticScene::load(saved);
    REQUIRE(reopened);
    CHECK(reopened->findNode(20)->parentId == 40);
    CHECK(reopened->findNode(20)->name == "renamed");
    CHECK(reopened->prepareChanges()->entries().size() == 4);
}

TEST_CASE(
    "Runtime retries only the changed scene subtree and rejects callback edits",
    "[scene-hierarchy-and-migration]") {
    using namespace ar;
    const TempDir temp(testOutputRoot());
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const auto source = showroomDir / "scene.json";
    runtime::StaticSceneSession session(showroomDir / "assets", true);
    REQUIRE(session.open(source));
    REQUIRE(session.scene()->prepareChanges());
    CHECK(session.scene()->prepareChanges()->entries().empty());
    CHECK(session.lastExtractionNodeCount() == 14);
    REQUIRE(session.setNodeParent(101, 3, scene::ReparentMode::KeepWorld));
    REQUIRE(session.setNodeParent(102, 3, scene::ReparentMode::KeepWorld));
    const auto original = session.input();
    const auto previousRevision = session.revision();
    const auto previous = session.scene()->findNode(3)->localTransform;
    auto desired = previous;
    desired.position[0] += 1.25F;
    const auto oldChildX = findDraw(*original, 101).modelMatrix[12];
    auto denied = session.setNodeTransform(
        3,
        desired,
        [&](const runtime::ScenePrepareView& view)
            -> std::expected<void, runtime::StaticSceneError> {
            CHECK(findDraw(view.input, 101).modelMatrix[12] == Catch::Approx(oldChildX + 1.25F));
            return std::unexpected(
                runtime::StaticSceneError{
                    runtime::StaticSceneStage::Validate, source, "reject candidate"});
        });
    CHECK_FALSE(denied);
    CHECK(session.input() == original);
    CHECK(session.revision() == previousRevision);
    CHECK(session.scene()->findNode(3)->localTransform == previous);
    CHECK_FALSE(session.scene()->prepareChanges()->entries().empty());
    unsigned callbacks = 0;
    REQUIRE(session.setNodeTransform(
        3,
        desired,
        [&](const runtime::ScenePrepareView& view)
            -> std::expected<void, runtime::StaticSceneError> {
            ++callbacks;
            const auto* delta = view.delta;
            REQUIRE(delta);
            CHECK(delta->upserts.size() == 3);
            CHECK(delta->removed.empty());
            CHECK_FALSE(session.setNodeVisibility(101, false, true));
            CHECK_FALSE(session.open(source));
            return {};
        }));
    CHECK(callbacks == 1);
    CHECK(session.lastExtractionNodeCount() == 3);
    CHECK(session.scene()->prepareChanges()->entries().empty());
    CHECK(findDraw(*session.input(), 101).modelMatrix[12] == Catch::Approx(oldChildX + 1.25F));
    CHECK(findDraw(*original, 101).modelMatrix[12] == oldChildX);
    REQUIRE(session.setNodeTransform(
        3,
        desired,
        [&](const runtime::ScenePrepareView&) -> std::expected<void, runtime::StaticSceneError> {
            ++callbacks;
            return {};
        }));
    CHECK(callbacks == 1);
    CHECK(session.lastExtractionNodeCount() == 0);
    REQUIRE(session.setNodeVisibility(101, false, false));
    CHECK(session.lastExtractionNodeCount() == 1);
    REQUIRE(session.setNodeVisibility(101, true, false));
    CHECK(session.lastExtractionNodeCount() == 1);
    CHECK_FALSE(findDraw(*session.input(), 101).castShadows);
    const auto saved = temp.path / "runtime.json";
    REQUIRE(session.save(saved));
    REQUIRE(session.open(saved));
    CHECK(session.scene()->prepareChanges()->entries().empty());
    CHECK(session.scene()->findNode(101)->parentId == 3);
}

TEST_CASE(
    "Scene request defers publication and GPU rejection preserves active scene",
    "[scene-hierarchy-and-migration]") {
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const auto source = showroomDir / "scene.json";
    ar::runtime::StaticSceneSession session(showroomDir / "assets", true);
    REQUIRE(session.open(source));
    const auto old = session.input();
    ar::assets::StaticAssetCache originalLoader(
        showroomDir / "assets", ar::assets::StaticMaterialMode::Opaque);
    for (const auto& node : session.scene()->nodes()) {
        if (!node.mesh || !node.mesh->visible) {
            continue;
        }
        auto original = originalLoader.load(node.mesh->asset);
        REQUIRE(original);
        CHECK(*findDraw(*old, node.id).mesh == **original);
    }
    const auto generation = session.sceneGeneration();
    auto request = session.requestOpen(source);
    REQUIRE(request);
    CHECK(session.hasPendingOpen());
    CHECK(session.input() == old);
    CHECK(session.sceneGeneration() == generation);
    auto rejected =
        session.pollOpen([](const auto&) -> std::expected<void, ar::runtime::StaticSceneError> {
            return std::unexpected(
                ar::runtime::StaticSceneError{
                    ar::runtime::StaticSceneStage::Asset, {}, "GPU prepare rejected"});
        });
    REQUIRE_FALSE(rejected);
    CHECK(session.input() == old);
    CHECK(session.sceneGeneration() == generation);
    REQUIRE(session.requestOpen(source));
    auto committed = session.pollOpen();
    REQUIRE(committed);
    CHECK(*committed);
    CHECK(session.sceneGeneration() == generation + 1);
    CHECK(session.input()->draws.front().mesh == old->draws.front().mesh);
    REQUIRE(session.requestOpen(source));
    session.cancelOpen();
    CHECK_FALSE(session.hasPendingOpen());
    CHECK_FALSE(*session.pollOpen());
    session.closeAssetRequests();
    CHECK_FALSE(session.requestOpen(source));
    CHECK(session.input()->draws.size() == old->draws.size());
}

TEST_CASE(
    "Background scene replacement shares work and publishes only the latest request",
    "[scene-hierarchy-and-migration]") {
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const auto source = showroomDir / "scene.json";
    auto jobs = ar::core::JobSystem::create({.backgroundWorkerCount = 1});
    REQUIRE(jobs);
    ar::runtime::StaticSceneSession session(showroomDir / "assets", true, jobs->get());
    auto released = std::make_shared<std::atomic<bool>>(false);
    auto gate = (*jobs)->submitTask<void>({}, [released](const ar::core::CancelToken&) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!released->load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::expected<void, ar::core::Error>{};
    });
    REQUIRE(gate);
    struct Release {
        std::shared_ptr<std::atomic<bool>> flag;
        ~Release() {
            flag->store(true);
        }
    } unblock{released};
    auto first = session.requestOpen(source);
    REQUIRE(first);
    auto early = session.pollOpen();
    REQUIRE(early);
    CHECK_FALSE(*early);
    CHECK_FALSE(session.input());
    auto replacement = session.requestOpen(source);
    REQUIRE(replacement);
    CHECK(*replacement > *first);
    released->store(true);
    int calls = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (session.hasPendingOpen() && std::chrono::steady_clock::now() < deadline) {
        auto result = session.pollOpen(
            [&](const auto&) -> std::expected<void, ar::runtime::StaticSceneError> {
                ++calls;
                CHECK_FALSE(
                    session.requestOpen(source)); // Prepare callback cannot reenter publication.
                return {};
            });
        REQUIRE(result);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE_FALSE(session.hasPendingOpen());
    REQUIRE(session.input());
    CHECK(session.sceneGeneration() == 1);
    CHECK(calls == 1);
    session.closeAssetRequests();
    auto stillUsable = (*jobs)->submitTask<void>(
        {}, [](const auto&) { return std::expected<void, ar::core::Error>{}; });
    REQUIRE(stillUsable);
    (*jobs)->wait(stillUsable->token()); // Scene close did not shut down the borrowed pool.
}

TEST_CASE(
    "Repeated scene cancellation cannot strand finished asset jobs",
    "[scene-hierarchy-and-migration]") {
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const auto source = showroomDir / "scene.json";
    ar::runtime::StaticSceneSession session(showroomDir / "assets", true);
    // The owned pool executes inline; each cancelled window is terminal before the next request.
    // More than the default 128-job capacity, without ever pumping an active scene.
    for (unsigned i = 0; i < 140; ++i) {
        INFO("scene cancellation iteration " << i);
        REQUIRE(session.requestOpen(source));
        session.cancelOpen();
        REQUIRE_FALSE(session.hasPendingOpen());
        REQUIRE_FALSE(*session.pollOpen());
        CHECK_FALSE(session.input());
    }
    REQUIRE(session.open(source));
    REQUIRE(session.input());
    CHECK_FALSE(session.input()->draws.empty());
    CHECK(session.sceneGeneration() == 1);
}

TEST_CASE(
    "Reparent and explicit local transform are one scene publication",
    "[scene-hierarchy-and-migration]") {
    using namespace ar;
    const std::filesystem::path showroom(AR_SHOWROOM_DEPLOYED_DIR);
    runtime::StaticSceneSession session(showroom / "assets", true);
    REQUIRE(session.open(showroom / "scene.json"));
    const auto before = session.findSceneNode(101);
    REQUIRE(before);
    const auto oldInput = session.input();
    const auto revision = session.revision();
    scene::Transform target{before->position, before->rotation, before->scale};
    target.position = {1, 2, 3};
    int publications = 0;
    const auto reject =
        [&](const runtime::ScenePrepareView&) -> std::expected<void, runtime::StaticSceneError> {
        ++publications;
        return std::unexpected(
            runtime::StaticSceneError{
                runtime::StaticSceneStage::Asset, {}, "injected candidate rejection"});
    };
    CHECK_FALSE(session.setNodeParent(101, 3, scene::ReparentMode::KeepLocal, reject, target));
    CHECK(publications == 1);
    CHECK(session.revision() == revision);
    CHECK(session.input() == oldInput);
    CHECK(session.findSceneNode(101)->parentId == before->parentId);
    CHECK(session.findSceneNode(101)->position == before->position);
    const auto accept =
        [&](const runtime::ScenePrepareView&) -> std::expected<void, runtime::StaticSceneError> {
        ++publications;
        return {};
    };
    publications = 0;
    REQUIRE(session.setNodeParent(101, 3, scene::ReparentMode::KeepLocal, accept, target));
    CHECK(publications == 1);
    CHECK(session.findSceneNode(101)->parentId == 3);
    CHECK(session.findSceneNode(101)->position == target.position);
}

TEST_CASE(
    "StaticScene serializes and strictly validates alpha_mode and alpha_cutoff overrides",
    "[scene-hierarchy-and-migration]") {
    using namespace ar::scene;
    const TempDir temp(testOutputRoot());
    const fs::path src = temp.path / "alpha_mask_scene.json";
    writeText(
        src,
        R"({
            "version": 2,
            "camera": {"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1.0,"near":0.1,"far":100.0},
            "shared_materials": {
                "assets/fence.gltf": {"alpha_mode": "mask", "alpha_cutoff": 0.35}
            },
            "objects": [
                {"id": 1, "asset": "assets/fence.gltf", "position":[0,0,0], "rotation":[0,0,0,1], "scale":[1,1,1]},
                {"id": 2, "asset": "assets/fence.gltf", "position":[2,0,0], "rotation":[0,0,0,1], "scale":[1,1,1],
                 "cast_shadows": false,
                 "material_override": {"alpha_mode": "opaque", "alpha_cutoff": 1.25}}
            ]
        })");
    auto loaded = StaticScene::load(src);
    REQUIRE(loaded.has_value());
    const auto sharedOv = loaded->findSharedMaterialOverride("assets/fence.gltf");
    REQUIRE(sharedOv.has_value());
    CHECK(sharedOv->alphaMode == AlphaMode::Mask);
    REQUIRE(sharedOv->alphaCutoff.has_value());
    CHECK(*sharedOv->alphaCutoff == Catch::Approx(0.35F));

    const auto node2 = loaded->findNode(2u);
    REQUIRE(node2.has_value());
    REQUIRE(node2->mesh.has_value());
    CHECK_FALSE(node2->mesh->castShadows);
    REQUIRE(node2->mesh->materialOverride.has_value());
    CHECK(node2->mesh->materialOverride->alphaMode == AlphaMode::Opaque);
    REQUIRE(node2->mesh->materialOverride->alphaCutoff.has_value());
    CHECK(*node2->mesh->materialOverride->alphaCutoff == Catch::Approx(1.25F));

    const fs::path dst = temp.path / "alpha_mask_roundtrip.json";
    REQUIRE(loaded->save(dst).has_value());
    auto reopened = StaticScene::load(dst);
    REQUIRE(reopened.has_value());
    CHECK(reopened->findSharedMaterialOverride("assets/fence.gltf") == sharedOv);
    CHECK(reopened->findNode(2u)->mesh->materialOverride == node2->mesh->materialOverride);

    // Valid "blend" alpha_mode round-trips cleanly (T110).
    {
        const fs::path blendSrc = temp.path / "alpha_blend_scene.json";
        writeText(
            blendSrc,
            R"({"version":2,"camera":{"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.1,"far":100},"shared_materials":{"assets/glass.gltf":{"alpha_mode":"blend","base_color":[0.3,0.7,1.0,0.35],"double_sided":true}},"objects":[{"id":1,"asset":"assets/glass.gltf","position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]}]})");
        auto loadedBlend = StaticScene::load(blendSrc);
        REQUIRE(loadedBlend.has_value());
        const auto blendOv = loadedBlend->findSharedMaterialOverride("assets/glass.gltf");
        REQUIRE(blendOv.has_value());
        CHECK(blendOv->alphaMode == AlphaMode::Blend);
        const fs::path blendDst = temp.path / "alpha_blend_roundtrip.json";
        REQUIRE(loadedBlend->save(blendDst).has_value());
        auto reopenedBlend = StaticScene::load(blendDst);
        REQUIRE(reopenedBlend.has_value());
        CHECK(reopenedBlend->findSharedMaterialOverride("assets/glass.gltf") == blendOv);
    }

    // Reject unknown strings and negative alpha_cutoff (no silent fallback).
    for (const char* badOverride :
         {R"({"alpha_mode":"cutout"})",
          R"({"alpha_mode":1})",
          R"({"alpha_cutoff":-0.01})",
          R"({"alpha_cutoff":"0.5"})"}) {
        const fs::path badFile = temp.path / "bad_alpha_override.json";
        writeText(
            badFile,
            std::string(
                R"({"version":2,"camera":{"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.1,"far":100},"shared_materials":{"assets/fence.gltf":)") +
                badOverride +
                R"(},"objects":[{"id":1,"asset":"assets/fence.gltf","position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]}]})");
        CHECK_FALSE(StaticScene::load(badFile).has_value());
    }
}

TEST_CASE(
    "StaticScene and StaticSceneSession support standalone local lights, non-uniform parent scale, "
    "KHR_lights_punctual validation, and 64-light capacity",
    "[scene-hierarchy-and-migration]") {
    using namespace ar::scene;
    const TempDir temp(testOutputRoot());
    const fs::path src = temp.path / "local_lights_scene.json";
    writeText(
        src,
        R"({
            "version": 2,
            "camera": {"position":[0,2,6],"orientation":[0,0,0,1],"fov_y":1.0,"near":0.1,"far":100.0},
            "objects": [
                {"id": 10, "name": "PointOnly", "position":[1,2,3], "rotation":[0,0,0,1], "scale":[1,1,1],
                 "light": {"type":"point", "color":[1.0,0.5,0.25], "intensity":42.0, "range":8.5, "enabled":true}},
                {"id": 20, "name": "ScaledParent", "position":[0,0,0], "rotation":[0,0,0,1], "scale":[2.0,1.0,0.5]},
                {"id": 21, "parent": 20, "name": "ChildSpot", "position":[0,1,0],
                 "rotation":[0,0.38268343,0,0.92387953], "scale":[1,1,1],
                 "light": {"type":"spot", "color":[0.2,0.6,1.0], "intensity":90.0, "range":15.0,
                           "inner_cone":0.25, "outer_cone":0.60, "enabled":true}}
            ]
        })");
    auto loaded = StaticScene::load(src);
    REQUIRE(loaded.has_value());
    const auto pt = loaded->findNode(10u);
    REQUIRE(pt.has_value());
    CHECK_FALSE(pt->mesh.has_value());
    REQUIRE(pt->light.has_value());
    CHECK(pt->light->kind == LocalLightKind::Point);
    CHECK(pt->light->intensity == Catch::Approx(42.F));
    CHECK(pt->light->range == Catch::Approx(8.5F));

    const auto sp = loaded->findNode(21u);
    REQUIRE(sp.has_value());
    CHECK_FALSE(sp->mesh.has_value());
    REQUIRE(sp->light.has_value());
    CHECK(sp->light->kind == LocalLightKind::Spot);
    CHECK(sp->light->innerConeRadians == Catch::Approx(0.25F));
    CHECK(sp->light->outerConeRadians == Catch::Approx(0.60F));

    const fs::path dst = temp.path / "local_lights_roundtrip.json";
    REQUIRE(loaded->save(dst).has_value());
    auto reopened = StaticScene::load(dst);
    REQUIRE(reopened.has_value());
    CHECK(reopened->findNode(10u)->light == pt->light);
    CHECK(reopened->findNode(21u)->light == sp->light);

    // Strict KHR_lights_punctual rejections: inner == outer, inner > outer, outer > pi/2,
    // range <= 0, negative intensity/color, unknown type.
    for (
        const char* badLight :
        {R"({"type":"spot","color":[1,1,1],"intensity":10,"range":5,"inner_cone":0.5,"outer_cone":0.5})",
         R"({"type":"spot","color":[1,1,1],"intensity":10,"range":5,"inner_cone":0.6,"outer_cone":0.4})",
         R"({"type":"spot","color":[1,1,1],"intensity":10,"range":5,"inner_cone":0.2,"outer_cone":1.7})",
         R"({"type":"spot","color":[1,1,1],"intensity":10,"range":5,"inner_cone":-0.1,"outer_cone":0.5})",
         R"({"type":"point","color":[1,1,1],"intensity":10,"range":0.0})",
         R"({"type":"point","color":[1,1,1],"intensity":10,"range":-2.0})",
         R"({"type":"point","color":[1,1,1],"intensity":-1.0,"range":5.0})",
         R"({"type":"point","color":[-0.1,1,1],"intensity":10,"range":5.0})",
         R"({"type":"directional","color":[1,1,1],"intensity":10,"range":5.0})"}) {
        const fs::path badFile = temp.path / "bad_light.json";
        writeText(
            badFile,
            std::string(
                R"({"version":2,"camera":{"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.1,"far":100},"objects":[{"id":1,"position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1],"light":)") +
                badLight + R"(}]})");
        CHECK_FALSE(StaticScene::load(badFile).has_value());
    }

    // 65 lights in JSON rejected by kMaxLocalLights = 64.
    {
        std::string many =
            R"({"version":2,"camera":{"position":[0,0,5],"orientation":[0,0,0,1],"fov_y":1,"near":0.1,"far":100},"objects":[)";
        for (std::uint32_t i = 0u; i < 65u; ++i) {
            if (i > 0u) {
                many += ',';
            }
            many +=
                R"({"id":)" + std::to_string(i + 1u) +
                R"(,"position":[0,1,0],"rotation":[0,0,0,1],"scale":[1,1,1],"light":{"type":"point","color":[1,1,1],"intensity":1,"range":5}})";
        }
        many += "]}";
        const fs::path tooManyFile = temp.path / "too_many_lights.json";
        writeText(tooManyFile, many);
        CHECK_FALSE(StaticScene::load(tooManyFile).has_value());
    }

    // StaticSceneSession independent extraction, non-uniform parent scale spot direction,
    // incremental delta without mesh upserts, and 64-light runtime capacity enforcement.
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    ar::runtime::StaticSceneSession session(showroomDir / "assets", true);
    REQUIRE(session.open(src).has_value());
    REQUIRE(session.input()->draws.empty());
    REQUIRE(session.input()->localLights.size() == 2u);

    // ChildSpot rotated +45 deg around Y under parent scale (2, 1, 0.5):
    // local -Z -> (-sin45, 0, -cos45) -> scaled (-2*0.7071, 0, -0.5*0.7071) ->
    // normalized (-4/sqrt(17), 0, -1/sqrt(17)) = (-0.9701425, 0, -0.2425356).
    const auto spotIt = std::find_if(
        session.input()->localLights.begin(),
        session.input()->localLights.end(),
        [](const ar::render::LocalLight& l) { return l.objectId == 21u; });
    REQUIRE(spotIt != session.input()->localLights.end());
    CHECK(spotIt->worldPosition[0] == Catch::Approx(0.F).margin(1e-5F));
    CHECK(spotIt->worldPosition[1] == Catch::Approx(1.F).margin(1e-5F));
    CHECK(spotIt->worldPosition[2] == Catch::Approx(0.F).margin(1e-5F));
    CHECK(spotIt->worldDirection[0] == Catch::Approx(-4.F / std::sqrt(17.F)).margin(1e-4F));
    CHECK(spotIt->worldDirection[1] == Catch::Approx(0.F).margin(1e-4F));
    CHECK(spotIt->worldDirection[2] == Catch::Approx(-1.F / std::sqrt(17.F)).margin(1e-4F));

    // Moving the parent emits delta.localLights with empty upserts/removed!
    bool sawLightOnlyDelta = false;
    REQUIRE(session.setNodeTransform(
        20u,
        Transform{{3.F, 0.F, -2.F}, {0.F, 0.F, 0.F, 1.F}, {2.F, 1.F, 0.5F}},
        [&](const ar::runtime::ScenePrepareView& view)
            -> std::expected<void, ar::runtime::StaticSceneError> {
            const auto* delta = view.delta;
            if (delta != nullptr && delta->upserts.empty() && delta->removed.empty() &&
                delta->localLights.has_value()) {
                sawLightOnlyDelta = true;
            }
            return {};
        }));
    CHECK(sawLightOnlyDelta);
    const auto movedSpotIt = std::find_if(
        session.input()->localLights.begin(),
        session.input()->localLights.end(),
        [](const ar::render::LocalLight& l) { return l.objectId == 21u; });
    REQUIRE(movedSpotIt != session.input()->localLights.end());
    CHECK(movedSpotIt->worldPosition[0] == Catch::Approx(3.F));
    CHECK(movedSpotIt->worldPosition[2] == Catch::Approx(-2.F));

    // Fill up to 64 lights (currently 2), then verify 65th is rejected cleanly.
    LocalLight filler{};
    filler.kind = LocalLightKind::Point;
    filler.intensity = 10.F;
    filler.range = 5.F;
    for (std::size_t i = session.input()->localLights.size(); i < kMaxLocalLights; ++i) {
        auto spawned = session.spawnLightNode(
            filler,
            "Filler " + std::to_string(i),
            Transform{{float(i), 1.F, 0.F}, {0, 0, 0, 1}, {1, 1, 1}});
        REQUIRE(spawned.has_value());
    }
    CHECK(session.input()->localLights.size() == kMaxLocalLights);
    const auto revAt64 = session.revision();
    CHECK_FALSE(session.spawnLightNode(filler, "Overflow", Transform{}).has_value());
    // Also cannot attach a 65th light onto parent node #20.
    ar::runtime::LightEditRequest overflowEdit{};
    overflowEdit.sceneGeneration = session.sceneGeneration();
    overflowEdit.objectId = 20u;
    overflowEdit.light = filler;
    CHECK_FALSE(session.updateNodeLight(overflowEdit).has_value());
    CHECK(session.input()->localLights.size() == kMaxLocalLights);
    CHECK(session.revision() == revAt64);
}

TEST_CASE(
    "StaticSceneSession spawnMeshNode does not stale an in-flight requestOpen",
    "[scene-hierarchy-and-migration]") {
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    ar::runtime::StaticSceneSession session(showroomDir / "assets", true);
    REQUIRE(session.open(showroomDir / "scene.json").has_value());
    const auto genBefore = session.sceneGeneration();

    REQUIRE(session.requestOpen(showroomDir / "scene.json").has_value());
    REQUIRE(session.hasPendingOpen());

    // Spawning a mesh node calls SceneAssetLoader::loadSingleMesh(); its pump must not
    // mark the in-flight requestOpen's subscriptions as Stale.
    auto spawned =
        session.spawnMeshNode("pillar.gltf", "SpawnDuringPendingOpen", ar::scene::Transform{});
    REQUIRE(spawned.has_value());
    REQUIRE(session.hasPendingOpen());

    bool opened = false;
    for (int i = 0; i < 500 && !opened; ++i) {
        auto polled = session.pollOpen();
        REQUIRE(polled.has_value());
        opened = *polled;
    }
    REQUIRE(opened);
    CHECK_FALSE(session.hasPendingOpen());
    CHECK(session.sceneGeneration() == genBefore + 1u);

    // Async mesh prefetch: non-blocking poll publishes node + undo snapshot on owner thread.
    const auto prefetchId = session.requestMeshPrefetch("pillar.gltf");
    REQUIRE(prefetchId.has_value());
    ar::runtime::SceneSubtreeSnapshot asyncUndo{};
    std::optional<ar::runtime::SceneNodeDetails> asyncSpawned;
    for (int i = 0; i < 500 && !asyncSpawned; ++i) {
        auto polled = session.pollSpawnMeshNode(
            *prefetchId,
            "AsyncPrefetched",
            ar::scene::Transform{},
            ar::scene::kNoParent,
            {},
            &asyncUndo);
        REQUIRE(polled.has_value());
        asyncSpawned = *polled;
    }
    REQUIRE(asyncSpawned.has_value());
    CHECK(asyncUndo.rootId == asyncSpawned->id);

    // Cancelling a prefetch prevents publication.
    const auto cancelledId = session.requestMeshPrefetch("pillar.gltf");
    REQUIRE(cancelledId.has_value());
    session.cancelMeshPrefetch(*cancelledId);
    const auto afterCancel =
        session.pollSpawnMeshNode(*cancelledId, "Cancelled", ar::scene::Transform{});
    CHECK_FALSE(afterCancel.has_value());

    // Switching scenes invalidates any in-flight prefetch from the previous generation.
    const auto staleId = session.requestMeshPrefetch("pillar.gltf");
    REQUIRE(staleId.has_value());
    const auto countBeforeSwitch = session.sceneOutline().nodes.size();
    REQUIRE(session.open(showroomDir / "scene.json").has_value());
    const auto afterSwitch =
        session.pollSpawnMeshNode(*staleId, "StaleAfterSwitch", ar::scene::Transform{});
    CHECK_FALSE(afterSwitch.has_value());
    CHECK(session.sceneOutline().nodes.size() <= countBeforeSwitch);
}

TEST_CASE(
    "N3 SceneAssetLoader 4-slot sliding window backfills while first asset is blocked, handles "
    "cache hits, rejects 5th cleanly, and isolates live prefetches",
    "[scene-hierarchy-and-migration][assets-static-gltf]") {
    using namespace ar::assets;
    using namespace ar::runtime::detail;

    auto makeDummyVersion = [](const fs::path& ref) {
        auto mesh = std::make_shared<MeshAsset>();
        mesh->id = AssetId{ref, AssetKind::Mesh};
        mesh->vertices = {
            StaticVertex{{0.F, 0.F, 0.F}, {0.F, 0.F}},
            StaticVertex{{1.F, 0.F, 0.F}, {1.F, 0.F}},
            StaticVertex{{0.F, 1.F, 0.F}, {0.F, 1.F}},
        };
        mesh->indices = {0u, 1u, 2u};
        mesh->normals = {{0.F, 0.F, 1.F}, {0.F, 0.F, 1.F}, {0.F, 0.F, 1.F}};
        mesh->tangents = {{1.F, 0.F, 0.F, 1.F}, {1.F, 0.F, 0.F, 1.F}, {1.F, 0.F, 0.F, 1.F}};
        auto material = std::make_shared<MaterialAsset>();
        material->id = AssetId{ref, AssetKind::Material};
        auto bundle = std::make_shared<MeshAssetBundle>();
        bundle->mesh = mesh;
        bundle->material = material;
        auto ver = std::make_shared<MeshAssetVersion>();
        ver->number = 1u;
        ver->assets = bundle;
        return ver;
    };

    class ControlledMeshClient final : public IMeshRequestClient {
    public:
        struct Entry {
            fs::path ref;
            AssetSubscriber subscriber{};
            AssetRequestState state = AssetRequestState::Pending;
            std::shared_ptr<const MeshAssetVersion> version;
            bool released = false;
        };

        std::map<std::uint32_t, Entry> entries;
        std::vector<fs::path> requestedOrder;
        std::set<fs::path> readyOnPump;
        std::set<fs::path> rejectRequest;
        std::set<fs::path> failOnPump;
        std::size_t activeCount = 0u;
        std::size_t peakInFlight = 0u;
        std::uint32_t nextIndex = 1u;

        std::expected<AssetRequestHandle, AssetError> requestMesh(
            const fs::path& reference, AssetSubscriber subscriber, AssetLoadPolicy) override {
            if (rejectRequest.contains(reference)) {
                return std::unexpected(
                    AssetError{AssetStage::Resolve, reference, "injected 5th asset rejection"});
            }
            const std::uint32_t idx = nextIndex++;
            const AssetRequestHandle h = AssetRequestHandle::make(idx, 1u);
            entries.emplace(
                idx, Entry{reference, subscriber, AssetRequestState::Pending, {}, false});
            requestedOrder.push_back(reference);
            ++activeCount;
            peakInFlight = std::max(peakInFlight, activeCount);
            return h;
        }

        std::size_t pump(AssetPublicationContext context) override {
            std::size_t terminal = 0u;
            for (auto& [idx, entry] : entries) {
                (void)idx;
                if (entry.released || entry.state != AssetRequestState::Pending) {
                    continue;
                }
                if (entry.subscriber.generation != 0u &&
                    entry.subscriber.generation != context.generation) {
                    entry.state = AssetRequestState::Stale;
                    ++terminal;
                    continue;
                }
                if (failOnPump.contains(entry.ref)) {
                    entry.state = AssetRequestState::Failed;
                    ++terminal;
                } else if (readyOnPump.contains(entry.ref)) {
                    entry.state = AssetRequestState::CpuReady;
                    entry.version = makeDummyVersion(entry.ref);
                    ++terminal;
                }
            }
            return terminal;
        }

        std::optional<AssetRequestSnapshot> snapshot(AssetRequestHandle handle) const override {
            const auto it = entries.find(handle.index());
            if (it == entries.end() || it->second.released) {
                return std::nullopt;
            }
            AssetRequestSnapshot snap{};
            snap.state = it->second.state;
            snap.reference = it->second.ref;
            snap.subscriber = it->second.subscriber;
            snap.meshVersion = it->second.version;
            if (snap.state == AssetRequestState::Failed) {
                snap.error = AssetError{AssetStage::Read, it->second.ref, "injected decode fail"};
            }
            return snap;
        }

        bool release(AssetRequestHandle handle) override {
            const auto it = entries.find(handle.index());
            if (it == entries.end() || it->second.released) {
                return false;
            }
            it->second.released = true;
            --activeCount;
            return true;
        }

        std::function<std::shared_ptr<const MeshAssetVersion>(const fs::path&)> makeDummyVersion;
    };

    const fs::path tempDir =
        testOutputRoot() /
        ("n3-sliding-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tempDir);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() {
            std::error_code ec;
            fs::remove_all(p, ec);
        }
    } cleanup{tempDir};

    auto writeFiveAssetScene = [&](const fs::path& path, const std::array<std::string, 5>& assets) {
        std::ofstream out(path, std::ios::binary);
        out << "{\n"
               "  \"version\": 2,\n"
               "  \"camera\": {\n"
               "    \"position\": [0, 1, 5],\n"
               "    \"orientation\": [0, 0, 0, 1],\n"
               "    \"fov_y\": 0.7853982,\n"
               "    \"near\": 0.1,\n"
               "    \"far\": 100.0\n"
               "  },\n"
               "  \"objects\": [\n";
        for (std::size_t i = 0; i < assets.size(); ++i) {
            out << "    {\"id\": " << (i + 1u) << ", \"name\": \"N" << (i + 1u)
                << "\", \"asset\": \"" << assets[i]
                << "\", \"position\": [0, 0, 0], \"rotation\": [0, 0, 0, 1], \"scale\": [1, 1, 1]}"
                << (i + 1u < assets.size() ? "," : "") << "\n";
        }
        out << "  ]\n}\n";
        REQUIRE(out.good());
    };

    const fs::path scene5 = tempDir / "five_assets.json";
    writeFiveAssetScene(scene5, {"a1.gltf", "a2.gltf", "a3.gltf", "a4.gltf", "a5.gltf"});

    SECTION("5 assets: #1 paused while #2-#4 finish -> #5 backfills immediately with peak <= 4") {
        auto client = std::make_unique<ControlledMeshClient>();
        client->makeDummyVersion = makeDummyVersion;
        auto* raw = client.get();
        auto loader = SceneAssetLoader::createWithClient(std::move(client));

        REQUIRE(loader->begin(scene5).has_value());
        CHECK(raw->requestedOrder.size() == 4u);
        CHECK(raw->activeCount == 4u);
        CHECK(raw->peakInFlight == 4u);

        // Hold a1.gltf Pending; allow a2, a3, a4 to complete.
        raw->readyOnPump.insert({"a2.gltf", "a3.gltf", "a4.gltf"});
        auto step1 = loader->takeReady();
        REQUIRE(step1.has_value());
        CHECK_FALSE(step1->has_value()); // Still waiting on a1 and a5.
        // a5.gltf MUST already have been scheduled while a1.gltf is still Pending!
        REQUIRE(raw->requestedOrder.size() == 5u);
        CHECK(raw->requestedOrder[4] == fs::path("a5.gltf"));
        CHECK(raw->activeCount == 2u); // Only a1 and a5 in flight.
        CHECK(raw->peakInFlight <= 4u);

        // Now complete a1 and a5 -> scene becomes ready with all 5 assets.
        raw->readyOnPump.insert({"a1.gltf", "a5.gltf"});
        auto step2 = loader->takeReady();
        REQUIRE(step2.has_value());
        REQUIRE(step2->has_value());
        CHECK((*step2)->meshes.size() == 5u);
        CHECK(raw->activeCount == 0u);
        CHECK(raw->peakInFlight <= 4u);
    }

    SECTION("cache hit on 5th asset harvests in same takeReady while #1 remains Pending") {
        auto client = std::make_unique<ControlledMeshClient>();
        client->makeDummyVersion = makeDummyVersion;
        auto* raw = client.get();
        auto loader = SceneAssetLoader::createWithClient(std::move(client));

        REQUIRE(loader->begin(scene5).has_value());
        // a2, a3, a4 complete AND a5 is already cached (ready immediately upon first pump).
        raw->readyOnPump.insert({"a2.gltf", "a3.gltf", "a4.gltf", "a5.gltf"});
        auto step1 = loader->takeReady();
        REQUIRE(step1.has_value());
        CHECK_FALSE(step1->has_value()); // Only a1 remains Pending.
        CHECK(raw->requestedOrder.size() == 5u);
        CHECK(raw->activeCount == 1u); // a5 was already harvested and released in the same call!
        CHECK(raw->peakInFlight <= 4u);
    }

    SECTION("5th asset rejection cancels paused #1 cleanly without leaving a half candidate") {
        auto client = std::make_unique<ControlledMeshClient>();
        client->makeDummyVersion = makeDummyVersion;
        auto* raw = client.get();
        auto loader = SceneAssetLoader::createWithClient(std::move(client));

        REQUIRE(loader->begin(scene5).has_value());
        raw->readyOnPump.insert({"a2.gltf", "a3.gltf", "a4.gltf"});
        raw->rejectRequest.insert("a5.gltf");

        auto failed = loader->takeReady();
        REQUIRE_FALSE(failed.has_value());
        CHECK_FALSE(loader->pending());
        CHECK(raw->activeCount == 0u);
    }

    SECTION(
        "candidate open does not cancel live scene mesh prefetches and mid-flight cancel "
        "releases all handles") {
        auto client = std::make_unique<ControlledMeshClient>();
        client->makeDummyVersion = makeDummyVersion;
        auto* raw = client.get();
        auto loader = SceneAssetLoader::createWithClient(std::move(client));

        // Start a live-scene mesh prefetch (scene generation 1).
        auto prefetchId = loader->beginMeshPrefetch("live_prop.gltf", 1u);
        REQUIRE(prefetchId.has_value());
        CHECK(loader->hasPendingMeshPrefetches());
        CHECK(raw->activeCount == 1u);

        // Starting a candidate scene open must NOT cancel the live scene's prefetch.
        REQUIRE(loader->begin(scene5).has_value());
        CHECK(loader->hasPendingMeshPrefetches());
        CHECK(raw->activeCount == 5u); // 1 live prefetch + 4 scene candidate slots.

        // Even if the candidate scene fails, the live scene's prefetch remains active and ready.
        raw->failOnPump.insert("a2.gltf");
        auto candidateFail = loader->takeReady();
        CHECK_FALSE(candidateFail.has_value());
        CHECK_FALSE(loader->pending());
        CHECK(loader->hasPendingMeshPrefetches());
        CHECK(raw->activeCount == 1u);

        raw->readyOnPump.insert("live_prop.gltf");
        const auto polled = loader->pollMeshPrefetch(*prefetchId, 1u);
        CHECK(polled.state == SceneAssetLoader::MeshPrefetchState::Ready);
        CHECK(raw->activeCount == 0u);

        // Mid-flight cancel releases all remaining candidate + prefetch handles.
        REQUIRE(loader->begin(scene5).has_value());
        auto p2 = loader->beginMeshPrefetch("prop2.gltf", 1u);
        REQUIRE(p2.has_value());
        CHECK(raw->activeCount == 5u);
        loader->cancel();
        CHECK_FALSE(loader->pending());
        CHECK_FALSE(loader->hasPendingMeshPrefetches());
        CHECK(raw->activeCount == 0u);
    }
}

TEST_CASE(
    "N4 scene publication preserves scene A on rejection, leaves zero dirty residue after "
    "rollback, retries once, and preserves error category/origin",
    "[scene-hierarchy-and-migration][scene-static-roundtrip]") {
    const fs::path showroomDir(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path showroomScene = showroomDir / "scene.json";
    const fs::path showroomAssets = showroomDir / "assets";

    SECTION(
        "rejected incremental edits leave zero lingering dirty nodes and retry publishes once") {
        ar::runtime::StaticSceneSession session(showroomAssets, true);
        REQUIRE(session.open(showroomScene).has_value());
        const auto genBefore = session.sceneGeneration();
        const auto revBefore = session.revision();
        const auto contentRevBefore = session.contentRevision();
        const auto node3Before = session.findSceneNode(3u);
        const auto node4Before = session.findSceneNode(4u);
        REQUIRE(node3Before.has_value());
        REQUIRE(node4Before.has_value());

        auto rejectPrepare = [](const ar::runtime::ScenePrepareView&)
            -> std::expected<void, ar::runtime::StaticSceneError> {
            return std::unexpected(
                ar::runtime::StaticSceneError{
                    ar::runtime::StaticSceneStage::Asset, {}, "injected gpu prepare failure"});
        };

        // 1. Reject transform edit on node 3.
        ar::scene::Transform moved = {
            {node3Before->position[0] + 5.F, node3Before->position[1], node3Before->position[2]},
            node3Before->rotation,
            node3Before->scale};
        CHECK_FALSE(session.setNodeTransform(3u, moved, rejectPrepare).has_value());
        CHECK(session.sceneGeneration() == genBefore);
        CHECK(session.revision() == revBefore);
        CHECK(session.contentRevision() == contentRevBefore);
        CHECK(session.findSceneNode(3u)->position == node3Before->position);

        // 2. Reject visibility edit on node 3.
        CHECK_FALSE(session.setNodeVisibility(3u, false, false, rejectPrepare).has_value());
        CHECK(session.revision() == revBefore);
        CHECK(session.findSceneNode(3u)->visible == node3Before->visible);

        // 3. Reject reparent edit on node 3 -> authoritative scene restored, dirty batch retained
        // for retry per §4.2 contract.
        CHECK_FALSE(
            session.setNodeParent(3u, 4u, ar::scene::ReparentMode::KeepLocal, rejectPrepare, moved)
                .has_value());
        CHECK(session.revision() == revBefore);
        CHECK(session.findSceneNode(3u)->parentId == node3Before->parentId);
        CHECK(session.findSceneNode(3u)->position == node3Before->position);
        REQUIRE(session.scene()->prepareChanges().has_value());
        CHECK_FALSE(session.scene()->prepareChanges()->entries().empty());

        // 4. Retrying the previously rejected edit on node 3 publishes exactly once and clears the
        // change batch.
        int prepareCalls = 0;
        REQUIRE(session
                    .setNodeTransform(
                        3u,
                        moved,
                        [&](const ar::runtime::ScenePrepareView& view)
                            -> std::expected<void, ar::runtime::StaticSceneError> {
                            ++prepareCalls;
                            REQUIRE(view.delta != nullptr);
                            CHECK(view.delta->upserts.size() == 1u);
                            CHECK(view.delta->upserts[0].objectId == 3u);
                            return {};
                        })
                    .has_value());
        CHECK(prepareCalls == 1);
        CHECK(session.findSceneNode(3u)->position == moved.position);
        CHECK(session.revision() == revBefore + 1u);
        REQUIRE(session.scene()->prepareChanges().has_value());
        CHECK(session.scene()->prepareChanges()->entries().empty());
    }

    SECTION(
        "SceneCoordinator preserves scene A and original render ErrorCategory/origin on "
        "rejected open and edit") {
        auto jobs = ar::core::JobSystem::create(ar::core::JobSystemConfig{0u, 32u, "n4-test"});
        REQUIRE(jobs.has_value());
        ar::runtime::detail::SceneCoordinator coordinator;
        coordinator.initialize(showroomAssets, true, jobs->get());

        auto okPrepare =
            [](const ar::render::StaticRenderInput& input,
               const ar::render::StaticSceneDelta*,
               bool,
               bool) -> std::expected<ar::runtime::detail::ScenePublication, ar::core::Error> {
            ar::runtime::detail::ScenePublication pub{};
            pub.camera = input.camera;
            pub.instanceCount = static_cast<std::uint32_t>(input.draws.size());
            return pub;
        };

        REQUIRE(coordinator.requestOpen(showroomScene, false).has_value());
        auto opened = coordinator.pollOpen(okPrepare);
        REQUIRE(opened.has_value());
        REQUIRE(*opened);
        const auto genA = coordinator.generation();
        const auto contentRevA = coordinator.contentRevision();
        const auto camA = coordinator.published().camera;
        const auto countA = coordinator.published().instanceCount;

        // Candidate B rejected with an explicit Vulkan OutOfMemory error -> preserve scene A and
        // original error category/stage/origin intact.
        auto oomPrepare =
            [](const ar::render::StaticRenderInput&,
               const ar::render::StaticSceneDelta*,
               bool,
               bool) -> std::expected<ar::runtime::detail::ScenePublication, ar::core::Error> {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InitializationFailed,
                    ar::core::ErrorStage::Capability,
                    "injected device OOM",
                    ar::core::ErrorOrigin{"vulkan", -2}});
        };

        REQUIRE(coordinator.requestOpen(showroomScene, false).has_value());
        auto rejectedOpen = coordinator.pollOpen(oomPrepare);
        REQUIRE_FALSE(rejectedOpen.has_value());
        CHECK(rejectedOpen.error().category == ar::core::ErrorCategory::InitializationFailed);
        CHECK(rejectedOpen.error().stage == ar::core::ErrorStage::Capability);
        REQUIRE(rejectedOpen.error().origin.has_value());
        CHECK(rejectedOpen.error().origin->domain == "vulkan");
        CHECK(rejectedOpen.error().origin->code == -2);

        // Scene A remains completely intact.
        CHECK(coordinator.generation() == genA);
        CHECK(coordinator.contentRevision() == contentRevA);
        CHECK(coordinator.published().camera == camA);
        CHECK(coordinator.published().instanceCount == countA);

        // Incremental edit rejection also preserves original error category/origin.
        ar::runtime::TransformEditRequest req{};
        req.sceneGeneration = genA;
        req.objectId = 3u;
        req.position = {9.F, 0.F, 0.F};
        req.rotation = {0.F, 0.F, 0.F, 1.F};
        req.scale = {1.F, 1.F, 1.F};
        auto rejectedEdit = coordinator.updateTransform(req, oomPrepare);
        REQUIRE_FALSE(rejectedEdit.has_value());
        CHECK(rejectedEdit.error().category == ar::core::ErrorCategory::InitializationFailed);
        REQUIRE(rejectedEdit.error().origin.has_value());
        CHECK(rejectedEdit.error().origin->code == -2);
        CHECK(coordinator.generation() == genA);
        CHECK(coordinator.contentRevision() == contentRevA);

        // Clean retry publishes once.
        auto retried = coordinator.updateTransform(req, okPrepare);
        REQUIRE(retried.has_value());
        CHECK(retried->position == req.position);
        CHECK(coordinator.contentRevision() == contentRevA + 1u);

        coordinator.closeAssetRequests();
    }

    SECTION(
        "StaticSceneSession separates cancelOpen, scene-switch prefetch cancellation, and full "
        "shutdown") {
        auto jobs = ar::core::JobSystem::create(ar::core::JobSystemConfig{0u, 32u, "n3-cancel"});
        REQUIRE(jobs.has_value());
        ar::runtime::StaticSceneSession session(showroomAssets, true, jobs->get());
        REQUIRE(session.open(showroomScene).has_value());
        REQUIRE(session.scene() != nullptr);

        // Pick a real mesh asset reference already present in the showroom scene.
        std::filesystem::path meshAsset;
        for (const auto& node : session.scene()->nodes()) {
            if (node.mesh.has_value()) {
                meshAsset = node.mesh->asset;
                break;
            }
        }
        REQUIRE_FALSE(meshAsset.empty());
        const ar::scene::Transform spawnXform{
            {1.F, 2.F, 3.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}};

        // 1. Opening candidate B and cancelling it must NOT cancel live scene A's mesh prefetch.
        auto prefetchA1 = session.requestMeshPrefetch(meshAsset);
        REQUIRE(prefetchA1.has_value());
        REQUIRE(session.requestOpen(showroomScene).has_value());
        REQUIRE(session.hasPendingOpen());
        session.cancelOpen();
        CHECK_FALSE(session.hasPendingOpen());

        auto spawnedA1 =
            session.pollSpawnMeshNode(*prefetchA1, "AfterCancelCandidateB", spawnXform);
        REQUIRE(spawnedA1.has_value());
        REQUIRE(spawnedA1->has_value());
        CHECK((*spawnedA1)->name == "AfterCancelCandidateB");

        // 2. Calling cancelOpen() with no pending candidate must NOT affect active scene prefetch.
        auto prefetchA2 = session.requestMeshPrefetch(meshAsset);
        REQUIRE(prefetchA2.has_value());
        CHECK_FALSE(session.hasPendingOpen());
        session.cancelOpen();

        auto spawnedA2 = session.pollSpawnMeshNode(*prefetchA2, "AfterNoOpCancelOpen", spawnXform);
        REQUIRE(spawnedA2.has_value());
        REQUIRE(spawnedA2->has_value());
        CHECK((*spawnedA2)->name == "AfterNoOpCancelOpen");

        // 3. Successful scene switch cancels old-generation prefetches and never publishes to B.
        const auto genA = session.sceneGeneration();
        auto stalePrefetch = session.requestMeshPrefetch(meshAsset);
        REQUIRE(stalePrefetch.has_value());
        REQUIRE(session.requestOpen(showroomScene).has_value());
        auto switched = session.pollOpen();
        REQUIRE(switched.has_value());
        REQUIRE(*switched);
        CHECK(session.sceneGeneration() == genA + 1u);
        const std::size_t nodeCountB = session.scene()->nodes().size();

        auto staleSpawn = session.pollSpawnMeshNode(*stalePrefetch, "MustNotLeakToB", spawnXform);
        CHECK_FALSE(staleSpawn.has_value());
        CHECK(session.scene()->nodes().size() == nodeCountB);

        // 4. Full shutdown (closeAssetRequests) cleans up both pending open and active prefetches.
        auto prefetchB = session.requestMeshPrefetch(meshAsset);
        REQUIRE(prefetchB.has_value());
        REQUIRE(session.requestOpen(showroomScene).has_value());
        REQUIRE(session.hasPendingOpen());

        session.closeAssetRequests();
        CHECK_FALSE(session.hasPendingOpen());
        CHECK_FALSE(session.pollSpawnMeshNode(*prefetchB, "AfterClose", spawnXform).has_value());
        CHECK_FALSE(session.requestOpen(showroomScene).has_value());
        CHECK_FALSE(session.requestMeshPrefetch(meshAsset).has_value());
    }

    SECTION(
        "F1 SceneEditTransaction preserves unrelated pending changes across rename, failed light "
        "edit rollback, and subtree removal") {
        auto jobs = ar::core::JobSystem::create(ar::core::JobSystemConfig{0u, 32u, "f1-tx"});
        REQUIRE(jobs.has_value());
        ar::runtime::StaticSceneSession session(showroomAssets, true, jobs->get());
        REQUIRE(session.open(showroomScene).has_value());
        REQUIRE(session.scene() != nullptr);

        // Find two distinct nodes in showroom (nodeA for rejected transform, nodeB for rename).
        const auto nodes = session.scene()->nodes();
        REQUIRE(nodes.size() >= 2u);
        const std::uint64_t nodeA = nodes[0].id;
        const std::uint64_t nodeB = nodes[1].id;

        // Spawn two independent light nodes: nodeC (failed light edit rollback) and nodeD
        // (removed).
        ar::scene::LocalLight ptLight{};
        ptLight.kind = ar::scene::LocalLightKind::Point;
        ptLight.intensity = 20.F;
        ptLight.range = 6.F;
        const auto spawnedC = session.spawnLightNode(ptLight, "TxLightC", {});
        REQUIRE(spawnedC.has_value());
        const std::uint64_t nodeC = spawnedC->id;
        const auto spawnedD = session.spawnLightNode(ptLight, "TxLightD", {});
        REQUIRE(spawnedD.has_value());
        const std::uint64_t nodeD = spawnedD->id;

        const auto rejectPrepare = [](const ar::runtime::ScenePrepareView&)
            -> std::expected<void, ar::runtime::StaticSceneError> {
            return std::unexpected(
                ar::runtime::StaticSceneError{
                    ar::runtime::StaticSceneStage::Validate, {}, "injected render prepare reject"});
        };

        // 1. Clean rename when no pending changes exist acknowledges cleanly.
        REQUIRE(session.renameNode(nodeB, "CleanRenameFirst").has_value());
        const auto batchAfterCleanRename = session.scene()->prepareChanges();
        REQUIRE(batchAfterCleanRename.has_value());
        CHECK(batchAfterCleanRename->entries().empty());

        // 2. Transform edit on nodeA fails during PrepareRender and rolls back authoritative state
        //    while leaving nodeA's unacknowledged dirty change for retry (N4 contract).
        ar::scene::Transform movedA = session.scene()->findNode(nodeA)->localTransform;
        movedA.position[0] += 2.5F;
        REQUIRE_FALSE(session.setNodeTransform(nodeA, movedA, rejectPrepare).has_value());
        const auto hasPendingNodeA = [&]() {
            const auto batch = session.scene()->prepareChanges();
            if (!batch) {
                return false;
            }
            return std::ranges::any_of(batch->entries(), [&](const ar::scene::SceneChange& e) {
                return e.node.id == nodeA && e.flags != ar::scene::SceneChangeFlags::Name;
            });
        };
        REQUIRE(hasPendingNodeA());

        // 3. Subsequent rename on nodeB must NOT clear nodeA's pending change.
        REQUIRE(session.renameNode(nodeB, "RenamedWhileAPending").has_value());
        CHECK(hasPendingNodeA());

        // 4. Subsequent failed light edit rollback on nodeC must NOT clear nodeA's pending change.
        ar::runtime::LightEditRequest lightReq{};
        lightReq.sceneGeneration = session.sceneGeneration();
        lightReq.objectId = nodeC;
        ar::scene::LocalLight brighter = ptLight;
        brighter.intensity = 90.F;
        lightReq.light = brighter;
        REQUIRE_FALSE(session.updateNodeLight(lightReq, rejectPrepare).has_value());
        CHECK(session.findSceneNode(nodeC)->light->intensity == Catch::Approx(20.F));
        CHECK(hasPendingNodeA());

        // 5. Subsequent subtree removal of nodeD must NOT clear nodeA's pending change.
        REQUIRE(session.removeNode(nodeD).has_value());
        CHECK_FALSE(session.findSceneNode(nodeD).has_value());
        CHECK(hasPendingNodeA());

        // 6. Retrying nodeA transform succeeds and acknowledges cleanly.
        REQUIRE(session.setNodeTransform(nodeA, movedA).has_value());
        CHECK(session.findSceneNode(nodeA)->position == movedA.position);
        const auto batchAfterRetry = session.scene()->prepareChanges();
        REQUIRE(batchAfterRetry.has_value());
        CHECK(batchAfterRetry->entries().empty());

        // 7. RestoreShared rollback preserves the orphaned override material intact without
        //    re-allocating during rollback; retrying RestoreShared succeeds cleanly.
        const auto matBefore = session.findNodeMaterial(nodeA);
        REQUIRE(matBefore.has_value());
        ar::runtime::MaterialEditRequest ovReq{};
        ovReq.sceneGeneration = session.sceneGeneration();
        ovReq.objectId = nodeA;
        ovReq.expectedMaterialId = matBefore->materialId;
        ovReq.scope = ar::runtime::MaterialEditScope::InstanceOverride;
        ovReq.parameters = matBefore->parameters;
        ovReq.parameters.baseColorFactor = {0.2F, 0.8F, 0.3F, 1.0F};
        const auto overridden = session.updateNodeMaterial(ovReq);
        REQUIRE(overridden.has_value());
        REQUIRE(overridden->isInstanceOverride);
        const std::uint32_t overrideMatId = overridden->materialId;

        ar::runtime::MaterialEditRequest restoreReq{};
        restoreReq.sceneGeneration = session.sceneGeneration();
        restoreReq.objectId = nodeA;
        restoreReq.expectedMaterialId = overrideMatId;
        restoreReq.scope = ar::runtime::MaterialEditScope::RestoreShared;
        REQUIRE_FALSE(session.updateNodeMaterial(restoreReq, rejectPrepare).has_value());
        const auto afterFailedRestore = session.findNodeMaterial(nodeA);
        REQUIRE(afterFailedRestore.has_value());
        CHECK(afterFailedRestore->isInstanceOverride);
        CHECK(afterFailedRestore->materialId == overrideMatId);
        CHECK(afterFailedRestore->parameters.baseColorFactor[1] == Catch::Approx(0.8F));

        const auto restoredOk = session.updateNodeMaterial(restoreReq);
        REQUIRE(restoredOk.has_value());
        CHECK_FALSE(restoredOk->isInstanceOverride);

        // 8. Throwing PrepareRender during duplicateNode unwinds via EditTransaction without
        //    leaking the duplicate node or override material bindings.
        const std::size_t nodeCountBeforeDup = session.scene()->nodes().size();
        const auto throwPrepare = [](const ar::runtime::ScenePrepareView&)
            -> std::expected<void, ar::runtime::StaticSceneError> {
            throw std::runtime_error("injected prepare exception");
        };
        bool caught = false;
        try {
            static_cast<void>(session.duplicateNode(nodeA, throwPrepare));
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught);
        CHECK(session.scene()->nodes().size() == nodeCountBeforeDup);

        // 9. Failed restoreSubtreeSnapshot leaves zero leaked nodes.
        const auto snap = session.captureSubtreeSnapshot(nodeB);
        REQUIRE(snap.has_value());
        REQUIRE(session.removeNode(nodeB).has_value());
        const std::size_t countAfterRemove = session.scene()->nodes().size();
        REQUIRE_FALSE(session.restoreSubtreeSnapshot(*snap, rejectPrepare).has_value());
        CHECK(session.scene()->nodes().size() == countAfterRemove);
        CHECK_FALSE(session.findSceneNode(nodeB).has_value());
        REQUIRE(session.restoreSubtreeSnapshot(*snap).has_value());
        CHECK(session.findSceneNode(nodeB).has_value());
    }
}
