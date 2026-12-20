#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "editor/core/CommandService.h"
#include "editor/core/DocumentService.h"
#include "editor/core/EditorFrameTypes.h"
#include "editor/core/ViewportNavigation.h"
#include "editor/core/commands/MaterialCommands.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "editor/core/commands/TransformCommands.h"
#include "render/lighting/DirectionalShadow.h"

#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace ar::app;

template <class T>
concept CanDeleteNode = requires(T& edits) { edits.removeNode(1u); };
template <class T>
concept CanEditMaterial = requires(T& edits, const ar::runtime::MaterialEditRequest& request) {
    edits.updateNodeMaterial(request);
};
static_assert(
    CanDeleteNode<IHierarchyEdits> && !CanDeleteNode<IMaterialEdits> &&
    !CanDeleteNode<INodeEdits> && !CanDeleteNode<ISceneQueries>);
static_assert(
    CanEditMaterial<IMaterialEdits> && !CanEditMaterial<IHierarchyEdits> &&
    !CanEditMaterial<INodeEdits> && !CanEditMaterial<ISceneQueries>);

template <class View>
concept HasMaterialAccess = requires(View& v) { v.materials; };
template <class View>
concept HasNodeAccess = requires(View& v) { v.nodes; };
template <class View>
concept HasHierarchyAccess = requires(View& v) { v.hierarchy; };
template <class View>
concept HasLightingAccess = requires(View& v) { v.lighting; };

static_assert(
    HasMaterialAccess<MaterialCommandView> && !HasNodeAccess<MaterialCommandView> &&
    !HasHierarchyAccess<MaterialCommandView> && !HasLightingAccess<MaterialCommandView>);
static_assert(
    HasNodeAccess<NodeCommandView> && !HasMaterialAccess<NodeCommandView> &&
    !HasHierarchyAccess<NodeCommandView> && !HasLightingAccess<NodeCommandView>);
static_assert(
    HasHierarchyAccess<HierarchyCommandView> && !HasMaterialAccess<HierarchyCommandView> &&
    !HasNodeAccess<HierarchyCommandView> && !HasLightingAccess<HierarchyCommandView>);
static_assert(
    HasLightingAccess<LightingCommandView> && !HasMaterialAccess<LightingCommandView> &&
    !HasNodeAccess<LightingCommandView> && !HasHierarchyAccess<LightingCommandView>);

class InMemoryCommandBackend final : public ICommandBackend {
public:
    std::uint64_t generation = 1u;
    bool failNextTransform = false;
    bool failNextRename = false;
    bool failNextDirectionalLight = false;
    std::uint64_t nextSpawnId = 1000u;
    ar::render::DirectionalLight directionalLight = ar::render::defaultDirectionalLight();
    std::optional<ar::render::DirectionalLight> directionalLightOverride;
    std::unordered_map<std::uint64_t, ar::runtime::SceneNodeDetails> nodes;
    std::unordered_map<std::uint64_t, ar::runtime::MaterialSnapshot> materials;

    std::uint64_t activeSceneGeneration() const noexcept override {
        return generation;
    }

    std::optional<ar::render::DirectionalLight> activeDirectionalLight() const noexcept override {
        return directionalLight;
    }

    std::optional<ar::render::DirectionalLight>
    sceneDirectionalLightOverride() const noexcept override {
        return directionalLightOverride;
    }

    std::expected<void, ar::core::Error>
    setDirectionalLight(const ar::render::DirectionalLight& light) override {
        return setDirectionalLightOverride(light);
    }

    std::expected<void, ar::core::Error>
    setDirectionalLightOverride(const std::optional<ar::render::DirectionalLight>& light) override {
        if (failNextDirectionalLight) {
            failNextDirectionalLight = false;
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "injected directional light failure",
                    std::nullopt});
        }
        if (!light.has_value()) {
            directionalLightOverride.reset();
            directionalLight = ar::render::defaultDirectionalLight();
            return {};
        }
        const float lenSq = light->direction[0] * light->direction[0] +
                            light->direction[1] * light->direction[1] +
                            light->direction[2] * light->direction[2];
        if (!(lenSq > 0.0F) || !(light->intensity >= 0.0F)) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "directional light direction must be non-zero",
                    std::nullopt});
        }
        directionalLightOverride = *light;
        directionalLight = *light;
        return {};
    }

    std::optional<ar::runtime::SceneNodeDetails>
    findSceneNode(std::uint64_t objectId) const override {
        if (const auto it = nodes.find(objectId); it != nodes.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    std::optional<ar::runtime::MaterialSnapshot>
    findNodeMaterial(std::uint64_t objectId) const override {
        if (const auto it = materials.find(objectId); it != materials.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    std::expected<ar::runtime::MaterialSnapshot, ar::core::Error>
    updateNodeMaterial(const ar::runtime::MaterialEditRequest& request) override {
        auto it = materials.find(request.objectId);
        if (it == materials.end()) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "missing material",
                    std::nullopt});
        }
        it->second.parameters = request.parameters;
        it->second.isInstanceOverride =
            request.scope == ar::runtime::MaterialEditScope::InstanceOverride;
        if (request.scope == ar::runtime::MaterialEditScope::RestoreShared) {
            it->second.materialId = 1;
        } else if (it->second.isInstanceOverride) {
            it->second.materialId = 2;
        }
        return it->second;
    }

    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    updateNodeLight(const ar::runtime::LightEditRequest& request) override {
        auto it = nodes.find(request.objectId);
        if (it == nodes.end()) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "missing node",
                    std::nullopt});
        }
        it->second.light = request.light;
        return it->second;
    }

    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    updateNodeTransform(const ar::runtime::TransformEditRequest& request) override {
        if (failNextTransform) {
            failNextTransform = false;
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "injected transform failure",
                    std::nullopt});
        }
        auto it = nodes.find(request.objectId);
        if (it == nodes.end()) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "missing node",
                    std::nullopt});
        }
        it->second.position = request.position;
        it->second.rotation = request.rotation;
        it->second.scale = request.scale;
        return it->second;
    }

    std::expected<void, ar::core::Error>
    setNodeVisibility(std::uint64_t objectId, bool visible, bool castShadows) override {
        auto it = nodes.find(objectId);
        if (it == nodes.end()) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "missing node",
                    std::nullopt});
        }
        it->second.visible = visible;
        it->second.castShadows = castShadows;
        return {};
    }

    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    renameNode(std::uint64_t objectId, std::string_view name) override {
        if (failNextRename) {
            failNextRename = false;
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "injected rename failure",
                    std::nullopt});
        }
        auto it = nodes.find(objectId);
        if (it == nodes.end()) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "missing node",
                    std::nullopt});
        }
        it->second.name = std::string(name);
        return it->second;
    }

    std::expected<void, ar::core::Error> setNodeParent(
        std::uint64_t objectId,
        std::uint64_t parentId,
        ar::scene::ReparentMode,
        std::optional<ar::scene::Transform> localTransform = std::nullopt) override {
        auto it = nodes.find(objectId);
        if (it == nodes.end()) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "missing node",
                    std::nullopt});
        }
        if (localTransform) {
            if (failNextTransform) {
                failNextTransform = false;
                return std::unexpected(
                    ar::core::Error{
                        ar::core::ErrorCategory::OutputFailed,
                        ar::core::ErrorStage::Output,
                        "injected reparent publication failure",
                        std::nullopt});
            }
            it->second.position = localTransform->position;
            it->second.rotation = localTransform->rotation;
            it->second.scale = localTransform->scale;
        }
        it->second.parentId = parentId;
        return {};
    }

    std::expected<std::optional<ar::runtime::SceneNodeDetails>, ar::core::Error> pollMeshSpawn(
        std::uint64_t&,
        const std::filesystem::path&,
        std::string_view,
        const ar::scene::Transform&,
        ar::runtime::SceneSubtreeSnapshot* = nullptr) override {
        return std::unexpected(
            ar::core::Error{
                ar::core::ErrorCategory::InvalidState,
                ar::core::ErrorStage::Validation,
                "not implemented in stub",
                std::nullopt});
    }

    void cancelMeshSpawn(std::uint64_t) override {}
    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error> spawnLightNode(
        const ar::scene::LocalLight& light,
        std::string_view name,
        const ar::scene::Transform& transform,
        std::uint64_t parentId = ar::scene::kNoParent,
        ar::runtime::SceneSubtreeSnapshot* undoSnapshot = nullptr) override {
        ar::runtime::SceneNodeDetails created{};
        created.sceneGeneration = generation;
        created.id = nextSpawnId++;
        created.parentId = parentId;
        created.name = std::string(name);
        created.position = transform.position;
        created.rotation = transform.rotation;
        created.scale = transform.scale;
        created.light = light;
        nodes[created.id] = created;
        if (undoSnapshot != nullptr) {
            ar::runtime::SceneSubtreeSnapshot snap{};
            snap.sceneGeneration = generation;
            snap.rootId = created.id;
            ar::scene::SceneNode sn{};
            sn.id = created.id;
            sn.parentId = parentId;
            sn.name = created.name;
            sn.localTransform = transform;
            sn.light = light;
            snap.nodes.push_back(std::move(sn));
            *undoSnapshot = std::move(snap);
        }
        return created;
    }

    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    duplicateNode(std::uint64_t, ar::runtime::SceneSubtreeSnapshot* = nullptr) override {
        return std::unexpected(
            ar::core::Error{
                ar::core::ErrorCategory::InvalidState,
                ar::core::ErrorStage::Validation,
                "not implemented in stub",
                std::nullopt});
    }

    std::expected<void, ar::core::Error> removeNode(std::uint64_t objectId) override {
        if (nodes.erase(objectId) == 0u) {
            return std::unexpected(
                ar::core::Error{
                    ar::core::ErrorCategory::InvalidArguments,
                    ar::core::ErrorStage::Validation,
                    "missing node",
                    std::nullopt});
        }
        return {};
    }

    std::optional<ar::runtime::SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t) const override {
        return std::nullopt;
    }

    std::expected<ar::runtime::SceneNodeDetails, ar::core::Error>
    restoreSubtreeSnapshot(const ar::runtime::SceneSubtreeSnapshot& snapshot) override {
        ar::runtime::SceneNodeDetails root{};
        root.sceneGeneration = generation;
        root.id = snapshot.rootId;
        if (!snapshot.nodes.empty()) {
            const auto& sn = snapshot.nodes.front();
            root.parentId = sn.parentId;
            root.name = sn.name;
            root.position = sn.localTransform.position;
            root.rotation = sn.localTransform.rotation;
            root.scale = sn.localTransform.scale;
            root.light = sn.light;
        }
        nodes[root.id] = root;
        return root;
    }
};

} // namespace

TEST_CASE(
    "CommandService executes deferred commands, merges previews, rolls back compound failures, and "
    "isolates scene generations",
    "[editor-material-transactions][editor][command-service]") {
    InMemoryCommandBackend backend{};
    ar::runtime::SceneNodeDetails nodeA{};
    nodeA.sceneGeneration = 1u;
    nodeA.id = 10u;
    nodeA.name = "Hero";
    nodeA.position = {0.F, 0.F, 0.F};
    nodeA.rotation = {0.F, 0.F, 0.F, 1.F};
    nodeA.scale = {1.F, 1.F, 1.F};
    backend.nodes[10u] = nodeA;

    EditorSelection selection{1u, 10u};
    CommandEnv env{backend, selection, {}};
    CommandService service{};

    SECTION("Deferred flush, undo/redo round-trip, and failure preserves cursor") {
        service.enqueue(std::make_unique<RenameNodeCmd>(1u, 10u, "Hero", "GoldKnot"));
        REQUIRE_FALSE(service.canUndo());
        const auto res1 = service.flush(env);
        CHECK_FALSE(res1.anyFailed);
        CHECK(res1.executedCount == 1u);
        CHECK(backend.nodes[10u].name == "GoldKnot");
        CHECK(service.canUndo());
        CHECK(service.isDirty());

        // Inject failure on undo: cursor must not move backward.
        backend.failNextRename = true;
        service.requestUndo();
        const auto failUndo = service.flush(env);
        CHECK(failUndo.anyFailed);
        CHECK(service.undoCount() == 1u);
        CHECK(backend.nodes[10u].name == "GoldKnot");

        // Retry undo cleanly.
        service.requestUndo();
        const auto okUndo = service.flush(env);
        CHECK_FALSE(okUndo.anyFailed);
        CHECK(backend.nodes[10u].name == "Hero");
        CHECK_FALSE(service.isDirty());

        // Redo restores GoldKnot, then save clears dirty.
        service.requestRedo();
        static_cast<void>(service.flush(env));
        CHECK(backend.nodes[10u].name == "GoldKnot");
        service.onSaveResult(true);
        CHECK_FALSE(service.isDirty());
    }

    SECTION("Continuous preview coalesces into single undo step and Esc cancels cleanly") {
        const ar::scene::Transform initial{{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}};
        const ar::scene::Transform mid{{1.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}};
        const ar::scene::Transform finalT{{3.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}};

        auto makePreview = [&](const ar::scene::Transform& target) {
            PreviewTransaction tx{};
            tx.key = "drag_10";
            tx.sceneGeneration = 1u;
            tx.applyLatest = [target](CommandEnv& e) -> std::expected<void, ar::core::Error> {
                auto r = e.nodes.updateNodeTransform(
                    {1u, 10u, target.position, target.rotation, target.scale});
                if (!r) {
                    return std::unexpected(r.error());
                }
                return {};
            };
            tx.revertToInitial = [initial](CommandEnv& e) -> std::expected<void, ar::core::Error> {
                auto r = e.nodes.updateNodeTransform(
                    {1u, 10u, initial.position, initial.rotation, initial.scale});
                if (!r) {
                    return std::unexpected(r.error());
                }
                return {};
            };
            tx.buildCommitCommand = [initial, target]() {
                return std::make_unique<TransformEditCmd>(1u, 10u, initial, target);
            };
            return tx;
        };

        service.updatePreview(makePreview(mid));
        static_cast<void>(service.flush(env));
        CHECK(backend.nodes[10u].position[0] == 1.F);
        CHECK(service.undoCount() == 0u);

        service.updatePreview(makePreview(finalT));
        service.requestCommitPreview();
        static_cast<void>(service.flush(env));
        CHECK(backend.nodes[10u].position[0] == 3.F);
        CHECK(service.undoCount() == 1u);

        // Undo reverts the entire drag in one step back to initial.
        service.requestUndo();
        static_cast<void>(service.flush(env));
        CHECK(backend.nodes[10u].position[0] == 0.F);

        // Start a second preview and cancel via Esc -> reverts to initial and does NOT push stack.
        service.updatePreview(makePreview(mid));
        static_cast<void>(service.flush(env));
        CHECK(backend.nodes[10u].position[0] == 1.F);
        service.requestCancelPreview();
        static_cast<void>(service.flush(env));
        CHECK(backend.nodes[10u].position[0] == 0.F);
        CHECK(service.undoCount() == 0u);
    }

    SECTION("CompoundCommand rolls back earlier children when a later child fails") {
        std::vector<std::unique_ptr<IEditorCommand>> children;
        children.push_back(std::make_unique<RenameNodeCmd>(1u, 10u, "Hero", "Step1"));
        children.push_back(
            std::make_unique<TransformEditCmd>(
                1u,
                10u,
                ar::scene::Transform{{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}},
                ar::scene::Transform{{5.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}}));
        backend.failNextTransform = true;

        service.enqueue(std::make_unique<CompoundCommand>("Batch", 1u, std::move(children)));
        const auto res = service.flush(env);
        CHECK(res.anyFailed);
        CHECK(service.undoCount() == 0u);
        // Step 1 rename must have been rolled back automatically.
        CHECK(backend.nodes[10u].name == "Hero");
    }

    SECTION("Scene generation switch clears undo history and active previews") {
        service.enqueue(std::make_unique<RenameNodeCmd>(1u, 10u, "Hero", "Changed"));
        static_cast<void>(service.flush(env));
        REQUIRE(service.undoCount() == 1u);

        backend.generation = 2u;
        static_cast<void>(service.flush(env));
        CHECK(service.undoCount() == 0u);
        CHECK_FALSE(service.isDirty());
    }
}

TEST_CASE(
    "Command previews preserve recovery and document dirty facts on failure",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend;
    ar::runtime::SceneNodeDetails node{};
    node.id = 10;
    node.sceneGeneration = 1;
    node.name = "Hero";
    backend.nodes[10] = node;
    EditorSelection selection{1, 10};
    CommandEnv env{backend, selection, {}};
    CommandService service;
    service.onSceneGenerationChanged(1);
    auto error = [] {
        return ar::core::Error{
            ar::core::ErrorCategory::OutputFailed,
            ar::core::ErrorStage::Output,
            "injected preview failure",
            std::nullopt};
    };
    SECTION("failed latest apply is not committed") {
        PreviewTransaction tx;
        tx.key = "name";
        tx.sceneGeneration = 1;
        tx.applyLatest = [&](CommandEnv&) -> std::expected<void, ar::core::Error> {
            return std::unexpected(error());
        };
        tx.buildCommitCommand = [] {
            return std::make_unique<RenameNodeCmd>(1, 10, "Hero", "After");
        };
        service.updatePreview(std::move(tx));
        service.requestCommitPreview();
        CHECK(service.flush(env).anyFailed);
        CHECK(service.undoCount() == 0);
        CHECK(service.hasActivePreview());
        CHECK(backend.nodes[10].name == "Hero");
    }
    SECTION("cancel failure retains recovery and retry") {
        bool failRevert = true;
        PreviewTransaction tx;
        tx.key = "name";
        tx.sceneGeneration = 1;
        tx.applyLatest = [](CommandEnv& e) -> std::expected<void, ar::core::Error> {
            auto r = e.nodes.renameNode(10, "After");
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        tx.revertToInitial = [&](CommandEnv& e) -> std::expected<void, ar::core::Error> {
            if (failRevert) {
                failRevert = false;
                return std::unexpected(error());
            }
            auto r = e.nodes.renameNode(10, "Hero");
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        service.updatePreview(std::move(tx));
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK(service.isDirty());
        service.requestCancelPreview();
        CHECK(service.flush(env).anyFailed);
        CHECK(service.hasActivePreview());
        CHECK(service.isDirty());
        service.requestCancelPreview();
        CHECK_FALSE(service.flush(env).anyFailed);
        CHECK_FALSE(service.hasActivePreview());
        CHECK_FALSE(service.isDirty());
        CHECK(backend.nodes[10].name == "Hero");
    }
    SECTION("external edit remains dirty after undo reaches saved cursor") {
        service.onSaveResult(true);
        service.markDirty();
        service.enqueue(std::make_unique<RenameNodeCmd>(1, 10, "Hero", "After"));
        REQUIRE_FALSE(service.flush(env).anyFailed);
        service.requestUndo();
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK(service.isDirty());
        service.onSaveResult(true);
        CHECK_FALSE(service.isDirty());
    }
}

TEST_CASE(
    "Material ownership and reparent publication survive undo and failure",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend;
    ar::runtime::SceneNodeDetails node{};
    node.id = 10;
    node.sceneGeneration = 1;
    node.parentId = 0;
    node.rotation = {0, 0, 0, 1};
    node.scale = {1, 1, 1};
    backend.nodes[10] = node;
    ar::runtime::MaterialSnapshot material{};
    material.objectId = 10;
    material.sceneGeneration = 1;
    material.materialId = 1;
    backend.materials[10] = material;
    EditorSelection selection{1, 10};
    CommandEnv env{backend, selection, {}};
    CommandService service;
    service.onSceneGenerationChanged(1);
    SECTION("first instance override cancel and undo restore shared identity") {
        auto latest = material.parameters;
        latest.roughnessFactor = .23F;
        service.updatePreview(makeMaterialPreview(
            material,
            ar::runtime::MaterialEditScope::InstanceOverride,
            latest,
            "material",
            "Edit Material"));
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK(backend.materials[10].isInstanceOverride);
        service.requestCancelPreview();
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK_FALSE(backend.materials[10].isInstanceOverride);
        CHECK(service.undoCount() == 0);
        service.updatePreview(makeMaterialPreview(
            material,
            ar::runtime::MaterialEditScope::InstanceOverride,
            latest,
            "material",
            "Edit Material"));
        service.requestCommitPreview();
        REQUIRE_FALSE(service.flush(env).anyFailed);
        service.requestUndo();
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK_FALSE(backend.materials[10].isInstanceOverride);
        service.requestRedo();
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK(backend.materials[10].isInstanceOverride);
        service.enqueue(
            std::make_unique<MaterialEditCmd>(
                1,
                10,
                2,
                ar::runtime::MaterialEditScope::RestoreShared,
                latest,
                latest,
                "Restore Shared",
                true));
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK_FALSE(backend.materials[10].isInstanceOverride);
        service.requestUndo();
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK(backend.materials[10].isInstanceOverride);
    }
    SECTION("reparent with local transform publishes once and failure keeps both old") {
        ar::scene::Transform before{{0, 0, 0}, {0, 0, 0, 1}, {1, 1, 1}};
        auto after = before;
        after.position = {2, 3, 4};
        backend.failNextTransform = true;
        service.enqueue(std::make_unique<ReparentNodeCmd>(1, 10, 0, before, 20, after));
        REQUIRE(service.flush(env).anyFailed);
        CHECK(backend.nodes[10].parentId == 0);
        CHECK(backend.nodes[10].position == before.position);
        CHECK(service.undoCount() == 0);
        service.enqueue(std::make_unique<ReparentNodeCmd>(1, 10, 0, before, 20, after));
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK(backend.nodes[10].parentId == 20);
        backend.failNextTransform = true;
        service.requestUndo();
        REQUIRE(service.flush(env).anyFailed);
        CHECK(backend.nodes[10].parentId == 20);
        CHECK(backend.nodes[10].position == after.position);
        CHECK(service.undoCount() == 1);
        service.requestUndo();
        REQUIRE_FALSE(service.flush(env).anyFailed);
        CHECK(backend.nodes[10].parentId == 0);
    }
}

TEST_CASE(
    "Document saving never clears rejected or unfinished edits",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend;
    ar::app::CommandService commands;
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};
    ar::app::DocumentService document("scene.json");
    int writes = 0;
    const auto writer = [&](const std::filesystem::path&) -> std::expected<void, ar::core::Error> {
        ++writes;
        return {};
    };
    commands.markDirty();
    ar::app::FrameEditReceipt failedReceipt = commands.flush(env);
    failedReceipt.anyFailed = true;
    CHECK_FALSE(document.save(commands, env, failedReceipt, writer));
    CHECK(writes == 0);
    CHECK(commands.isDirty());
    const ar::app::FrameEditReceipt cleanReceipt = commands.flush(env);
    CHECK(document.save(commands, env, cleanReceipt, writer));
    CHECK(writes == 1);
    CHECK_FALSE(commands.isDirty());
    commands.markDirty();
    const ar::app::FrameEditReceipt dirtyReceipt = commands.flush(env);
    const auto failing = [](const std::filesystem::path&) -> std::expected<void, ar::core::Error> {
        return std::unexpected(
            ar::core::Error{
                ar::core::ErrorCategory::OutputFailed,
                ar::core::ErrorStage::Output,
                "disk failure"});
    };
    CHECK_FALSE(document.save(commands, env, dirtyReceipt, failing));
    CHECK(commands.isDirty());
    // Retry save after disk failure succeeds and clears dirty state.
    CHECK(document.save(commands, env, dirtyReceipt, writer));
    CHECK(writes == 2);
    CHECK_FALSE(commands.isDirty());
}

TEST_CASE(
    "Deferred scene intents reject failed edits and missing recovery before mutation",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend;
    ar::runtime::SceneNodeDetails node{};
    node.id = 10;
    node.sceneGeneration = 1;
    node.name = "Before";
    backend.nodes.emplace(10, node);
    ar::app::CommandService commands;
    ar::app::EditorSelection selection{1, 10};
    ar::app::CommandEnv env{backend, selection, {}};
    ar::app::EditorFrameActions actions{};
    actions.requestedNodeRename = ar::app::EditorNodeRenameRequest{10, "After"};
    ar::app::enqueueSceneNodeActions(commands, 1, actions);
    CHECK(backend.nodes.at(10).name == "Before");
    backend.failNextRename = true;
    CHECK(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(10).name == "Before");
    CHECK(commands.undoCount() == 0);
    ar::app::enqueueSceneNodeActions(commands, 1, actions);
    CHECK_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(10).name == "After");
    actions = {};
    actions.requestedDeleteNode = 10;
    ar::app::enqueueSceneNodeActions(commands, 1, actions);
    CHECK(commands.flush(env).anyFailed); // This backend deliberately cannot capture recovery data.
    CHECK(backend.nodes.contains(10));
    CHECK(commands.undoCount() == 1);
    commands.requestUndo();
    CHECK_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(10).name == "Before");
}

TEST_CASE(
    "Switching preview targets preserves the earlier transaction",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend;
    for (auto id : {10u, 20u}) {
        ar::runtime::SceneNodeDetails node{};
        node.id = id;
        node.sceneGeneration = 1;
        backend.nodes.emplace(id, node);
    }
    ar::app::CommandService commands;
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};
    const auto preview = [&](std::uint64_t id, float x) {
        ar::app::PreviewTransaction tx{};
        tx.key = std::to_string(id);
        tx.sceneGeneration = 1;
        ar::scene::Transform before{};
        auto after = before;
        after.position[0] = x;
        tx.applyLatest = [id,
                          after](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
            auto r =
                e.nodes.updateNodeTransform({1u, id, after.position, after.rotation, after.scale});
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        tx.revertToInitial =
            [id, before](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
            auto r = e.nodes.updateNodeTransform(
                {1u, id, before.position, before.rotation, before.scale});
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        tx.buildCommitCommand = [id, before, after] {
            return std::make_unique<ar::app::TransformEditCmd>(1, id, before, after);
        };
        return tx;
    };
    commands.updatePreview(preview(10, 1));
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    commands.updatePreview(preview(20, 2));
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(commands.undoCount() == 1);
    commands.requestCancelPreview();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(10).position[0] == 1);
    CHECK(backend.nodes.at(20).position[0] == 0);
    CHECK(commands.isDirty());
    commands.requestUndo();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(10).position[0] == 0);
    CHECK_FALSE(commands.isDirty());
}

TEST_CASE(
    "Empty preview command retains recovery and blocks saving",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend;
    ar::runtime::SceneNodeDetails node{};
    node.id = 10;
    node.sceneGeneration = 1;
    backend.nodes.emplace(10, node);
    ar::app::CommandService commands;
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};
    ar::app::PreviewTransaction preview{};
    preview.key = "null-builder";
    preview.sceneGeneration = 1;
    preview.applyLatest = [](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
        ar::scene::Transform t{};
        t.position[0] = 1;
        auto r = e.nodes.updateNodeTransform({1u, 10u, t.position, t.rotation, t.scale});
        if (!r) {
            return std::unexpected(r.error());
        }
        return {};
    };
    preview.revertToInitial = [](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
        ar::scene::Transform t{};
        auto r = e.nodes.updateNodeTransform({1u, 10u, t.position, t.rotation, t.scale});
        if (!r) {
            return std::unexpected(r.error());
        }
        return {};
    };
    preview.buildCommitCommand = []() -> std::unique_ptr<ar::app::IEditorCommand> { return {}; };
    commands.updatePreview(std::move(preview));
    commands.requestCommitPreview();
    const auto failedCommitReceipt = commands.flush(env);
    CHECK(failedCommitReceipt.anyFailed);
    CHECK(commands.hasActivePreview());
    CHECK(commands.isDirty());
    CHECK(commands.undoCount() == 0);
    int writes = 0;
    ar::app::DocumentService document("scene.json");
    CHECK_FALSE(document.save(
        commands,
        env,
        failedCommitReceipt,
        [&](const auto&) -> std::expected<void, ar::core::Error> {
            ++writes;
            return {};
        }));
    CHECK(writes == 0);
    commands.requestCancelPreview();
    CHECK_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(10).position[0] == 0);
    CHECK_FALSE(commands.hasActivePreview());
}

TEST_CASE(
    "Shutdown rolls back previews without running queued edits or undo",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend;
    ar::runtime::SceneNodeDetails node{};
    node.id = 10;
    node.sceneGeneration = 1;
    node.name = "Before";
    backend.nodes.emplace(10, node);
    ar::app::CommandService commands;
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};
    ar::app::PreviewTransaction preview{};
    preview.key = "close";
    preview.sceneGeneration = 1;
    preview.applyLatest = [](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
        ar::scene::Transform t{};
        t.position[0] = 1;
        auto r = e.nodes.updateNodeTransform({1u, 10u, t.position, t.rotation, t.scale});
        if (!r) {
            return std::unexpected(r.error());
        }
        return {};
    };
    preview.revertToInitial = [](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
        ar::scene::Transform t{};
        auto r = e.nodes.updateNodeTransform({1u, 10u, t.position, t.rotation, t.scale});
        if (!r) {
            return std::unexpected(r.error());
        }
        return {};
    };
    commands.updatePreview(std::move(preview));
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    commands.enqueue(std::make_unique<ar::app::RenameNodeCmd>(1, 10, "Before", "Must not execute"));
    commands.requestUndo();
    commands.requestRedo();
    REQUIRE(commands.cancelPendingEdits(env));
    CHECK(backend.nodes.at(10).position[0] == 0);
    CHECK(backend.nodes.at(10).name == "Before");
    CHECK_FALSE(commands.hasActivePreview());
    CHECK(commands.undoCount() == 0);
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(10).name == "Before");
}

TEST_CASE(
    "Local light spawn, LightEditCmd, and makeLightPreview undo/redo and cancel cleanly",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend{};
    ar::app::CommandService commands{};
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};

    ar::app::EditorFrameActions spawnActions{};
    ar::app::EditorSpawnLightRequest req{};
    req.name = "Key Spot";
    req.light.kind = ar::scene::LocalLightKind::Spot;
    req.light.color = {1.F, 0.8F, 0.6F};
    req.light.intensity = 50.F;
    req.light.range = 12.F;
    req.light.innerConeRadians = 0.25F;
    req.light.outerConeRadians = 0.55F;
    req.localTransform.position = {1.F, 3.F, 2.F};
    spawnActions.requestedSpawnLight = req;

    ar::app::enqueueSceneNodeActions(commands, 1u, spawnActions);
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    REQUIRE(selection.valid());
    const std::uint64_t lightId = selection.objectId;
    REQUIRE(backend.nodes.contains(lightId));
    REQUIRE(backend.nodes.at(lightId).light.has_value());
    CHECK(backend.nodes.at(lightId).light->intensity == 50.F);

    // Continuous preview -> cancel reverts cleanly.
    const ar::scene::LocalLight initial = *backend.nodes.at(lightId).light;
    ar::scene::LocalLight dragged = initial;
    dragged.intensity = 125.F;
    commands.updatePreview(
        ar::app::makeLightPreview(1u, lightId, initial, dragged, "light_intensity", "Intensity"));
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(lightId).light->intensity == 125.F);
    commands.requestCancelPreview();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(lightId).light->intensity == 50.F);

    // Continuous preview -> commit pushes single undo step.
    dragged.intensity = 90.F;
    commands.updatePreview(
        ar::app::makeLightPreview(1u, lightId, initial, dragged, "light_intensity", "Intensity"));
    commands.requestCommitPreview();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(lightId).light->intensity == 90.F);
    CHECK(commands.undoCount() == 2u);

    // Undo edit, undo spawn, redo spawn (preserving exact node ID), redo edit.
    commands.requestUndo();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(lightId).light->intensity == 50.F);
    commands.requestUndo();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK_FALSE(backend.nodes.contains(lightId));
    CHECK_FALSE(selection.valid());
    commands.requestRedo();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    REQUIRE(backend.nodes.contains(lightId));
    CHECK(selection.objectId == lightId);
    commands.requestRedo();
    REQUIRE_FALSE(commands.flush(env).anyFailed);
    CHECK(backend.nodes.at(lightId).light->intensity == 90.F);
}

TEST_CASE(
    "CompoundCommand rejects null children, rolls back exact applied indices, and preserves "
    "rollback errors",
    "[editor-material-transactions][command-service]") {
    struct StubCmd final : ar::app::IEditorCommand {
        std::string name;
        bool failExec = false;
        bool failUndo = false;
        std::vector<std::string>* log = nullptr;

        std::string_view label() const noexcept override {
            return name;
        }
        std::uint64_t sceneGeneration() const noexcept override {
            return 1u;
        }
        std::expected<void, ar::core::Error> execute(ar::app::CommandEnv&) override {
            if (log != nullptr) {
                log->push_back("exec:" + name);
            }
            if (failExec) {
                return std::unexpected(
                    ar::core::Error{
                        ar::core::ErrorCategory::OutputFailed,
                        ar::core::ErrorStage::Output,
                        "exec failed in " + name});
            }
            return {};
        }
        std::expected<void, ar::core::Error> undo(ar::app::CommandEnv&) override {
            if (log != nullptr) {
                log->push_back("undo:" + name);
            }
            if (failUndo) {
                return std::unexpected(
                    ar::core::Error{
                        ar::core::ErrorCategory::OutputFailed,
                        ar::core::ErrorStage::Output,
                        "undo failed in " + name});
            }
            return {};
        }
    };

    InMemoryCommandBackend backend{};
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};

    // 1. Null child is rejected upfront without executing any sibling command.
    {
        std::vector<std::string> log;
        std::vector<std::unique_ptr<ar::app::IEditorCommand>> children;
        children.push_back(nullptr);
        auto cmdA = std::make_unique<StubCmd>();
        cmdA->name = "A";
        cmdA->log = &log;
        children.push_back(std::move(cmdA));
        ar::app::CompoundCommand compound("NullChild", 1u, std::move(children));
        auto res = compound.execute(env);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == ar::core::ErrorCategory::InvalidArguments);
        CHECK(log.empty());
    }

    // 2. Second child fails -> first child is rolled back in reverse order; rollback failure is
    // preserved alongside the primary error.
    {
        std::vector<std::string> log;
        std::vector<std::unique_ptr<ar::app::IEditorCommand>> children;
        auto cmdA = std::make_unique<StubCmd>();
        cmdA->name = "A";
        cmdA->failUndo = true;
        cmdA->log = &log;
        auto cmdB = std::make_unique<StubCmd>();
        cmdB->name = "B";
        cmdB->failExec = true;
        cmdB->log = &log;
        children.push_back(std::move(cmdA));
        children.push_back(std::move(cmdB));
        ar::app::CompoundCommand compound("FailWithRollbackError", 1u, std::move(children));
        auto res = compound.execute(env);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().message.find("exec failed in B") != std::string::npos);
        CHECK(res.error().message.find("undo failed in A") != std::string::npos);
        REQUIRE(log.size() == 3u);
        CHECK(log[0] == "exec:A");
        CHECK(log[1] == "exec:B");
        CHECK(log[2] == "undo:A");
    }
}

TEST_CASE(
    "N1 focusSceneNode and applyCameraTransaction preserve live camera on rejection without "
    "polluting history",
    "[editor-material-transactions][editor][navigation]") {
    InMemoryCommandBackend backend{};
    ar::runtime::SceneNodeDetails target{};
    target.sceneGeneration = 1u;
    target.id = 42u;
    target.name = "HeroStatue";
    target.worldMatrix = {
        1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 4.F, 2.F, -6.F, 1.F};
    backend.nodes[42u] = target;

    ar::render::StaticCamera initialCam{};
    initialCam.position = {0.F, 1.5F, 5.F};
    initialCam.orientation = {0.F, 0.F, 0.F, 1.F};
    initialCam.verticalFovRadians = 0.7853982F;
    initialCam.nearPlane = 0.1F;
    initialCam.farPlane = 100.F;
    auto liveCamera = ar::render::FreeCameraController::create(initialCam);
    REQUIRE(liveCamera.has_value());

    ar::app::CommandService commands{};
    ar::app::EditorSelection selection{1u, 42u};
    ar::app::CommandEnv env{backend, selection, {}};

    SECTION(
        "backend camera rejection returns error, keeps live camera, and allows unrelated edits") {
        bool backendCalled = false;
        const auto rejected = ar::app::focusSceneNode(
            backend,
            initialCam,
            *liveCamera,
            ar::app::FocusNodeRequest{.targetNodeId = 42u, .distanceMeters = 3.2F},
            [&](const ar::render::StaticCamera&) -> std::expected<void, ar::core::Error> {
                backendCalled = true;
                return std::unexpected(
                    ar::core::Error{
                        ar::core::ErrorCategory::InvalidState,
                        ar::core::ErrorStage::Validation,
                        "camera update rejected by runtime"});
            });
        CHECK(backendCalled);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().category == ar::core::ErrorCategory::InvalidState);
        // Live camera must remain completely unchanged on rejection.
        CHECK(liveCamera->camera().position == initialCam.position);
        CHECK(liveCamera->camera().orientation == initialCam.orientation);
        CHECK(commands.undoCount() == 0u);
        CHECK_FALSE(commands.isDirty());

        // Unrelated edit in the same frame continues cleanly.
        commands.enqueue(std::make_unique<RenameNodeCmd>(1u, 42u, "HeroStatue", "RenamedStatue"));
        const auto receipt = commands.flush(env);
        CHECK_FALSE(receipt.anyFailed);
        CHECK(backend.nodes[42u].name == "RenamedStatue");
        CHECK(commands.undoCount() == 1u);
    }

    SECTION("missing node and non-finite worldMatrix fail before invoking backend") {
        int backendCalls = 0;
        const auto missing = ar::app::focusSceneNode(
            backend,
            initialCam,
            *liveCamera,
            ar::app::FocusNodeRequest{.targetNodeId = 999u, .distanceMeters = 3.2F},
            [&](const ar::render::StaticCamera&) -> std::expected<void, ar::core::Error> {
                ++backendCalls;
                return {};
            });
        CHECK_FALSE(missing.has_value());
        CHECK(backendCalls == 0);
        CHECK(liveCamera->camera().position == initialCam.position);

        backend.nodes[42u].worldMatrix[12] = std::numeric_limits<float>::quiet_NaN();
        const auto badMatrix = ar::app::focusSceneNode(
            backend,
            initialCam,
            *liveCamera,
            ar::app::FocusNodeRequest{.targetNodeId = 42u, .distanceMeters = 3.2F},
            [&](const ar::render::StaticCamera&) -> std::expected<void, ar::core::Error> {
                ++backendCalls;
                return {};
            });
        CHECK_FALSE(badMatrix.has_value());
        CHECK(backendCalls == 0);
        CHECK(liveCamera->camera().position == initialCam.position);
    }

    SECTION("accepted focus updates live camera and backend without touching command history") {
        std::optional<ar::render::StaticCamera> appliedCam;
        const auto ok = ar::app::focusSceneNode(
            backend,
            initialCam,
            *liveCamera,
            ar::app::FocusNodeRequest{.targetNodeId = 42u, .distanceMeters = 3.2F},
            [&](const ar::render::StaticCamera& cam) -> std::expected<void, ar::core::Error> {
                appliedCam = cam;
                return {};
            });
        REQUIRE(ok.has_value());
        REQUIRE(appliedCam.has_value());
        CHECK(ok->nodeId == 42u);
        CHECK(liveCamera->camera().position == appliedCam->position);
        CHECK(appliedCam->position[0] == 4.F);
        CHECK(appliedCam->position[1] == 2.F);
        CHECK(appliedCam->position[2] == -2.8F);
        CHECK(commands.undoCount() == 0u);
        CHECK_FALSE(commands.isDirty());

        // Reset camera rejection preserves focused camera.
        const auto focusedPos = liveCamera->camera().position;
        const auto resetRejected = ar::app::applyCameraTransaction(
            *liveCamera,
            initialCam,
            [](const ar::render::StaticCamera&) -> std::expected<void, ar::core::Error> {
                return std::unexpected(
                    ar::core::Error{
                        ar::core::ErrorCategory::InvalidState,
                        ar::core::ErrorStage::Validation,
                        "reset rejected"});
            });
        CHECK_FALSE(resetRejected.has_value());
        CHECK(liveCamera->camera().position == focusedPos);
    }
}

TEST_CASE(
    "N1 FrameEditReceipt enforces single async advance per frame, active-preview save, stale "
    "receipt rejection, and undo back to save point",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend{};
    ar::runtime::SceneNodeDetails node{};
    node.id = 10u;
    node.sceneGeneration = 1u;
    node.name = "Cube";
    backend.nodes[10u] = node;

    ar::app::EditorSelection selection{1u, 10u};
    ar::app::CommandEnv env{backend, selection, {}};
    ar::app::CommandService commands{};
    ar::app::DocumentService document("scene.json");

    int writeCount = 0;
    const auto writer = [&](const std::filesystem::path&) -> std::expected<void, ar::core::Error> {
        ++writeCount;
        return {};
    };

    SECTION(
        "pending async command advances exactly once per frame even with repeated save presses") {
        struct CountingPendingCmd final : ar::app::IHierarchyCommand {
            int remainingPending = 2;
            int advanceCalls = 0;
            bool cancelled = false;
            std::string_view label() const noexcept override {
                return "Async Import";
            }
            std::uint64_t sceneGeneration() const noexcept override {
                return 1u;
            }
            std::expected<ar::app::CommandProgress, ar::core::Error>
            advanceHierarchy(ar::app::HierarchyCommandView) override {
                ++advanceCalls;
                if (remainingPending > 0) {
                    --remainingPending;
                    return ar::app::CommandProgress::Pending;
                }
                return ar::app::CommandProgress::Committed;
            }
            void cancelPendingHierarchy(ar::app::HierarchyCommandView) override {
                cancelled = true;
            }
            std::expected<void, ar::core::Error>
            executeHierarchy(ar::app::HierarchyCommandView) override {
                return {};
            }
            std::expected<void, ar::core::Error>
            undoHierarchy(ar::app::HierarchyCommandView) override {
                return {};
            }
        };

        auto cmd = std::make_unique<CountingPendingCmd>();
        auto* raw = cmd.get();
        commands.enqueue(std::move(cmd));

        // Frame 1: advances once -> Pending; pressing Save must NOT advance a second time.
        const auto r1 = commands.flush(env);
        CHECK(raw->advanceCalls == 1);
        CHECK(r1.hasPendingCommands);
        CHECK(r1.isDirty);
        CHECK_FALSE(document.save(commands, env, r1, writer).has_value());
        CHECK_FALSE(document.save(commands, env, r1, writer).has_value());
        CHECK(raw->advanceCalls == 1);
        CHECK(writeCount == 0);

        // Frame 2: advances once more -> still Pending; Save still rejected without re-advancing.
        const auto r2 = commands.flush(env);
        CHECK(raw->advanceCalls == 2);
        CHECK(r2.hasPendingCommands);
        CHECK_FALSE(document.save(commands, env, r2, writer).has_value());
        CHECK(raw->advanceCalls == 2);
        CHECK(writeCount == 0);

        // Frame 3: completes on third advance -> Save succeeds.
        const auto r3 = commands.flush(env);
        CHECK(raw->advanceCalls == 3);
        CHECK_FALSE(r3.hasPendingCommands);
        CHECK(commands.undoCount() == 1u);
        REQUIRE(document.save(commands, env, r3, writer).has_value());
        CHECK(writeCount == 1);
        CHECK_FALSE(commands.isDirty());
    }

    SECTION(
        "saving while dragging commits active preview once and undo to save point clears dirty") {
        const ar::scene::Transform initial{{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}};
        const ar::scene::Transform dragged{{2.5F, 0.F, 0.F}, {0.F, 0.F, 0.F, 1.F}, {1.F, 1.F, 1.F}};
        ar::app::PreviewTransaction tx{};
        tx.key = "gizmo_10";
        tx.sceneGeneration = 1u;
        tx.applyLatest = [dragged](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
            auto r = e.nodes.updateNodeTransform(
                {1u, 10u, dragged.position, dragged.rotation, dragged.scale});
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        tx.revertToInitial =
            [initial](ar::app::CommandEnv& e) -> std::expected<void, ar::core::Error> {
            auto r = e.nodes.updateNodeTransform(
                {1u, 10u, initial.position, initial.rotation, initial.scale});
            if (!r) {
                return std::unexpected(r.error());
            }
            return {};
        };
        tx.buildCommitCommand = [initial, dragged] {
            return std::make_unique<TransformEditCmd>(1u, 10u, initial, dragged);
        };

        commands.updatePreview(std::move(tx));
        const auto draggingReceipt = commands.flush(env);
        REQUIRE(draggingReceipt.hasActivePreview);
        CHECK(backend.nodes[10u].position[0] == 2.5F);
        CHECK(commands.undoCount() == 0u);

        // Pressing Save while still dragging commits preview via commitPreviewsOnly and writes.
        REQUIRE(document.save(commands, env, draggingReceipt, writer).has_value());
        CHECK(writeCount == 1);
        CHECK_FALSE(commands.hasActivePreview());
        CHECK(commands.undoCount() == 1u);
        CHECK_FALSE(commands.isDirty());

        // Subsequent edit makes document dirty; undoing back to save cursor restores clean state.
        commands.enqueue(std::make_unique<RenameNodeCmd>(1u, 10u, "Cube", "CubeMoved"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(commands.isDirty());
        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.nodes[10u].name == "Cube");
        CHECK_FALSE(commands.isDirty());
    }

    SECTION("stale receipt and mismatched scene generation are rejected before writing") {
        const auto fresh = commands.flush(env);
        // Enqueue a new edit after obtaining fresh -> receipt revision is now stale.
        commands.enqueue(std::make_unique<RenameNodeCmd>(1u, 10u, "Cube", "StaleCheck"));
        CHECK_FALSE(document.save(commands, env, fresh, writer).has_value());
        CHECK(writeCount == 0);

        // Flush executes the edit; now switch scene generation -> old generation receipt rejected.
        const auto gen1Receipt = commands.flush(env);
        REQUIRE(gen1Receipt.sceneGeneration == 1u);
        backend.generation = 2u;
        CHECK_FALSE(document.save(commands, env, gen1Receipt, writer).has_value());
        CHECK(writeCount == 0);

        // Switching scene clears old-generation queued edits cleanly without mutating gen 2.
        commands.enqueue(std::make_unique<RenameNodeCmd>(1u, 10u, "StaleCheck", "ClearedOnSwitch"));
        const auto switchReceipt = commands.flush(env);
        CHECK(switchReceipt.sceneGeneration == 2u);
        CHECK_FALSE(switchReceipt.anyFailed);
        CHECK(commands.undoCount() == 0u);
        CHECK(backend.nodes[10u].name == "StaleCheck");

        // Once gen 2 is active, a late command carrying stale gen 1 is explicitly rejected.
        commands.enqueue(std::make_unique<RenameNodeCmd>(1u, 10u, "StaleCheck", "LateEdit"));
        const auto lateReceipt = commands.flush(env);
        CHECK(lateReceipt.sceneGeneration == 2u);
        CHECK(lateReceipt.anyFailed);
        CHECK(commands.undoCount() == 0u);
        CHECK(backend.nodes[10u].name == "StaleCheck");
    }

    SECTION("subtree delete undo restores selection and remaps sibling material command IDs") {
        ar::runtime::MaterialSnapshot mat{};
        mat.sceneGeneration = 1u;
        mat.objectId = 10u;
        mat.materialId = 1u;
        backend.materials[10u] = mat;

        // First edit material (materialId 1 -> 2), then delete subtree via HierarchyCommandView.
        auto editedParams = mat.parameters;
        editedParams.roughnessFactor = 0.35F;
        commands.enqueue(
            std::make_unique<MaterialEditCmd>(
                1u,
                10u,
                1u,
                ar::runtime::MaterialEditScope::InstanceOverride,
                mat.parameters,
                editedParams,
                "Edit Material",
                false));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.materials[10u].materialId == 2u);

        struct RemappingSubtreeDeleteCmd final : ar::app::IHierarchyCommand {
            std::uint64_t nodeId = 10u;
            ar::runtime::SceneSubtreeSnapshot snap{};
            std::string_view label() const noexcept override {
                return "Delete Subtree";
            }
            std::uint64_t sceneGeneration() const noexcept override {
                return 1u;
            }
            std::expected<void, ar::core::Error>
            executeHierarchy(ar::app::HierarchyCommandView view) override {
                snap.sceneGeneration = 1u;
                snap.rootId = nodeId;
                ar::scene::SceneNode sn{};
                sn.id = nodeId;
                sn.name = "Cube";
                snap.nodes.push_back(sn);
                if (auto rm = view.hierarchy.removeNode(nodeId); !rm) {
                    return rm;
                }
                view.selection = {};
                return {};
            }
            std::expected<void, ar::core::Error>
            undoHierarchy(ar::app::HierarchyCommandView view) override {
                auto restored = view.hierarchy.restoreSubtreeSnapshot(snap);
                if (!restored) {
                    return std::unexpected(restored.error());
                }
                view.remappedMaterialIds.emplace_back(nodeId, 77u);
                view.selection = {restored->sceneGeneration, restored->id};
                return {};
            }
        };

        commands.enqueue(std::make_unique<RemappingSubtreeDeleteCmd>());
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK_FALSE(selection.valid());
        CHECK_FALSE(backend.nodes.contains(10u));

        // Undo delete: restores node, restores selection, and remaps sibling MaterialEditCmd ID.
        backend.materials[10u].materialId = 77u;
        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(selection.valid());
        CHECK(selection.objectId == 10u);
        REQUIRE(backend.nodes.contains(10u));

        // Undo material edit after remap still succeeds cleanly against remapped material.
        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK_FALSE(backend.materials[10u].isInstanceOverride);
    }
}

TEST_CASE(
    "Directional light commands coalesce previews, support undo/redo, and block save on failure",
    "[editor-material-transactions][command-service]") {
    InMemoryCommandBackend backend{};
    ar::render::DirectionalLight initial{};
    initial.direction = {0.0F, -1.0F, 0.0F};
    initial.color = {1.0F, 1.0F, 1.0F};
    initial.intensity = 2.0F;
    initial.castShadows = true;
    backend.directionalLight = initial;
    backend.directionalLightOverride = initial;

    ar::app::CommandService commands{};
    ar::app::EditorSelection selection{};
    ar::app::CommandEnv env{backend, selection, {}};
    const ar::app::DocumentService document("scene.json");

    SECTION("Preview coalesces multi-frame drag into a single undoable step") {
        ar::render::DirectionalLight step1 = initial;
        step1.intensity = 4.0F;
        ar::render::DirectionalLight step2 = initial;
        step2.intensity = 6.5F;

        commands.updatePreview(
            ar::app::makeDirectionalLightPreview(
                1u, initial, step1, "dir_light_intensity", "Directional Light Intensity"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(4.0F));
        CHECK(commands.undoCount() == 0u);

        commands.updatePreview(
            ar::app::makeDirectionalLightPreview(
                1u, initial, step2, "dir_light_intensity", "Directional Light Intensity"));
        commands.requestCommitPreview();
        const auto committed = commands.flush(env);
        REQUIRE_FALSE(committed.anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(6.5F));
        CHECK(commands.undoCount() == 1u);
        CHECK(commands.isDirty());

        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(2.0F));
        CHECK_FALSE(commands.isDirty());

        commands.requestRedo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(6.5F));
        CHECK(commands.isDirty());
    }

    SECTION("Preview cancel restores initial directional light without writing history") {
        ar::render::DirectionalLight dragged = initial;
        dragged.intensity = 9.0F;

        commands.updatePreview(
            ar::app::makeDirectionalLightPreview(
                1u, initial, dragged, "dir_light_intensity", "Directional Light Intensity"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(9.0F));

        commands.requestCancelPreview();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(2.0F));
        CHECK(commands.undoCount() == 0u);
        CHECK_FALSE(commands.isDirty());
    }

    SECTION("Deferred-capture command and invalid light failure gate same-frame save") {
        ar::render::DirectionalLight toggled = initial;
        toggled.castShadows = false;
        commands.enqueue(
            std::make_unique<ar::app::DirectionalLightEditCmd>(
                1u, toggled, "Toggle Directional Shadows"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK_FALSE(backend.directionalLight.castShadows);
        CHECK(commands.undoCount() == 1u);
        CHECK(commands.isDirty());

        ar::render::DirectionalLight invalid = toggled;
        invalid.direction = {0.0F, 0.0F, 0.0F};
        commands.enqueue(
            std::make_unique<ar::app::DirectionalLightEditCmd>(
                1u, invalid, "Invalid Directional Light"));
        const auto failedReceipt = commands.flush(env);
        CHECK(failedReceipt.anyFailed);
        CHECK_FALSE(failedReceipt.statusOk);
        CHECK(failedReceipt.statusMessage == "directional light direction must be non-zero");
        CHECK(backend.directionalLight.direction[1] == Catch::Approx(-1.0F));

        int writeCalls = 0;
        const auto blocked =
            document.save(commands, env, failedReceipt, [&](const std::filesystem::path&) {
                ++writeCalls;
                return std::expected<void, ar::core::Error>{};
            });
        CHECK_FALSE(blocked.has_value());
        CHECK(writeCalls == 0);
        CHECK(commands.isDirty());

        // Stale scene generation command is rejected without mutating light.
        ar::render::DirectionalLight stale = toggled;
        stale.intensity = 11.0F;
        commands.enqueue(
            std::make_unique<ar::app::DirectionalLightEditCmd>(
                999u, stale, "Stale Directional Light"));
        const auto staleReceipt = commands.flush(env);
        CHECK(staleReceipt.anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(2.0F));

        // Next clean frame flushes cleanly and allows saving.
        const auto cleanReceipt = commands.flush(env);
        CHECK_FALSE(cleanReceipt.anyFailed);
        const auto saved =
            document.save(commands, env, cleanReceipt, [&](const std::filesystem::path&) {
                ++writeCalls;
                return std::expected<void, ar::core::Error>{};
            });
        REQUIRE(saved.has_value());
        CHECK(writeCalls == 1);
        CHECK_FALSE(commands.isDirty());

        // Undo the earlier valid toggle restores castShadows = true.
        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.castShadows);
        REQUIRE(backend.directionalLightOverride.has_value());
        CHECK(backend.directionalLightOverride->castShadows);
    }

    SECTION("Unset scene directional light restores to nullopt on undo and preview cancel") {
        backend.directionalLightOverride.reset();
        backend.directionalLight = ar::render::defaultDirectionalLight();

        ar::render::DirectionalLight edited = ar::render::defaultDirectionalLight();
        edited.intensity = 5.5F;

        // Preview cancel on an unset scene restores nullopt override and default effective light.
        commands.updatePreview(
            ar::app::makeDirectionalLightPreview(
                1u, std::nullopt, edited, "dir_light_intensity", "Directional Light Intensity"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        REQUIRE(backend.directionalLightOverride.has_value());
        CHECK(backend.directionalLightOverride->intensity == Catch::Approx(5.5F));

        commands.requestCancelPreview();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK_FALSE(backend.directionalLightOverride.has_value());
        CHECK(
            backend.directionalLight.intensity ==
            Catch::Approx(ar::render::defaultDirectionalLight().intensity));
        CHECK_FALSE(commands.isDirty());

        // Deferred-capture edit on an unset scene restores nullopt on Undo, and re-applies on
        // Redo.
        commands.enqueue(
            std::make_unique<ar::app::DirectionalLightEditCmd>(
                1u, edited, "Edit Directional Light"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        REQUIRE(backend.directionalLightOverride.has_value());
        CHECK(backend.directionalLightOverride->intensity == Catch::Approx(5.5F));

        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK_FALSE(backend.directionalLightOverride.has_value());
        CHECK(
            backend.directionalLight.intensity ==
            Catch::Approx(ar::render::defaultDirectionalLight().intensity));
        CHECK_FALSE(commands.isDirty());

        commands.requestRedo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        REQUIRE(backend.directionalLightOverride.has_value());
        CHECK(backend.directionalLightOverride->intensity == Catch::Approx(5.5F));
    }

    SECTION("Explicit default directional light stays explicit after undo") {
        const ar::render::DirectionalLight explicitDefault = ar::render::defaultDirectionalLight();
        backend.directionalLight = explicitDefault;
        backend.directionalLightOverride = explicitDefault;

        ar::render::DirectionalLight edited = explicitDefault;
        edited.intensity = 7.0F;
        commands.enqueue(
            std::make_unique<ar::app::DirectionalLightEditCmd>(
                1u, edited, "Edit Directional Light"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        REQUIRE(backend.directionalLightOverride.has_value());
        CHECK(backend.directionalLightOverride->intensity == Catch::Approx(7.0F));

        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        REQUIRE(backend.directionalLightOverride.has_value());
        CHECK(
            backend.directionalLightOverride->intensity ==
            Catch::Approx(explicitDefault.intensity));
    }

    SECTION("recordCommittedCommand integrates external preset edits into undo/redo chain") {
        ar::render::DirectionalLight l1 = initial;
        l1.intensity = 1.0F;
        backend.directionalLight = l1;
        backend.directionalLightOverride = l1;

        ar::render::DirectionalLight l3 = l1;
        l3.intensity = 3.0F;
        commands.enqueue(
            std::make_unique<ar::app::DirectionalLightEditCmd>(1u, l3, "Manual Light"));
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(3.0F));

        // Simulate atomic preset application (3 -> 8) recorded as committed command.
        ar::render::DirectionalLight l8 = l1;
        l8.intensity = 8.0F;
        REQUIRE(backend.setDirectionalLightOverride(l8).has_value());
        commands.recordCommittedCommand(
            std::make_unique<ar::app::DirectionalLightEditCmd>(1u, l3, l8, "Load Preset"));
        CHECK(commands.undoCount() == 2u);
        CHECK(commands.isDirty());

        // Foreign generation command is ignored.
        commands.recordCommittedCommand(
            std::make_unique<ar::app::DirectionalLightEditCmd>(99u, l8, l1, "Stale"));
        CHECK(commands.undoCount() == 2u);

        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(3.0F));

        commands.requestUndo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(1.0F));
        CHECK_FALSE(commands.isDirty());

        commands.requestRedo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(3.0F));

        commands.requestRedo();
        REQUIRE_FALSE(commands.flush(env).anyFailed);
        CHECK(backend.directionalLight.intensity == Catch::Approx(8.0F));
    }
}
