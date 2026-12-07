#include "editor/ui/panels/ContentBrowserPanelAdapter.h"

#include <utility>

namespace ar::app {

void ContentBrowserPanelAdapter::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ctx.lastAssetRoot = input.assetRoot;
    ContentBrowserActions cbActions{};
    ctx.contentBrowser.draw(
        &ctx.prefs.panels.contentBrowser,
        input.assetRoot,
        input.activeCamera,
        input.activeSkySettings,
        ctx.thumbnails,
        cbActions);
    if (cbActions.refreshThumbnails) {
        ctx.pendingThumbnailInvalidate = true;
    }
    if (cbActions.requestImportAssets) {
        actions.requestImportAssetsDir = cbActions.importTargetRelativeDir;
    }
    if (cbActions.statusMessage) {
        ctx.statusOk = cbActions.statusOk;
        ctx.statusMessage = *cbActions.statusMessage;
    }
    if (cbActions.spawnMesh) {
        EditorSpawnMeshRequest req{};
        req.assetRef = std::move(cbActions.spawnMesh->assetRef);
        req.name = std::move(cbActions.spawnMesh->name);
        req.localTransform = cbActions.spawnMesh->localTransform;
        actions.requestedSpawnMesh = std::move(req);
    }
    if (cbActions.loadEnvironment) {
        actions.requestedEnvironment = std::move(cbActions.loadEnvironment);
    }
}

} // namespace ar::app
