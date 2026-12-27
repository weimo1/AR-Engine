#include "world/InstanceTable.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <utility>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"

namespace ar::render {
namespace {
std::unexpected<core::Error>
invalid(const char* text, core::ErrorCategory category = core::ErrorCategory::InvalidArguments) {
    return std::unexpected(core::Error{category, core::ErrorStage::Validation, text});
}
bool finite(const glm::vec4& v) {
    for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(v[i])) {
            return false;
        }
    }
    return true;
}
bool valid(const gpu::InstanceGpu& v) {
    for (int c = 0; c < 4; ++c) {
        if (!finite(v.modelMatrix[c])) {
            return false;
        }
    }
    if (!finite(v.normalColumn0) || !finite(v.normalColumn1) || !finite(v.normalColumn2) ||
        !finite(v.boundsMin) || !finite(v.boundsMax)) {
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        if (v.boundsMin[i] > v.boundsMax[i]) {
            return false;
        }
    }
    return true;
}
} // namespace
struct InstanceTable::Impl {
    struct Meta {
        std::uint64_t id = 0, revision = 0;
    };
    struct Normals {
        glm::vec4 columns[3];
    };
    struct Bounds {
        glm::vec4 minimum, maximum;
    };
    struct Draw {
        std::uint32_t firstIndex, indexCount;
        std::int32_t vertexOffset;
        std::uint32_t materialIndex;
    };
    core::ThreadOwnerGuard thread;
    core::Uuid identity = core::Uuid::generate();
    core::DenseSlotMap<Meta, RenderInstanceTag> identities;
    using IdIndex = std::unordered_map<std::uint64_t, RenderInstanceHandle>;
    std::shared_ptr<IdIndex> byId;
    std::vector<glm::mat4> models;
    std::vector<Normals> normals;
    std::vector<Bounds> bounds;
    std::vector<Draw> draws;
    std::vector<std::uint64_t> committed;
    std::uint64_t revision = 0;
    explicit Impl(std::uint32_t slots, std::shared_ptr<IdIndex> index = std::make_shared<IdIndex>())
        : byId(std::move(index)), committed(slots, 0) {}

    // Forks stay on the owner thread. Moving an instance changes rows, never its ID mapping.
    IdIndex& writableIndex() {
        if (byId.use_count() != 1) {
            byId = std::make_shared<IdIndex>(*byId);
        }
        return *byId;
    }
    void store(std::size_t i, const gpu::InstanceGpu& v) {
        models[i] = v.modelMatrix;
        normals[i] = {{v.normalColumn0, v.normalColumn1, v.normalColumn2}};
        bounds[i] = {v.boundsMin, v.boundsMax};
        draws[i] = {v.firstIndex, v.indexCount, v.vertexOffset, v.materialIndex};
    }
    gpu::InstanceGpu pack(std::size_t i) const {
        gpu::InstanceGpu v{};
        v.modelMatrix = models[i];
        v.normalColumn0 = normals[i].columns[0];
        v.normalColumn1 = normals[i].columns[1];
        v.normalColumn2 = normals[i].columns[2];
        v.boundsMin = bounds[i].minimum;
        v.boundsMax = bounds[i].maximum;
        v.firstIndex = draws[i].firstIndex;
        v.indexCount = draws[i].indexCount;
        v.vertexOffset = draws[i].vertexOffset;
        v.materialIndex = draws[i].materialIndex;
        return v;
    }
    void reserveRow() {
        const auto n = models.size() + 1;
        if (n <= models.capacity() && n <= normals.capacity() && n <= bounds.capacity() &&
            n <= draws.capacity()) {
            return;
        }
        const auto capacity = (std::max)(n, models.capacity() * 2);
        models.reserve(capacity);
        normals.reserve(capacity);
        bounds.reserve(capacity);
        draws.reserve(capacity);
    }
    void pop() {
        models.pop_back();
        normals.pop_back();
        bounds.pop_back();
        draws.pop_back();
    }
};
InstanceUploadPlan::InstanceUploadPlan(InstanceUploadPlan&& other) noexcept {
    *this = std::move(other);
}
InstanceUploadPlan& InstanceUploadPlan::operator=(InstanceUploadPlan&& other) noexcept {
    if (this != &other) {
        m_owner = std::exchange(other.m_owner, {});
        m_slot = other.m_slot;
        m_count = other.m_count;
        m_base = other.m_base;
        m_revision = other.m_revision;
        m_full = other.m_full;
        m_ranges = std::move(other.m_ranges);
        m_records = std::move(other.m_records);
    }
    return *this;
}
InstanceTable::InstanceTable(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}
InstanceTable::~InstanceTable() = default;
std::unique_ptr<InstanceTable> InstanceTable::fork() const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    auto p = std::make_unique<Impl>(frameSlots(), s.byId);
    p->identities = s.identities;
    p->models = s.models;
    p->normals = s.normals;
    p->bounds = s.bounds;
    p->draws = s.draws;
    p->committed = s.committed;
    p->revision = s.revision;
    return std::unique_ptr<InstanceTable>(new InstanceTable(std::move(p)));
}
std::expected<std::unique_ptr<InstanceTable>, core::Error>
InstanceTable::create(std::uint32_t slots) {
    if (slots == 0) {
        return invalid("InstanceTable requires at least one frame slot");
    }
    return std::unique_ptr<InstanceTable>(new InstanceTable(std::make_unique<Impl>(slots)));
}
std::expected<RenderInstanceHandle, core::Error>
InstanceTable::upsert(std::uint64_t id, const gpu::InstanceGpu& value) {
    auto& s = *m_impl;
    s.thread.assertOwnerThread();
    if (id == 0 || !valid(value)) {
        return invalid(
            "InstanceTable requires a nonzero object ID, finite data and ordered bounds");
    }
    const auto found = s.byId->find(id);
    if (found != s.byId->end()) {
        const auto index = *s.identities.indexOf(found->second);
        const auto prior = s.pack(index);
        if (std::memcmp(&prior, &value, sizeof(value)) == 0) {
            return found->second;
        }
        if (s.revision == std::numeric_limits<std::uint64_t>::max()) {
            return invalid("InstanceTable revision exhausted", core::ErrorCategory::InvalidState);
        }
        s.store(index, value);
        s.identities.values()[index].revision = ++s.revision;
        return found->second;
    }
    if (s.revision == std::numeric_limits<std::uint64_t>::max()) {
        return invalid("InstanceTable revision exhausted", core::ErrorCategory::InvalidState);
    }
    s.reserveRow();
    auto& ids = s.writableIndex();
    auto entry = ids.emplace(id, RenderInstanceHandle{}).first;
    RenderInstanceHandle handle{};
    try {
        handle = s.identities.create(Impl::Meta{id, s.revision + 1});
    } catch (...) {
        ids.erase(entry);
        throw;
    }
    if (!handle.valid()) {
        ids.erase(entry);
        return invalid(
            "InstanceTable handle capacity exhausted", core::ErrorCategory::InvalidState);
    }
    // All column capacity was secured before publishing the identity. These are trivial copies.
    s.models.push_back(value.modelMatrix);
    s.normals.push_back({{value.normalColumn0, value.normalColumn1, value.normalColumn2}});
    s.bounds.push_back({value.boundsMin, value.boundsMax});
    s.draws.push_back(
        {value.firstIndex, value.indexCount, value.vertexOffset, value.materialIndex});
    entry->second = handle;
    ++s.revision;
    return handle;
}
std::expected<void, core::Error> InstanceTable::erase(RenderInstanceHandle handle) {
    auto& s = *m_impl;
    s.thread.assertOwnerThread();
    const auto index = s.identities.indexOf(handle);
    if (!index) {
        return invalid("InstanceTable erase requires a live local handle");
    }
    if (s.revision == std::numeric_limits<std::uint64_t>::max()) {
        return invalid("InstanceTable revision exhausted", core::ErrorCategory::InvalidState);
    }
    auto& ids = s.writableIndex();
    const auto id = s.identities.values()[*index].id;
    const auto last = s.models.size() - 1;
    if (*index != last) {
        s.models[*index] = s.models[last];
        s.normals[*index] = s.normals[last];
        s.bounds[*index] = s.bounds[last];
        s.draws[*index] = s.draws[last];
    }
    (void)s.identities.destroy(handle);
    ids.erase(id);
    s.pop();
    ++s.revision;
    if (*index != last) {
        s.identities.values()[*index].revision = s.revision;
    }
    return {};
}
std::expected<void, core::Error> InstanceTable::clear() {
    auto& s = *m_impl;
    s.thread.assertOwnerThread();
    if (s.identities.empty()) {
        return {};
    }
    if (s.revision == std::numeric_limits<std::uint64_t>::max()) {
        return invalid("InstanceTable revision exhausted", core::ErrorCategory::InvalidState);
    }
    if (s.byId.use_count() == 1) {
        s.byId->clear();
    } else {
        s.byId = std::make_shared<Impl::IdIndex>();
    }
    s.identities.clear();
    s.models.clear();
    s.normals.clear();
    s.bounds.clear();
    s.draws.clear();
    ++s.revision;
    return {};
}
std::optional<RenderInstanceHandle> InstanceTable::find(std::uint64_t id) const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    const auto it = s.byId->find(id);
    return it == s.byId->end() ? std::nullopt : std::optional{it->second};
}
std::optional<std::uint32_t> InstanceTable::indexOf(RenderInstanceHandle handle) const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    const auto i = s.identities.indexOf(handle);
    return i ? std::optional{static_cast<std::uint32_t>(*i)} : std::nullopt;
}
std::optional<gpu::InstanceGpu> InstanceTable::read(RenderInstanceHandle handle) const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    const auto i = s.identities.indexOf(handle);
    return i ? std::optional{s.pack(*i)} : std::nullopt;
}
std::shared_ptr<const FrozenInstances> InstanceTable::freeze() const {
    const auto& state = *m_impl;
    state.thread.assertOwnerThread();
    const auto rows = state.identities.values();
    auto frozen = std::make_shared<FrozenInstances>();
    frozen->records.reserve(rows.size());
    frozen->ids.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        frozen->records.push_back(state.pack(i));
        frozen->ids.push_back(rows[i].id);
    }
    return frozen;
}

std::uint32_t InstanceTable::size() const noexcept {
    m_impl->thread.assertOwnerThread();
    return static_cast<std::uint32_t>(m_impl->models.size());
}
std::uint32_t InstanceTable::frameSlots() const noexcept {
    m_impl->thread.assertOwnerThread();
    return static_cast<std::uint32_t>(m_impl->committed.size());
}
std::uint64_t InstanceTable::estimatedMemoryBytes() const noexcept {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    const std::uint64_t rowCount = s.models.size();
    return rowCount *
               (sizeof(decltype(s.models)::value_type) + sizeof(decltype(s.normals)::value_type) +
                sizeof(decltype(s.bounds)::value_type) + sizeof(decltype(s.draws)::value_type) +
                sizeof(std::uint64_t) * 2u) +
           s.committed.size() * sizeof(std::uint64_t);
}
std::expected<InstanceUploadPlan, core::Error>
InstanceTable::prepare(std::uint32_t slot, bool full) const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    if (slot >= s.committed.size()) {
        return invalid("InstanceTable frame slot is out of range");
    }
    InstanceUploadPlan plan;
    plan.m_owner = s.identity;
    plan.m_slot = slot;
    plan.m_base = s.committed[slot];
    plan.m_revision = s.revision;
    plan.m_count = size();
    plan.m_full = full;
    const auto meta = s.identities.values();
    for (std::uint32_t i = 0; i < plan.m_count; ++i) {
        if (!full && meta[i].revision <= plan.m_base) {
            continue;
        }
        const auto packed = static_cast<std::uint32_t>(plan.m_records.size());
        if (!plan.m_ranges.empty() &&
            plan.m_ranges.back().firstInstance + plan.m_ranges.back().count == i) {
            ++plan.m_ranges.back().count;
        } else {
            plan.m_ranges.push_back({i, 1, packed});
        }
        plan.m_records.push_back(s.pack(i));
    }
    return plan;
}
std::expected<void, core::Error> InstanceTable::validate(const InstanceUploadPlan& plan) const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    if (!plan.m_owner.valid() || plan.m_owner != s.identity || plan.m_slot >= s.committed.size()) {
        return invalid("InstanceUploadPlan belongs to another table or was moved from");
    }
    if (plan.m_base != s.committed[plan.m_slot] || plan.m_revision < plan.m_base ||
        plan.m_revision > s.revision) {
        return invalid(
            "InstanceUploadPlan has a stale slot baseline", core::ErrorCategory::InvalidState);
    }
    return {};
}
std::expected<void, core::Error> InstanceTable::commit(const InstanceUploadPlan& plan) {
    if (auto check = validate(plan); !check) {
        return check;
    }
    m_impl->committed[plan.m_slot] = plan.m_revision;
    return {};
}
} // namespace ar::render
