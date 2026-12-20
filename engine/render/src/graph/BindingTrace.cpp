#include "render/graph/BindingTrace.h"

#include <sstream>
#include <utility>

namespace ar::render {

namespace {

[[nodiscard]] const char* backendName(rhi::BindingBackend backend) noexcept {
    switch (backend) {
    case rhi::BindingBackend::DescriptorSet13:
        return "Vulkan 1.3 DescriptorSet";
    case rhi::BindingBackend::DescriptorHeap14:
        return "Vulkan 1.4 DescriptorHeap";
    }
    return "UnknownBackend";
}

[[nodiscard]] const char* commitStateName(BindingTraceCommitState state) noexcept {
    switch (state) {
    case BindingTraceCommitState::Recorded:
        return "Recorded";
    case BindingTraceCommitState::Submitted:
        return "Submitted";
    case BindingTraceCommitState::Aborted:
        return "Aborted";
    case BindingTraceCommitState::ConservativelyRetired:
        return "ConservativelyRetired";
    }
    return "Unknown";
}

[[nodiscard]] const char* bindlessKindName(rhi::BindlessKind kind) noexcept {
    switch (kind) {
    case rhi::BindlessKind::SampledImage:
        return "SampledImage";
    case rhi::BindlessKind::StorageImage:
        return "StorageImage";
    case rhi::BindlessKind::UniformBuffer:
        return "UniformBuffer";
    case rhi::BindlessKind::StorageBuffer:
        return "StorageBuffer";
    case rhi::BindlessKind::Sampler:
        return "Sampler";
    }
    return "UnknownKind";
}

[[nodiscard]] const char* formatShortName(rhi::Format format) noexcept {
    switch (format) {
    case rhi::Format::Undefined:
        return "Undefined";
    case rhi::Format::R8Unorm:
        return "R8Unorm";
    case rhi::Format::Rg8Unorm:
        return "Rg8Unorm";
    case rhi::Format::Rgba8Unorm:
        return "Rgba8Unorm";
    case rhi::Format::Rgba8Srgb:
        return "Rgba8Srgb";
    case rhi::Format::Bgra8Unorm:
        return "Bgra8Unorm";
    case rhi::Format::Bgra8Srgb:
        return "Bgra8Srgb";
    case rhi::Format::R16Float:
        return "R16Float";
    case rhi::Format::Rg16Float:
        return "Rg16Float";
    case rhi::Format::Rgba16Float:
        return "Rgba16Float";
    case rhi::Format::R32Float:
        return "R32Float";
    case rhi::Format::Rg32Float:
        return "Rg32Float";
    case rhi::Format::Rgb32Float:
        return "Rgb32Float";
    case rhi::Format::Rgba32Float:
        return "Rgba32Float";
    case rhi::Format::R32Uint:
        return "R32Uint";
    case rhi::Format::Rg32Uint:
        return "Rg32Uint";
    case rhi::Format::Rgba32Uint:
        return "Rgba32Uint";
    case rhi::Format::A2B10G10R10Unorm:
        return "A2B10G10R10Unorm";
    case rhi::Format::B10G11R11Ufloat:
        return "B10G11R11Ufloat";
    case rhi::Format::D16Unorm:
        return "D16Unorm";
    case rhi::Format::D32Sfloat:
        return "D32Sfloat";
    case rhi::Format::D24UnormS8Uint:
        return "D24UnormS8Uint";
    case rhi::Format::D32SfloatS8Uint:
        return "D32SfloatS8Uint";
    }
    return "UnknownFormat";
}

} // namespace

const BindingTraceEntry*
BindingTracePassSnapshot::findBinding(std::string_view fieldName) const noexcept {
    for (const auto& entry : bindings) {
        if (entry.fieldName == fieldName) {
            return &entry;
        }
    }
    return nullptr;
}

std::size_t BindingTraceFrameSnapshot::countPasses(std::string_view passName) const noexcept {
    std::size_t count = 0u;
    for (const auto& pass : passes) {
        if (pass.passName == passName) {
            ++count;
        }
    }
    return count;
}

const BindingTracePassSnapshot*
BindingTraceFrameSnapshot::findPass(std::string_view passName) const noexcept {
    return findPassAt(passName, 0u);
}

const BindingTracePassSnapshot* BindingTraceFrameSnapshot::findPassAt(
    std::string_view passName, std::size_t occurrence) const noexcept {
    std::size_t seen = 0u;
    for (const auto& pass : passes) {
        if (pass.passName == passName) {
            if (seen == occurrence) {
                return &pass;
            }
            ++seen;
        }
    }
    return nullptr;
}

const BindingTracePassSnapshot* BindingTraceFrameSnapshot::findPassByVariant(
    std::string_view passName, std::string_view variantLabel) const noexcept {
    for (const auto& pass : passes) {
        if (pass.passName == passName && pass.variantLabel == variantLabel) {
            return &pass;
        }
    }
    return nullptr;
}

const BindingTraceEntry* BindingTraceFrameSnapshot::findBinding(
    std::string_view passName, std::string_view fieldName) const noexcept {
    return findBindingAt(passName, 0u, fieldName);
}

const BindingTraceEntry* BindingTraceFrameSnapshot::findBindingAt(
    std::string_view passName, std::size_t occurrence, std::string_view fieldName) const noexcept {
    const auto* pass = findPassAt(passName, occurrence);
    return pass != nullptr ? pass->findBinding(fieldName) : nullptr;
}

const BindingTraceEntry* BindingTraceFrameSnapshot::findBindingByVariant(
    std::string_view passName,
    std::string_view variantLabel,
    std::string_view fieldName) const noexcept {
    const auto* pass = findPassByVariant(passName, variantLabel);
    return pass != nullptr ? pass->findBinding(fieldName) : nullptr;
}

std::string BindingTraceFrameSnapshot::formatReport() const {
    std::ostringstream os;
    os << "[BindingTrace] frame=" << frameIndex << " slot=" << frameSlot << " backend=\""
       << backendName(backend) << "\" commit=" << commitStateName(commitState);
    if (submitPoint.valid()) {
        os << " syncValue=" << submitPoint.value;
    }
    os << " passes=" << passes.size();
    if (droppedPasses > 0u || droppedEntries > 0u) {
        os << " droppedPasses=" << droppedPasses << " droppedEntries=" << droppedEntries;
    }
    os << "\n";

    for (const auto& pass : passes) {
        os << "  Pass \"" << pass.passName << "\" shader=\"" << pass.shaderId << "\"";
        if (!pass.variantLabel.empty()) {
            os << " variant=\"" << pass.variantLabel << "\"";
        }
        os << " commit=" << commitStateName(pass.commitState)
           << " pushBytes=" << pass.pushConstantBytes.size();
        if (!pass.pushSummary.empty()) {
            os << " {" << pass.pushSummary << "}";
        }
        os << "\n";

        for (const auto& b : pass.bindings) {
            os << "    ." << b.fieldName;
            if (!b.debugAlias.empty() && b.debugAlias != b.fieldName) {
                os << " (alias=\"" << b.debugAlias << "\")";
            }
            os << " [" << b.resourceUsage << "] -> "
               << "shaderIndex=" << b.shaderIndex << " kind=" << bindlessKindName(b.bindlessKind)
               << " cpuHandle=(" << b.cpuHandleIndex << " gen=" << b.cpuHandleGeneration << ")";
            if (b.isTexture) {
                os << " rg=\"" << b.rgResourceName << "\"(id=" << b.rgResourceId << " v"
                   << b.rgVersion << " g" << b.rgGraphGen << ")"
                   << " physImg=0x" << std::hex << b.physicalResourceRaw << " physView=0x"
                   << b.physicalViewRaw << std::dec << " " << formatShortName(b.textureFormat)
                   << " " << b.textureExtent.width << "x" << b.textureExtent.height
                   << " mips=" << b.textureMipLevels << " range=[mip "
                   << b.subresourceRange.baseMipLevel << "+" << b.subresourceRange.levelCount
                   << ", layer " << b.subresourceRange.baseArrayLayer << "+"
                   << b.subresourceRange.layerCount << "]";
            } else if (b.isBuffer) {
                os << " rg=\"" << b.rgResourceName << "\"(id=" << b.rgResourceId << " v"
                   << b.rgVersion << " g" << b.rgGraphGen << ")"
                   << " physBuf=0x" << std::hex << b.physicalResourceRaw << std::dec << " range=["
                   << b.bufferOffset << ", +" << b.bufferSize << "B]";
            } else if (b.isSampler) {
                os << " (shared/pass sampler)";
            }
            os << "\n";
        }
    }
    return os.str();
}

namespace detail {

struct BindingTraceState {
    BindingTraceFilter filter{};
    std::uint64_t nextFrameIndex = 0u;
    std::uint32_t nextFrameSlot = 0u;
    std::uint64_t captureToken = 0u;
    bool activeFrameCapturing = false;
    std::optional<BindingTraceFrameSnapshot> latest{};

    [[nodiscard]] bool matchesPass(std::string_view passName) const noexcept {
        if (!activeFrameCapturing) {
            return false;
        }
        if (filter.passNameFilter.empty()) {
            return true;
        }
        return passName.find(filter.passNameFilter) != std::string_view::npos;
    }

    std::uint64_t beginExecution(rhi::BindingBackend backend) {
        activeFrameCapturing = false;
        if (!filter.enabled) {
            return 0u;
        }
        if (filter.frameIndex.has_value() && *filter.frameIndex != nextFrameIndex) {
            return 0u;
        }
        if (filter.frameSlot.has_value() && *filter.frameSlot != nextFrameSlot) {
            return 0u;
        }

        ++captureToken;
        activeFrameCapturing = true;
        BindingTraceFrameSnapshot snap{};
        snap.frameIndex = nextFrameIndex;
        snap.frameSlot = nextFrameSlot;
        snap.backend = backend;
        snap.commitState = BindingTraceCommitState::Recorded;
        latest = std::move(snap);
        return captureToken;
    }

    void recordPass(BindingTracePassSnapshot&& passSnapshot) {
        if (!activeFrameCapturing || !latest.has_value()) {
            return;
        }
        if (!matchesPass(passSnapshot.passName)) {
            return;
        }
        if (latest->passes.size() >= filter.maxPasses) {
            ++latest->droppedPasses;
            return;
        }
        if (passSnapshot.bindings.size() > filter.maxEntriesPerPass) {
            latest->droppedEntries +=
                static_cast<std::uint32_t>(passSnapshot.bindings.size() - filter.maxEntriesPerPass);
            passSnapshot.bindings.resize(filter.maxEntriesPerPass);
        }
        passSnapshot.frameIndex = latest->frameIndex;
        passSnapshot.frameSlot = latest->frameSlot;
        passSnapshot.backend = latest->backend;
        passSnapshot.commitState = latest->commitState;
        latest->passes.push_back(std::move(passSnapshot));
    }

    void markSubmitted(std::uint64_t token, rhi::SyncPoint submitPoint) noexcept {
        if (token == 0u || token != captureToken || !latest.has_value()) {
            return;
        }
        latest->commitState = BindingTraceCommitState::Submitted;
        latest->submitPoint = submitPoint;
        for (auto& pass : latest->passes) {
            pass.commitState = BindingTraceCommitState::Submitted;
            pass.submitPoint = submitPoint;
        }
        activeFrameCapturing = false;
    }

    void markAborted(std::uint64_t token) noexcept {
        if (token == 0u || token != captureToken || !latest.has_value()) {
            return;
        }
        latest->commitState = BindingTraceCommitState::Aborted;
        latest->submitPoint = {};
        for (auto& pass : latest->passes) {
            pass.commitState = BindingTraceCommitState::Aborted;
            pass.submitPoint = {};
        }
        activeFrameCapturing = false;
    }

    void markConservativelyRetired(std::uint64_t token, rhi::SyncPoint retirementFence) noexcept {
        if (token == 0u || token != captureToken || !latest.has_value()) {
            return;
        }
        latest->commitState = BindingTraceCommitState::ConservativelyRetired;
        latest->submitPoint = retirementFence;
        for (auto& pass : latest->passes) {
            pass.commitState = BindingTraceCommitState::ConservativelyRetired;
            pass.submitPoint = retirementFence;
        }
        activeFrameCapturing = false;
    }
};

std::uint64_t
bindingTraceBegin(const std::shared_ptr<BindingTraceState>& state, rhi::BindingBackend backend) {
    return state != nullptr ? state->beginExecution(backend) : 0u;
}

bool bindingTraceMatchesPass(
    const std::shared_ptr<BindingTraceState>& state, std::string_view passName) noexcept {
    return state != nullptr && state->matchesPass(passName);
}

void bindingTraceRecordPass(
    const std::shared_ptr<BindingTraceState>& state, BindingTracePassSnapshot&& passSnapshot) {
    if (state != nullptr) {
        state->recordPass(std::move(passSnapshot));
    }
}

void bindingTraceMarkSubmitted(
    const std::weak_ptr<BindingTraceState>& weakState,
    std::uint64_t captureToken,
    rhi::SyncPoint submitPoint) noexcept {
    if (auto state = weakState.lock()) {
        state->markSubmitted(captureToken, submitPoint);
    }
}

void bindingTraceMarkAborted(
    const std::weak_ptr<BindingTraceState>& weakState, std::uint64_t captureToken) noexcept {
    if (auto state = weakState.lock()) {
        state->markAborted(captureToken);
    }
}

void bindingTraceMarkConservativelyRetired(
    const std::weak_ptr<BindingTraceState>& weakState,
    std::uint64_t captureToken,
    rhi::SyncPoint retirementFence) noexcept {
    if (auto state = weakState.lock()) {
        state->markConservativelyRetired(captureToken, retirementFence);
    }
}

} // namespace detail

namespace {

const BindingTraceFilter kDefaultDisabledFilter{};
const std::optional<BindingTraceFrameSnapshot> kEmptySnapshot{};

} // namespace

std::shared_ptr<detail::BindingTraceState>& BindingTraceSession::ensureState() {
    if (!m_state) {
        m_state = std::make_shared<detail::BindingTraceState>();
        m_state->nextFrameIndex = m_pendingFrameIndex;
        m_state->nextFrameSlot = m_pendingFrameSlot;
    }
    return m_state;
}

std::weak_ptr<detail::BindingTraceState> BindingTraceSession::weakState() {
    return ensureState();
}

void BindingTraceSession::setFilter(BindingTraceFilter filter) {
    if (!m_state && !filter.enabled && !filter.frameIndex.has_value() &&
        !filter.frameSlot.has_value() && filter.passNameFilter.empty()) {
        return;
    }
    ensureState()->filter = std::move(filter);
}

const BindingTraceFilter& BindingTraceSession::filter() const noexcept {
    return m_state ? m_state->filter : kDefaultDisabledFilter;
}

void BindingTraceSession::setNextFrameContext(
    std::uint64_t frameIndex, std::uint32_t frameSlot) noexcept {
    m_pendingFrameIndex = frameIndex;
    m_pendingFrameSlot = frameSlot;
    if (m_state) {
        m_state->nextFrameIndex = frameIndex;
        m_state->nextFrameSlot = frameSlot;
    }
}

bool BindingTraceSession::isEnabled() const noexcept {
    return m_state != nullptr && m_state->filter.enabled;
}

bool BindingTraceSession::isCapturingActiveFrame() const noexcept {
    return m_state != nullptr && m_state->activeFrameCapturing;
}

bool BindingTraceSession::matchesPass(std::string_view passName) const noexcept {
    return m_state != nullptr && m_state->matchesPass(passName);
}

std::uint64_t BindingTraceSession::beginExecution(rhi::BindingBackend backend) {
    return m_state != nullptr ? m_state->beginExecution(backend) : 0u;
}

void BindingTraceSession::recordPass(BindingTracePassSnapshot&& passSnapshot) {
    if (m_state != nullptr) {
        m_state->recordPass(std::move(passSnapshot));
    }
}

void BindingTraceSession::markSubmitted(
    std::uint64_t captureToken, rhi::SyncPoint submitPoint) noexcept {
    if (m_state != nullptr) {
        m_state->markSubmitted(captureToken, submitPoint);
    }
}

void BindingTraceSession::markAborted(std::uint64_t captureToken) noexcept {
    if (m_state != nullptr) {
        m_state->markAborted(captureToken);
    }
}

void BindingTraceSession::markConservativelyRetired(
    std::uint64_t captureToken, rhi::SyncPoint retirementFence) noexcept {
    if (m_state != nullptr) {
        m_state->markConservativelyRetired(captureToken, retirementFence);
    }
}

const std::optional<BindingTraceFrameSnapshot>&
BindingTraceSession::latestSnapshot() const noexcept {
    return m_state != nullptr ? m_state->latest : kEmptySnapshot;
}

void BindingTraceSession::clear() noexcept {
    if (m_state != nullptr) {
        m_state->latest.reset();
        m_state->activeFrameCapturing = false;
    }
}

} // namespace ar::render
