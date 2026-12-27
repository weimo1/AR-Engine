#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <type_traits>
#include "world/InstanceTable.h"

using namespace ar;
namespace {
gpu::InstanceGpu instance(float x = 0) {
    gpu::InstanceGpu v{};
    v.modelMatrix = glm::mat4{1.F};
    v.modelMatrix[3].x = x;
    v.normalColumn0 = {1, 0, 0, 0};
    v.normalColumn1 = {0, 1, 0, 0};
    v.normalColumn2 = {0, 0, 1, 0};
    v.boundsMin = {-.5F, -.5F, -.5F, 0};
    v.boundsMax = {.5F, .5F, .5F, 0};
    v.indexCount = 3;
    return v;
}
} // namespace
TEST_CASE(
    "Instance snapshots preserve edits and independent slow slots",
    "[render-world-instance-table]") {
    static_assert(!std::is_copy_constructible_v<render::InstanceUploadPlan>);
    auto made = render::InstanceTable::create(2);
    REQUIRE(made);
    auto& t = **made;
    auto a = t.upsert(10, instance()), b = t.upsert(20, instance(1)), c = t.upsert(30, instance(2));
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(c);
    CHECK(t.find(20) == *b);
    auto p0 = t.prepare(0), p1 = t.prepare(1);
    REQUIRE(p0);
    REQUIRE(p1);
    REQUIRE(p0->ranges().size() == 1);
    CHECK(p0->ranges()[0].count == 3);
    CHECK(p0->records().size_bytes() == 480);
    REQUIRE(t.commit(*p0));
    REQUIRE(t.commit(*p1));
    auto clean = t.prepare(0);
    REQUIRE(clean);
    CHECK_FALSE(clean->changed());
    CHECK(clean->records().empty());
    REQUIRE(t.upsert(20, instance(3)));
    auto old = t.prepare(0);
    REQUIRE(old);
    REQUIRE(old->records().size() == 1);
    CHECK(old->records().size_bytes() == 160);
    CHECK(old->ranges()[0].firstInstance == 1);
    REQUIRE(t.upsert(20, instance(4)));
    CHECK(old->records()[0].modelMatrix[3].x == 3);
    REQUIRE(t.commit(*old));
    auto latest = t.prepare(0);
    REQUIRE(latest);
    CHECK(latest->records()[0].modelMatrix[3].x == 4);
    auto abandoned = t.prepare(1);
    REQUIRE(abandoned);
    CHECK(abandoned->records()[0].modelMatrix[3].x == 4);
    auto retry = t.prepare(1);
    REQUIRE(retry);
    CHECK(retry->changed());
    REQUIRE(t.commit(*retry));
    REQUIRE(t.commit(*latest));
    CHECK_FALSE(t.commit(*old));
    REQUIRE(t.upsert(10, instance(8)));
    REQUIRE(t.upsert(20, instance(9)));
    auto merged = t.prepare(0);
    REQUIRE(merged);
    REQUIRE(merged->ranges().size() == 1);
    CHECK(merged->ranges()[0].firstInstance == 0);
    CHECK(merged->ranges()[0].count == 2);
    CHECK(merged->ranges()[0].packedOffset == 0);
}
TEST_CASE(
    "Instance deletion keeps stable handles and marks moved dense positions",
    "[render-world-instance-table]") {
    auto made = render::InstanceTable::create(2);
    REQUIRE(made);
    auto& t = **made;
    auto a = t.upsert(10, instance()), b = t.upsert(20, instance(1)), c = t.upsert(30, instance(2));
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(c);
    for (unsigned s = 0; s < 2; ++s) {
        auto p = t.prepare(s);
        REQUIRE(p);
        REQUIRE(t.commit(*p));
    }
    REQUIRE(t.erase(*b));
    CHECK_FALSE(t.indexOf(*b));
    CHECK_FALSE(t.find(20));
    CHECK(t.indexOf(*c) == 1);
    REQUIRE(t.read(*c));
    CHECK(t.read(*c)->modelMatrix[3].x == 2);
    auto p = t.prepare(0);
    REQUIRE(p);
    CHECK(p->instanceCount() == 2);
    REQUIRE(p->ranges().size() == 1);
    CHECK(p->ranges()[0].firstInstance == 1);
    CHECK(p->records().size() == 1);
    REQUIRE(t.commit(*p));
    auto fresh = t.upsert(40, instance(7));
    REQUIRE(fresh);
    CHECK(*fresh != *b);
    auto forced = t.prepare(0, true);
    REQUIRE(forced);
    CHECK(forced->records().size() == 3);
    REQUIRE(t.clear());
    CHECK_FALSE(t.read(*a));
    CHECK_FALSE(t.read(*c));
    auto empty = t.prepare(0);
    REQUIRE(empty);
    CHECK(empty->changed());
    CHECK(empty->instanceCount() == 0);
    CHECK(empty->records().empty());
    REQUIRE(t.commit(*empty));
    auto clean = t.prepare(0);
    REQUIRE(clean);
    CHECK_FALSE(clean->changed());
}
TEST_CASE(
    "Instance plans reject wrong owners stale baselines and invalid input",
    "[render-world-instance-table]") {
    CHECK_FALSE(render::InstanceTable::create(0));
    auto made = render::InstanceTable::create(2), other = render::InstanceTable::create(2);
    REQUIRE(made);
    REQUIRE(other);
    auto& t = **made;
    CHECK_FALSE(t.upsert(0, instance()));
    CHECK_FALSE(t.prepare(2));
    CHECK_FALSE(t.erase({}));
    auto bad = instance();
    bad.modelMatrix[0][0] = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(t.upsert(1, bad));
    bad = instance();
    bad.boundsMin.x = 2;
    CHECK_FALSE(t.upsert(1, bad));
    CHECK(t.size() == 0);
    auto a = t.upsert(1, instance());
    REQUIRE(a);
    auto p = t.prepare(0);
    REQUIRE(p);
    CHECK_FALSE((**other).commit(*p));
    REQUIRE(t.upsert(1, instance(2)));
    auto newer = t.prepare(0);
    REQUIRE(newer);
    REQUIRE(t.commit(*newer));
    CHECK_FALSE(t.validate(*p));
    CHECK_FALSE(t.commit(*p));
    auto p1 = t.prepare(1);
    REQUIRE(p1);
    auto moved = std::move(*p1);
    CHECK_FALSE(t.commit(*p1));
    REQUIRE(t.commit(moved));
    const auto before = t.prepare(0);
    REQUIRE(before);
    bad = instance();
    bad.normalColumn0.z = std::numeric_limits<float>::infinity();
    CHECK_FALSE(t.upsert(1, bad));
    auto after = t.prepare(0);
    REQUIRE(after);
    CHECK(after->revision() == before->revision());
}

TEST_CASE(
    "Compaction after a snapshot and sparse dirty ranges remain pending",
    "[render-world-instance-table]") {
    auto made = render::InstanceTable::create(3);
    REQUIRE(made);
    auto& t = **made;
    CHECK(t.frameSlots() == 3);
    auto a = t.upsert(10, instance()), b = t.upsert(20, instance(1)), c = t.upsert(30, instance(2));
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(c);
    for (unsigned slot = 0; slot < 3; ++slot) {
        auto p = t.prepare(slot);
        REQUIRE(p);
        REQUIRE(t.commit(*p));
    }
    REQUIRE(t.upsert(10, instance(3)));
    REQUIRE(t.upsert(30, instance(4)));
    auto old = t.prepare(0);
    REQUIRE(old);
    REQUIRE(old->ranges().size() == 2);
    CHECK(old->ranges()[0].firstInstance == 0);
    CHECK(old->ranges()[1].firstInstance == 2);
    CHECK(old->ranges()[1].packedOffset == 1);
    CHECK(old->records()[1].modelMatrix[3].x == 4);
    REQUIRE(t.erase(*a));
    REQUIRE(t.commit(*old));
    auto moved = t.prepare(0);
    REQUIRE(moved);
    REQUIRE(moved->ranges().size() == 1);
    CHECK(moved->ranges()[0].firstInstance == 0);
    CHECK(moved->records()[0].modelMatrix[3].x == 4);
    CHECK(moved->instanceCount() == 2);
    CHECK(t.indexOf(*c) == 0);
    REQUIRE(t.commit(*moved));
    auto clean = t.prepare(0);
    REQUIRE(clean);
    CHECK_FALSE(clean->changed());
    REQUIRE(t.upsert(30, instance(4)));
    auto unchanged = t.prepare(0);
    REQUIRE(unchanged);
    CHECK_FALSE(unchanged->changed());
    auto slow = t.prepare(2);
    REQUIRE(slow);
    CHECK(slow->changed());
    CHECK(slow->instanceCount() == 2);
    auto foreign = render::InstanceTable::create(1);
    REQUIRE(foreign);
    auto foreignHandle = (**foreign).upsert(20, instance());
    REQUIRE(foreignHandle);
    CHECK_FALSE(t.read(*foreignHandle));
    CHECK_FALSE(t.erase(*foreignHandle));
}

TEST_CASE(
    "Instance table forks isolate ID changes in either branch", "[render-world-instance-table]") {
    auto made = render::InstanceTable::create(2);
    REQUIRE(made);
    auto& source = **made;
    const auto original = source.upsert(10, instance());
    REQUIRE(original);
    REQUIRE(source.upsert(20, instance(2)));
    auto moved = source.fork();
    auto emptied = source.fork();
    const auto updated = moved->upsert(10, instance(3));
    REQUIRE(updated);
    CHECK(*updated == *original);
    CHECK(source.read(*original)->modelMatrix[3].x == 0.F);
    REQUIRE(source.erase(*original));
    CHECK_FALSE(source.find(10));
    CHECK(moved->find(10) == *original);
    REQUIRE(source.upsert(10, instance(4)));
    CHECK(source.find(10) != moved->find(10));
    REQUIRE(emptied->clear());
    CHECK_FALSE(emptied->find(20));
    auto sibling = moved->fork();
    REQUIRE(moved->upsert(30, instance(5)));
    CHECK_FALSE(sibling->find(30));
    CHECK(sibling->find(10) == *original);
    CHECK(sibling->find(20));
}
