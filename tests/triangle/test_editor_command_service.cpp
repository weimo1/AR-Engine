#include <catch2/catch_test_macros.hpp>

#include "editor/core/CommandService.h"
#include "editor/core/DocumentService.h"
#include "editor/core/EditorFrameTypes.h"
#include "editor/core/commands/MaterialCommands.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "editor/core/commands/TransformCommands.h"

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

class InMemoryCommandBackend final : public ICommandBackend {
public:
    std::uint64_t generation = 1u;
    bool failNextTransform = false;
    bool failNextRename = false;
    std::uint64_t nextSpawnId = 1000u;
    std::unordered_map<std::uint64_t, ar::runtime::SceneNodeDetails> nodes;
    std::unordered_map<std::uint64_t, ar::runtime::MaterialSnapshot> materials;

    std::uint64_t activeSceneGeneration() const noexcept override {
        return generation;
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
    CHECK_FALSE(document.save(commands, env, writer, true));
    CHECK(writes == 0);
    CHECK(commands.isDirty());
    CHECK(document.save(commands, env, writer));
    CHECK(writes == 1);
    CHECK_FALSE(commands.isDirty());
    commands.markDirty();
    const auto failing = [](const std::filesystem::path&) -> std::expected<void, ar::core::Error> {
        return std::unexpected(
            ar::core::Error{
                ar::core::ErrorCategory::OutputFailed,
                ar::core::ErrorStage::Output,
                "disk failure"});
    };
    CHECK_FALSE(document.save(commands, env, failing));
    CHECK(commands.isDirty());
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
    CHECK(commands.flush(env).anyFailed);
    CHECK(commands.hasActivePreview());
    CHECK(commands.isDirty());
    CHECK(commands.undoCount() == 0);
    int writes = 0;
    ar::app::DocumentService document("scene.json");
    CHECK_FALSE(
        document.save(commands, env, [&](const auto&) -> std::expected<void, ar::core::Error> {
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
