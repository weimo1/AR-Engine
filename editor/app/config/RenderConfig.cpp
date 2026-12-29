#include "editor/app/config/RenderConfig.h"

#include <algorithm>
#include <limits>
#include <set>
#include <sstream>

namespace ar::app {
namespace {

namespace fs = std::filesystem;

std::string pathToUtf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

const core::CVarValue* findOverride(
    const std::vector<std::pair<std::string, core::CVarValue>>& map,
    std::string_view key) noexcept {
    for (const auto& [k, v] : map) {
        if (k == key) {
            return &v;
        }
    }
    return nullptr;
}

void upsertOverride(
    std::vector<std::pair<std::string, core::CVarValue>>& map,
    std::string_view key,
    const core::CVarValue& value) {
    for (auto& [k, v] : map) {
        if (k == key) {
            v = value;
            return;
        }
    }
    map.emplace_back(std::string(key), value);
}

void eraseOverride(
    std::vector<std::pair<std::string, core::CVarValue>>& map, std::string_view key) {
    std::erase_if(map, [key](const auto& kv) { return kv.first == key; });
}

bool containsKey(const std::vector<std::string>& keys, std::string_view key) noexcept {
    return std::ranges::find(keys, key) != keys.end();
}

void eraseKey(std::vector<std::string>& keys, std::string_view key) {
    std::erase(keys, key);
}

} // namespace

RenderConfigStore::RenderConfigStore() {
    const render::PostProcessSettings factory{};
    const render::DirectionalShadowSettings factoryShadow{};
    const render::HzbSettings factoryHzb{};
    for (const auto& desc : renderConfigKeyDescriptors()) {
        const core::CVarValue defVal =
            isManagedShadowKey(desc.key)
                ? readManagedShadowField(factoryShadow, desc.key)
                : (isManagedHzbKey(desc.key) ? readManagedHzbField(factoryHzb, desc.key)
                                             : readManagedPostProcessField(factory, desc.key));
        if (desc.isBool) {
            static_cast<void>(m_registry.registerBool(
                desc.key,
                std::get<bool>(defVal),
                desc.description,
                core::CVarFlags::EditorVisible));
        } else if (desc.isInt) {
            static_cast<void>(m_registry.registerInt(
                desc.key,
                std::get<std::int32_t>(defVal),
                desc.minInt,
                desc.maxInt,
                desc.description,
                core::CVarFlags::EditorVisible));
        } else {
            const float upper = desc.hasMax ? desc.maxFloat : (std::numeric_limits<float>::max)();
            static_cast<void>(m_registry.registerFloat(
                desc.key,
                std::get<float>(defVal),
                desc.minFloat,
                upper,
                desc.description,
                core::CVarFlags::EditorVisible));
        }
    }
    m_lastCommittedManaged = factory;
    m_lastCommittedShadow = factoryShadow;
    m_lastCommittedHzb = factoryHzb;
    rebuildCachedSnapshot();
}

RenderConfigLoadReport RenderConfigStore::load(
    RenderConfigBaseline baseline,
    const fs::path& projectIniPath,
    const fs::path& userIniPath,
    const fs::path& defaultExportPath,
    const render::PostProcessSettings& preserveUnmanaged,
    const render::DirectionalShadowSettings& preserveUnmanagedShadow,
    const render::HzbSettings& preserveUnmanagedHzb) {
    m_baseline = baseline;
    m_projectIniPath = projectIniPath;
    m_userIniPath = userIniPath;
    m_defaultExportPath = defaultExportPath;
    m_projectOverrides.clear();
    m_userOverrides.clear();
    m_userUnknownEntries.clear();
    m_sessionOverrides.clear();
    m_sessionClearedKeys.clear();
    m_warnings.clear();
    m_errors.clear();
    m_userIniCorrupted = false;

    RenderConfigLoadReport report{};

    ParsedIniLayer project = parseRenderIniFile(projectIniPath);
    for (auto& w : project.warnings) {
        report.warnings.push_back(w);
        m_warnings.push_back(std::move(w));
    }
    if (project.ok) {
        m_projectOverrides = std::move(project.knownOverrides);
        report.projectIniLoaded = project.filePresent;
    } else {
        for (auto& e : project.errors) {
            report.errors.push_back(e);
            m_errors.push_back(std::move(e));
        }
    }

    ParsedIniLayer user = parseRenderIniFile(userIniPath);
    for (auto& w : user.warnings) {
        report.warnings.push_back(w);
        m_warnings.push_back(std::move(w));
    }
    if (user.ok) {
        m_userOverrides = std::move(user.knownOverrides);
        m_userUnknownEntries = std::move(user.unknownEntries);
        report.userIniLoaded = user.filePresent;
    } else {
        m_userIniCorrupted = user.filePresent;
        report.userIniCorrupted = m_userIniCorrupted;
        for (auto& e : user.errors) {
            report.errors.push_back(e);
            m_errors.push_back(std::move(e));
        }
    }

    const render::PostProcessSettings resolved =
        resolveWithMaps(preserveUnmanaged, m_sessionOverrides, m_sessionClearedKeys);
    const render::DirectionalShadowSettings resolvedShadow =
        resolveShadowWithMaps(preserveUnmanagedShadow, m_sessionOverrides, m_sessionClearedKeys);
    const render::HzbSettings resolvedHzb =
        resolveHzbWithMaps(preserveUnmanagedHzb, m_sessionOverrides, m_sessionClearedKeys);
    if (resolved != m_lastCommittedManaged || resolvedShadow != m_lastCommittedShadow ||
        resolvedHzb != m_lastCommittedHzb || m_effectiveRevision == 0u) {
        ++m_effectiveRevision;
        m_lastCommittedManaged = resolved;
        m_lastCommittedShadow = resolvedShadow;
        m_lastCommittedHzb = resolvedHzb;
    }
    syncRegistry(resolved, resolvedShadow, resolvedHzb);
    rebuildCachedSnapshot();
    report.resolved = resolved;
    report.resolvedShadow = resolvedShadow;
    report.resolvedHzb = resolvedHzb;
    return report;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stagePostProcessEdit(
    const render::PostProcessSettings& currentActive,
    const render::PostProcessSettings& requested) const {
    if (!render::isValidPostProcessSettings(requested)) {
        return std::unexpected("requested PostProcessSettings failed range validation");
    }
    StagedRenderConfigEdit staged{};
    staged.candidate = requested;
    staged.candidateShadow = m_lastCommittedShadow;
    staged.candidateHzb = m_lastCommittedHzb;
    staged.affectsPostProcess = true;
    staged.kind = StagedRenderConfigEdit::Kind::DiffPostProcess;

    for (const auto& desc : renderConfigKeyDescriptors()) {
        if (isManagedShadowKey(desc.key) || isManagedHzbKey(desc.key)) {
            continue;
        }
        const core::CVarValue curVal = readManagedPostProcessField(currentActive, desc.key);
        const core::CVarValue reqVal = readManagedPostProcessField(requested, desc.key);
        if (auto ok = validateRenderConfigValue(desc, reqVal); !ok) {
            return std::unexpected(std::string(desc.key) + ": " + ok.error());
        }
        if (!cvarValuesEqual(curVal, reqVal)) {
            staged.changedValues.emplace_back(std::string(desc.key), reqVal);
            staged.anyManagedChange = true;
            staged.anyEffectiveValueChange = true;
            staged.anySourceChange = true;
        }
    }
    if (!staged.anyManagedChange && currentActive != requested) {
        staged.anyEffectiveValueChange = true;
    }
    return staged;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stageShadowEdit(
    const render::DirectionalShadowSettings& currentActive,
    const render::DirectionalShadowSettings& requested) const {
    if (!requested.valid()) {
        return std::unexpected("requested DirectionalShadowSettings failed range validation");
    }
    StagedRenderConfigEdit staged{};
    staged.candidate = m_lastCommittedManaged;
    staged.candidateShadow = requested;
    staged.candidateHzb = m_lastCommittedHzb;
    staged.affectsShadow = true;
    staged.kind = StagedRenderConfigEdit::Kind::DiffShadow;

    for (const auto& desc : renderConfigKeyDescriptors()) {
        if (!isManagedShadowKey(desc.key)) {
            continue;
        }
        const core::CVarValue curVal = readManagedShadowField(currentActive, desc.key);
        const core::CVarValue reqVal = readManagedShadowField(requested, desc.key);
        if (auto ok = validateRenderConfigValue(desc, reqVal); !ok) {
            return std::unexpected(std::string(desc.key) + ": " + ok.error());
        }
        if (!cvarValuesEqual(curVal, reqVal)) {
            staged.changedValues.emplace_back(std::string(desc.key), reqVal);
            staged.anyManagedChange = true;
            staged.anyEffectiveValueChange = true;
            staged.anySourceChange = true;
        }
    }
    if (!staged.anyManagedChange && currentActive != requested) {
        staged.anyEffectiveValueChange = true;
    }
    return staged;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stageHzbEdit(
    const render::HzbSettings& currentActive, const render::HzbSettings& requested) const {
    if (!requested.valid()) {
        return std::unexpected("requested HzbSettings failed range validation");
    }
    StagedRenderConfigEdit staged{};
    staged.candidate = m_lastCommittedManaged;
    staged.candidateShadow = m_lastCommittedShadow;
    staged.candidateHzb = requested;
    staged.affectsHzb = true;
    staged.kind = StagedRenderConfigEdit::Kind::DiffHzb;

    for (const auto& desc : renderConfigKeyDescriptors()) {
        if (!isManagedHzbKey(desc.key)) {
            continue;
        }
        const core::CVarValue curVal = readManagedHzbField(currentActive, desc.key);
        const core::CVarValue reqVal = readManagedHzbField(requested, desc.key);
        if (auto ok = validateRenderConfigValue(desc, reqVal); !ok) {
            return std::unexpected(std::string(desc.key) + ": " + ok.error());
        }
        if (!cvarValuesEqual(curVal, reqVal)) {
            staged.changedValues.emplace_back(std::string(desc.key), reqVal);
            staged.anyManagedChange = true;
            staged.anyEffectiveValueChange = true;
            staged.anySourceChange = true;
        }
    }
    if (!staged.anyManagedChange && currentActive != requested) {
        staged.anyEffectiveValueChange = true;
    }
    return staged;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stageClearUserOverride(
    std::string_view key,
    const render::PostProcessSettings& currentActive,
    const render::DirectionalShadowSettings& currentActiveShadow,
    const render::HzbSettings& currentActiveHzb) const {
    if (!findRenderConfigDescriptor(key)) {
        return std::unexpected("unknown render config key: " + std::string(key));
    }
    auto nextSessionOv = m_sessionOverrides;
    auto nextSessionClr = m_sessionClearedKeys;
    eraseOverride(nextSessionOv, key);
    if (findOverride(m_userOverrides, key) != nullptr && !containsKey(nextSessionClr, key)) {
        nextSessionClr.emplace_back(key);
    }

    const ConfigValueSource oldSrc = sourceForKey(key, m_sessionOverrides, m_sessionClearedKeys);
    const ConfigValueSource newSrc = sourceForKey(key, nextSessionOv, nextSessionClr);

    const bool shadowKey = isManagedShadowKey(key);
    const bool hzbKey = isManagedHzbKey(key);
    StagedRenderConfigEdit staged{};
    staged.kind = StagedRenderConfigEdit::Kind::ClearUserOverride;
    staged.targetKey = std::string(key);
    staged.affectsPostProcess = !shadowKey && !hzbKey;
    staged.affectsShadow = shadowKey;
    staged.affectsHzb = hzbKey;
    staged.candidate = staged.affectsPostProcess
                           ? resolveWithMaps(currentActive, nextSessionOv, nextSessionClr)
                           : currentActive;
    staged.candidateShadow =
        shadowKey ? resolveShadowWithMaps(currentActiveShadow, nextSessionOv, nextSessionClr)
                  : currentActiveShadow;
    staged.candidateHzb = hzbKey
                              ? resolveHzbWithMaps(currentActiveHzb, nextSessionOv, nextSessionClr)
                              : currentActiveHzb;
    staged.anyEffectiveValueChange = shadowKey ? (staged.candidateShadow != currentActiveShadow)
                                               : (hzbKey ? (staged.candidateHzb != currentActiveHzb)
                                                         : (staged.candidate != currentActive));
    staged.anySourceChange = (oldSrc != newSrc) || (nextSessionOv != m_sessionOverrides) ||
                             (nextSessionClr != m_sessionClearedKeys);
    staged.anyManagedChange = staged.anyEffectiveValueChange || staged.anySourceChange;
    return staged;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stageResetToFactory(
    std::string_view key,
    const render::PostProcessSettings& currentActive,
    const render::DirectionalShadowSettings& currentActiveShadow,
    const render::HzbSettings& currentActiveHzb) const {
    if (!findRenderConfigDescriptor(key)) {
        return std::unexpected("unknown render config key: " + std::string(key));
    }
    const bool shadowKey = isManagedShadowKey(key);
    const bool hzbKey = isManagedHzbKey(key);
    const render::PostProcessSettings factory{};
    const render::DirectionalShadowSettings factoryShadow{};
    const render::HzbSettings factoryHzb{};
    const core::CVarValue factoryVal = shadowKey
                                           ? readManagedShadowField(factoryShadow, key)
                                           : (hzbKey ? readManagedHzbField(factoryHzb, key)
                                                     : readManagedPostProcessField(factory, key));

    auto nextSessionOv = m_sessionOverrides;
    auto nextSessionClr = m_sessionClearedKeys;
    eraseKey(nextSessionClr, key);
    upsertOverride(nextSessionOv, key, factoryVal);

    const ConfigValueSource oldSrc = sourceForKey(key, m_sessionOverrides, m_sessionClearedKeys);
    const ConfigValueSource newSrc = sourceForKey(key, nextSessionOv, nextSessionClr);

    StagedRenderConfigEdit staged{};
    staged.kind = StagedRenderConfigEdit::Kind::ResetToFactory;
    staged.targetKey = std::string(key);
    staged.affectsPostProcess = !shadowKey && !hzbKey;
    staged.affectsShadow = shadowKey;
    staged.affectsHzb = hzbKey;
    staged.candidate = staged.affectsPostProcess
                           ? resolveWithMaps(currentActive, nextSessionOv, nextSessionClr)
                           : currentActive;
    staged.candidateShadow =
        shadowKey ? resolveShadowWithMaps(currentActiveShadow, nextSessionOv, nextSessionClr)
                  : currentActiveShadow;
    staged.candidateHzb = hzbKey
                              ? resolveHzbWithMaps(currentActiveHzb, nextSessionOv, nextSessionClr)
                              : currentActiveHzb;
    staged.changedValues.emplace_back(std::string(key), factoryVal);
    staged.anyEffectiveValueChange = shadowKey ? (staged.candidateShadow != currentActiveShadow)
                                               : (hzbKey ? (staged.candidateHzb != currentActiveHzb)
                                                         : (staged.candidate != currentActive));
    staged.anySourceChange = (oldSrc != newSrc) || (nextSessionOv != m_sessionOverrides) ||
                             (nextSessionClr != m_sessionClearedKeys);
    staged.anyManagedChange = staged.anyEffectiveValueChange || staged.anySourceChange;
    return staged;
}

void RenderConfigStore::commitStagedEdit(const StagedRenderConfigEdit& staged) {
    switch (staged.kind) {
    case StagedRenderConfigEdit::Kind::None:
        return;
    case StagedRenderConfigEdit::Kind::DiffPostProcess:
    case StagedRenderConfigEdit::Kind::DiffShadow:
    case StagedRenderConfigEdit::Kind::DiffHzb:
        for (const auto& [k, v] : staged.changedValues) {
            eraseKey(m_sessionClearedKeys, k);
            upsertOverride(m_sessionOverrides, k, v);
        }
        break;
    case StagedRenderConfigEdit::Kind::ClearUserOverride:
        eraseOverride(m_sessionOverrides, staged.targetKey);
        if (findOverride(m_userOverrides, staged.targetKey) != nullptr) {
            if (!containsKey(m_sessionClearedKeys, staged.targetKey)) {
                m_sessionClearedKeys.push_back(staged.targetKey);
            }
        }
        break;
    case StagedRenderConfigEdit::Kind::ResetToFactory:
        eraseKey(m_sessionClearedKeys, staged.targetKey);
        for (const auto& [k, v] : staged.changedValues) {
            upsertOverride(m_sessionOverrides, k, v);
        }
        break;
    }

    if (staged.anyEffectiveValueChange) {
        ++m_effectiveRevision;
        if (staged.affectsPostProcess) {
            m_lastCommittedManaged = staged.candidate;
        }
        if (staged.affectsShadow) {
            m_lastCommittedShadow = staged.candidateShadow;
        }
        if (staged.affectsHzb) {
            m_lastCommittedHzb = staged.candidateHzb;
        }
        syncRegistry(m_lastCommittedManaged, m_lastCommittedShadow, m_lastCommittedHzb);
    }
    if (staged.anyEffectiveValueChange || staged.anySourceChange) {
        rebuildCachedSnapshot();
    }
}

std::expected<void, std::string>
RenderConfigStore::saveUserIni(const AtomicReplaceFn& replaceOverride) {
    if (m_userIniPath.empty()) {
        return std::unexpected("user.ini path is not configured");
    }
    if (m_userIniCorrupted) {
        return std::unexpected(
            "refusing to overwrite corrupted user.ini; back up or fix the file first: " +
            pathToUtf8(m_userIniPath));
    }

    auto mergedUser = m_userOverrides;
    for (const auto& cleared : m_sessionClearedKeys) {
        eraseOverride(mergedUser, cleared);
    }
    for (const auto& [k, v] : m_sessionOverrides) {
        upsertOverride(mergedUser, k, v);
    }

    std::ostringstream oss;
    oss << "; AR Engine user rendering overrides (saved explicitly from Render Settings).\n";
    oss << "; Only keys explicitly overridden by the user are stored here.\n";

    const auto& descriptors = renderConfigKeyDescriptors();
    std::vector<std::string_view> sections;
    for (const auto& desc : descriptors) {
        if (std::ranges::find(sections, desc.section) == sections.end()) {
            sections.push_back(desc.section);
        }
    }

    for (const auto section : sections) {
        bool wroteSectionHeader = false;
        for (const auto& desc : descriptors) {
            if (desc.section != section) {
                continue;
            }
            if (const auto* val = findOverride(mergedUser, desc.key)) {
                if (!wroteSectionHeader) {
                    oss << "\n[" << section << "]\n";
                    wroteSectionHeader = true;
                }
                oss << desc.key << "=" << formatRenderConfigValue(*val) << "\n";
            }
        }
        for (const auto& unk : m_userUnknownEntries) {
            if (unk.section == section) {
                if (!wroteSectionHeader) {
                    oss << "\n[" << section << "]\n";
                    wroteSectionHeader = true;
                }
                oss << unk.rawLine << "\n";
            }
        }
    }

    std::set<std::string> extraSections;
    for (const auto& unk : m_userUnknownEntries) {
        if (std::ranges::find(sections, std::string_view(unk.section)) == sections.end()) {
            extraSections.insert(unk.section);
        }
    }
    for (const auto& sec : extraSections) {
        if (!sec.empty()) {
            oss << "\n[" << sec << "]\n";
        } else {
            oss << "\n";
        }
        for (const auto& unk : m_userUnknownEntries) {
            if (unk.section == sec) {
                oss << unk.rawLine << "\n";
            }
        }
    }

    // atomicWriteIniFile validates serialized payload against UTF-8, size, line length & key count.
    if (auto written = atomicWriteIniFile(m_userIniPath, oss.str(), replaceOverride); !written) {
        return std::unexpected(written.error());
    }

    m_userOverrides = std::move(mergedUser);
    m_sessionOverrides.clear();
    m_sessionClearedKeys.clear();
    rebuildCachedSnapshot();
    return {};
}

std::expected<void, std::string>
RenderConfigStore::exportDefaultIni(const AtomicReplaceFn& replaceOverride) const {
    if (m_defaultExportPath.empty()) {
        return std::unexpected("default.ini export path is not configured");
    }
    const render::PostProcessSettings baselinePp = sceneBaselinePostProcess(m_baseline);
    const render::DirectionalShadowSettings baselineShadow = sceneBaselineShadow(m_baseline);
    const render::HzbSettings baselineHzb = sceneBaselineHzb(m_baseline);
    std::ostringstream oss;
    oss << "; AR Engine factory rendering defaults reference (read-only export).\n";
    oss << "; Baseline: "
        << (m_baseline == RenderConfigBaseline::Showcase ? "Showcase" : "Standard") << "\n";
    oss << "; This file is never read on startup. Copy desired entries into config/rendering.ini\n";
    oss << "; or editor/config/user.ini to override.\n";

    std::string_view lastSection;
    for (const auto& desc : renderConfigKeyDescriptors()) {
        if (desc.section != lastSection) {
            oss << "\n[" << desc.section << "]\n";
            lastSection = desc.section;
        }
        oss << "; " << desc.description << "\n";
        const core::CVarValue val =
            isManagedShadowKey(desc.key)
                ? readManagedShadowField(baselineShadow, desc.key)
                : (isManagedHzbKey(desc.key) ? readManagedHzbField(baselineHzb, desc.key)
                                             : readManagedPostProcessField(baselinePp, desc.key));
        oss << desc.key << "=" << formatRenderConfigValue(val) << "\n";
    }
    return atomicWriteIniFile(m_defaultExportPath, oss.str(), replaceOverride);
}

render::PostProcessSettings RenderConfigStore::resolveWithMaps(
    const render::PostProcessSettings& preserveUnmanaged,
    const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
    const std::vector<std::string>& sessionClr) const {
    render::PostProcessSettings out = preserveUnmanaged;
    const render::PostProcessSettings base = sceneBaselinePostProcess(m_baseline);
    for (const auto& desc : renderConfigKeyDescriptors()) {
        if (isManagedShadowKey(desc.key) || isManagedHzbKey(desc.key) || desc.key == "r.aa.mode") {
            continue;
        }
        core::CVarValue val = readManagedPostProcessField(base, desc.key);
        if (const auto* proj = findOverride(m_projectOverrides, desc.key)) {
            val = *proj;
        }
        if (!containsKey(sessionClr, desc.key)) {
            if (const auto* usr = findOverride(m_userOverrides, desc.key)) {
                val = *usr;
            }
        }
        if (const auto* ses = findOverride(sessionOv, desc.key)) {
            val = *ses;
        }
        writeManagedPostProcessField(out, desc.key, val);
    }
    // TA-08 INI migration rule: legacy files without explicit `r.aa.mode` inherit `r.fxaa.enabled`
    // (out.aaMode stays std::nullopt); explicit `r.aa.mode` from any layer takes precedence.
    std::optional<core::CVarValue> explicitAaMode;
    if (const auto* proj = findOverride(m_projectOverrides, "r.aa.mode")) {
        explicitAaMode = *proj;
    }
    if (!containsKey(sessionClr, "r.aa.mode")) {
        if (const auto* usr = findOverride(m_userOverrides, "r.aa.mode")) {
            explicitAaMode = *usr;
        }
    }
    if (const auto* ses = findOverride(sessionOv, "r.aa.mode")) {
        explicitAaMode = *ses;
    }
    if (explicitAaMode.has_value()) {
        writeManagedPostProcessField(out, "r.aa.mode", *explicitAaMode);
    } else {
        out.aaMode.reset();
    }
    return out;
}

render::DirectionalShadowSettings RenderConfigStore::resolveShadowWithMaps(
    const render::DirectionalShadowSettings& preserveUnmanaged,
    const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
    const std::vector<std::string>& sessionClr) const {
    render::DirectionalShadowSettings out = preserveUnmanaged;
    const render::DirectionalShadowSettings base = sceneBaselineShadow(m_baseline);
    for (const auto& desc : renderConfigKeyDescriptors()) {
        if (!isManagedShadowKey(desc.key)) {
            continue;
        }
        core::CVarValue val = readManagedShadowField(base, desc.key);
        if (const auto* proj = findOverride(m_projectOverrides, desc.key)) {
            val = *proj;
        }
        if (!containsKey(sessionClr, desc.key)) {
            if (const auto* usr = findOverride(m_userOverrides, desc.key)) {
                val = *usr;
            }
        }
        if (const auto* ses = findOverride(sessionOv, desc.key)) {
            val = *ses;
        }
        writeManagedShadowField(out, desc.key, val);
    }
    return out;
}

render::HzbSettings RenderConfigStore::resolveHzbWithMaps(
    const render::HzbSettings& preserveUnmanaged,
    const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
    const std::vector<std::string>& sessionClr) const {
    render::HzbSettings out = preserveUnmanaged;
    const render::HzbSettings base = sceneBaselineHzb(m_baseline);
    for (const auto& desc : renderConfigKeyDescriptors()) {
        if (!isManagedHzbKey(desc.key)) {
            continue;
        }
        core::CVarValue val = readManagedHzbField(base, desc.key);
        if (const auto* proj = findOverride(m_projectOverrides, desc.key)) {
            val = *proj;
        }
        if (!containsKey(sessionClr, desc.key)) {
            if (const auto* usr = findOverride(m_userOverrides, desc.key)) {
                val = *usr;
            }
        }
        if (const auto* ses = findOverride(sessionOv, desc.key)) {
            val = *ses;
        }
        writeManagedHzbField(out, desc.key, val);
    }
    return out;
}

ConfigValueSource RenderConfigStore::sourceForKey(
    std::string_view key,
    const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
    const std::vector<std::string>& sessionClr) const noexcept {
    if (findOverride(sessionOv, key) != nullptr) {
        return ConfigValueSource::SessionEdit;
    }
    if (!containsKey(sessionClr, key) && findOverride(m_userOverrides, key) != nullptr) {
        return ConfigValueSource::UserIni;
    }
    if (findOverride(m_projectOverrides, key) != nullptr) {
        return ConfigValueSource::ProjectIni;
    }
    if (isManagedShadowKey(key)) {
        const render::DirectionalShadowSettings factory{};
        const render::DirectionalShadowSettings base = sceneBaselineShadow(m_baseline);
        if (!cvarValuesEqual(
                readManagedShadowField(factory, key), readManagedShadowField(base, key))) {
            return ConfigValueSource::SceneBaseline;
        }
        return ConfigValueSource::FactoryDefault;
    }
    if (isManagedHzbKey(key)) {
        const render::HzbSettings factory{};
        const render::HzbSettings base = sceneBaselineHzb(m_baseline);
        if (!cvarValuesEqual(readManagedHzbField(factory, key), readManagedHzbField(base, key))) {
            return ConfigValueSource::SceneBaseline;
        }
        return ConfigValueSource::FactoryDefault;
    }
    const render::PostProcessSettings factory{};
    const render::PostProcessSettings base = sceneBaselinePostProcess(m_baseline);
    if (!cvarValuesEqual(
            readManagedPostProcessField(factory, key), readManagedPostProcessField(base, key))) {
        return ConfigValueSource::SceneBaseline;
    }
    return ConfigValueSource::FactoryDefault;
}

void RenderConfigStore::syncRegistry(
    const render::PostProcessSettings& effective,
    const render::DirectionalShadowSettings& effectiveShadow,
    const render::HzbSettings& effectiveHzb) {
    for (const auto& desc : renderConfigKeyDescriptors()) {
        const core::CVarValue val =
            isManagedShadowKey(desc.key)
                ? readManagedShadowField(effectiveShadow, desc.key)
                : (isManagedHzbKey(desc.key) ? readManagedHzbField(effectiveHzb, desc.key)
                                             : readManagedPostProcessField(effective, desc.key));
        if (desc.isBool) {
            static_cast<void>(m_registry.setBool(desc.key, std::get<bool>(val)));
        } else if (desc.isInt) {
            static_cast<void>(m_registry.setInt(desc.key, std::get<std::int32_t>(val)));
        } else {
            static_cast<void>(m_registry.setFloat(desc.key, std::get<float>(val)));
        }
    }
}

void RenderConfigStore::rebuildCachedSnapshot() {
    RenderConfigSnapshot snap{};
    snap.baseline = m_baseline;
    snap.hasUnsavedChanges = hasUnsavedChanges();
    snap.userIniCorrupted = m_userIniCorrupted;
    snap.effectiveRevision = m_effectiveRevision;
    snap.projectIniPath = m_projectIniPath;
    snap.userIniPath = m_userIniPath;
    snap.defaultExportPath = m_defaultExportPath;
    snap.warnings = m_warnings;
    snap.errors = m_errors;

    const auto& descriptors = renderConfigKeyDescriptors();
    for (std::size_t i = 0u; i < descriptors.size(); ++i) {
        const auto& desc = descriptors[i];
        const bool inUser = findOverride(m_userOverrides, desc.key) != nullptr;
        const bool inSessionOv = findOverride(m_sessionOverrides, desc.key) != nullptr;
        const bool inSessionClr = containsKey(m_sessionClearedKeys, desc.key);
        snap.keys[i] = RenderConfigKeySnapshot{
            std::string(desc.key),
            std::string(desc.section),
            sourceForKey(desc.key, m_sessionOverrides, m_sessionClearedKeys),
            (inUser && !inSessionClr) || inSessionOv,
            inSessionOv || inSessionClr,
        };
    }
    m_cachedSnapshot = std::move(snap);
}

} // namespace ar::app
