#include "runtime/PresentationTypes.h"
#include "editor/ContentBrowserPanel.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <set>
#include <system_error>

#include <imgui.h>

#include "editor/EditorTypes.h"
#include "editor/SceneGizmo.h"

namespace ar::app {
namespace {

std::string pathToUtf8Str(const std::filesystem::path& path) {
    const auto u8 = path.generic_u8string();
    return std::string(u8.begin(), u8.end());
}

std::string toLowerAscii(std::string s) {
    std::ranges::transform(
        s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string formatBytes(std::uint64_t bytes) {
    char buf[48]{};
    if (bytes >= 1024u * 1024u) {
        std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024u) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::array<float, 3> defaultSpawnPos(const render::StaticCamera& cam) {
    const auto ray = buildCameraRay(cam, 1280.F, 720.F, 0.5F, 0.5F);
    if (ray) {
        return {
            ray->origin[0] + ray->direction[0] * 3.0F,
            std::max(0.34F, ray->origin[1] + ray->direction[1] * 3.0F),
            ray->origin[2] + ray->direction[2] * 3.0F};
    }
    return {0.F, 0.5F, 0.F};
}

std::string ellipsizeLabel(const std::string& text, float maxWidthPx) {
    if (ImGui::CalcTextSize(text.c_str()).x <= maxWidthPx) {
        return text;
    }
    std::string out = text;
    while (out.size() > 4u && ImGui::CalcTextSize((out + "...").c_str()).x > maxWidthPx) {
        out.pop_back();
    }
    return out + "...";
}

const char* kindTag(AssetEntryKind kind) noexcept {
    switch (kind) {
    case AssetEntryKind::Folder:
        return "DIR";
    case AssetEntryKind::Mesh:
        return "MESH";
    case AssetEntryKind::Hdr:
        return "HDR";
    case AssetEntryKind::Texture:
        return "TEX";
    }
    return "";
}

ImU32 kindBadgeColor(AssetEntryKind kind) noexcept {
    switch (kind) {
    case AssetEntryKind::Folder:
        return IM_COL32(205, 165, 68, 235);
    case AssetEntryKind::Mesh:
        return IM_COL32(58, 124, 210, 235);
    case AssetEntryKind::Hdr:
        return IM_COL32(204, 134, 42, 235);
    case AssetEntryKind::Texture:
        return IM_COL32(56, 154, 108, 235);
    }
    return IM_COL32(90, 90, 90, 235);
}

void drawFolderGlyph(ImDrawList* dl, ImVec2 minPt, ImVec2 maxPt) {
    const float w = maxPt.x - minPt.x;
    const float h = maxPt.y - minPt.y;
    const float padX = w * 0.16F;
    const float padY = h * 0.22F;
    const ImVec2 tabMin(minPt.x + padX, minPt.y + padY);
    const ImVec2 tabMax(minPt.x + padX + w * 0.30F, minPt.y + padY + h * 0.14F);
    const ImVec2 bodyMin(minPt.x + padX, minPt.y + padY + h * 0.10F);
    const ImVec2 bodyMax(maxPt.x - padX, maxPt.y - padY);
    dl->AddRectFilled(tabMin, tabMax, IM_COL32(214, 172, 72, 240), 3.F);
    dl->AddRectFilled(bodyMin, bodyMax, IM_COL32(194, 148, 54, 240), 4.F);
    dl->AddRect(bodyMin, bodyMax, IM_COL32(240, 206, 120, 200), 4.F);
}

} // namespace

void ContentBrowserPanel::setAssetRoot(const std::filesystem::path& assetRoot) {
    if (m_assetRoot == assetRoot && m_scanned) {
        return;
    }
    m_assetRoot = assetRoot;
    m_currentDir.clear();
    m_selectedKey.clear();
    refresh();
}

void ContentBrowserPanel::setThumbnailSizePx(float px) noexcept {
    m_thumbnailSizePx = std::clamp(px, 56.F, 144.F);
}

void ContentBrowserPanel::setCurrentDirectory(const std::filesystem::path& relativeDir) {
    m_currentDir = relativeDir.lexically_normal();
    if (m_currentDir == ".") {
        m_currentDir.clear();
    }
}

void ContentBrowserPanel::selectAsset(const std::filesystem::path& relativePath) {
    if (relativePath.empty()) {
        m_selectedKey.clear();
        return;
    }
    const auto norm = relativePath.lexically_normal();
    auto parent = norm.parent_path();
    if (parent == ".") {
        parent.clear();
    }
    m_currentDir = parent;
    m_selectedKey = pathToUtf8Str(norm);
}

void ContentBrowserPanel::refresh() {
    m_directories.clear();
    m_items.clear();
    m_scanned = true;
    if (m_assetRoot.empty()) {
        return;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(m_assetRoot, ec)) {
        return;
    }

    std::set<std::filesystem::path> dirSet;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             m_assetRoot, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        std::error_code relErr;
        const auto rel = std::filesystem::relative(entry.path(), m_assetRoot, relErr);
        if (relErr || rel.empty()) {
            continue;
        }
        const std::string fname = pathToUtf8Str(entry.path().filename());
        if (fname.rfind(".ar_imp_", 0u) == 0u) {
            continue;
        }
        if (entry.is_directory(ec)) {
            dirSet.insert(rel.lexically_normal());
            continue;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string ext = toLowerAscii(pathToUtf8Str(entry.path().extension()));
        AssetEntryKind kind{};
        if (ext == ".gltf" || ext == ".glb") {
            kind = AssetEntryKind::Mesh;
        } else if (ext == ".hdr") {
            kind = AssetEntryKind::Hdr;
        } else if (ext == ".png" || ext == ".jpg" || ext == ".jpeg") {
            kind = AssetEntryKind::Texture;
        } else {
            continue;
        }

        std::error_code statErr;
        const auto ftime = entry.last_write_time(statErr);
        const std::int64_t ticks = statErr ? 0 : ftime.time_since_epoch().count();
        statErr.clear();
        const std::uint64_t fsize = entry.file_size(statErr);

        ContentBrowserItem item{};
        item.kind = kind;
        item.relativePath = rel.lexically_normal();
        item.parentRelativeDir = item.relativePath.parent_path();
        if (item.parentRelativeDir == ".") {
            item.parentRelativeDir.clear();
        }
        item.displayName = sanitizeDisplayUtf8(pathToUtf8Str(item.relativePath.filename()), 96u);
        item.relativeUtf8 = pathToUtf8Str(item.relativePath);
        item.mtimeTicks = ticks;
        item.fileSize = statErr ? 0u : fsize;
        item.contentFingerprint = computeAssetContentFingerprint(
            m_assetRoot, item.relativePath, item.kind, item.mtimeTicks, item.fileSize);
        m_items.push_back(std::move(item));
    }

    m_directories.assign(dirSet.begin(), dirSet.end());
    std::ranges::sort(m_items, [](const auto& a, const auto& b) {
        if (a.kind != b.kind) {
            return static_cast<int>(a.kind) < static_cast<int>(b.kind);
        }
        return a.relativeUtf8 < b.relativeUtf8;
    });
    if (!m_currentDir.empty() && !dirSet.contains(m_currentDir)) {
        m_currentDir.clear();
    }
}

void ContentBrowserPanel::drawFolderTreeNode(
    const std::filesystem::path& dirRel, const std::string& label) {
    std::vector<std::filesystem::path> children;
    for (const auto& d : m_directories) {
        auto parent = d.parent_path();
        if (parent == ".") {
            parent.clear();
        }
        if (parent == dirRel) {
            children.push_back(d);
        }
    }
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth |
                               ImGuiTreeNodeFlags_DefaultOpen;
    if (children.empty()) {
        flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    }
    if (m_currentDir == dirRel) {
        flags |= ImGuiTreeNodeFlags_Selected;
    }
    const bool opened = ImGui::TreeNodeEx(
        dirRel.empty() ? "Assets##root" : (label + "##" + pathToUtf8Str(dirRel)).c_str(), flags);
    if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
        m_currentDir = dirRel;
    }
    if (opened && !children.empty()) {
        for (const auto& child : children) {
            drawFolderTreeNode(child, sanitizeDisplayUtf8(pathToUtf8Str(child.filename()), 64u));
        }
        ImGui::TreePop();
    }
}

void ContentBrowserPanel::draw(
    bool* open,
    const std::filesystem::path& assetRoot,
    const render::StaticCamera& activeCamera,
    const runtime::SkySettings& activeSkySettings,
    ThumbnailManager& thumbnails,
    ContentBrowserActions& outActions) {
    if (open != nullptr && !(*open)) {
        return;
    }
    if (!m_scanned || m_assetRoot != assetRoot) {
        setAssetRoot(assetRoot);
    }

    if (!ImGui::Begin("Content Browser", open)) {
        ImGui::End();
        return;
    }

    // --- Top navigation & filter bar ---
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20F, 0.50F, 0.34F, 0.92F));
    if (ImGui::SmallButton("Import...")) {
        outActions.requestImportAssets = true;
        outActions.importTargetRelativeDir = m_currentDir;
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Import .gltf / .glb / .png / .jpg / .hdr into current folder");
    }
    ImGui::SameLine(0.F, 4.F);
    if (ImGui::SmallButton("+ Folder")) {
        m_newFolderBuf.fill('\0');
        ImGui::OpenPopup("##cb_new_folder_popup");
    }
    if (ImGui::BeginPopup("##cb_new_folder_popup")) {
        ImGui::TextUnformatted("Create subfolder in current directory:");
        ImGui::SetNextItemWidth(180.F);
        const bool submitted = ImGui::InputTextWithHint(
            "##new_folder_name",
            "folder_name",
            m_newFolderBuf.data(),
            m_newFolderBuf.size(),
            ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (submitted || ImGui::SmallButton("Create")) {
            const std::string rawName = sanitizeDisplayUtf8(m_newFolderBuf.data(), 48u);
            const bool validName = !rawName.empty() && rawName != "." && rawName != ".." &&
                                   rawName.find('/') == std::string::npos &&
                                   rawName.find('\\') == std::string::npos &&
                                   rawName.find(':') == std::string::npos;
            if (!validName) {
                outActions.statusOk = false;
                outActions.statusMessage = "Invalid folder name";
            } else if (!m_assetRoot.empty()) {
                const auto targetDir =
                    (m_currentDir.empty() ? m_assetRoot : (m_assetRoot / m_currentDir)) / rawName;
                std::error_code ec;
                std::filesystem::create_directories(targetDir, ec);
                if (ec) {
                    outActions.statusOk = false;
                    outActions.statusMessage = "Create folder failed: " + ec.message();
                } else {
                    refresh();
                    m_currentDir = m_currentDir.empty() ? std::filesystem::path(rawName)
                                                        : (m_currentDir / rawName);
                    outActions.statusOk = true;
                    outActions.statusMessage = "Created folder: " + rawName;
                }
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine(0.F, 4.F);
    if (ImGui::SmallButton("Refresh")) {
        refresh();
        outActions.refreshThumbnails = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Assets")) {
        m_currentDir.clear();
    }
    if (!m_currentDir.empty()) {
        std::filesystem::path accum;
        for (const auto& part : m_currentDir) {
            accum /= part;
            ImGui::SameLine(0.F, 4.F);
            ImGui::TextDisabled(">");
            ImGui::SameLine(0.F, 4.F);
            const std::string partLabel = sanitizeDisplayUtf8(pathToUtf8Str(part), 48u);
            if (ImGui::SmallButton((partLabel + "##bc_" + pathToUtf8Str(accum)).c_str())) {
                m_currentDir = accum;
            }
        }
    }

    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.F);
    ImGui::InputTextWithHint("##cb_search", "Search...", m_searchBuf.data(), m_searchBuf.size());
    ImGui::SameLine();
    const auto filterBtn = [&](const char* label, int idx) {
        const bool active = (m_typeFilter == idx);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24F, 0.48F, 0.78F, 0.92F));
        }
        if (ImGui::SmallButton(label)) {
            m_typeFilter = idx;
        }
        if (active) {
            ImGui::PopStyleColor();
        }
    };
    filterBtn("All", 0);
    ImGui::SameLine(0.F, 3.F);
    filterBtn("Mesh", 1);
    ImGui::SameLine(0.F, 3.F);
    filterBtn("HDR", 2);
    ImGui::SameLine(0.F, 3.F);
    filterBtn("Tex", 3);

    ImGui::SameLine();
    if (ImGui::SmallButton(m_listView ? "Grid" : "List")) {
        m_listView = !m_listView;
    }
    if (!m_listView) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(82.F);
        ImGui::SliderFloat("##thumb_size", &m_thumbnailSizePx, 56.F, 144.F, "%.0fpx");
    }

    const std::string searchLower = toLowerAscii(m_searchBuf.data());
    const bool searching = !searchLower.empty();

    // Build visible subdirectories (when not searching) and filtered items.
    std::vector<std::filesystem::path> childDirs;
    if (!searching) {
        for (const auto& d : m_directories) {
            auto parent = d.parent_path();
            if (parent == ".") {
                parent.clear();
            }
            if (parent == m_currentDir) {
                childDirs.push_back(d);
            }
        }
    }

    std::vector<const ContentBrowserItem*> matchedItems;
    matchedItems.reserve(m_items.size());
    for (const auto& item : m_items) {
        if (!searching && item.parentRelativeDir != m_currentDir) {
            continue;
        }
        if (m_typeFilter == 1 && item.kind != AssetEntryKind::Mesh) {
            continue;
        }
        if (m_typeFilter == 2 && item.kind != AssetEntryKind::Hdr) {
            continue;
        }
        if (m_typeFilter == 3 && item.kind != AssetEntryKind::Texture) {
            continue;
        }
        if (searching && toLowerAscii(item.relativeUtf8).find(searchLower) == std::string::npos) {
            continue;
        }
        matchedItems.push_back(&item);
    }

    ImGui::SameLine();
    ImGui::TextDisabled("%zu / %zu", matchedItems.size(), m_items.size());
    ImGui::Separator();

    const float footerH = 22.F;
    const float bodyH = std::max(40.F, ImGui::GetContentRegionAvail().y - footerH - 4.F);

    // --- Left folder tree ---
    const float treeW = 148.F;
    if (ImGui::BeginChild("##cb_tree", ImVec2(treeW, bodyH), ImGuiChildFlags_Borders)) {
        drawFolderTreeNode({}, "Assets");
    }
    ImGui::EndChild();
    ImGui::SameLine();

    // --- Right asset grid / list ---
    const ContentBrowserItem* selectedItem = nullptr;
    ThumbnailView selectedThumb{};
    if (ImGui::BeginChild("##cb_grid_wrap", ImVec2(0.F, bodyH), ImGuiChildFlags_None)) {
        if (m_listView) {
            if (ImGui::BeginTable(
                    "##cb_list",
                    4,
                    ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                        ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 54.F);
                ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 76.F);
                ImGui::TableSetupColumn("Path", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                for (const auto& dir : childDirs) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    const std::string name =
                        sanitizeDisplayUtf8(pathToUtf8Str(dir.filename()), 64u);
                    if (ImGui::Selectable(
                            ("[DIR] " + name + "##ldir_" + pathToUtf8Str(dir)).c_str(),
                            false,
                            ImGuiSelectableFlags_SpanAllColumns |
                                ImGuiSelectableFlags_AllowDoubleClick)) {
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            m_currentDir = dir;
                        }
                    }
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextDisabled("DIR");
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextDisabled("--");
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextDisabled("%s", pathToUtf8Str(dir).c_str());
                }

                for (const ContentBrowserItem* item : matchedItems) {
                    const ThumbnailView thumb = thumbnails.requestVisible(
                        item->relativePath,
                        item->kind,
                        item->mtimeTicks,
                        item->fileSize,
                        item->contentFingerprint);
                    const bool isSelected = (m_selectedKey == item->relativeUtf8);
                    if (isSelected) {
                        selectedItem = item;
                        selectedThumb = thumb;
                    }
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    if (ImGui::Selectable(
                            (item->displayName + "##litem_" + item->relativeUtf8).c_str(),
                            isSelected,
                            ImGuiSelectableFlags_SpanAllColumns |
                                ImGuiSelectableFlags_AllowDoubleClick)) {
                        m_selectedKey = item->relativeUtf8;
                        selectedItem = item;
                        selectedThumb = thumb;
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            if (item->kind == AssetEntryKind::Mesh) {
                                ContentBrowserSpawnAction req{};
                                req.assetRef = item->relativePath;
                                req.name = item->relativePath.stem().string();
                                req.localTransform.position = defaultSpawnPos(activeCamera);
                                outActions.spawnMesh = std::move(req);
                            } else if (item->kind == AssetEntryKind::Hdr) {
                                runtime::EnvironmentRequest req{};
                                req.kind = runtime::EnvironmentSourceKind::HdrFile;
                                req.hdrPath = m_assetRoot / item->relativePath;
#ifdef NDEBUG
                                req.bakeSettings.skyboxExtent = 1024u;
                                req.bakeSettings.maxBakeBytes = 128u * 1024u * 1024u;
#else
                                req.bakeSettings.skyboxExtent = 512u;
#endif
                                runtime::SkySettings nextSky = activeSkySettings;
                                nextSky.renderSkybox = true;
                                req.applySkySettings = nextSky;
                                outActions.loadEnvironment = std::move(req);
                            }
                        }
                    }
                    if (item->kind == AssetEntryKind::Mesh &&
                        ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
                        ImGui::SetDragDropPayload(
                            "AR_ASSET_MESH",
                            item->relativeUtf8.c_str(),
                            item->relativeUtf8.size() + 1u);
                        ImGui::Text("Spawn %s", item->displayName.c_str());
                        ImGui::EndDragDropSource();
                    }
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(kindTag(item->kind));
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextDisabled("%s", formatBytes(item->fileSize).c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextDisabled("%s", item->relativeUtf8.c_str());
                }
                ImGui::EndTable();
            }
        } else {
            const float thumbSize = m_thumbnailSizePx;
            const float cardW = thumbSize + 12.F;
            const float cardH = thumbSize + 28.F;
            const float availW = std::max(cardW, ImGui::GetContentRegionAvail().x);
            const int cols = std::max(1, static_cast<int>(availW / (cardW + 6.F)));

            if (ImGui::BeginTable("##cb_cards", cols, ImGuiTableFlags_SizingFixedSame)) {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                int cardId = 0;

                // Subfolder cards first.
                for (const auto& dir : childDirs) {
                    ImGui::TableNextColumn();
                    ImGui::PushID(cardId++);
                    const ImVec2 pos = ImGui::GetCursorScreenPos();
                    const bool clicked =
                        ImGui::InvisibleButton("##folder_card", ImVec2(cardW, cardH));
                    const bool hovered = ImGui::IsItemHovered();
                    const ImVec2 maxPt(pos.x + cardW, pos.y + cardH);
                    dl->AddRectFilled(
                        pos,
                        maxPt,
                        hovered ? IM_COL32(42, 48, 58, 220) : IM_COL32(26, 30, 36, 210),
                        4.F);
                    dl->AddRect(
                        pos,
                        maxPt,
                        hovered ? IM_COL32(120, 145, 180, 220) : IM_COL32(55, 62, 74, 180),
                        4.F);
                    drawFolderGlyph(
                        dl,
                        ImVec2(pos.x + 6.F, pos.y + 4.F),
                        ImVec2(pos.x + 6.F + thumbSize, pos.y + 4.F + thumbSize));
                    const std::string name =
                        sanitizeDisplayUtf8(pathToUtf8Str(dir.filename()), 64u);
                    const std::string shortName = ellipsizeLabel(name, cardW - 8.F);
                    dl->AddText(
                        ImVec2(pos.x + 4.F, pos.y + thumbSize + 8.F),
                        IM_COL32(230, 234, 240, 245),
                        shortName.c_str());
                    if (hovered) {
                        ImGui::SetTooltip("Folder: %s", pathToUtf8Str(dir).c_str());
                    }
                    if (clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        m_currentDir = dir;
                    }
                    ImGui::PopID();
                }

                // Asset cards with real thumbnails.
                for (const ContentBrowserItem* item : matchedItems) {
                    ImGui::TableNextColumn();
                    ImGui::PushID(cardId++);
                    const ImVec2 pos = ImGui::GetCursorScreenPos();
                    const bool isVisible = ImGui::IsRectVisible(ImVec2(cardW, cardH));
                    ThumbnailView thumb{};
                    if (isVisible) {
                        thumb = thumbnails.requestVisible(
                            item->relativePath,
                            item->kind,
                            item->mtimeTicks,
                            item->fileSize,
                            item->contentFingerprint);
                    }
                    const bool isSelected = (m_selectedKey == item->relativeUtf8);
                    if (isSelected) {
                        selectedItem = item;
                        selectedThumb = thumb;
                    }

                    const bool clicked =
                        ImGui::InvisibleButton("##asset_card", ImVec2(cardW, cardH));
                    const bool hovered = ImGui::IsItemHovered();

                    if (clicked) {
                        m_selectedKey = item->relativeUtf8;
                        selectedItem = item;
                        selectedThumb = thumb;
                    }

                    const ImVec2 maxPt(pos.x + cardW, pos.y + cardH);
                    const ImU32 bgCol = isSelected ? IM_COL32(40, 66, 104, 235)
                                                   : (hovered ? IM_COL32(38, 44, 54, 225)
                                                              : IM_COL32(24, 28, 34, 215));
                    const ImU32 borderCol = isSelected ? IM_COL32(95, 168, 255, 255)
                                                       : (hovered ? IM_COL32(120, 145, 180, 220)
                                                                  : IM_COL32(52, 58, 70, 180));
                    dl->AddRectFilled(pos, maxPt, bgCol, 4.F);
                    dl->AddRect(pos, maxPt, borderCol, 4.F, 0, isSelected ? 1.8F : 1.0F);

                    const ImVec2 imgMin(pos.x + 6.F, pos.y + 4.F);
                    const ImVec2 imgMax(imgMin.x + thumbSize, imgMin.y + thumbSize);
                    if (thumb.state == ThumbnailState::Ready && thumb.texture.valid()) {
                        const auto texId =
                            static_cast<ImTextureID>(runtime::packOverlayTextureId(thumb.texture));
                        dl->AddImage(ImTextureRef(texId), imgMin, imgMax);
                    } else {
                        dl->AddRectFilled(imgMin, imgMax, IM_COL32(18, 21, 27, 235), 3.F);
                        const char* statusText =
                            (thumb.state == ThumbnailState::Failed) ? "ERR" : "Loading...";
                        const ImU32 statusCol = (thumb.state == ThumbnailState::Failed)
                                                    ? IM_COL32(240, 92, 92, 245)
                                                    : IM_COL32(148, 162, 182, 220);
                        const ImVec2 ts = ImGui::CalcTextSize(statusText);
                        dl->AddText(
                            ImVec2(
                                imgMin.x + (thumbSize - ts.x) * 0.5F,
                                imgMin.y + (thumbSize - ts.y) * 0.5F),
                            statusCol,
                            statusText);
                    }

                    // Compact corner type tag.
                    const char* tag = kindTag(item->kind);
                    const ImVec2 tagSz = ImGui::CalcTextSize(tag);
                    const ImVec2 tagMax(imgMax.x - 2.F, imgMin.y + tagSz.y + 4.F);
                    const ImVec2 tagMin(tagMax.x - tagSz.x - 8.F, imgMin.y + 2.F);
                    dl->AddRectFilled(tagMin, tagMax, kindBadgeColor(item->kind), 3.F);
                    dl->AddText(
                        ImVec2(tagMin.x + 4.F, tagMin.y + 1.F), IM_COL32(245, 248, 252, 250), tag);

                    // Error badge at top-left if thumbnail generation failed.
                    if (thumb.state == ThumbnailState::Failed) {
                        dl->AddRectFilled(
                            ImVec2(imgMin.x + 2.F, imgMin.y + 2.F),
                            ImVec2(imgMin.x + 18.F, imgMin.y + 18.F),
                            IM_COL32(205, 52, 52, 240),
                            3.F);
                        dl->AddText(
                            ImVec2(imgMin.x + 8.F, imgMin.y + 2.F),
                            IM_COL32(255, 255, 255, 255),
                            "!");
                    }

                    // Ellipsized filename below preview.
                    const std::string shortName = ellipsizeLabel(item->displayName, cardW - 8.F);
                    dl->AddText(
                        ImVec2(pos.x + 4.F, imgMax.y + 5.F),
                        IM_COL32(228, 234, 242, 245),
                        shortName.c_str());

                    if (hovered) {
                        if (thumb.state == ThumbnailState::Failed && !thumb.errorMessage.empty()) {
                            ImGui::SetTooltip(
                                "%s\nPath: %s\nSize: %s\nPreview Error: %s",
                                item->displayName.c_str(),
                                item->relativeUtf8.c_str(),
                                formatBytes(item->fileSize).c_str(),
                                thumb.errorMessage.c_str());
                        } else {
                            ImGui::SetTooltip(
                                "%s\nPath: %s\nSize: %s",
                                item->displayName.c_str(),
                                item->relativeUtf8.c_str(),
                                formatBytes(item->fileSize).c_str());
                        }
                    }

                    if (item->kind == AssetEntryKind::Mesh) {
                        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
                            ImGui::SetDragDropPayload(
                                "AR_ASSET_MESH",
                                item->relativeUtf8.c_str(),
                                item->relativeUtf8.size() + 1u);
                            ImGui::Text("Spawn %s", item->displayName.c_str());
                            ImGui::EndDragDropSource();
                        }
                        if (clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            ContentBrowserSpawnAction req{};
                            req.assetRef = item->relativePath;
                            req.name = item->relativePath.stem().string();
                            req.localTransform.position = defaultSpawnPos(activeCamera);
                            outActions.spawnMesh = std::move(req);
                        }
                    } else if (
                        item->kind == AssetEntryKind::Hdr && clicked &&
                        ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        runtime::EnvironmentRequest req{};
                        req.kind = runtime::EnvironmentSourceKind::HdrFile;
                        req.hdrPath = m_assetRoot / item->relativePath;
#ifdef NDEBUG
                        req.bakeSettings.skyboxExtent = 1024u;
                        req.bakeSettings.maxBakeBytes = 128u * 1024u * 1024u;
#else
                        req.bakeSettings.skyboxExtent = 512u;
#endif
                        runtime::SkySettings nextSky = activeSkySettings;
                        nextSky.renderSkybox = true;
                        req.applySkySettings = nextSky;
                        outActions.loadEnvironment = std::move(req);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
        }
    }
    ImGui::EndChild();

    // --- Bottom selected asset info strip ---
    ImGui::Separator();
    if (selectedItem != nullptr) {
        const char* thumbLabel = "Unloaded";
        if (selectedThumb.state == ThumbnailState::Ready) {
            thumbLabel = "Preview Ready";
        } else if (selectedThumb.state == ThumbnailState::Pending) {
            thumbLabel = "Generating Preview...";
        } else if (selectedThumb.state == ThumbnailState::Failed) {
            thumbLabel = "Preview Failed";
        }
        ImGui::TextDisabled(
            "Selected: %s | %s | %s | %s",
            selectedItem->relativeUtf8.c_str(),
            kindTag(selectedItem->kind),
            formatBytes(selectedItem->fileSize).c_str(),
            thumbLabel);
    } else {
        const auto s = thumbnails.stats();
        ImGui::TextDisabled(
            "Thumbnails: %zu ready, %zu pending, %zu failed | Drag Mesh to Scene View or "
            "double-click",
            s.readyCount,
            s.pendingCount,
            s.failedCount);
    }

    ImGui::End();
}

} // namespace ar::app
