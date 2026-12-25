#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "core/types.hpp"
#include "sim/manipulator.hpp"
#include "sim/unit.hpp"
#include "sim/bone_data.hpp"
#include "sim/anim_cache.hpp"
#include "sim/sca_parser.hpp"

#include <memory>

using namespace osc;
using namespace osc::sim;
using Catch::Matchers::WithinAbs;

// ---------------------------------------------------------------------------
// Helpers: build minimal BoneData and SCA animations for a 1-bone skeleton
// ---------------------------------------------------------------------------

static BoneData make_one_bone() {
    BoneData bd;
    BoneInfo bi;
    bi.name = "root";
    bi.parent_index = -1;
    bi.local_position = {0, 0, 0};
    bi.local_rotation = {0, 0, 0, 1};
    bi.world_position = {0, 0, 0};
    bi.world_rotation = {0, 0, 0, 1};
    // Identity inverse bind pose
    bi.inverse_bind_pose = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    bd.bones.push_back(bi);
    bd.index_names();
    return bd;
}

/// Build a 2-frame SCA that moves the root bone from `start` to `end`.
static SCAData make_linear_sca(const Vector3& start, const Vector3& end,
                                f32 duration) {
    SCAData sca;
    sca.num_frames = 2;
    sca.num_bones = 1;
    sca.duration = duration;
    sca.bone_names.push_back("root");
    sca.parent_indices.push_back(-1);

    Quaternion identity = {0, 0, 0, 1};

    SCAFrame f0;
    f0.time = 0.0f;
    f0.bones.push_back({start, identity});
    sca.frames.push_back(f0);

    SCAFrame f1;
    f1.time = duration;
    f1.bones.push_back({end, identity});
    sca.frames.push_back(f1);

    return sca;
}

/// An animator the unit owns, as scripts' CreateAnimator makes one: the
/// unit's tick_manipulators advances it, takes its pose and writes the
/// matrices the renderer skins with.
static AnimManipulator& add_animator(Unit& unit) {
    return static_cast<AnimManipulator&>(
        *unit.add_manipulator(std::make_unique<AnimManipulator>()));
}

// ---------------------------------------------------------------------------
// Test 1: No cross-fade unless SetBlendTime asks for one
// ---------------------------------------------------------------------------
TEST_CASE("An animator switches animations at once unless SetBlendTime asks for a cross-fade",
          "[anim]") {
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    AnimCache cache(nullptr);
    cache.inject("/anim_a.sca", make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f));
    cache.inject("/anim_b.sca", make_linear_sca({0, 0, 0}, {0, 2, 0}, 1.0f));

    auto& anim = add_animator(unit);
    anim.play_anim("/anim_a.sca", false, &cache);
    unit.tick_manipulators(1.0f, nullptr);
    anim.play_anim("/anim_b.sca", false, &cache);
    unit.tick_manipulators(0.1f, nullptr);

    const auto mat = unit.animated_bone_matrices()[0];
    CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(0.0, 1e-6));
    CHECK_THAT(static_cast<double>(mat[13]), WithinAbs(0.2, 1e-6));
}

// ---------------------------------------------------------------------------
// Test 2: SetBlendTime changes duration
// ---------------------------------------------------------------------------
TEST_CASE("AnimManipulator SetBlendTime changes duration", "[anim]") {
    AnimManipulator anim;
    anim.set_blend_time(0.5f);
    CHECK_THAT(anim.blend_time(), WithinAbs(0.5, 0.001));
}

// ---------------------------------------------------------------------------
// Test 3: Cross-fade blends bone matrices over time
// ---------------------------------------------------------------------------
TEST_CASE("Cross-fade blends the posed bones over time", "[anim]") {
    // Set up bone data and unit
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    REQUIRE(unit.animated_bone_count() == 1);

    // Prepare two SCA animations and inject into cache
    // anim_a: root moves from (0,0,0) to (1,0,0) over 1s
    // anim_b: root moves from (0,0,0) to (0,2,0) over 1s
    AnimCache cache(nullptr);
    cache.inject("/anim_a.sca", make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f));
    cache.inject("/anim_b.sca", make_linear_sca({0, 0, 0}, {0, 2, 0}, 1.0f));

    // Create animator, attach to unit
    auto& anim = add_animator(unit);
    anim.set_bone_index(0);
    anim.set_blend_time(0.4f);

    // Play anim_a and advance to fraction=1.0 (bone at X=1)
    anim.play_anim("/anim_a.sca", false, &cache);
    anim.set_rate(1.0f);
    // Tick 1.0s to reach the end of anim_a
    unit.tick_manipulators(1.0f, nullptr);
    CHECK_THAT(anim.animation_fraction(), WithinAbs(1.0, 0.001));

    // Verify bone is at X=1 (column-major: translation at [12],[13],[14])
    {
        const auto mat = unit.animated_bone_matrices()[0];
        CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(1.0, 0.01));
        CHECK_THAT(static_cast<double>(mat[13]), WithinAbs(0.0, 0.01));
    }

    // Switch to anim_b — this should snapshot the current pose and start blending
    anim.play_anim("/anim_b.sca", false, &cache);
    anim.set_rate(1.0f);

    // Tick 0.1s into the blend.
    // The animator's tick shortens the blend before the unit takes its pose.
    // blend_remaining: 0.4 - 0.1 = 0.3, weight = 0.3/0.4 = 0.75
    // anim_b fraction=0.1, so "to" Y = 0.1*2 = 0.2, "to" X = 0
    // "from" snapshot: X=1, Y=0
    // Blended X = lerp(0, 1, 0.75) = 0.75, Y = lerp(0.2, 0, 0.75) = 0.05
    unit.tick_manipulators(0.1f, nullptr);

    {
        const auto mat = unit.animated_bone_matrices()[0];
        CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(0.75, 0.01));
        CHECK_THAT(static_cast<double>(mat[13]), WithinAbs(0.05, 0.01));
    }

    // Tick 0.3s more — blend_remaining: 0.3 - 0.3 = 0, blend complete.
    // fraction=0.4, anim_b Y = 0.4*2 = 0.8, pure new anim (no blend).
    unit.tick_manipulators(0.3f, nullptr);
    {
        const auto mat = unit.animated_bone_matrices()[0];
        CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(0.0, 0.01));
        CHECK_THAT(static_cast<double>(mat[13]), WithinAbs(0.8, 0.01));
    }
}

// ---------------------------------------------------------------------------
// Test 4: No blend when blend_time is 0
// ---------------------------------------------------------------------------
TEST_CASE("No blend when blend_time is 0", "[anim]") {
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();

    AnimCache cache(nullptr);
    cache.inject("/anim_a.sca", make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f));
    cache.inject("/anim_b.sca", make_linear_sca({0, 0, 0}, {0, 2, 0}, 1.0f));

    auto& anim = add_animator(unit);
    anim.set_bone_index(0);
    anim.set_blend_time(0.0f); // No blending

    // Play anim_a to completion
    anim.play_anim("/anim_a.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(1.0f, nullptr);

    // Switch to anim_b with zero blend time
    anim.play_anim("/anim_b.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(0.1f, nullptr);

    // Pure anim_b at fraction=0.1 => Y=0.2, X=0 (no blending from old pose)
    {
        const auto mat = unit.animated_bone_matrices()[0];
        CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(0.0, 0.01));
        CHECK_THAT(static_cast<double>(mat[13]), WithinAbs(0.2, 0.05));
    }
}

// ---------------------------------------------------------------------------
// Test 5: Identity reset clears stale pose when manipulators are removed
// ---------------------------------------------------------------------------
TEST_CASE("Identity reset clears stale bone data", "[anim]") {
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    REQUIRE(unit.animated_bone_count() == 1);

    // Pose the bone with a slider, then remove all manipulators.
    auto& slider =
        static_cast<SlideManipulator&>(*unit.add_manipulator(std::make_unique<SlideManipulator>()));
    slider.set_bone_index(0);
    slider.set_goal(99.0f, 88.0f, 77.0f);
    slider.set_speed(-1.0f);
    unit.tick_manipulators(0.1f, nullptr);
    REQUIRE(unit.has_animated_pose());
    REQUIRE_THAT(static_cast<double>(unit.animated_bone_matrices()[0][12]), WithinAbs(99.0, 0.001));

    // tick_manipulators with no manipulators should clear pose back to identity
    unit.destroy_all_manipulators();
    unit.tick_manipulators(0.1f, nullptr);
    CHECK_FALSE(unit.has_animated_pose());

    std::vector<std::array<f32, 16>> lazy;
    CHECK(unit.compute_skinning_matrices(lazy) == 0);

    // Verify on-demand identity matrix: diagonal ones, everything else zero
    const auto result = unit.animated_bone_matrices()[0];
    // Translation should be zeroed
    CHECK_THAT(static_cast<double>(result[12]), WithinAbs(0.0, 0.001));
    CHECK_THAT(static_cast<double>(result[13]), WithinAbs(0.0, 0.001));
    CHECK_THAT(static_cast<double>(result[14]), WithinAbs(0.0, 0.001));
    // Diagonal should be 1
    CHECK_THAT(static_cast<double>(result[0]),  WithinAbs(1.0, 0.001));
    CHECK_THAT(static_cast<double>(result[5]),  WithinAbs(1.0, 0.001));
    CHECK_THAT(static_cast<double>(result[10]), WithinAbs(1.0, 0.001));
    CHECK_THAT(static_cast<double>(result[15]), WithinAbs(1.0, 0.001));
}

// ---------------------------------------------------------------------------
// A finished or paused animation keeps posing its bones. Unit::tick_manipulators
// resets every bone to identity each tick and takes the pose afresh, so an
// animator that stopped posing would snap the unit back to its bind pose.
// ---------------------------------------------------------------------------

TEST_CASE("Finished non-looping animation holds its last frame", "[anim]") {
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();

    AnimCache cache(nullptr);
    cache.inject("/anim_a.sca", make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f));

    auto& anim = add_animator(unit);
    anim.set_bone_index(0);
    anim.play_anim("/anim_a.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(1.0f, nullptr);
    REQUIRE(anim.is_at_goal());

    unit.tick_manipulators(0.1f, nullptr);
    const auto mat = unit.animated_bone_matrices()[0];
    CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(1.0, 0.01));
    CHECK_THAT(anim.animation_fraction(), WithinAbs(1.0, 0.001));
}

TEST_CASE("Paused animation poses at its set fraction", "[anim]") {
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();

    AnimCache cache(nullptr);
    cache.inject("/anim_a.sca", make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f));

    // Scripts pose units this way: PlayAnim, SetRate(0), SetAnimationFraction.
    auto& anim = add_animator(unit);
    anim.set_bone_index(0);
    anim.play_anim("/anim_a.sca", false, &cache);
    anim.set_rate(0.0f);
    anim.set_animation_fraction(0.5f);

    for (int i = 0; i < 3; ++i) {
        unit.tick_manipulators(0.1f, nullptr);
        const auto mat = unit.animated_bone_matrices()[0];
        CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(0.5, 0.01));
    }
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.5, 0.001));
}

TEST_CASE("An animation that fails to load fades the last one out", "[anim]") {
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();

    AnimCache cache(nullptr);
    cache.inject("/anim_a.sca", make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f));

    auto& anim = add_animator(unit);
    anim.set_blend_time(0.4f);
    anim.play_anim("/anim_a.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(1.0f, nullptr);
    REQUIRE_THAT(static_cast<double>(unit.animated_bone_matrices()[0][12]), WithinAbs(1.0, 0.01));

    // No such animation: the bone eases back toward rest over the blend
    // time (0.3 of 0.4 s left: three quarters of the way from rest).
    anim.play_anim("/missing.sca", false, &cache);
    unit.tick_manipulators(0.1f, nullptr);
    CHECK_THAT(static_cast<double>(unit.animated_bone_matrices()[0][12]), WithinAbs(0.75, 0.01));
    unit.tick_manipulators(0.3f, nullptr);
    CHECK_THAT(static_cast<double>(unit.animated_bone_matrices()[0][12]), WithinAbs(0.0, 0.01));
}

TEST_CASE("AnimCache caches SCA-to-SCM bone maps, invalidates on inject, and blends deferred poses",
          "[anim]") {
    BoneData bd = make_one_bone();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();

    AnimCache cache(nullptr);
    cache.inject("/anim_a.sca", make_linear_sca({0, 0, 0}, {2, 0, 0}, 1.0f));
    cache.inject("/anim_b.sca", make_linear_sca({0, 0, 0}, {0, 4, 0}, 1.0f));

    const SCAData* sca_a = cache.get("/anim_a.sca");
    REQUIRE(sca_a != nullptr);
    const AnimBoneMap& bm1 = cache.bone_map(sca_a, bd);
    const AnimBoneMap& bm2 = cache.bone_map(sca_a, bd);
    CHECK(&bm1 == &bm2); // exact cached map reused
    REQUIRE(bm1.sca_to_scm.size() == 1);
    CHECK(bm1.sca_to_scm[0] == 0);

    // Deferred pose materialization (W7-S1 hook): tick anim_a WITHOUT reading
    // animated_bone_matrices(), then switch to anim_b with blend_time > 0.
    // play_anim must call owner_->ensure_pose() so blend_from_ captures X=2.
    auto& anim = add_animator(unit);
    anim.set_blend_time(0.4f);
    anim.play_anim("/anim_a.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(1.0f, nullptr); // do NOT call animated_bone_matrices() here!

    anim.play_anim("/anim_b.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(0.2f, nullptr); // half-way through 0.4s blend: 50% of X=2 + 50% of Y=0.8
    const auto mat = unit.animated_bone_matrices()[0];
    CHECK_THAT(static_cast<double>(mat[12]), WithinAbs(1.0, 0.05));
    CHECK_THAT(static_cast<double>(mat[13]), WithinAbs(0.4, 0.05));

    // Re-injecting an SCA at the same path with an unmatched bone name must
    // invalidate cached bone maps (no pointer ABA).
    SCAData unmatched = make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f);
    unmatched.bone_names[0] = "nonexistent_bone";
    cache.inject("/anim_a.sca", std::move(unmatched));
    const SCAData* sca_a2 = cache.get("/anim_a.sca");
    REQUIRE(sca_a2 != nullptr);
    const AnimBoneMap& bm3 = cache.bone_map(sca_a2, bd);
    REQUIRE(bm3.sca_to_scm.size() == 1);
    CHECK(bm3.sca_to_scm[0] == -1);
}

TEST_CASE("A track moves its own bone of two whose names differ by case, and of two with the same "
          "name the one Moho finds",
          "[anim]") {
    struct Skeleton {
        std::vector<const char*> bones;
        const char* track;
        i32 moved;
    };
    const std::vector<Skeleton> skeletons = {
        // XEL0209_lod0.scm's pair, whose first XEL0209_Afold.sca folds, and its reverse
        {{"root", "Attachpoint", "AttachPoint"}, "Attachpoint", 1},
        {{"root", "Attachpoint", "AttachPoint"}, "AttachPoint", 2},
        {{"root", "AttachPoint", "Attachpoint"}, "Attachpoint", 2},
        {{"root", "AttachPoint", "Attachpoint"}, "AttachPoint", 1},
        {{"root", "Attachpoint", "AttachPoint"}, "ATTACHPOINT", -1},
        {{"base", "pod", "pod"}, "pod", 1},
        {{"root", "pod", "pod"}, "pod", 2},
    };
    for (const Skeleton& skeleton : skeletons) {
        INFO(skeleton.bones[0] << ", " << skeleton.bones[1] << ", " << skeleton.bones[2] << ": "
                               << skeleton.track);
        BoneData bd;
        for (const char* name : skeleton.bones) {
            BoneInfo bone;
            bone.name = name;
            bd.bones.push_back(bone);
        }
        bd.index_names();
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        AnimCache cache(nullptr);
        SCAData fold = make_linear_sca({0, 0, 0}, {1, 0, 0}, 1.0f);
        fold.bone_names[0] = skeleton.track;
        cache.inject("/fold.sca", std::move(fold));

        auto& anim = add_animator(unit);
        anim.play_anim("/fold.sca", false, &cache);
        anim.set_rate(1.0f);
        unit.tick_manipulators(1.0f, nullptr);
        for (i32 bone = 0; bone < bd.bone_count(); ++bone) {
            INFO("bone " << bone);
            CHECK_THAT(static_cast<double>(unit.bone_pose(bone).position.x),
                       WithinAbs(bone == skeleton.moved ? 1.0 : 0.0, 1e-6));
        }
    }
}
