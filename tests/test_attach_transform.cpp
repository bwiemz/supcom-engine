#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/attach_transform.hpp"
#include "sim/bone_data.hpp"
#include "sim/manipulator.hpp"
#include "sim/pose.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <cctype>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

using namespace osc;
using namespace osc::sim;
using Catch::Matchers::WithinAbs;

namespace {

const Quaternion kLevel{};
const Quaternion kHalfTurn{0.0f, 1.0f, 0.0f, 0.0f};

/// No lane is zero.
Quaternion tilted() {
    return quat_normalized_moho({0.13f, 0.57f, -0.21f, 0.78f});
}

struct Joint {
    std::string name;
    BonePose local;
};

BoneData skeleton(const std::vector<Joint>& joints) {
    BoneData data;
    for (const Joint& joint : joints) {
        BoneInfo bone;
        bone.name = joint.name;
        bone.local_position = joint.local.position;
        bone.local_rotation = joint.local.rotation;
        BonePose rest = joint.local;
        if (!data.bones.empty()) {
            bone.parent_index = 0;
            const BoneInfo& root = data.bones.front();
            rest = pose_compose({root.world_position, root.world_rotation}, rest);
        }
        bone.world_position = rest.position;
        bone.world_rotation = rest.rotation;
        std::string key = joint.name;
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        data.name_to_index[key] = data.bone_count();
        data.bones.push_back(bone);
    }
    return data;
}

BonePose at_of(const Unit& u) {
    return {u.pending_position(), u.pending_orientation()};
}

BonePose composite(const BoneData& bones, i32 bone, const BonePose& at) {
    const auto local = [&](i32 i) {
        const BoneInfo& info = bones.bones[static_cast<size_t>(i)];
        return BonePose{info.local_position, info.local_rotation};
    };
    const BonePose root = compose_moho(local(0), at);
    return bone == 0 ? root : compose_moho(local(bone), root);
}

/// Unit::GetBoneLocalTransform.
BonePose own_bone(const BoneData& bones, i32 bone, const BonePose& at) {
    return compose_moho(composite(bones, bone, at), inverse_moho(at));
}

BonePose centre(f32 size_y) {
    return {{0.0f, size_y * 0.5f, 0.0f}, Quaternion{}};
}

/// CalculateAttachedTransform with no relative transform.
BonePose attached(const BonePose& own, const BonePose& parent_bone) {
    return attached_moho(own, compose_moho(BonePose{}, parent_bone));
}

void check_same(const BonePose& got, const BonePose& want) {
    CHECK(got.position.x == want.position.x);
    CHECK(got.position.y == want.position.y);
    CHECK(got.position.z == want.position.z);
    CHECK(got.rotation.x == want.rotation.x);
    CHECK(got.rotation.y == want.rotation.y);
    CHECK(got.rotation.z == want.rotation.z);
    CHECK(got.rotation.w == want.rotation.w);
}

f32 apart(const Vector3& a, const Vector3& b) {
    const Vector3 d{a.x - b.x, a.y - b.y, a.z - b.z};
    return std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
}

f32 alike(const Quaternion& a, const Quaternion& b) {
    return std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
}

struct Scene {
    lua::LuaState state;
    SimState sim{state.raw(), nullptr};
    std::vector<std::unique_ptr<BoneData>> skeletons;

    Scene() {
        lua::register_moho_bindings(state, sim);
        lua::register_sim_bindings(state, sim);
    }

    Unit& make(const char* name, const std::vector<Joint>& joints, const BonePose& at, f32 size_y) {
        skeletons.push_back(std::make_unique<BoneData>(skeleton(joints)));
        auto owned = std::make_unique<Unit>();
        Unit& unit = *owned;
        unit.set_army(0);
        unit.set_bone_data(skeletons.back().get());
        unit.init_animated_bones();
        unit.set_size_y(size_y);
        unit.set_position(at.position);
        unit.set_orientation(at.rotation);
        sim.entity_registry().register_entity(std::move(owned));
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, static_cast<Entity*>(&unit));
        lua_rawset(L, -3);
        lua_setglobal(L, name);
        return unit;
    }

    void run(const std::string& code) { REQUIRE(state.do_string(code).ok()); }
};

std::vector<Joint> holder_joints() {
    return {{"root", {}}};
}

BonePose holder_at() {
    return {{40.3f, 21.7f, 33.1f}, tilted()};
}

BonePose cargo_at() {
    return {{37.9f, 10.2f, 30.6f}, quat_normalized_moho({0.02f, -0.41f, 0.05f, 0.91f})};
}

std::vector<Joint> hooked_joints() {
    return {
        {"root", {{0.0f, 0.005f, 0.0f}, kHalfTurn}},
        {"Hook", {{0.31f, 1.27f, -0.42f}, quat_normalized_moho({0.0f, 0.3f, 0.1f, 0.95f})}},
    };
}

std::vector<Joint> plain_joints() {
    return {{"root", {}}, {"Hook", {}}};
}

} // namespace

TEST_CASE("A unit a script attaches hangs by the bone it names", "[attach]") {
    struct Way {
        const char* script;
        i32 bone;
    };
    for (const Way& way : {Way{"moho.entity_methods.AttachBoneTo(cargo, 'Hook', holder, -1)", 1},
                           Way{"moho.entity_methods.AttachTo(cargo, holder, -1)", 0}}) {
        CAPTURE(way.script);
        for (const bool hooked : {true, false}) {
            CAPTURE(hooked);
            Scene scene;
            const Unit& holder = scene.make("holder", holder_joints(), holder_at(), 1.6f);
            const std::vector<Joint> joints = hooked ? hooked_joints() : plain_joints();
            const Unit& cargo = scene.make("cargo", joints, cargo_at(), 1.1f);
            scene.run(way.script);
            const BonePose held = compose_moho(at_of(holder), centre(1.6f));
            const BonePose own = own_bone(skeleton(joints), way.bone, at_of(cargo));
            scene.sim.tick();
            check_same(at_of(cargo), attached(own, held));

            const BonePose by_origin = attached(BonePose{}, held);
            const f32 off = apart(cargo.pending_position(), by_origin.position);
            const f32 turn = alike(cargo.pending_orientation(), by_origin.rotation);
            if (hooked) {
                CHECK(off > 0.004f);
                CHECK(turn < 0.5f);
            } else {
                CHECK(off < 1e-5f);
                CHECK(turn > 0.99999f);
            }
        }
    }
}

TEST_CASE("A unit a script attaches by no bone hangs by its centre at -1, else by its origin",
          "[attach]") {
    for (const bool by_centre : {true, false}) {
        CAPTURE(by_centre);
        Scene scene;
        const Unit& holder = scene.make("holder", holder_joints(), holder_at(), 1.6f);
        const Unit& cargo = scene.make("cargo", hooked_joints(), cargo_at(), 1.1f);
        scene.run(by_centre ? "moho.entity_methods.AttachBoneTo(cargo, -1, holder, -1)"
                            : "moho.entity_methods.AttachBoneTo(cargo, -2, holder, -1)");
        const BonePose held = compose_moho(at_of(holder), centre(1.6f));
        scene.sim.tick();
        check_same(at_of(cargo), attached(by_centre ? centre(1.1f) : BonePose{}, held));
    }
}

TEST_CASE("A unit aboard hangs by its AttachPoint, turned as that is in its model", "[attach]") {
    const std::vector<Joint> ferry_joints{
        {"root", {}},
        {"Attachpoint01",
         {{0.9f, -0.35f, 1.7f}, quat_normalized_moho({0.05f, 0.1f, -0.02f, 1.0f})}}};
    for (const bool level : {true, false}) {
        for (const bool turned : {true, false}) {
            CAPTURE(level, turned);
            const std::vector<Joint> cargo_joints{
                {"root", {{}, turned ? kHalfTurn : kLevel}},
                {"AttachPoint", {{0.21f, 0.83f, -0.37f}, kLevel}}};
            Scene scene;
            Unit& ferry = scene.make("ferry", ferry_joints,
                                     {{40.3f, 21.7f, 33.1f}, level ? kLevel : tilted()}, 1.6f);
            Unit& cargo = scene.make("cargo", cargo_joints, cargo_at(), 1.1f);
            const BonePose point = composite(skeleton(ferry_joints), 1, at_of(ferry));

            const BonePose boarding = own_bone(skeleton(cargo_joints), 1, at_of(cargo));
            cargo.attach_to_transport(&ferry, scene.sim.entity_registry(), scene.state.raw());
            REQUIRE(cargo.transport_id() == ferry.entity_id());
            check_same(at_of(cargo), attached(boarding, point));

            scene.sim.tick();
            const BonePose riding = own_bone(skeleton(cargo_joints), 1, at_of(cargo));
            scene.sim.tick();
            check_same(at_of(cargo), attached(riding, point));
            CHECK_THAT(alike(cargo.pending_orientation(), point.rotation),
                       WithinAbs(turned ? 0.0f : 1.0f, 1e-5));
        }
    }
}

TEST_CASE("A stored unit's centre is on its carrier's, turned as the carrier", "[attach]") {
    for (const bool level : {true, false}) {
        CAPTURE(level);
        Scene scene;
        Unit& carrier = scene.make("carrier", holder_joints(),
                                   {{40.3f, 21.7f, 33.1f}, level ? kLevel : tilted()}, 1.6f);
        Unit& cargo = scene.make("cargo", hooked_joints(), cargo_at(), 1.1f);
        const BonePose want = attached(centre(1.1f), compose_moho(at_of(carrier), centre(1.6f)));
        carrier.add_to_storage(cargo, scene.sim.entity_registry(), scene.state.raw());
        REQUIRE(carrier.is_stored_unit(cargo.entity_id()));
        check_same(at_of(cargo), want);
        scene.sim.tick();
        check_same(at_of(cargo), want);
        CHECK(alike(cargo.pending_orientation(), carrier.pending_orientation()) > 0.99999f);
    }
}
