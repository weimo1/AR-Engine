#include "core/Assert.h"
#include "core/BitFlags.h"
#include "core/Bounds.h"
#include "core/Clock.h"
#include "core/Color.h"
#include "core/CVar.h"
#include "core/Hash.h"
#include "core/Math.h"
#include "core/ThreadAffinity.h"
#include "core/Uuid.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace {

enum class SampleFlags : std::uint32_t {
    None = 0u,
    Read = 1u << 0u,
    Write = 1u << 1u,
    Execute = 1u << 2u,
};

} // namespace

AR_ENABLE_BITMASK_OPERATORS(SampleFlags)

namespace {

TEST_CASE("T61 BitFlags, Assert, ThreadAffinity, and Clock primitives", "[core-utils-and-math]") {
    using namespace ar::core;

    // BitFlags
    SampleFlags f = SampleFlags::Read | SampleFlags::Write;
    REQUIRE(hasAny(f, SampleFlags::Read));
    REQUIRE(hasAll(f, SampleFlags::Read | SampleFlags::Write));
    REQUIRE_FALSE(hasAny(f, SampleFlags::Execute));
    f |= SampleFlags::Execute;
    REQUIRE(hasAll(f, SampleFlags::Read | SampleFlags::Write | SampleFlags::Execute));
    f &= ~SampleFlags::Write;
    REQUIRE_FALSE(hasAny(f, SampleFlags::Write));

    // Assert / Verify side-effect guarantee
    int verifyCounter = 0;
    AR_ASSERT(verifyCounter == 0, "counter must start at zero");
    AR_VERIFY(++verifyCounter == 1, "AR_VERIFY must evaluate expression");
    REQUIRE(verifyCounter == 1);

    // ThreadAffinity
    setMainThread();
    REQUIRE(isMainThread());
    AR_ASSERT_MAIN_THREAD();

    ThreadOwnerGuard guard;
    REQUIRE(guard.isOwnerThread());
    bool workerSawMain = true;
    bool workerSawOwner = true;
    std::thread worker([&]() {
        workerSawMain = isMainThread();
        workerSawOwner = guard.isOwnerThread();
    });
    worker.join();
    REQUIRE_FALSE(workerSawMain);
    REQUIRE_FALSE(workerSawOwner);

    // Clock & FrameTimer
    const std::uint64_t t0 = MonotonicClock::nowNanoseconds();
    const std::uint64_t t1 = MonotonicClock::nowNanoseconds();
    REQUIRE(t1 >= t0);

    FrameTimer timer(0.1);
    timer.tickWithDelta(0.5); // exceeds clamp -> clamped to 0.1s
    REQUIRE(timer.frameIndex() == 1u);
    REQUIRE(timer.rawDt() == Catch::Approx(0.5));
    REQUIRE(timer.clampedDt() == Catch::Approx(0.1));
    for (int i = 0; i < 60; ++i) {
        timer.tickWithDelta(1.0 / 60.0);
    }
    REQUIRE(timer.frameIndex() == 61u);
    REQUIRE(timer.smoothFps() > 50.0);
    REQUIRE(timer.smoothFps() < 70.0);
}

TEST_CASE("T61 Hash64, Uuid, NameId, and explicit CVarRegistry", "[core-utils-and-math]") {
    using namespace ar::core;

    // Deterministic Hash64 & HashBuilder
    const std::uint64_t h1 = hashString("GBufferPass");
    const std::uint64_t h2 = hashString("GBufferPass");
    const std::uint64_t h3 = hashString("GBufferPasS");
    REQUIRE(h1 == h2);
    REQUIRE(h1 != h3);
    REQUIRE(h1 != 0u);

    HashBuilder b1;
    b1.append(std::uint32_t{42}).append(std::uint64_t{99}).appendString("alpha");
    HashBuilder b2;
    b2.append(std::uint32_t{42}).append(std::uint64_t{99}).appendString("alpha");
    HashBuilder b3;
    b3.append(std::uint32_t{99}).append(std::uint64_t{42}).appendString("alpha");
    REQUIRE(b1.finish() == b2.finish());
    REQUIRE(b1.finish() != b3.finish());

    // NameId compile-time vs runtime parity
    constexpr NameId kPassLiteral = NameId::fromLiteral("SkyboxPass");
    const NameId passRuntime = NameId::fromString("SkyboxPass");
    REQUIRE(kPassLiteral.valid());
    REQUIRE(kPassLiteral == passRuntime);
    REQUIRE(kPassLiteral != NameId::fromLiteral("DisplayPass"));

    // Uuid parse / format / generate
    const auto parsed = Uuid::parse("550e8400-e29b-41d4-a716-446655440000");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->valid());
    REQUIRE(parsed->toString() == "550e8400-e29b-41d4-a716-446655440000");
    REQUIRE_FALSE(Uuid::parse("not-a-uuid").has_value());

    const Uuid u1 = Uuid::generate();
    const Uuid u2 = Uuid::generate();
    REQUIRE(u1.valid());
    REQUIRE(u2.valid());
    REQUIRE(u1 != u2);

    // Explicit CVarRegistry isolation, clamping, read-only, revision
    CVarRegistry regA;
    CVarRegistry regB;
    REQUIRE(regA.registerFloat(
                    "r.shadow.bias",
                    0.0005F,
                    0.0F,
                    0.05F,
                    "Shadow depth bias",
                    CVarFlags::EditorVisible)
                .has_value());
    REQUIRE(regA.registerBool("r.cull.gpu", true, "Enable GPU culling", CVarFlags::ReadOnly)
                .has_value());
    REQUIRE(regA.registerInt("r.debug.view", 0, 0, 8, "Debug view mode").has_value());
    REQUIRE(regA.registerString("r.scene.default", "showroom", "Default scene").has_value());

    // Isolated registries: regB does not see regA variables
    REQUIRE_FALSE(regB.getFloat("r.shadow.bias").has_value());

    const std::uint64_t rev0 = regA.revision();
    REQUIRE(regA.setFloat("r.shadow.bias", 1.0F).has_value()); // clamped to 0.05F
    REQUIRE(regA.getFloat("r.shadow.bias").value() == Catch::Approx(0.05F));
    REQUIRE(regA.revision() == rev0 + 1u);

    // Setting same value does not bump revision
    REQUIRE(regA.setFloat("r.shadow.bias", 0.05F).has_value());
    REQUIRE(regA.revision() == rev0 + 1u);

    // ReadOnly rejects mutation
    const auto roRes = regA.setBool("r.cull.gpu", false);
    REQUIRE_FALSE(roRes.has_value());
    REQUIRE(regA.getBool("r.cull.gpu").value() == true);

    // Reset restores default
    REQUIRE(regA.reset("r.shadow.bias").has_value());
    REQUIRE(regA.getFloat("r.shadow.bias").value() == Catch::Approx(0.0005F));

    // Moved-from registry fails cleanly with InvalidState instead of dereferencing null m_impl
    CVarRegistry regMoved = std::move(regA);
    REQUIRE(regMoved.getFloat("r.shadow.bias").value() == Catch::Approx(0.0005F));
    const auto movedGet = regA.getFloat("r.shadow.bias");
    REQUIRE_FALSE(movedGet.has_value());
    REQUIRE(movedGet.error().category == ErrorCategory::InvalidState);
    REQUIRE_FALSE(regA.registerBool("r.after.move", false).has_value());
    REQUIRE_FALSE(regA.setFloat("r.shadow.bias", 0.01F).has_value());
    REQUIRE_FALSE(regA.reset("r.shadow.bias").has_value());
    REQUIRE(regA.revision() == 0u);
}

TEST_CASE("T61 Math Reverse-Z, TRS, Bounds, and strong Color types", "[core-utils-and-math]") {
    using namespace ar::core;

    // Alignment helpers
    REQUIRE(isPowerOfTwo(64u));
    REQUIRE_FALSE(isPowerOfTwo(0u));
    REQUIRE_FALSE(isPowerOfTwo(48u));
    REQUIRE(alignUp(13u, 16u) == 16u);
    REQUIRE(alignUp(16u, 16u) == 16u);
    REQUIRE(alignDown(31u, 16u) == 16u);
    REQUIRE(isFinite(glm::vec3(1.F, 2.F, 3.F)));
    REQUIRE_FALSE(isFinite(glm::vec3(1.F, std::numeric_limits<float>::quiet_NaN(), 3.F)));

    // Reverse-Z perspective projection & depth linearization
    constexpr float kNear = 0.1F;
    constexpr float kFar = 100.0F;
    const glm::mat4 proj = perspectiveReverseZ(glm::radians(60.0F), 16.0F / 9.0F, kNear, kFar);
    auto projectZ = [&](float viewZ) {
        const glm::vec4 clip = proj * glm::vec4(0.F, 0.F, viewZ, 1.F);
        return clip.z / clip.w;
    };
    const float zNearNdc = projectZ(-kNear);
    const float zFarNdc = projectZ(-kFar);
    const float zMidNdc = projectZ(-10.0F);
    REQUIRE(zNearNdc == Catch::Approx(1.0F).margin(1e-5F));
    REQUIRE(zFarNdc == Catch::Approx(0.0F).margin(1e-5F));
    REQUIRE(zMidNdc > 0.0F);
    REQUIRE(zMidNdc < 1.0F);
    REQUIRE(linearizeReverseZDepth(zNearNdc, kNear, kFar) == Catch::Approx(kNear).margin(1e-4F));
    REQUIRE(linearizeReverseZDepth(zFarNdc, kNear, kFar) == Catch::Approx(kFar).margin(1e-3F));
    REQUIRE(linearizeReverseZDepth(zMidNdc, kNear, kFar) == Catch::Approx(10.0F).margin(1e-3F));

    // TRS compose & decompose roundtrip
    const glm::vec3 t{3.0F, -2.5F, 7.25F};
    const glm::quat r =
        glm::angleAxis(glm::radians(35.0F), glm::normalize(glm::vec3(1.F, 2.F, -1.F)));
    const glm::vec3 s{1.5F, 0.75F, 2.0F};
    const glm::mat4 m = composeTrs(t, r, s);
    glm::vec3 outT{};
    glm::quat outR{};
    glm::vec3 outS{};
    REQUIRE(decomposeTrs(m, outT, outR, outS));
    REQUIRE(outT.x == Catch::Approx(t.x).margin(1e-4F));
    REQUIRE(outT.y == Catch::Approx(t.y).margin(1e-4F));
    REQUIRE(outT.z == Catch::Approx(t.z).margin(1e-4F));
    REQUIRE(outS.x == Catch::Approx(s.x).margin(1e-4F));
    REQUIRE(outS.y == Catch::Approx(s.y).margin(1e-4F));
    REQUIRE(outS.z == Catch::Approx(s.z).margin(1e-4F));
    REQUIRE(std::abs(glm::dot(outR, r)) == Catch::Approx(1.0F).margin(1e-4F));

    // Aabb Arvo transform vs 8-corner exact transform
    const Aabb localBox{glm::vec3(-1.F, -2.F, -0.5F), glm::vec3(2.F, 1.F, 3.F)};
    const Aabb arvoBox = localBox.transformed(m);
    Aabb refBox{};
    for (int i = 0; i < 8; ++i) {
        const glm::vec3 corner{
            (i & 1) ? localBox.max.x : localBox.min.x,
            (i & 2) ? localBox.max.y : localBox.min.y,
            (i & 4) ? localBox.max.z : localBox.min.z};
        refBox.expand(glm::vec3(m * glm::vec4(corner, 1.F)));
    }
    REQUIRE(arvoBox.min.x == Catch::Approx(refBox.min.x).margin(1e-4F));
    REQUIRE(arvoBox.min.y == Catch::Approx(refBox.min.y).margin(1e-4F));
    REQUIRE(arvoBox.min.z == Catch::Approx(refBox.min.z).margin(1e-4F));
    REQUIRE(arvoBox.max.x == Catch::Approx(refBox.max.x).margin(1e-4F));
    REQUIRE(arvoBox.max.y == Catch::Approx(refBox.max.y).margin(1e-4F));
    REQUIRE(arvoBox.max.z == Catch::Approx(refBox.max.z).margin(1e-4F));

    // Ray intersections
    const Ray hitRay{glm::vec3(0.F, 0.F, 5.F), glm::vec3(0.F, 0.F, -1.F)};
    const Aabb unitBox{glm::vec3(-1.F), glm::vec3(1.F)};
    const auto hitT = hitRay.intersect(unitBox);
    REQUIRE(hitT.has_value());
    REQUIRE(*hitT == Catch::Approx(4.0F).margin(1e-5F));

    const Ray missRay{glm::vec3(5.F, 0.F, 5.F), glm::vec3(0.F, 0.F, -1.F)};
    REQUIRE_FALSE(missRay.intersect(unitBox).has_value());

    const auto sphereHit = hitRay.intersect(BoundingSphere{glm::vec3(0.F), 1.F});
    REQUIRE(sphereHit.has_value());
    REQUIRE(*sphereHit == Catch::Approx(4.0F).margin(1e-5F));

    // Reverse-Z Frustum culling
    const glm::mat4 view =
        glm::lookAtRH(glm::vec3(0.F, 0.F, 5.F), glm::vec3(0.F), glm::vec3(0.F, 1.F, 0.F));
    const Frustum frustum = Frustum::fromViewProjectionReverseZ(proj * view);
    REQUIRE(frustum.intersects(unitBox));
    REQUIRE(frustum.intersects(BoundingSphere{glm::vec3(0.F), 0.5F}));
    REQUIRE_FALSE(frustum.intersects(
        Aabb{glm::vec3(0.F, 0.F, 20.F), glm::vec3(1.F, 1.F, 21.F)})); // behind camera
    REQUIRE_FALSE(frustum.intersects(
        Aabb{glm::vec3(50.F, 0.F, 0.F), glm::vec3(51.F, 1.F, 1.F)})); // far right

    // Strong Color types: no implicit conversion between LinearColor and SrgbColor
    static_assert(!std::is_convertible_v<LinearColor, SrgbColor>);
    static_assert(!std::is_convertible_v<SrgbColor, LinearColor>);

    const LinearColor lin{0.214041F, 0.001F, 1.0F, 0.75F};
    const SrgbColor srgb = linearToSrgb(lin);
    REQUIRE(srgb.r == Catch::Approx(0.5F).margin(1e-3F));
    REQUIRE(srgb.g == Catch::Approx(0.001F * 12.92F).margin(1e-5F));
    REQUIRE(srgb.b == Catch::Approx(1.0F).margin(1e-5F));
    REQUIRE(srgb.a == Catch::Approx(0.75F));

    const LinearColor back = srgbToLinear(srgb);
    REQUIRE(back.r == Catch::Approx(lin.r).margin(1e-4F));
    REQUIRE(back.g == Catch::Approx(lin.g).margin(1e-5F));
    REQUIRE(back.b == Catch::Approx(lin.b).margin(1e-5F));
    REQUIRE(back.a == Catch::Approx(lin.a));
}

} // namespace
