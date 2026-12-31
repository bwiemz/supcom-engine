// Collision (M201d): the shapes shots meet, the query that finds them, and a
// shot's sweep through a tick.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/collision.hpp"
#include "sim/collision_beam.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/line_collider_grid.hpp"
#include "sim/lua_sim.hpp"
#include "sim/manipulator.hpp"
#include "sim/pose.hpp"
#include "sim/projectile.hpp"
#include "sim/projectile_script.hpp"
#include "sim/prop.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"
#include "sim/shield.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::u32;
using osc::sim::CollisionShape;
using osc::sim::CollisionShapeType;
using osc::sim::EntityId;
using osc::sim::EntityRegistry;
using osc::sim::Projectile;
using osc::sim::Quaternion;
using osc::sim::Unit;
using osc::sim::Vector3;
using osc::test::tick_until;

namespace {

CollisionShape box(f32 hx, f32 hy, f32 hz, f32 cy = 0) {
    CollisionShape s;
    s.type = CollisionShapeType::BOX;
    s.cy = cy;
    s.sx = hx;
    s.sy = hy;
    s.sz = hz;
    return s;
}

CollisionShape sphere(f32 r) {
    CollisionShape s;
    s.type = CollisionShapeType::SPHERE;
    s.sx = r;
    return s;
}

EntityId add_unit(EntityRegistry& reg, const Vector3& at, const CollisionShape& shape,
                  int army = 0) {
    auto u = std::make_unique<Unit>();
    u->set_position(at);
    u->set_army(army);
    u->set_default_collision_shape(shape);
    return reg.register_entity(std::move(u));
}

Projectile* add_shot(EntityRegistry& reg, const Vector3& at, const Vector3& velocity,
                     EntityId launcher = {}) {
    auto p = std::make_unique<Projectile>();
    p->set_position(at);
    p->velocity = velocity;
    p->launcher_id = launcher;
    return static_cast<Projectile*>(reg.find(reg.register_entity(std::move(p))));
}

Projectile* add_flying(EntityRegistry& reg, const Vector3& at, const Vector3& move) {
    Projectile* p = add_shot(reg, {at.x - move.x, at.y - move.y, at.z - move.z}, {});
    p->place_now();
    p->set_position(at);
    p->advance_coords();
    return p;
}

void fly(EntityRegistry& reg, Projectile& p) {
    p.update(0.1, reg, nullptr);
    reg.advance_coords();
}


/// A Cybran ACU's bones from its root to its MLG muzzle (URL0001_lod0.scm), at its UniformScale,
/// their model-space rest as the SCM parser sums it.
osc::sim::BoneData acu_mlg_bones() {
    struct Bone {
        osc::i32 parent;
        u32 pos[3];
        u32 rot[4]; // w, x, y, z
    };
    const Bone bones[] = {
        {-1, {0, 0x410449ba, 0}, {0x3f800000, 0xb4200000, 0, 0}},
        {0, {0xb624f882, 0x3e4d3380, 0xbebb9aa9}, {0x3f800000, 0x34800000, 0, 0}},
        {1, {0xbca8a77b, 0x401ba4f0, 0x3f09d54f}, {0x3f800000, 0, 0, 0}},
        {2, {0x3ca8a731, 0xbbddb800, 0x3f54a2f4}, {0x3f800000, 0, 0, 0}},
    };
    const auto f = [](u32 b) { return std::bit_cast<f32>(b); };
    osc::sim::BoneData bd;
    bd.model_scale = 0.16f;
    for (const Bone& b : bones) {
        osc::sim::BoneInfo info;
        info.parent_index = b.parent;
        info.local_position = {f(b.pos[0]), f(b.pos[1]), f(b.pos[2])};
        info.local_rotation = {f(b.rot[1]), f(b.rot[2]), f(b.rot[3]), f(b.rot[0])};
        info.world_position = info.local_position;
        info.world_rotation = info.local_rotation;
        if (b.parent >= 0) {
            const osc::sim::BoneInfo& up = bd.bones[static_cast<size_t>(b.parent)];
            const Vector3 turned = osc::sim::quat_rotate(up.world_rotation, info.local_position);
            info.world_position = {up.world_position.x + turned.x, up.world_position.y + turned.y,
                                   up.world_position.z + turned.z};
            info.world_rotation = osc::sim::quat_multiply(up.world_rotation, info.local_rotation);
        }
        bd.bones.push_back(info);
    }
    return bd;
}

u32 bits(f32 v) {
    return std::bit_cast<u32>(v);
}

} // namespace

TEST_CASE("a blueprint's footprint is its own, else its size rounded up", "[collision]") {
    // Moho's REntityBlueprint default: most units and props have no
    // Footprint table.
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    REQUIRE(lua.do_string("fp_small = {SizeX = 0.6, SizeZ = 1.2}\n"
                          "fp_own = {SizeX = 3, SizeZ = 3, Footprint = {SizeX = 5, SizeZ = 5}}\n"
                          "fp_half = {SizeX = 0.5, SizeZ = 3.2, Footprint = {SizeX = 2}}\n"
                          "fp_none = {}\n"));
    const auto footprint = [&](const char* name) {
        lua_pushstring(L, name);
        lua_rawget(L, LUA_GLOBALSINDEX);
        const auto fp = osc::sim::blueprint_footprint(L, lua_gettop(L));
        lua_pop(L, 1);
        return fp;
    };
    CHECK(footprint("fp_small") == std::pair<f32, f32>{1.0f, 2.0f});
    CHECK(footprint("fp_own") == std::pair<f32, f32>{5.0f, 5.0f});
    CHECK(footprint("fp_half") == std::pair<f32, f32>{2.0f, 4.0f});
    CHECK(footprint("fp_none") == std::pair<f32, f32>{0.0f, 0.0f});
}

TEST_CASE("a line meets a box where it crosses its face", "[collision]") {
    const auto s = box(1, 1, 1);
    const Quaternion level{};
    const auto hit = osc::sim::line_contact(s, {0, 0, 0}, level, {-3, 0, 0}, {1, 0, 0});
    REQUIRE(hit);
    CHECK(hit->at.x == Approx(-1.0f));
    CHECK(hit->distance == Approx(2.0f));
    CHECK_FALSE(osc::sim::line_contact(s, {0, 0, 0}, level, {-3, 2, 0}, {3, 2, 0}));
    CHECK_FALSE(osc::sim::line_contact(s, {0, 0, 0}, level, {-3, 0, 0}, {-2, 0, 0}));
    // Starting inside, it is met where it starts if it leaves before its end, and not at all if
    // it stays in (Moho's CColPrimitive_Box::CollideLine: Wild Magic's segment-box test, not
    // solid).
    const auto inside = osc::sim::line_contact(s, {0, 0, 0}, level, {0, 0, 0}, {3, 0, 0});
    REQUIRE(inside);
    CHECK(inside->distance == 0.0f);
    CHECK_FALSE(osc::sim::line_contact(s, {0, 0, 0}, level, {-0.5f, 0, 0}, {0.5f, 0, 0}));
}

TEST_CASE("a box turns with its entity", "[collision]") {
    // Long along its own z, turned 90 degrees: long along the world's x.
    const auto s = box(0.25f, 1, 3);
    const Quaternion turned = osc::sim::euler_to_quat(3.14159265f * 0.5f, 0, 0);
    const auto along_x = osc::sim::line_contact(s, {0, 0, 0}, turned, {2.5f, 0, -5}, {2.5f, 0, 5});
    const auto along_z = osc::sim::line_contact(s, {0, 0, 0}, turned, {-5, 0, 2.5f}, {5, 0, 2.5f});
    CHECK(along_x);
    CHECK_FALSE(along_z);
}

TEST_CASE("a line meets a sphere at its surface", "[collision]") {
    const auto s = sphere(2);
    const Quaternion level{};
    const auto hit = osc::sim::line_contact(s, {10, 0, 0}, level, {0, 0, 0}, {10, 0, 0});
    REQUIRE(hit);
    CHECK(hit->at.x == Approx(8.0f));
    CHECK(hit->distance == Approx(8.0f));
    CHECK_FALSE(osc::sim::line_contact(s, {10, 0, 0}, level, {0, 3, 0}, {20, 3, 0}));
    // Through it, both ends outside: where it comes in.
    const auto through = osc::sim::line_contact(s, {10, 0, 0}, level, {0, 0, 0}, {20, 0, 0});
    REQUIRE(through);
    CHECK(through->distance == Approx(8.0f));
    // Starting inside, it is met where it leaves, and not at all if it stays in (Moho's
    // CColPrimitive_Sphere::CollideLine: Wild Magic's FindSegment3Sphere3).
    const auto out = osc::sim::line_contact(s, {10, 0, 0}, level, {10, 0, 0}, {20, 0, 0});
    REQUIRE(out);
    CHECK(out->at.x == Approx(12.0f));
    CHECK(out->distance == Approx(2.0f));
    CHECK_FALSE(osc::sim::line_contact(s, {10, 0, 0}, level, {9, 0, 0}, {11, 0, 0}));
    // Heading away, outside it.
    CHECK_FALSE(osc::sim::line_contact(s, {10, 0, 0}, level, {13, 0, 0}, {20, 0, 0}));
}

TEST_CASE("a shape's world box: a sphere's radius, a box as it is turned", "[collision]") {
    Unit ball;
    ball.set_position({10, 2, 20});
    CollisionShape s = sphere(1.5f);
    s.cy = 1; // its centre above the entity's position
    ball.set_default_collision_shape(s);
    const auto b = osc::sim::collision_bounds(ball);
    REQUIRE(b);
    CHECK(b->first.x == Approx(8.5f));
    CHECK(b->first.y == Approx(1.5f));
    CHECK(b->second.y == Approx(4.5f));
    CHECK(b->second.z == Approx(21.5f));

    // Long along its own z (half 3), turned 90 degrees about y: long along x.
    Unit brick;
    brick.set_position({0, 0, 0});
    brick.set_orientation(osc::sim::euler_to_quat(3.14159265f * 0.5f, 0, 0));
    brick.set_default_collision_shape(box(0.25f, 1, 3, 1));
    const auto t = osc::sim::collision_bounds(brick);
    REQUIRE(t);
    CHECK(t->first.x == Approx(-3).margin(1e-4));
    CHECK(t->second.x == Approx(3).margin(1e-4));
    CHECK(t->second.z == Approx(0.25f).margin(1e-4));
    CHECK(t->first.y == Approx(0).margin(1e-4));
    CHECK(t->second.y == Approx(2).margin(1e-4));

    // Turned 45 degrees, a square's box grows to its diagonal.
    Unit crate;
    crate.set_orientation(osc::sim::euler_to_quat(3.14159265f * 0.25f, 0, 0));
    crate.set_default_collision_shape(box(1, 1, 1));
    const auto d = osc::sim::collision_bounds(crate);
    REQUIRE(d);
    CHECK(d->second.x == Approx(std::sqrt(2.0f)).margin(1e-4));
    CHECK(d->second.y == Approx(1).margin(1e-4));

    Unit bare;
    CHECK_FALSE(osc::sim::collision_bounds(bare));
}

TEST_CASE("a sphere collides with a shape that reaches into it, not with one that touches it",
          "[collision]") {
    const int shape = GENERATE(0, 1, 2);
    CAPTURE(shape);
    Unit u;
    u.set_position({10, 0, 10});
    if (shape == 0) {
        u.set_default_collision_shape(box(0.5f, 0.5f, 0.5f));
    } else if (shape == 1) {
        u.set_default_collision_shape(sphere(0.5f));
    }
    const bool shaped = shape != 2;
    const Vector3 at{12.5f, 0, 10};
    CHECK(osc::sim::collides_sphere(u, at, std::nextafter(2.0f, 3.0f)) == shaped);
    CHECK_FALSE(osc::sim::collides_sphere(u, at, 2.0f));
    CHECK_FALSE(osc::sim::collides_sphere(u, at, std::nextafter(2.0f, 1.0f)));
    CHECK(osc::sim::collides_sphere(u, {10, 0, 10}, 2.0f) == shaped);
}

TEST_CASE("a sphere's reach into a shape is squared and summed in floats as Moho sums it",
          "[collision]") {
    const auto f = [](u32 b) { return std::bit_cast<f32>(b); };
    Unit crate;
    crate.set_default_collision_shape(box(0.5f, 0.5f, 0.5f));
    const Vector3 near{f(0x3f7dff20), 0, f(0x3faf6c70)};
    const double dx = near.x - 0.5;
    const double dz = near.z - 0.5;
    REQUIRE(dx * dx + dz * dz < 1.0);
    CHECK_FALSE(osc::sim::collides_sphere(crate, near, 1.0f));

    Unit ball;
    ball.set_default_collision_shape(sphere(0.25f));
    const Vector3 by{f(0x3e4e180e), f(0x3eef3913), f(0x3f5c6564)};
    REQUIRE((by.x * by.x + by.y * by.y) + by.z * by.z < 1.0f);
    CHECK_FALSE(osc::sim::collides_sphere(ball, by, 0.75f));
}

TEST_CASE("a point on a box's face is in it, one on a sphere's surface is not", "[collision]") {
    Unit crate;
    crate.set_default_collision_shape(box(0.5f, 0.5f, 0.5f));
    CHECK(osc::sim::point_in_shape(crate, {0.5f, 0, 0}));
    CHECK_FALSE(osc::sim::point_in_shape(crate, {std::nextafter(0.5f, 1.0f), 0, 0}));
    Unit ball;
    ball.set_default_collision_shape(sphere(0.5f));
    CHECK_FALSE(osc::sim::point_in_shape(ball, {0.5f, 0, 0}));
    CHECK(osc::sim::point_in_shape(ball, {std::nextafter(0.5f, 0.0f), 0, 0}));
    Unit bare;
    CHECK_FALSE(osc::sim::point_in_shape(bare, {0, 0, 0}));
}

TEST_CASE("the collider query finds shapes near a path, large ones from afar", "[collision]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId near = add_unit(reg, {100, 0, 102}, box(1, 1, 1));
    add_unit(reg, {100, 0, 150}, box(1, 1, 1));               // far off the path
    add_unit(reg, {101, 0, 100}, CollisionShape{});           // no shape
    const EntityId big = add_unit(reg, {100, 0, 130}, sphere(30)); // a shield's reach
    std::vector<EntityId> out;
    reg.collect_colliders(95, 100, 105, 100, out);
    CHECK(out == std::vector<EntityId>{near, big});

    // A shape set later is tracked; 'None' drops it.
    reg.find(big)->set_collision_shape(CollisionShape{});
    reg.collect_colliders(95, 100, 105, 100, out);
    CHECK(out == std::vector<EntityId>{near});
    reg.find(big)->revert_collision_shape();
    reg.collect_colliders(95, 100, 105, 100, out);
    CHECK(out == std::vector<EntityId>{near, big});

    // A shot's or a beam's line gathers no prop (Moho's GetEntityCollisionsInLine); the
    // area query (a blast's shields) still finds it.
    auto rock = std::make_unique<osc::sim::Prop>();
    rock->set_position({101, 0, 101});
    rock->set_default_collision_shape(box(1, 1, 1));
    const EntityId prop = reg.register_entity(std::move(rock));
    reg.collect_colliders(95, 100, 105, 100, out);
    CHECK(out == std::vector<EntityId>{near, big, prop});
    reg.collect_line_colliders(95, 100, 105, 100, out);
    CHECK(out == std::vector<EntityId>{near, big});
}

TEST_CASE("a shot stops at the first thing in its way", "[collision]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId shooter = add_unit(reg, {100, 0, 100}, box(1, 1, 1, 1));
    add_unit(reg, {100, 0, 106}, box(1, 1, 1, 1));
    add_unit(reg, {100, 0, 104}, box(1, 1, 1, 1)); // nearer, though registered later
    // From inside its launcher, which it passes, at 60 u/s: both boxes lie
    // on this tick's path (100..106).
    Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 60}, shooter);
    fly(reg, *shot);
    // It met the nearer box's face at z = 103.
    CHECK_FALSE(shot->destroyed());
    CHECK(shot->position().z == Approx(103.0f));
    fly(reg, *shot);
    CHECK(shot->destroyed());
    CHECK(shot->position().z == Approx(103.0f));
}

TEST_CASE("a shot stops at a dying unit as at a living one", "[collision]") {
    for (const bool dying : {false, true}) {
        CAPTURE(dying);
        EntityRegistry reg;
        reg.init_spatial_grid(512, 512);
        const EntityId in_way = add_unit(reg, {100, 0, 104}, box(1, 1, 1, 1));
        if (dying) {
            static_cast<Unit*>(reg.find(in_way))->begin_dying();
        }
        Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 60});
        fly(reg, *shot);
        CHECK(shot->position().z == Approx(103.0f));
        fly(reg, *shot);
        CHECK(shot->destroyed());
    }
}

TEST_CASE("a beam stops at a dying unit as at a living one", "[collision]") {
    for (const bool dying : {false, true}) {
        CAPTURE(dying);
        osc::lua::LuaState state;
        osc::sim::SimState sim{state.raw(), nullptr};
        EntityRegistry& reg = sim.entity_registry();
        reg.init_spatial_grid(512, 512);
        const EntityId shooter = add_unit(reg, {100, 1, 100}, CollisionShape{});
        static_cast<Unit*>(reg.find(shooter))->set_size_y(0); // its muzzle (bone -1) at 1 up
        const EntityId in_way = add_unit(reg, {100, 0, 105}, box(1, 1, 1, 1));
        static_cast<Unit*>(reg.find(in_way))->set_size_y(2);
        if (dying) {
            static_cast<Unit*>(reg.find(in_way))->begin_dying();
        }
        auto beam = std::make_unique<osc::sim::Entity>();
        beam->set_collision_beam(true);
        beam->set_beam_launcher_id(shooter);
        beam->beam_setup().length = 20;
        const EntityId beam_id = reg.register_entity(std::move(beam));
        osc::sim::check_collision_beam(sim, nullptr, beam_id);
        // As far as its centre (its face is at 104)
        CHECK(reg.find(beam_id)->beam_endpoint().z == Approx(105.0f));
    }
}

TEST_CASE("a beam from inside a shield meets it where it leaves, as Moho's", "[collision]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    EntityRegistry& reg = sim.entity_registry();
    reg.init_spatial_grid(512, 512);
    const EntityId shooter = add_unit(reg, {100, 1, 100}, CollisionShape{});
    auto shield = std::make_unique<osc::sim::Shield>();
    shield->set_position({100, 0, 100});
    shield->set_collision_shape(sphere(10));
    reg.register_entity(std::move(shield));
    auto beam = std::make_unique<osc::sim::Entity>();
    beam->set_collision_beam(true);
    beam->set_beam_launcher_id(shooter);
    beam->beam_setup().length = 20;
    const EntityId beam_id = reg.register_entity(std::move(beam));
    osc::sim::check_collision_beam(sim, nullptr, beam_id);
    // On the bubble, ahead: not at the muzzle, and not at its full length.
    const Vector3 end = reg.find(beam_id)->beam_endpoint();
    const f32 dy = end.y;
    const f32 dz = end.z - 100.0f;
    CHECK(end.x == Approx(100.0f));
    CHECK(dz > 9.0f);
    CHECK(std::sqrt(dy * dy + dz * dz) == Approx(10.0f).margin(1e-3));
}

TEST_CASE("a beam passes what has no OnCollisionCheckWeapon or fails it", "[collision]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::SimState sim{L, nullptr};
    EntityRegistry& reg = sim.entity_registry();
    reg.init_spatial_grid(512, 512);
    const auto script = [&](const char* code) {
        REQUIRE(luaL_loadbuffer(L, code, std::strlen(code), "script") == 0);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        return luaL_ref(L, LUA_REGISTRYINDEX);
    };
    const EntityId shooter = add_unit(reg, {100, 1, 100}, CollisionShape{});
    static_cast<Unit*>(reg.find(shooter))->set_size_y(0); // its muzzle (bone -1) at 1 up
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 20;
    gun->lua_table_ref = script("return {}");
    static_cast<Unit*>(reg.find(shooter))->add_weapon(std::move(gun));
    const EntityId bare = add_unit(reg, {100, 0, 104}, box(1, 2, 1));
    reg.find(bare)->set_lua_table_ref(script("return {}"));
    const EntityId broken = add_unit(reg, {100, 0, 107}, box(0.5f, 2, 0.5f));
    reg.find(broken)->set_lua_table_ref(
        script("return {OnCollisionCheckWeapon = function() error('broken') end}"));
    const EntityId tank = add_unit(reg, {100, 0, 110}, box(1, 2, 1));
    static_cast<Unit*>(reg.find(tank))->set_size_y(2);
    reg.find(tank)->set_lua_table_ref(
        script("return {OnCollisionCheckWeapon = function() return true end}"));
    auto beam = std::make_unique<osc::sim::Entity>();
    beam->set_collision_beam(true);
    beam->set_beam_launcher_id(shooter);
    beam->beam_setup().weapon = 0;
    beam->beam_setup().length = 20;
    const EntityId beam_id = reg.register_entity(std::move(beam));
    osc::sim::check_collision_beam(sim, L, beam_id);
    // The tank's: as far as its centre
    CHECK(reg.find(beam_id)->beam_endpoint().z == Approx(110.0f));
}

TEST_CASE("a beam sits on its muzzle as Moho attaches it, bit for bit", "[collision]") {
    // A Cybran ACU's MLG beam in retail 3599's /synclog, at rest and with the torso turned.
    struct Case {
        u32 at[3];
        u32 torso_degrees;
        u32 pos[3];
        u32 rot[4]; // w, x, y, z
    };
    const Case cases[] = {
        {{0x421a0000, 0x418bc000, 0x43258000},
         0,
         {0x421a0000, 0x4199b19a, 0x4325a912},
         {0x3f800000, 0x33c00000, 0, 0}},
        {{0x42bb0000, 0x41bacc33, 0x42a50000},
         0xc2bf6bd3,
         {0x42ba9068, 0x41c8bdcd, 0x42a4d6d3},
         {0x3f2bc702, 0x3380d542, 0xbf3dcfd6, 0xb38e5be1}},
    };
    const osc::sim::BoneData bones = acu_mlg_bones();
    for (const Case& c : cases) {
        EntityRegistry reg;
        const auto f = [](u32 b) { return std::bit_cast<f32>(b); };
        const EntityId acu = add_unit(reg, {f(c.at[0]), f(c.at[1]), f(c.at[2])}, CollisionShape{});
        auto& unit = *static_cast<Unit*>(reg.find(acu));
        unit.set_bone_data(&bones);
        unit.init_animated_bones();
        auto& torso = static_cast<osc::sim::RotateManipulator&>(
            *unit.add_manipulator(std::make_unique<osc::sim::RotateManipulator>()));
        torso.set_bone_index(1);
        torso.set_axis({0, 1, 0});
        torso.set_current_angle(f(c.torso_degrees));
        unit.tick_manipulators(0.0f, nullptr);
        auto made = std::make_unique<osc::sim::Entity>();
        made->set_collision_beam(true);
        made->set_beam_launcher_id(acu);
        made->beam_setup().muzzle_bone = 3;
        osc::sim::Entity& beam = *reg.find(reg.register_entity(std::move(made)));
        osc::sim::repose_collision_beam(reg, beam);
        const Vector3& p = beam.pending_position();
        const Quaternion& q = beam.pending_orientation();
        CHECK(bits(p.x) == c.pos[0]);
        CHECK(bits(p.y) == c.pos[1]);
        CHECK(bits(p.z) == c.pos[2]);
        CHECK(bits(q.w) == c.rot[0]);
        CHECK(bits(q.x) == c.rot[1]);
        CHECK(bits(q.y) == c.rot[2]);
        CHECK(bits(q.z) == c.rot[3]);
    }
}

TEST_CASE("a shot with entity collision off flies through", "[collision]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    add_unit(reg, {100, 0, 102}, box(1, 1, 1, 1));
    Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 40});
    shot->collide_entity = false;
    fly(reg, *shot);
    CHECK_FALSE(shot->destroyed());
    CHECK(shot->position().z == Approx(104.0f));
}

TEST_CASE("a shield stops shots where they cross it, going out as coming in, as Moho's",
          "[collision]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    auto shield = std::make_unique<osc::sim::Shield>();
    shield->set_position({100, 0, 100});
    shield->set_collision_shape(sphere(10));
    reg.register_entity(std::move(shield));

    // One that stays inside meets nothing.
    Projectile* within = add_shot(reg, {100, 1, 100}, {0, 0, 20});
    fly(reg, *within);
    CHECK_FALSE(within->destroyed());
    CHECK(within->position().z == Approx(102.0f));

    // One going out is stopped where it leaves (CColPrimitive_Sphere::CollideLine's exit point).
    Projectile* out = add_shot(reg, {100, 1, 105}, {0, 0, 80});
    fly(reg, *out);
    CHECK(out->position().z == Approx(100.0f + std::sqrt(100.0f - 1.0f)).margin(1e-3));
    fly(reg, *out);
    CHECK(out->destroyed());

    Projectile* in = add_shot(reg, {100, 1, 115}, {0, 0, -80});
    fly(reg, *in);
    fly(reg, *in);
    CHECK(in->destroyed());
    CHECK(in->position().z == Approx(100.0f + std::sqrt(100.0f - 1.0f)).margin(1e-3));
}

TEST_CASE("a shot leaves along its muzzle unless its weapon fires along its solution",
          "[collision]") {
    // Moho's CreateProjectile: the launch is the muzzle bone's facing as the
    // aim controller posed it; UseFiringSolutionInsteadOfAimBone uses the aim, if it has one.
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    osc::sim::Weapon w;
    w.muzzle_velocity = 30;
    w.max_range = 24;
    const Quaternion muzzle = osc::sim::coords_orient_moho({1, 0, 0});
    const Projectile* along = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false, muzzle);
    REQUIRE(along);
    CHECK(along->velocity.x == Approx(30.0f));
    CHECK(along->velocity.z == Approx(0.0f).margin(1e-4));
    w.use_firing_solution = true;
    const Projectile* unsolved = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false, muzzle);
    REQUIRE(unsolved);
    CHECK(unsolved->velocity.x == Approx(30.0f));
    CHECK(unsolved->velocity.z == Approx(0.0f).margin(1e-4));
    w.aiming_at = {0, 0, 1};
    const Projectile* solved = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false, muzzle);
    REQUIRE(solved);
    CHECK(solved->velocity.x == Approx(0.0f).margin(1e-4));
    CHECK(solved->velocity.z == Approx(30.0f));
    // StraightDownOrdinance: down, whatever the muzzle.
    w.use_firing_solution = false;
    w.projectile_physics = osc::sim::Weapon::ProjectilePhysics{};
    w.projectile_physics->straight_down = true;
    const Projectile* down = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false, muzzle);
    REQUIRE(down);
    CHECK(down->velocity.y == Approx(-30.0f));
    CHECK(down->velocity.x == Approx(0.0f).margin(1e-4));
}

TEST_CASE("a shot leaves turned and sped as Moho's CreateProjectile makes it, bit for bit",
          "[collision]") {
    constexpr f32 kDegToRad = 3.14159265358979f / 180.0f;
    EntityRegistry reg;
    auto& owner = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
    for (const bool solution : {false, true}) {
        for (const f32 randomness : {0.0f, 2.0f}) {
            for (int i = 0; i < 32; ++i) {
                INFO("solution " << solution << ", randomness " << randomness << ", shot " << i);
                const f32 a = 0.41f * static_cast<f32>(i);
                const f32 rise = 0.2f - 0.013f * static_cast<f32>(i);
                const Vector3 aim{std::sin(a) * 1.7f, rise, std::cos(a) * 1.3f};
                const Quaternion muzzle = osc::sim::coords_orient_moho({aim.z, aim.x, aim.y});
                osc::sim::Weapon w;
                w.muzzle_velocity = 30;
                w.max_range = 24;
                w.use_firing_solution = solution;
                w.firing_randomness = randomness;
                w.aiming_at = aim;
                osc::sim::SimRandom draws = reg.sim_random();
                const Projectile* shot =
                    w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false, muzzle);
                REQUIRE(shot);
                Quaternion want = muzzle;
                if (solution) {
                    want = osc::sim::coords_orient_moho(osc::sim::normalized_moho(aim));
                }
                if (randomness > 0.0f) {
                    const f32 pitch = draws.gaussian() * randomness * kDegToRad;
                    const f32 heading = draws.gaussian() * randomness * kDegToRad;
                    const Quaternion jitter = osc::sim::euler_to_quat(heading, pitch, 0.0f);
                    want = osc::sim::quat_multiply_moho(want, jitter);
                }
                Vector3 velocity = osc::sim::forward_moho(want);
                osc::sim::wm3_normalize(velocity);
                const Quaternion q = shot->pending_orientation();
                CHECK(bits(q.x) == bits(want.x));
                CHECK(bits(q.y) == bits(want.y));
                CHECK(bits(q.z) == bits(want.z));
                CHECK(bits(q.w) == bits(want.w));
                CHECK(bits(shot->velocity.x) == bits(velocity.x * 30.0f));
                CHECK(bits(shot->velocity.y) == bits(velocity.y * 30.0f));
                CHECK(bits(shot->velocity.z) == bits(velocity.z * 30.0f));
            }
        }
    }
}

TEST_CASE("a weapon aims a shot that doesn't fall along NormalizeVectorInto's direction",
          "[collision]") {
    EntityRegistry reg;
    const auto& owner = static_cast<const Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
    const Vector3 muzzle{0.3f, 1.1f, -0.2f};
    for (int i = 0; i < 32; ++i) {
        INFO("target " << i);
        const f32 a = 0.37f * static_cast<f32>(i);
        const Vector3 at{std::sin(a) * 17.0f, 0.4f * static_cast<f32>(i % 5), std::cos(a) * 23.0f};
        osc::sim::Weapon w;
        w.muzzle_velocity = 30;
        w.max_range = 40;
        w.set_target_ground(at);
        const Vector3 way = w.aim_direction(owner, nullptr, muzzle, {0, 0, 1});
        const Vector3 want =
            osc::sim::normalized_moho({at.x - muzzle.x, at.y - muzzle.y, at.z - muzzle.z});
        CHECK(bits(way.x) == bits(want.x));
        CHECK(bits(way.y) == bits(want.y));
        CHECK(bits(way.z) == bits(want.z));
    }
}

TEST_CASE("a shot that turns to its velocity faces as the original game's after its first tick",
          "[collision]") {
    // Retail 3599, replay 0908062208_Kazam: the Seraphim commander's Chronotron shot, beat 15.
    const auto f = [](u32 b) { return std::bit_cast<f32>(b); };
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {['/chronotron'] = {Physics = {InitialSpeed = 14.6,"
                          " RotationalVelocity = 900, TurnRate = 360, VelocityAlign = true}}}")
                .ok());
    EntityRegistry reg;
    auto& owner = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
    osc::sim::Weapon w;
    w.muzzle_velocity = 35;
    w.max_range = 22;
    w.use_firing_solution = true;
    w.aiming_at = {f(0xbf376186), f(0xbe2094f5), f(0x3f2e0e8b)};
    w.projectile_bp_id = "/chronotron";
    Projectile* shot = w.launch(owner, {0, 0, 0}, nullptr, reg, lua.raw(), false, Quaternion{});
    REQUIRE(shot);
    shot->angular_velocity = {0, 0, 900.0f * 0.017453292f};
    fly(reg, *shot);
    const Quaternion q = shot->pending_orientation();
    CHECK(bits(q.w) == 0x3f1f9a34u);
    CHECK(bits(q.x) == 0xbe63d81fu);
    CHECK(bits(q.y) == 0xbeaad294u);
    CHECK(bits(q.z) == 0x3f2bd2e8u);
}

TEST_CASE("firing randomness turns a shot by a normal heading and pitch, in degrees",
          "[collision]") {
    // Moho's CreateProjectile: heading and pitch each N(0, FiringRandomness)
    // degrees; FAF's circle of r x distance / 12 is what it looks like.
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    osc::sim::Weapon w;
    w.muzzle_velocity = 30;
    w.max_range = 24;
    w.firing_randomness = 2.0f;
    constexpr int kShots = 4000;
    double sum_h = 0;
    double sum_h2 = 0;
    double sum_p2 = 0;
    for (int i = 0; i < kShots; ++i) {
        const Projectile* p = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false);
        REQUIRE(p);
        const Vector3& v = p->velocity;
        CHECK(std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z) == Approx(30.0f).epsilon(1e-4));
        const double heading = std::atan2(v.x, v.z) * 57.29578;
        const double pitch = std::asin(v.y / 30.0) * 57.29578;
        sum_h += heading;
        sum_h2 += heading * heading;
        sum_p2 += pitch * pitch;
    }
    const double mean = sum_h / kShots;
    CHECK(std::abs(mean) < 0.15);
    CHECK(std::sqrt(sum_h2 / kShots - mean * mean) == Approx(2.0).epsilon(0.08));
    CHECK(std::sqrt(sum_p2 / kShots) == Approx(2.0).epsilon(0.08));
}

namespace {

struct DrawScene {
    osc::lua::LuaState lua;
    EntityRegistry reg;
    Unit* owner = nullptr;

    DrawScene() {
        REQUIRE(lua.do_string("__blueprints = {['/shell'] = {Physics = {}},"
                              " ['/bomb'] = {Physics = {RealisticOrdinance = true,"
                              " RotationalVelocityRange = 0.25}}}")
                    .ok());
        owner = static_cast<Unit*>(reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
        reg.sim_random().set_mt19937(true);
        reg.sim_random().seed(1);
        for (int word = 0; word < 120; ++word) {
            reg.sim_random().next_u32();
        }
    }

    f32 random() { return static_cast<f32>(reg.sim_random().next_double()); }

    std::vector<const Projectile*> fire(osc::sim::Weapon& w, const Vector3& muzzle) {
        std::vector<const Projectile*> shots;
        for (int shot = 0; shot < 3; ++shot) {
            shots.push_back(w.launch(*owner, {0, 0, 0}, nullptr, reg, lua.raw(), false,
                                     osc::sim::coords_orient_moho(muzzle)));
            REQUIRE(shots.back());
        }
        return shots;
    }
};

void check_direction(const Projectile& shot, const Vector3& expected) {
    const Vector3& v = shot.velocity;
    const f32 speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    CHECK(v.x / speed == Approx(expected.x).margin(1e-6));
    CHECK(v.y / speed == Approx(expected.y).margin(1e-6));
    CHECK(v.z / speed == Approx(expected.z).margin(1e-6));
}

void check_facing(const Projectile& shot, const Quaternion& expected, double margin) {
    const Quaternion q = shot.pending_orientation();
    CHECK(q.x == Approx(expected.x).margin(margin));
    CHECK(q.y == Approx(expected.y).margin(margin));
    CHECK(q.z == Approx(expected.z).margin(margin));
    CHECK(q.w == Approx(expected.w).margin(margin));
}

} // namespace

TEST_CASE("A weapon's shots draw from Moho's stream and turn as the original game's",
          "[collision]") {
    // Retail 3599, seed 1: a Striker's, a Mavor's and a bomber's three CreateProjectile shots
    // each, Random() before and after; the Mavor's barrel and its shots' directions, and the
    // bombs' GetOrientation (x, y, z, w).
    DrawScene scene;
    CHECK(scene.random() == 0.102334432f);
    osc::sim::Weapon gun;
    gun.muzzle_velocity = 25;
    gun.projectile_bp_id = "/shell";
    scene.fire(gun, {0, 0, 1});
    CHECK(scene.random() == 0.725997984f);

    CHECK(scene.random() == 0.126314878f);
    osc::sim::Weapon mavor;
    mavor.firing_randomness = 0.22f;
    mavor.muzzle_velocity = 160;
    mavor.muzzle_velocity_random = 0.7f;
    mavor.muzzle_velocity_reduce_distance = 4000;
    mavor.projectile_bp_id = "/shell";
    const auto shells = scene.fire(mavor, {0, 0.0052353677f, 0.999986295f});
    CHECK(scene.random() == 0.831692576f);
    check_direction(*shells[0], {0.00271445432f, 0.0104989261f, 0.9999412f});
    check_direction(*shells[1], {-0.0027565949f, -0.0038919352f, 0.999988627f});
    check_direction(*shells[2], {-0.00687255158f, 0.00929375174f, 0.999933195f});

    CHECK(scene.random() == 0.690896928f);
    osc::sim::Weapon bomber;
    bomber.firing_randomness = 3;
    bomber.need_compute_bomb_drop = true;
    bomber.projectile_bp_id = "/bomb";
    const auto bombs = scene.fire(bomber, {0, 0, 1});
    CHECK(scene.random() == 0.289759994f);
    check_facing(*bombs[0], {0.00730385957f, 4.54308938e-005f, -3.31499365e-007f, 0.999973297f},
                 1e-5);
    check_facing(*bombs[1], {-0.00309709343f, 0.00145525986f, 4.51768437e-006f, 0.99999404f}, 1e-5);
    check_facing(*bombs[2], {-0.00892207678f, -0.00981675833f, -8.76649865e-005f, 0.999912024f},
                 1e-5);
}

TEST_CASE("A straight-down shot is turned in COORDS_Orient's frame, as the original game's",
          "[collision]") {
    // Retail 3599, seed 1: the Mavor's three shots with its shell made StraightDownOrdinance,
    // Random() before and after, and their GetOrientation (x, y, z, w).
    DrawScene scene;
    CHECK(scene.random() == 0.102334432f);
    osc::sim::Weapon mavor;
    mavor.firing_randomness = 0.22f;
    mavor.muzzle_velocity = 160;
    mavor.muzzle_velocity_random = 0.7f;
    mavor.muzzle_velocity_reduce_distance = 4000;
    mavor.projectile_bp_id = "/shell";
    mavor.projectile_physics = osc::sim::Weapon::ProjectilePhysics{};
    mavor.projectile_physics->straight_down = true;
    const auto shells = scene.fire(mavor, {0, 0, 1});
    CHECK(scene.random() == 0.269927889f);
    check_facing(*shells[0], {0.708378255f, -0.00329561299f, -0.00328370044f, 0.70581764f}, 1e-6);
    check_facing(*shells[1], {0.707399428f, 0.00130162167f, 0.00130053994f, 0.706811607f}, 1e-6);
    check_facing(*shells[2], {0.705379844f, -0.00188522518f, -0.00189443131f, 0.708824396f}, 1e-6);
    check_direction(*shells[0], {-0.00930440754f, -0.999950093f, -0.00362122644f});
}

TEST_CASE("A shot leaves as its muzzle bone is turned, its roll about its axis included",
          "[collision]") {
    // XAA0202_lod0.scm: its root and its AutoCannon1 muzzle, rolled a quarter turn about +Z.
    const auto f = [](u32 b) { return std::bit_cast<f32>(b); };
    osc::sim::BoneData bones;
    osc::sim::BoneInfo root;
    root.name = "XAA0202";
    root.local_rotation = {f(0x33800000), 0, 0, f(0x3f7fffff)};
    bones.bones.push_back(root);
    osc::sim::BoneInfo muzzle;
    muzzle.name = "Muzzle";
    muzzle.parent_index = 0;
    muzzle.local_position = {f(0x3ca5d100), f(0x3e9ed800), f(0x41241b49)};
    muzzle.local_rotation = {f(0xa6b504f2), f(0x26b504f4), f(0x3f3504f4), f(0x3f3504f2)};
    bones.bones.push_back(muzzle);
    bones.index_names();

    for (const f32 randomness : {0.0f, 2.0f}) {
        osc::lua::LuaState lua;
        REQUIRE(lua.do_string("__blueprints = {['/shell'] = {Physics = {}}}").ok());
        EntityRegistry reg;
        auto& owner = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1, 1))));
        owner.set_bone_data(&bones);
        owner.init_animated_bones();
        reg.sim_random().set_mt19937(true);
        reg.sim_random().seed(1);
        osc::sim::SimRandom draws = reg.sim_random();
        osc::sim::Weapon gun;
        gun.muzzle_bone_name = "Muzzle";
        gun.max_range = 40;
        gun.damage = 10;
        gun.muzzle_velocity = 30;
        gun.firing_randomness = randomness;
        gun.projectile_bp_id = "/shell";
        gun.set_target_ground({0, 0, 30});
        for (int tick = 0; tick < 30 && gun.fire_clock <= 0; ++tick) {
            gun.update(owner, reg, lua.raw());
        }
        const Projectile* shot = nullptr;
        reg.for_each([&](osc::sim::Entity& e) {
            if (e.is_projectile()) {
                shot = static_cast<const Projectile*>(&e);
            }
        });
        REQUIRE(shot);
        Quaternion expected = owner.bone_world_rotation(1);
        if (randomness > 0.0f) {
            constexpr f32 kDegToRad = 3.14159265358979f / 180.0f;
            const f32 pitch = draws.gaussian() * randomness * kDegToRad;
            const f32 heading = draws.gaussian() * randomness * kDegToRad;
            expected =
                osc::sim::quat_multiply_moho(expected, osc::sim::euler_to_quat(heading, pitch, 0));
        }
        check_facing(*shot, expected, 1e-7);
        check_direction(*shot, osc::sim::forward_moho(expected));
    }
}

TEST_CASE("A weapon with no MuzzleVelocity launches at its projectile's InitialSpeed",
          "[collision]") {
    // Retail 3599: a Striker's MainGun made MuzzleVelocity 0 fires its TDFGauss01 at
    // InitialSpeed 12.
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {['/gauss'] = {Physics = {InitialSpeed = 12}}}").ok());
    EntityRegistry reg;
    auto& owner = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
    osc::sim::Weapon gun;
    gun.projectile_bp_id = "/gauss";
    const Projectile* shot =
        gun.launch(owner, {0, 0, 0}, nullptr, reg, lua.raw(), false, Quaternion{});
    REQUIRE(shot);
    CHECK(shot->velocity.x == Approx(0.0f).margin(1e-6));
    CHECK(shot->velocity.y == Approx(0.0f).margin(1e-6));
    CHECK(shot->velocity.z == Approx(12.0f));
}

TEST_CASE("a shot's speed is MuzzleVelocity, randomised and slowed close in", "[collision]") {
    // Moho's GetMuzzleVelocity: plus N(0, MuzzleVelocityRandom), then times
    // sqrt(distance / MuzzleVelocityReduceDistance) within that distance.
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    osc::sim::Weapon w;
    w.muzzle_velocity = 30;
    w.max_range = 24;
    w.muzzle_velocity_random = 3;
    double sum = 0;
    double sum2 = 0;
    constexpr int kShots = 4000;
    for (int i = 0; i < kShots; ++i) {
        const Projectile* p = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false);
        REQUIRE(p);
        const Vector3& v = p->velocity;
        const double speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        sum += speed;
        sum2 += speed * speed;
    }
    const double mean = sum / kShots;
    CHECK(mean == Approx(30.0).epsilon(0.01));
    CHECK(std::sqrt(sum2 / kShots - mean * mean) == Approx(3.0).epsilon(0.08));

    w.muzzle_velocity_random = 0;
    w.max_range = 10;
    w.muzzle_velocity_reduce_distance = 40;
    const Projectile* close = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false);
    REQUIRE(close);
    CHECK(close->velocity.z == Approx(15.0f));
    CHECK(w.muzzle_speed_at(10.0f, nullptr) == Approx(15.0f));
}

TEST_CASE("a lob's angle is the low or the high arc's, and none out of reach", "[collision]") {
    using Arc = osc::sim::Weapon::Arc;
    osc::sim::Weapon w;
    for (const Arc arc : {Arc::None, Arc::Low, Arc::High}) {
        INFO("arc " << static_cast<int>(arc));
        w.ballistic_arc = arc;
        const std::optional<f32> pitch = w.firing_pitch(10.0f, 0.0f, 15.0f);
        REQUIRE(pitch);
        CHECK(std::sin(2.0f * *pitch) ==
              Approx(Projectile::GRAVITY * 10.0f / 225.0f).epsilon(1e-3));
        CHECK((*pitch > 0.7853981f) == (arc == Arc::High));
        CHECK_FALSE(w.firing_pitch(50.0f, 0.0f, 15.0f));
        CHECK_FALSE(w.firing_pitch(0.0f, 5.0f, 15.0f));
        CHECK_FALSE(w.firing_pitch(10.0f, 0.0f, 0.0f));
    }
}

TEST_CASE("a shot falls at Moho's gravity unless its blueprint says UseGravity = false",
          "[collision]") {
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {['/shell'] = {Physics = {}},"
                          " ['/missile'] = {Physics = {TrackTarget = true}},"
                          " ['/bolt'] = {Physics = {UseGravity = false}}}")
                .ok());
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 20, 0}, box(1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    osc::sim::Weapon bomb;
    bomb.need_compute_bomb_drop = true;
    const Projectile* dropped = bomb.launch(owner, {0, 20, 0}, nullptr, reg, nullptr, false);
    REQUIRE(dropped);
    CHECK(dropped->ballistic_accel == Approx(-Projectile::GRAVITY));

    osc::sim::Weapon gun;
    gun.muzzle_velocity = 30;
    for (const char* bp : {"/shell", "/missile"}) {
        gun.projectile_bp_id = bp;
        const Projectile* shot = gun.launch(owner, {0, 20, 0}, nullptr, reg, lua.raw(), false);
        REQUIRE(shot);
        CHECK(shot->ballistic_accel == Approx(-Projectile::GRAVITY));
    }
    gun.projectile_bp_id = "/bolt";
    const Projectile* bolt = gun.launch(owner, {0, 20, 0}, nullptr, reg, lua.raw(), false);
    REQUIRE(bolt);
    CHECK(bolt->ballistic_accel == 0.0f);
}

TEST_CASE("a straight weapon lobs its falling shots onto their target", "[collision]") {
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {['/shell'] = {Physics = {}}}").ok());
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId owner_id = add_unit(reg, {100, 0, 100}, box(1, 1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    const EntityId target_id = add_unit(reg, {100, 0, 130}, box(1, 1, 1, 1));
    const auto& target = static_cast<const Unit&>(*reg.find(target_id));
    osc::sim::Weapon gun;
    gun.muzzle_velocity = 20;
    gun.max_range = 40;
    gun.projectile_bp_id = "/shell";
    gun.projectile_physics = osc::sim::Weapon::ProjectilePhysics{};
    const f32 level = target.target_point(-1).y;
    Projectile* shot = gun.launch(owner, {100, level, 100}, &target, reg, lua.raw(), false);
    REQUIRE(shot);
    const Vector3 v = shot->velocity;
    const f32 pitch = std::asin(v.y / std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z));
    CHECK(std::sin(2.0f * pitch) == Approx(Projectile::GRAVITY * 30.0f / 400.0f).epsilon(1e-3));
    tick_until([&] { fly(reg, *shot); }, "the shot lands on its target", 40,
               [&] { return shot->destroyed(); });
    CHECK(shot->position().z == Approx(129.0f).margin(1e-3));
}

namespace {

struct Turret {
    osc::lua::LuaState lua;
    osc::sim::BoneData bones;
    EntityRegistry reg;
    Unit* owner = nullptr;
    osc::sim::AimManipulator* aim = nullptr;
    osc::sim::Weapon* gun = nullptr;

    explicit Turret(f32 muzzle_velocity) {
        REQUIRE(lua.do_string("__blueprints = {['/shell'] = {Physics = {}}}").ok());
        osc::sim::BoneInfo turret;
        turret.name = "turret";
        bones.bones.push_back(turret);
        osc::sim::BoneInfo barrel;
        barrel.name = "barrel";
        barrel.parent_index = 0;
        barrel.local_position = {0, 0.5f, 0.5f};
        barrel.world_position = {0, 0.5f, 0.5f};
        barrel.inverse_bind_pose = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -0.5f, -0.5f, 1};
        bones.bones.push_back(barrel);
        bones.index_names();
        owner = static_cast<Unit*>(reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1, 1))));
        owner->set_bone_data(&bones);
        owner->init_animated_bones();
        aim = static_cast<osc::sim::AimManipulator*>(
            owner->add_manipulator(std::make_unique<osc::sim::AimManipulator>()));
        aim->set_weapon(0, "Gun");
        aim->set_yaw_bone(0);
        aim->set_pitch_bone(1);
        aim->set_firing_arc(-180.0f, 180.0f, 180.0f, -90.0f, 90.0f, 180.0f);
        owner->add_weapon(std::make_unique<osc::sim::Weapon>());
        gun = owner->get_weapon(0);
        gun->label = "Gun";
        gun->muzzle_bone_name = "barrel";
        gun->max_range = 40;
        gun->damage = 10;
        gun->firing_tolerance = 1;
        gun->always_recheck_target = false;
        gun->muzzle_velocity = muzzle_velocity;
        gun->projectile_bp_id = "/shell";
        gun->projectile_physics = osc::sim::Weapon::ProjectilePhysics{};
    }

    Projectile* fire_at(const Vector3& at, int ticks) {
        gun->set_target_ground(at);
        for (int tick = 0; tick < ticks; ++tick) {
            gun->update(*owner, reg, lua.raw());
            if (gun->fire_clock > 0) {
                break;
            }
            owner->tick_manipulators(0.1f, nullptr);
        }
        Projectile* shot = nullptr;
        reg.for_each([&](osc::sim::Entity& e) {
            if (e.is_projectile()) {
                shot = static_cast<Projectile*>(&e);
            }
        });
        return shot;
    }
};

} // namespace

TEST_CASE("a straight weapon's turret pitches up to lob its falling shots", "[collision]") {
    Turret t(20);
    Projectile* shot = t.fire_at({0, 0, 30}, 30);
    REQUIRE(shot);
    const f32 v2 = 400.0f;
    const f32 g = Projectile::GRAVITY;
    const f32 d = 29.5f;
    const f32 h = -0.5f;
    const f32 low = std::atan((v2 - std::sqrt(v2 * v2 - g * (g * d * d + 2 * h * v2))) / (g * d));
    CHECK(t.aim->pitch() == Approx(low).margin(1e-4));
    Vector3 was = shot->position();
    tick_until(
        [&] {
            was = shot->position();
            fly(t.reg, *shot);
        },
        "the shot comes down", 60, [&] { return shot->position().y <= 0.0f; });
    const Vector3 now = shot->position();
    const f32 landed = was.z + (now.z - was.z) * was.y / (was.y - now.y);
    CHECK(landed == Approx(30.0f).margin(0.05f));
}

TEST_CASE("a shot that doesn't fall is aimed and flies straight, whatever its BallisticArc",
          "[collision]") {
    using Arc = osc::sim::Weapon::Arc;
    for (const Arc arc : {Arc::Low, Arc::High}) {
        INFO("arc " << static_cast<int>(arc));
        Turret t(20);
        REQUIRE(t.lua.do_string("__blueprints['/bolt'] = {Physics = {UseGravity = false}}").ok());
        t.gun->projectile_bp_id = "/bolt";
        t.gun->projectile_physics->use_gravity = false;
        t.gun->ballistic_arc = arc;
        const Projectile* shot = t.fire_at({0, 1.5f, 30}, 30);
        REQUIRE(shot);
        CHECK(t.aim->pitch() == Approx(std::atan2(1.0f, 29.5f)).margin(1e-4));
        CHECK(shot->ballistic_accel == 0.0f);
    }
}

TEST_CASE("a lob is aimed at the speed for where its target is, not for where it is led to",
          "[collision]") {
    EntityRegistry reg;
    const auto& owner = static_cast<const Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
    auto& target = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 20}, box(1, 1, 1), 1)));
    osc::sim::Weapon w;
    w.muzzle_velocity = 15;
    w.muzzle_velocity_reduce_distance = 40;
    w.projectile_physics = osc::sim::Weapon::ProjectilePhysics{};
    const Vector3 muzzle{0, target.target_point(-1).y, 0};
    const Vector3 ahead{0, 0, 1};

    target.set_velocity({0, 0, 1});
    const f32 led = w.aim_point(target, owner, muzzle, ahead).z;
    CHECK(led > 22.0f);
    const Vector3 way = w.aim_direction(owner, &target, muzzle, ahead);
    const f32 v2 = 225.0f * 20.1f / 40.0f;
    CHECK(std::sin(2.0f * std::asin(way.y)) ==
          Approx(Projectile::GRAVITY * led / v2).epsilon(1e-3));

    target.set_velocity({0, 0, 4});
    CHECK_FALSE(osc::sim::has_direction(w.aim_direction(owner, &target, muzzle, ahead)));
}

TEST_CASE("a shot's speed goes by how far its target is, not by how far it is led", "[collision]") {
    EntityRegistry reg;
    auto& owner = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
    auto& target = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 20}, box(1, 1, 1), 1)));
    target.set_velocity({0, 0, 5});
    osc::sim::Weapon w;
    w.muzzle_velocity = 20;
    w.muzzle_velocity_reduce_distance = 40;
    const Projectile* shot = w.launch(owner, {0, target.target_point(-1).y, 0}, &target, reg,
                                      nullptr, false, Quaternion{});
    REQUIRE(shot);
    CHECK(shot->velocity.z == Approx(20.0f * std::sqrt(0.5f)));
}

TEST_CASE("a weapon's aim controllers each turn their own muzzle to the target, and its shot "
          "leaves along the last one's aim",
          "[collision]") {
    osc::lua::LuaState lua;
    osc::sim::BoneData bones;
    const auto add_bone = [&](const char* name, osc::i32 parent, f32 x) {
        osc::sim::BoneInfo bone;
        bone.name = name;
        bone.parent_index = parent;
        bone.local_position = {x, 0, 0};
        bone.world_position = {x, 0, 0};
        bone.inverse_bind_pose = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -x, 0, 0, 1};
        bones.bones.push_back(bone);
    };
    add_bone("root", -1, 0);
    add_bone("left", 0, -2);
    add_bone("right", 0, 2);
    bones.index_names();
    EntityRegistry reg;
    auto& owner = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
    owner.set_bone_data(&bones);
    owner.init_animated_bones();
    const auto add_arm = [&](const char* name, osc::i32 bone) {
        auto* arm = static_cast<osc::sim::AimManipulator*>(
            owner.add_manipulator(std::make_unique<osc::sim::AimManipulator>()));
        arm->set_weapon(0, name);
        arm->set_yaw_bone(bone);
        arm->set_firing_arc(-180.0f, 180.0f, 180.0f, -90.0f, 90.0f, 180.0f);
        return arm;
    };
    const auto* left = add_arm("Left", 1);
    const auto* right = add_arm("Right", 2);
    owner.add_weapon(std::make_unique<osc::sim::Weapon>());
    osc::sim::Weapon& gun = *owner.get_weapon(0);
    gun.muzzle_bone_name = "left";
    gun.max_range = 40;
    gun.muzzle_velocity = 20;
    gun.use_firing_solution = true;
    gun.enabled = false;
    gun.set_target_ground({0, 0, 20});
    for (int tick = 0; tick < 5; ++tick) {
        gun.update(owner, reg, lua.raw());
        owner.tick_manipulators(0.1f, nullptr);
    }
    CHECK(left->heading() == Approx(std::atan2(2.0f, 20.0f)).margin(1e-4));
    CHECK(right->heading() == Approx(std::atan2(-2.0f, 20.0f)).margin(1e-4));

    const Projectile* shot =
        gun.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false, Quaternion{});
    REQUIRE(shot);
    CHECK(shot->velocity.x / shot->velocity.z == Approx(-0.1f).margin(1e-4));
}

TEST_CASE("a turret holds, off target, where no arc reaches", "[collision]") {
    using Arc = osc::sim::Weapon::Arc;
    for (const Arc arc : {Arc::None, Arc::Low, Arc::High}) {
        INFO("arc " << static_cast<int>(arc));
        Turret t(15);
        t.gun->ballistic_arc = arc;
        CHECK(t.fire_at({0, 25, 30}, 30) == nullptr);
        CHECK_FALSE(t.aim->on_target());
        CHECK(t.aim->pitch() == 0.0f);
        CHECK(t.fire_at({0, 0, 20}, 30) != nullptr);
    }
}

TEST_CASE("a turret holds, off target, while a near vertical barrel's lead runs away",
          "[collision]") {
    using Arc = osc::sim::Weapon::Arc;
    for (const Arc arc : {Arc::None, Arc::High}) {
        INFO("arc " << static_cast<int>(arc));
        Turret t(14);
        t.gun->ballistic_arc = arc;
        t.gun->enabled = false;
        t.aim->set_firing_arc(-180.0f, 180.0f, 0.0f, -90.0f, 90.0f, 0.0f);
        t.aim->set_heading_pitch(0.5f, 1.5706f);
        t.owner->tick_manipulators(0.1f, nullptr);
        t.aim->set_firing_arc(-180.0f, 180.0f, 180.0f, -90.0f, 90.0f, 180.0f);
        const EntityId foe_id = add_unit(t.reg, {20, 0, 0.5f}, box(1, 1, 1), 1);
        Unit& foe = static_cast<Unit&>(*t.reg.find(foe_id));
        foe.set_velocity({0, 0, 4});
        t.gun->set_target_entity(foe_id);
        const auto barrel = t.owner->bone_data()->find_bone("barrel");
        const Vector3 lead = t.gun->aim_point(foe, *t.owner, t.owner->bone_world_position(barrel),
                                              t.owner->bone_world_forward(barrel));
        REQUIRE_FALSE(std::isfinite(lead.z));

        const auto step = [&] {
            t.gun->update(*t.owner, t.reg, t.lua.raw());
            t.owner->tick_manipulators(0.1f, nullptr);
        };
        for (int i = 0; i < 5; ++i) {
            step();
            CHECK(t.aim->heading() == 0.5f);
            CHECK(t.aim->pitch() == 1.5706f);
            CHECK_FALSE(t.aim->on_target());
        }
        CHECK(t.owner->bone_world_forward(barrel).y == Approx(1.0f));

        foe.set_velocity({});
        for (int i = 0; i < 15 && !t.aim->on_target(); ++i) {
            step();
        }
        CHECK(t.aim->on_target());
        CHECK(t.aim->heading() == Approx(std::atan2(20.0f, 0.5f)).margin(0.02));
    }
}

TEST_CASE("a turret holds, off target, while its weapon keeps a dead target", "[collision]") {
    Turret t(20);
    t.aim->set_firing_arc(-180.0f, 180.0f, 90.0f, -90.0f, 90.0f, 90.0f);
    t.aim->set_reset_pose_ticks(2);
    t.gun->enabled = false;
    const auto step = [&] {
        t.gun->update(*t.owner, t.reg, t.lua.raw());
        t.owner->tick_manipulators(0.1f, nullptr);
    };
    const EntityId foe_id = add_unit(t.reg, {20, 0, 0.5f}, box(1, 1, 1), 1);
    t.gun->set_target_entity(foe_id);
    step();
    CHECK(t.aim->heading() == Approx(0.15707963f));

    static_cast<Unit&>(*t.reg.find(foe_id)).begin_dying();
    const f32 held = t.aim->heading();
    for (int i = 0; i < 5; ++i) {
        step();
        CHECK(t.aim->heading() == held);
        CHECK_FALSE(t.aim->on_target());
    }
    t.reg.unregister_entity(foe_id);
    for (int i = 0; i < 5; ++i) {
        step();
        CHECK(t.aim->heading() == held);
    }

    t.gun->set_target_entity(EntityId());
    for (int i = 0; i < 2; ++i) {
        step();
        CHECK(t.aim->heading() == held);
    }
    step();
    CHECK(t.aim->heading() == 0.0f);
}

TEST_CASE("a disabled weapon's turret follows the target it keeps", "[collision]") {
    Turret t(20);
    const EntityId foe_id = add_unit(t.reg, {0, 0, 30.5f}, box(1, 1, 1), 1);
    Unit& foe = static_cast<Unit&>(*t.reg.find(foe_id));
    t.gun->set_target_entity(foe_id);
    t.gun->enabled = false;
    for (int i = 0; i < 20; ++i) {
        if (i == 10) {
            foe.set_position({30, 0, 0});
            foe.place_now();
        }
        t.gun->update(*t.owner, t.reg, t.lua.raw());
        t.owner->tick_manipulators(0.1f, nullptr);
    }
    CHECK(t.aim->heading() == Approx(1.5707963f).margin(1e-3));
}

TEST_CASE("a shot whose projectile gives no Lifetime lives Moho's 15 seconds", "[collision]") {
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {bare = {Physics = {}},"
                          " spread = {Physics = {LifetimeRange = 2}}}")
                .ok());
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 20, 0}, box(1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    const auto lifetime = [&](osc::sim::Weapon& w) {
        const Projectile* p = w.launch(owner, {0, 20, 0}, nullptr, reg, lua.raw(), false);
        REQUIRE(p);
        return p->lifetime_end;
    };
    osc::sim::Weapon gun;
    gun.muzzle_velocity = 20;
    gun.max_range = 40;
    gun.projectile_bp_id = "bare";
    CHECK(lifetime(gun) == 150);
    osc::sim::Weapon bomb;
    bomb.need_compute_bomb_drop = true;
    bomb.projectile_bp_id = "bare";
    CHECK(lifetime(bomb) == 150);
    osc::sim::Weapon silo;
    silo.counted_projectile = true;
    silo.projectile_bp_id = "bare";
    CHECK(lifetime(silo) == 150);

    gun.projectile_bp_id = "spread";
    u32 low = 1000;
    u32 high = 0;
    for (int i = 0; i < 200; ++i) {
        const u32 t = lifetime(gun);
        low = std::min(low, t);
        high = std::max(high, t);
    }
    CHECK(low >= 130);
    CHECK(low < 135);
    CHECK(high > 165);
    CHECK(high <= 170);
}

TEST_CASE("a projectile blueprint's LifeTime is not its Lifetime", "[collision]") {
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {typo = {Physics = {LifeTime = 30}}}").ok());
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    osc::sim::Weapon w;
    w.muzzle_velocity = 20;
    w.max_range = 40;
    w.projectile_bp_id = "typo";
    const Projectile* p = w.launch(owner, {0, 0, 0}, nullptr, reg, lua.raw(), false);
    REQUIRE(p);
    CHECK(p->lifetime_end == 150);
}

TEST_CASE("a weapon's lifetime for its shots overrides the default", "[collision]") {
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    auto& owner = static_cast<Unit&>(*reg.find(owner_id));
    osc::sim::Weapon w;
    w.muzzle_velocity = 20;
    w.max_range = 40;
    const Projectile* plain = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false);
    REQUIRE(plain);
    CHECK(plain->lifetime_end == 150);
    // ProjectileLifetime sets it.
    w.projectile_lifetime = 7;
    const Projectile* timed = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false);
    REQUIRE(timed);
    CHECK(timed->lifetime_end == 70);
    // The multiplier wins: 1.15 x 40 / 20.
    w.projectile_lifetime_multiplier = 1.15f;
    const Projectile* scaled = w.launch(owner, {0, 0, 0}, nullptr, reg, nullptr, false);
    REQUIRE(scaled);
    CHECK(scaled->lifetime_end == 23);
}

TEST_CASE("a leading weapon aims where a missile will be", "[collision]") {
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    const auto& owner = static_cast<const Unit&>(*reg.find(owner_id));
    Projectile* missile = add_flying(reg, {40, 0, 0}, {0, 0, 1});
    osc::sim::Weapon w;
    w.muzzle_velocity = 100;
    const Vector3 ahead{0, 0, 1};
    w.lead_target = false;
    CHECK(w.aim_point(*missile, owner, owner.position(), ahead).z == Approx(1.0f));
    w.lead_target = true;
    CHECK(w.aim_point(*missile, owner, owner.position(), ahead).z == Approx(4.6376f));
}

TEST_CASE("only FAF's exe doesn't lead a target that has made its step by another tick",
          "[collision]") {
    for (const bool faf : {false, true}) {
        INFO("faf " << faf);
        const u32 tick = 5;
        EntityRegistry reg;
        reg.set_tick_source(&tick);
        reg.set_faf_exe(faf);
        const auto& owner =
            static_cast<const Unit&>(*reg.find(add_unit(reg, {0, 0, 0}, box(1, 1, 1))));
        auto& target = static_cast<Unit&>(*reg.find(add_unit(reg, {0, 0, 30}, box(1, 1, 1), 1)));
        target.set_velocity({0, 0, 10});
        osc::sim::Weapon w;
        w.lead_target = false;
        CHECK(w.aim_point(target, owner, owner.position(), {0, 0, 1}).z == Approx(31.0f));
        target.set_stepped_tick(tick);
        CHECK(w.aim_point(target, owner, owner.position(), {0, 0, 1}).z ==
              Approx(faf ? 30.0f : 31.0f));
    }
}

TEST_CASE("a leading weapon aims at its target when no shot can meet it", "[collision]") {
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    const auto& owner = static_cast<const Unit&>(*reg.find(owner_id));
    Projectile* missile = add_flying(reg, {40, 0, 0}, {-1, 0, 0});
    osc::sim::Weapon w;
    w.muzzle_velocity = 5;
    w.lead_target = true;
    const Vector3 at = w.aim_point(*missile, owner, owner.position(), {1, 0, 0});
    CHECK(at.x == Approx(39.0f));
    CHECK(at.z == Approx(0.0f));
}

TEST_CASE("a weapon with no muzzle velocity, as a beam's, leads by nothing", "[collision]") {
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    const auto& owner = static_cast<const Unit&>(*reg.find(owner_id));
    Projectile* missile = add_flying(reg, {40, 0, 0}, {0, 0, 1});
    const osc::sim::Weapon w;
    CHECK(w.aim_point(*missile, owner, owner.position(), {0, 0, 1}).z == Approx(1.0f));
}

TEST_CASE("a weapon firing tracking shots leads at their top speed", "[collision]") {
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    const auto& owner = static_cast<const Unit&>(*reg.find(owner_id));
    Projectile* missile = add_flying(reg, {40, 0, 0}, {0, 0, 1});
    osc::sim::Weapon w;
    w.muzzle_velocity = 5;
    w.lead_target = true;
    w.projectile_physics = osc::sim::Weapon::ProjectilePhysics{true, true, 100};
    CHECK(w.aim_point(*missile, owner, owner.position(), {0, 0, 1}).z == Approx(4.6376f));
}

TEST_CASE("a weapon firing falling shots leads by its muzzle's level speed", "[collision]") {
    EntityRegistry reg;
    const EntityId owner_id = add_unit(reg, {0, 0, 0}, box(1, 1, 1));
    const auto& owner = static_cast<const Unit&>(*reg.find(owner_id));
    const EntityId target_id = add_unit(reg, {50, 0, 0}, box(1, 1, 1));
    auto& target = static_cast<Unit&>(*reg.find(target_id));
    target.set_velocity({0, 0, 2});
    osc::sim::Weapon w;
    w.muzzle_velocity = 20;
    w.lead_target = true;
    w.projectile_physics = osc::sim::Weapon::ProjectilePhysics{};
    const Vector3 raised{0.5f, std::sqrt(3.0f) * 0.5f, 0};
    CHECK(w.aim_point(target, owner, owner.position(), raised).z == Approx(10.4143f));
}

TEST_CASE("a point's distance from a shape is negative inside it", "[collision]") {
    const Quaternion level{};
    const auto s = sphere(10);
    CHECK(osc::sim::shape_distance(s, {0, 0, 0}, level, {13, 0, 0}) == Approx(3.0f));
    CHECK(osc::sim::shape_distance(s, {0, 0, 0}, level, {0, 4, 0}) == Approx(-6.0f));
    // A box 2 x 2 x 2 standing on the ground (centre 1 up).
    const auto b = box(1, 1, 1, 1);
    CHECK(osc::sim::shape_distance(b, {0, 0, 0}, level, {4, 1, 0}) == Approx(3.0f));
    CHECK(osc::sim::shape_distance(b, {0, 0, 0}, level, {4, 6, 0}) ==
          Approx(5.0f)); // past a corner: 3-4-5
    CHECK(osc::sim::shape_distance(b, {0, 0, 0}, level, {0, 1.5f, 0}) == Approx(-0.5f));
    CHECK(osc::sim::shape_distance(CollisionShape{}, {0, 0, 0}, level, {0, 0, 0}) > 1e30f);
}

TEST_CASE("a projectile's blueprint ranges spread each one made", "[collision]") {
    // Moho's Projectile: TurnRate, MaxSpeed, Acceleration and Lifetime each
    // base +- their *Range, uniformly.
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {['/p'] = {Physics = {MaxSpeed = 10, MaxSpeedRange = 2,"
                          " TurnRate = 90, Acceleration = 4, Lifetime = 5, LifetimeRange = 1}}}")
                .ok());
    osc::sim::SimRandom rng(9);
    f32 low = 1e9f;
    f32 high = -1e9f;
    for (int i = 0; i < 400; ++i) {
        Projectile p;
        p.set_blueprint_id("/p");
        const auto found = p.apply_blueprint_physics(lua.raw(), &rng);
        CHECK(p.max_speed >= 8.0f);
        CHECK(p.max_speed <= 12.0f);
        CHECK(p.turn_rate == 90.0f); // no range: as it is
        CHECK(p.acceleration == 4.0f);
        CHECK(found.lifetime >= 4.0f);
        CHECK(found.lifetime <= 6.0f);
        low = std::min(low, p.max_speed);
        high = std::max(high, p.max_speed);
    }
    CHECK(low < 8.2f);
    CHECK(high > 11.8f);
    // Without the stream (a query, not a projectile made), the blueprint's own.
    Projectile plain;
    plain.set_blueprint_id("/p");
    plain.apply_blueprint_physics(lua.raw());
    CHECK(plain.max_speed == 10.0f);
}

TEST_CASE("a projectile spins at its blueprint's RotationalVelocity about a random axis",
          "[collision]") {
    osc::lua::LuaState lua;
    REQUIRE(lua.do_string("__blueprints = {['/bomblet'] = {Physics = {RotationalVelocity = 200,"
                          " RotationalVelocityRange = 100}},"
                          " ['/torpedo'] = {Physics = {RotationalVelocity = 800}},"
                          " ['/shell'] = {Physics = {MaxSpeed = 30}}}")
                .ok());
    constexpr f32 kDeg = 0.017453292f;
    const auto rate = [](const Projectile& p) {
        const Vector3& w = p.angular_velocity;
        return std::sqrt(w.x * w.x + w.y * w.y + w.z * w.z);
    };
    osc::sim::SimRandom rng(9);
    f32 low = 1e9f;
    f32 high = -1e9f;
    f32 lowest_x = 1e9f;
    f32 highest_x = -1e9f;
    for (int i = 0; i < 400; ++i) {
        Projectile p;
        p.set_blueprint_id("/bomblet");
        (void)p.apply_blueprint_physics(lua.raw(), &rng);
        CHECK(rate(p) >= Approx(100 * kDeg));
        CHECK(rate(p) <= Approx(300 * kDeg));
        low = std::min(low, rate(p));
        high = std::max(high, rate(p));
        lowest_x = std::min(lowest_x, p.angular_velocity.x / rate(p));
        highest_x = std::max(highest_x, p.angular_velocity.x / rate(p));
    }
    CHECK(low < 110 * kDeg);
    CHECK(high > 290 * kDeg);
    CHECK(lowest_x < -0.9f);
    CHECK(highest_x > 0.9f);

    Projectile torpedo;
    torpedo.set_blueprint_id("/torpedo");
    (void)torpedo.apply_blueprint_physics(lua.raw(), &rng);
    CHECK(rate(torpedo) == Approx(800 * kDeg));

    const auto before = rng.state();
    Projectile shell;
    shell.set_blueprint_id("/shell");
    (void)shell.apply_blueprint_physics(lua.raw(), &rng);
    CHECK(rate(shell) == 0.0f);
    CHECK(rng.state() != before);
}

namespace {

int script_of(lua_State* L, const std::string& source) {
    const std::string code = "return " + source;
    REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "script") == 0);
    REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
    return luaL_ref(L, LUA_REGISTRYINDEX);
}

void run_lua(lua_State* L, const std::string& code) {
    REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "run") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
}

lua_Number global_number(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    const lua_Number n = lua_tonumber(L, -1);
    lua_pop(L, 1);
    return n;
}

std::string global_string(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    const char* s = lua_tostring(L, -1);
    std::string out = s ? s : "";
    lua_pop(L, 1);
    return out;
}

} // namespace

TEST_CASE("a shot an entity turned away is asked again the next tick, as Moho asks",
          "[collision]") {
    // CheckCollision keeps no memory of an OnCollisionCheck's answer: flares and redirects
    // (defaultantiprojectile.lua) answer differently as they go
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId wall = add_unit(reg, {100, 0, 110}, box(5, 1, 5, 1)); // z 105..115
    run_lua(L, "asked = 0");
    reg.find(wall)->set_lua_table_ref(
        script_of(L, "{ OnCollisionCheck = function() asked = asked + 1 return asked > 1 end }"));
    Projectile* shot = add_shot(reg, {100, 1, 104}, {0, 0, 10}); // a unit a tick
    shot->set_lua_table_ref(script_of(L, "{}"));
    shot->update(0.1, reg, L);
    reg.advance_coords();
    CHECK(global_number(L, "asked") == 1);
    CHECK_FALSE(shot->impact_waiting());
    shot->update(0.1, reg, L);
    reg.advance_coords();
    CHECK(global_number(L, "asked") == 2);
    REQUIRE(shot->impact_waiting());
    CHECK(shot->impact_entity_id == wall);
}

TEST_CASE("a shot passes an entity whose script has no OnCollisionCheck, as Moho's",
          "[collision]") {
    // Moho's RunScript (0x0069F6B0): no OnCollisionCheck is no collision, as for a bare Entity
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId bare = add_unit(reg, {100, 0, 102}, box(1, 1, 1, 1));
    reg.find(bare)->set_lua_table_ref(script_of(L, "{}"));
    Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 40});
    shot->set_lua_table_ref(script_of(L, "{}"));
    shot->update(0.1, reg, L);
    reg.advance_coords();
    CHECK_FALSE(shot->impact_waiting());
    CHECK(shot->position().z == Approx(104.0f));
}

TEST_CASE("a shot passes a prop in its way, unasked, and hits what is behind it, as Moho's",
          "[collision]") {
    // Moho's line gather (COGrid::GetEntityCollisionsInLine) walks the unit and entity buckets,
    // not the props': a rock, a tree or a wreck in the way is never asked OnCollisionCheck,
    // though retail's Prop.lua would say yes and its TreeGroup break up. The original game, on
    // SCMP_009 (tools/moho_probes/shotprops): a level shell from a Striker passes each one onto
    // the power generator behind it.
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    run_lua(L, "asked = 0");
    auto rock = std::make_unique<osc::sim::Prop>();
    rock->set_position({100, 0, 103});
    rock->set_default_collision_shape(box(1, 1, 1, 1)); // z 102..104
    rock->set_lua_table_ref(
        script_of(L, "{ OnCollisionCheck = function() asked = asked + 1 return true end }"));
    reg.register_entity(std::move(rock));
    const EntityId wall = add_unit(reg, {100, 0, 106}, box(1, 1, 1, 1)); // z 105..107
    reg.find(wall)->set_lua_table_ref(
        script_of(L, "{ OnCollisionCheck = function() return true end }"));
    Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 60});
    shot->set_lua_table_ref(script_of(L, "{}"));
    shot->update(0.1, reg, L);
    reg.advance_coords();
    CHECK(global_number(L, "asked") == 0);
    REQUIRE(shot->impact_waiting());
    CHECK(shot->impact_entity_id == wall);
    CHECK(shot->position().z == Approx(105.0f));
}

TEST_CASE("a beam passes a prop, unasked, even one whose script would let it hit, as Moho's",
          "[collision]") {
    // Moho's beam (UnitWeapon::CreateCollisionBeamHelper) gathers with the shots' line gather,
    // COGrid::GetEntityCollisionsInLine, which walks no prop. It reaches its weapon's range, as
    // far as the centre of what it strikes.
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::SimState sim{L, nullptr};
    EntityRegistry& reg = sim.entity_registry();
    reg.init_spatial_grid(512, 512);
    run_lua(L, "asked = 0");
    const EntityId shooter = add_unit(reg, {100, 1, 100}, CollisionShape{});
    static_cast<Unit*>(reg.find(shooter))->set_size_y(0); // its muzzle (bone -1) at 1 up
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->max_range = 20;
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->lua_table_ref = script_of(L, "{}");
    static_cast<Unit*>(reg.find(shooter))->add_weapon(std::move(gun));
    auto rock = std::make_unique<osc::sim::Prop>();
    rock->set_position({100, 0, 104});
    rock->set_default_collision_shape(box(1, 2, 1));
    rock->set_lua_table_ref(
        script_of(L, "{ OnCollisionCheckWeapon = function() asked = asked + 1 return true end }"));
    reg.register_entity(std::move(rock));
    const EntityId tank = add_unit(reg, {100, 0, 110}, box(1, 2, 1));
    static_cast<Unit*>(reg.find(tank))->set_size_y(2); // its centre at 1 up
    reg.find(tank)->set_lua_table_ref(
        script_of(L, "{ OnCollisionCheckWeapon = function() return true end }"));
    auto beam = std::make_unique<osc::sim::Entity>();
    beam->set_collision_beam(true);
    beam->set_beam_launcher_id(shooter);
    beam->beam_setup().weapon = 0;
    beam->beam_setup().length = 20;
    const EntityId beam_id = reg.register_entity(std::move(beam));
    osc::sim::check_collision_beam(sim, L, beam_id);
    CHECK(global_number(L, "asked") == 0);
    CHECK(reg.find(beam_id)->beam_endpoint().z == Approx(110.0f)); // the tank's centre
}

TEST_CASE("a shot crossing into the water hears OnEnterWater first on retail's rule, and not "
          "under FAF's if the ground came first",
          "[collision]") {
    // Retail's CheckCollision changes the layer before the ground test, whatever else the step
    // meets; FAF's exe after it, and not when the ground is no farther than the water
    // (FA-Binary-Patches hooks/FixCollisions.cpp). A beach: ground at 12, water at 10.
    for (const bool faf : {false, true}) {
        CAPTURE(faf);
        osc::lua::LuaState state;
        lua_State* L = state.raw();
        const osc::map::Terrain terrain(
            osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 1536)), 10.0f,
            true);
        EntityRegistry reg;
        reg.init_spatial_grid(64, 64);
        reg.set_faf_exe(faf);
        run_lua(L, "entered = 0");
        Projectile* shot = add_shot(reg, {20, 13, 20}, {0, -40, 0}); // 13 to 9 this tick
        shot->set_lua_table_ref(
            script_of(L, "{ OnEnterWater = function() entered = entered + 1 end }"));
        shot->update(0.1, reg, L, &terrain, 1);
        REQUIRE(shot->impact_waiting());
        CHECK(shot->impact_kind == "Terrain");
        CHECK(global_number(L, "entered") == (faf ? 0 : 1));
    }
}

TEST_CASE("a shell strikes the ground where retail's did, to the bit", "[collision]") {
    std::vector<osc::u16> heights(1025 * 1025, 0);
    heights[155 * 1025 + 850] = 3412;
    heights[155 * 1025 + 851] = 3420;
    heights[156 * 1025 + 850] = 3405;
    heights[156 * 1025 + 851] = 3410;
    heights[157 * 1025 + 850] = 3399;
    heights[157 * 1025 + 851] = 3400;
    const osc::map::Terrain terrain(
        osc::map::Heightmap(1024, 1024, 1.0f / 128.0f, std::move(heights)), 17.5f, true);
    for (const bool ahead : {false, true}) {
        CAPTURE(ahead);
        EntityRegistry reg;
        reg.init_spatial_grid(1024, 1024);
        Projectile* shell =
            add_shot(reg, {850.779846f, 26.9218712f, 155.950012f}, {-8.2f, -14.6f, 11.9f});
        osc::sim::ProjectileSpeculativeStep spec;
        if (ahead) {
            REQUIRE(shell->speculate_step(0.1, 1, reg, nullptr, &terrain, nullptr, 0, spec));
        }
        shell->update(0.1, reg, nullptr, &terrain, 1, nullptr, ahead ? &spec : nullptr, 0);
        REQUIRE(shell->impact_waiting());
        CHECK(shell->impact_kind == "Terrain");
        CHECK(shell->pending_position().x == 850.604187f);
        CHECK(shell->pending_position().y == 26.6091557f);
        CHECK(shell->pending_position().z == 156.204895f);
        shell->advance_coords();
        CHECK(shell->frame_velocity().x == -0.820114851f);
        CHECK(shell->frame_velocity().y == -1.46000147f);
        CHECK(shell->frame_velocity().z == 1.1899929f);
    }
}

TEST_CASE("a shell that DestroyOnWater ends where retail's met the water, to the bit",
          "[collision]") {
    const osc::map::Terrain terrain(
        osc::map::Heightmap(512, 512, 1.0f / 128.0f, std::vector<osc::u16>(513 * 513, 512)), 17.5f,
        true);
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    Projectile* shot =
        add_shot(reg, {380.600006f, 18.1200008f, 258.200012f}, {25.0f, -8.8f, 20.3f});
    shot->destroy_on_water = true;
    shot->update(0.1, reg, nullptr, &terrain, 1);
    REQUIRE(shot->impact_waiting());
    CHECK(shot->impact_kind == "Water");
    CHECK(shot->pending_position().x == 382.361359f);
    CHECK(shot->pending_position().y == 17.5f);
    CHECK(shot->pending_position().z == 259.630249f);
}

TEST_CASE(
    "a shot past the map's edge flies on under the edge's height on retail's exe, and strikes "
    "it on FAF's",
    "[collision]") {
    for (const bool faf : {false, true}) {
        for (const bool ahead : {false, true}) {
            CAPTURE(faf, ahead);
            const osc::map::Terrain terrain(
                osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 1536)),
                0.0f, false);
            EntityRegistry reg;
            reg.init_spatial_grid(64, 64);
            reg.set_faf_exe(faf);
            Projectile* shot = add_shot(reg, {63.5f, 13, 20}, {30, -20, 0});
            osc::sim::ProjectileSpeculativeStep spec;
            if (ahead) {
                REQUIRE(shot->speculate_step(0.1, 1, reg, nullptr, &terrain, nullptr, 0, spec));
            }
            shot->update(0.1, reg, nullptr, &terrain, 1, nullptr, ahead ? &spec : nullptr, 0);
            CHECK(shot->impact_waiting() == faf);
            if (faf) {
                CHECK(shot->impact_kind == "Terrain");
                CHECK(shot->pending_position().x == Approx(65.0f));
                CHECK(shot->pending_position().y == 12.0f);
            }
        }
    }
}

TEST_CASE("a shot coming in from past the map's edge strikes the ground at the edge",
          "[collision]") {
    const osc::map::Terrain terrain(
        osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 1536)), 0.0f,
        false);
    EntityRegistry reg;
    reg.init_spatial_grid(64, 64);
    Projectile* shot = add_shot(reg, {65.5f, 9, 20}, {-25, 0, 2});
    shot->update(0.1, reg, nullptr, &terrain, 1);
    REQUIRE(shot->impact_waiting());
    CHECK(shot->impact_kind == "Terrain");
    CHECK(shot->pending_position().x == Approx(64.0f));
}

TEST_CASE("SetCollision turns a projectile's surface and entity collision on or off together, as "
          "Moho's",
          "[collision]") {
    for (const bool on : {false, true}) {
        CAPTURE(on);
        osc::lua::LuaState lua;
        lua_State* L = lua.raw();
        osc::sim::SimState sim{L, nullptr};
        osc::lua::register_sim_bindings(lua, sim);
        osc::lua::register_moho_bindings(lua, sim);
        EntityRegistry& reg = sim.entity_registry();
        reg.init_spatial_grid(64, 64);
        const osc::map::Terrain terrain(
            osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0)), 10.0f,
            true);
        const auto box_id = add_unit(reg, {20, 11, 20}, box(1, 1, 1, 1));
        Projectile* shot = add_shot(reg, {20, 9, 20}, {0, 40, 0});
        shot->collide_surface = !on;
        shot->collide_entity = !on;
        osc::sim::create_projectile_object(L, *shot, true, true);
        lua_setglobal(L, "shot");
        run_lua(L, "exited = 0 shot.OnExitWater = function() exited = exited + 1 end");
        run_lua(L, std::string("moho.projectile_methods.SetCollision(shot, ") +
                       (on ? "true" : "false") + ")");
        shot->update(0.1, reg, L, &terrain, 1);
        CHECK(std::string(shot->layer()) == (on ? "Air" : "Water"));
        CHECK(global_number(L, "exited") == (on ? 1 : 0));
        CHECK(shot->impact_waiting() == on);
        CHECK(shot->impact_entity_id == (on ? box_id : osc::sim::EntityId()));
    }
}

TEST_CASE("a homing shot sent to a point on the water goes in, and on to the ground under it, as "
          "Moho's",
          "[collision]") {
    // TrackTargetGround puts the point on the water's surface (retail's Projectile.OnCreate)
    EntityRegistry reg;
    reg.init_spatial_grid(64, 64);
    const osc::map::Terrain terrain(
        osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0)), 10.0f, true);
    Projectile* shot = add_shot(reg, {20, 14, 20}, {0, -80, 0});
    shot->tracking = true;
    shot->has_target_position = true;
    shot->target_position = {20, 10, 20};
    shot->update(0.1, reg, nullptr, &terrain, 1);
    reg.advance_coords();
    CHECK_FALSE(shot->impact_waiting());
    CHECK(std::string(shot->layer()) == "Water");
    shot->update(0.1, reg, nullptr, &terrain, 2);
    reg.advance_coords();
    REQUIRE(shot->impact_waiting());
    CHECK(shot->impact_kind == "Terrain");
    CHECK(shot->position().y == Approx(0.0f).margin(0.05f));
}

TEST_CASE("a shot its OnImpact leaves alive flies on, and meets what comes after, as Moho's",
          "[collision]") {
    // Moho's Projectile::Impact (faf-re 0x0069DEC0, the Steam exe's 0x006A4950) runs OnImpact,
    // then clears the impact and nothing more: MotionTick steps the shot on the next tick, and
    // only its script ends it. Retail's Projectile.OnImpactDestroy spares a DestroyOnImpact =
    // false shot (a UEF cruise missile) that struck an ANTIMISSILE projectile.
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    run_lua(L, "hits = ''");
    // An interceptor in its way, which says no once struck (the blast killed it), and a wall
    // beyond it.
    Projectile* interceptor = add_shot(reg, {100, 1, 104}, {0, 0, 0});
    interceptor->set_collision_shape(sphere(1)); // z 103 to 105
    interceptor->set_lua_table_ref(
        script_of(L, "{ OnCollisionCheck = function() return hits == '' end }"));
    const EntityId wall = add_unit(reg, {100, 0, 110}, box(5, 1, 1, 1)); // z 109 to 111
    reg.find(wall)->set_lua_table_ref(
        script_of(L, "{ OnCollisionCheck = function() return true end }"));
    Projectile* shot = add_shot(reg, {100, 1, 101}, {0, 0, 10}); // a unit a tick
    shot->set_lua_table_ref(
        script_of(L, "{ OnImpact = function(self, kind) hits = hits .. kind .. ' ' end }"));
    const auto step = [&] {
        shot->update(0.1, reg, L);
        reg.advance_coords();
    };
    tick_until(step, "the shot strikes the interceptor", 10,
               [&] { return !global_string(L, "hits").empty(); });
    CHECK(global_string(L, "hits") == "Projectile ");
    CHECK(shot->position().z == Approx(103.0f));
    tick_until(step, "the shot flies on and strikes the wall", 20,
               [&] { return global_string(L, "hits") != "Projectile "; });
    CHECK(global_string(L, "hits") == "Projectile Unit ");
    CHECK(shot->position().z == Approx(109.0f));
    CHECK_FALSE(shot->destroyed());
}

TEST_CASE("a shot its OnImpact leaves alive meets what it struck again while that is still in "
          "its way, as Moho's",
          "[collision]") {
    // Moho's Impact lets go of what it struck, and CheckCollision keeps no memory of it: the
    // sweep starts a tenth of the step behind the shot (a hundredth in FAF's exe), so a shot
    // still at the face of what it struck meets it again, and stays there.
    for (const bool faf : {false, true}) {
        CAPTURE(faf);
        osc::lua::LuaState state;
        lua_State* L = state.raw();
        EntityRegistry reg;
        reg.init_spatial_grid(512, 512);
        reg.set_faf_exe(faf);
        run_lua(L, "hits = 0");
        Projectile* interceptor = add_shot(reg, {100, 1, 104}, {0, 0, 0});
        interceptor->set_collision_shape(sphere(1)); // z 103 to 105
        interceptor->set_lua_table_ref(
            script_of(L, "{ OnCollisionCheck = function() return true end }"));
        Projectile* shot = add_shot(reg, {100, 1, 101}, {0, 0, 10});
        shot->set_lua_table_ref(script_of(L, "{ OnImpact = function() hits = hits + 1 end }"));
        tick_until(
            [&] {
                shot->update(0.1, reg, L);
                reg.advance_coords();
            },
            "the shot strikes the interceptor twice", 10,
            [&] { return global_number(L, "hits") == 2; });
        CHECK(shot->position().z == Approx(103.0f));
    }
}

TEST_CASE("a shot stops at an entity destroyed earlier in its tick, and not once the tick is over, "
          "as Moho's",
          "[collision]") {
    // Moho's Entity::Destroy only queues the removal: the box stays in the grid CheckCollision
    // gathers from until the tick ends
    for (const bool tick_over : {false, true}) {
        CAPTURE(tick_over);
        osc::lua::LuaState state;
        lua_State* L = state.raw();
        EntityRegistry reg;
        reg.init_spatial_grid(512, 512);
        run_lua(L, "asked = 0");
        const EntityId wreck = add_unit(reg, {100, 0, 104}, box(1, 1, 1, 1));
        reg.find(wreck)->set_lua_table_ref(
            script_of(L, "{ OnCollisionCheck = function() asked = asked + 1 return true end }"));
        reg.destroy(*reg.find(wreck));
        if (tick_over) {
            reg.purge_destroyed();
        }
        Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 60});
        shot->set_lua_table_ref(script_of(L, "{}"));
        shot->update(0.1, reg, L);
        CHECK(global_number(L, "asked") == (tick_over ? 0 : 1));
        CHECK(shot->impact_waiting() == !tick_over);
        CHECK(shot->pending_position().z == Approx(tick_over ? 106.0f : 103.0f));
    }
}

TEST_CASE("a shot's OnImpact is given what it struck, though that was destroyed earlier in the "
          "tick, and nil once the tick is over, as Moho's",
          "[collision]") {
    for (const bool tick_over : {false, true}) {
        CAPTURE(tick_over);
        osc::lua::LuaState state;
        lua_State* L = state.raw();
        EntityRegistry reg;
        reg.init_spatial_grid(512, 512);
        run_lua(L, "struck = ''");
        const EntityId wall = add_unit(reg, {100, 0, 104}, box(1, 1, 1, 1));
        reg.find(wall)->set_lua_table_ref(
            script_of(L, "{ name = 'wall', OnCollisionCheck = function() return true end }"));
        Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 60});
        shot->set_lua_table_ref(script_of(
            L, "{ OnImpact = function(self, kind, other) struck = other and other.name or 'nil' "
               "end }"));
        shot->update(0.1, reg, L);
        reg.advance_coords();
        REQUIRE(shot->impact_waiting());
        reg.destroy(*reg.find(wall));
        if (tick_over) {
            reg.purge_destroyed();
        }
        shot->update(0.1, reg, L);
        CHECK(global_string(L, "struck") == (tick_over ? "nil" : "wall"));
    }
}

TEST_CASE("a beam stops at a unit destroyed earlier in its tick, and not once the tick is over, as "
          "Moho's",
          "[collision]") {
    for (const bool tick_over : {false, true}) {
        CAPTURE(tick_over);
        osc::lua::LuaState state;
        osc::sim::SimState sim{state.raw(), nullptr};
        EntityRegistry& reg = sim.entity_registry();
        reg.init_spatial_grid(512, 512);
        const EntityId shooter = add_unit(reg, {100, 1, 100}, CollisionShape{});
        static_cast<Unit*>(reg.find(shooter))->set_size_y(0);
        const EntityId in_way = add_unit(reg, {100, 0, 105}, box(1, 1, 1, 1));
        static_cast<Unit*>(reg.find(in_way))->set_size_y(2);
        reg.destroy(*reg.find(in_way));
        if (tick_over) {
            reg.purge_destroyed();
        }
        auto beam = std::make_unique<osc::sim::Entity>();
        beam->set_collision_beam(true);
        beam->set_beam_launcher_id(shooter);
        beam->beam_setup().length = 20;
        const EntityId beam_id = reg.register_entity(std::move(beam));
        osc::sim::check_collision_beam(sim, nullptr, beam_id);
        CHECK(reg.find(beam_id)->beam_endpoint().z == Approx(tick_over ? 120.0f : 105.0f));
    }
}

namespace {

/// A beam weapon of MaxRadius `range` on a unit whose muzzle (its bone -1, its position: it has
/// no height) is at `muzzle`, pitched `pitch_up` radians up from +z, and its beam, made as
/// CollisionBeamEntity.__init makes it. Its OnImpact writes the kind to the global `kind`.
struct BeamScene {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::SimState sim{L, nullptr};
    EntityRegistry& reg = sim.entity_registry();
    EntityId shooter{};
    EntityId beam_id{};

    BeamScene(const Vector3& muzzle, f32 pitch_up, f32 range, bool ground) {
        if (ground) {
            osc::map::Heightmap flat(256, 256, 1.0f / 128.0f, std::vector<osc::u16>(257 * 257, 0));
            sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(flat), 0.0f, false));
        }
        reg.init_spatial_grid(256, 256);
        shooter = add_unit(reg, muzzle, CollisionShape{});
        Unit& unit = *static_cast<Unit*>(reg.find(shooter));
        unit.set_size_y(0);
        unit.set_orientation({-std::sin(pitch_up / 2), 0, 0, std::cos(pitch_up / 2)});
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->max_range = range;
        gun->lua_table_ref = script_of(L, "{}");
        unit.add_weapon(std::move(gun));
        auto beam = std::make_unique<osc::sim::Entity>();
        beam->set_collision_beam(true);
        beam->set_beam_launcher_id(shooter);
        beam->beam_setup().weapon = 0;
        beam->beam_setup().length = range;
        beam->set_lua_table_ref(script_of(L, "{ OnImpact = function(self, k) kind = k end }"));
        beam_id = reg.register_entity(std::move(beam));
    }

    osc::sim::Weapon& gun() { return *static_cast<Unit*>(reg.find(shooter))->weapons()[0]; }
    const osc::sim::Entity& beam() { return *reg.find(beam_id); }

    /// A unit whose box, `half` wide each way and `height` tall, stands on `at`.
    EntityId target(const Vector3& at, f32 half, f32 height) {
        const EntityId id = add_unit(reg, at, box(half, height / 2, half, height / 2));
        static_cast<Unit*>(reg.find(id))->set_size_y(height);
        return id;
    }

    /// One check: the kind its OnImpact heard.
    std::string check() {
        run_lua(L, "kind = nil");
        osc::sim::check_collision_beam(sim, L, beam_id);
        lua_getglobal(L, "kind");
        const char* k = lua_tostring(L, -1);
        std::string kind = k ? k : "(none)";
        lua_pop(L, 1);
        return kind;
    }
};

} // namespace

TEST_CASE("a beam aimed down reaches a target near the edge of its range, as Moho's "
          "CreateCollisionBeamHelper sweeps it",
          "[collision][beam]") {
    // Its muzzle 15 above a small target 0.95 of its MaxRadius (30) away across the ground: the
    // target lies 31.6 along the beam, past its reach. Moho sweeps reach / its reach across the
    // ground farther (at most 5 times), so a beam covers its range across the ground at any
    // pitch. With no target, the ground (33.3 along it) lies past its reach; Moho takes the
    // surface only nearer than the beam's length, so it ends in the air.
    const f32 drop = 15.0f;
    const f32 across = 0.95f * 30.0f;
    const f32 along = std::sqrt(drop * drop + across * across);
    for (const bool target : {true, false}) {
        CAPTURE(target);
        BeamScene s({100, 15.5f, 100}, -std::atan2(drop, across), 30.0f, true);
        if (target) {
            s.target({100, 0, 100 + across}, 0.5f, 1.0f); // its centre 0.5 up, on the beam
        }
        CHECK(s.check() == (target ? "Unit" : "Air"));
        // To the target's centre; else its reach.
        CHECK(s.beam().beam_setup().reached == Approx(target ? along : 30.0f));
        if (target) {
            CHECK(s.beam().beam_endpoint().y == Approx(0.5f).margin(0.001f));
            CHECK(s.beam().beam_endpoint().z == Approx(100 + across));
        }
    }
}

TEST_CASE("a steep beam sweeps at most five times its reach, and one straight up its reach, as "
          "Moho's CreateCollisionBeamHelper",
          "[collision][beam]") {
    // Reach 10. Pitched up until its reach across the ground is 1, it would sweep ten times as
    // far: Moho stops at five. Straight up (0.001 across or less), it sweeps only its reach.
    struct Case {
        f32 pitch_up;
        f32 along; // where the target's centre is along the beam
        bool hit;
    };
    const f32 steep = std::acos(0.1f);
    const f32 up = std::acos(0.0f);
    const Case cases[] = {
        {steep, 48.0f, true}, {steep, 52.0f, false}, {up, 9.6f, true}, {up, 11.0f, false}};
    for (const Case& c : cases) {
        CAPTURE(c.pitch_up, c.along);
        BeamScene s({100, 10, 100}, c.pitch_up, 10.0f, false);
        const Vector3 f{0, std::sin(c.pitch_up), std::cos(c.pitch_up)};
        const EntityId id =
            add_unit(s.reg, {100, 10 + f.y * c.along, 100 + f.z * c.along}, box(0.5f, 0.5f, 0.5f));
        static_cast<Unit*>(s.reg.find(id))->set_size_y(0); // its centre is its position
        CHECK(s.check() == (c.hit ? "Unit" : "Air"));
        CHECK(s.beam().beam_setup().reached == Approx(c.hit ? c.along : 10.0f));
    }
}

TEST_CASE("a beam that strikes a unit reaches its centre, a shield where it meets it, and stops "
          "at the ground nearer than that, as Moho's CreateCollisionBeamHelper measures",
          "[collision][beam]") {
    SECTION("a unit: to its centre, half its height above it (its bone -1)") {
        BeamScene s({100, 1, 100}, 0, 30.0f, true);
        s.target({100, 0, 105}, 1, 2); // its face at 104
        CHECK(s.check() == "Unit");
        CHECK(s.beam().beam_setup().reached == Approx(5.0f));
        CHECK(s.beam().beam_endpoint().z == Approx(105.0f));
    }
    SECTION("anything but a unit or a shield, a projectile: to its position") {
        // (Not a prop: Moho's beams, as its shots, never meet one.)
        BeamScene s({100, 1, 100}, 0, 30.0f, true);
        Projectile* shot = add_shot(s.reg, {100, 0, 104}, {0, 0, 0});
        shot->set_collision_shape(box(1, 2, 1));
        CHECK(s.check() == "Projectile");
        CHECK(s.beam().beam_setup().reached == Approx(std::sqrt(17.0f)));
    }
    SECTION("a shield: to where it met it") {
        BeamScene s({100, 1, 100}, 0, 30.0f, true);
        auto shield = std::make_unique<osc::sim::Shield>();
        shield->set_position({100, 1, 110});
        shield->set_collision_shape(sphere(2));
        s.reg.register_entity(std::move(shield));
        CHECK(s.check() == "Shield");
        CHECK(s.beam().beam_setup().reached == Approx(8.0f));
    }
    SECTION("the ground, where it lies nearer than the centre of the unit the beam entered") {
        // Aimed down at the ground 10 ahead, it enters a long unit's box at 8.4 along, but the
        // unit's centre is 11.2 away: the ground, 10.4 along, is nearer.
        BeamScene s({100, 3, 100}, -std::atan2(3.0f, 10.0f), 30.0f, true);
        const EntityId id = add_unit(s.reg, {100, 0, 111}, box(1, 1, 3, 1));
        static_cast<Unit*>(s.reg.find(id))->set_size_y(2);
        CHECK(s.check() == "Terrain");
        CHECK(s.beam().beam_setup().reached == Approx(std::sqrt(109.0f)).epsilon(0.01));
    }
}

TEST_CASE("a beam reaches its weapon's MaximumBeamLength, else its MaxRadius as it is at each "
          "check, as Moho's CreateCollisionBeamHelper",
          "[collision][beam]") {
    // A Cybran commander's beams are made with its weapons; its range upgrade then calls
    // ChangeMaxRadius on them (URL0001_script.lua), and retail's beams reach the new radius.
    BeamScene s({100, 1, 100}, 0, 22.0f, false);
    s.target({100, 0, 126}, 0.5f, 2); // its centre 26 away
    CHECK(s.check() == "Air");
    CHECK(s.beam().beam_setup().reached == Approx(22.0f));
    s.gun().max_range = 30.0f; // ChangeMaxRadius(30)
    CHECK(s.check() == "Unit");
    CHECK(s.beam().beam_setup().reached == Approx(26.0f));
    s.gun().max_beam_length = 24.0f; // MaximumBeamLength wins
    CHECK(s.check() == "Air");
    CHECK(s.beam().beam_setup().reached == Approx(24.0f));
}

namespace {

/// Armies for IgnoresAlly: 0 and 1 allies, 2 their enemy (armies are enemies unless set), 3
/// neutral to 0. The sim is its Lua state's, as in a game.
struct AlliedArmies {
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    osc::sim::SimState sim{L, nullptr};
    EntityRegistry& reg = sim.entity_registry();

    AlliedArmies() {
        for (const char* name : {"ARMY_1", "ARMY_2", "ARMY_3", "NEUTRAL_CIVILIAN"}) {
            sim.add_army(name, name);
        }
        sim.set_alliance(0, 1, osc::sim::Alliance::Ally);
        sim.set_alliance(0, 3, osc::sim::Alliance::Neutral);
        osc::sim::set_sim(L, &sim);
        reg.init_spatial_grid(512, 512);
    }

    /// A 2-unit box of `army`'s on `layer`, standing on y = 0. It has no script, so nothing
    /// refuses a shot (retail's Unit.lua refuses only its own army's).
    EntityId unit(const Vector3& at, int army, const char* layer) {
        const EntityId id = add_unit(reg, at, box(1, 1, 1, 1), army);
        static_cast<Unit*>(reg.find(id))->set_layer(layer);
        return id;
    }

    Projectile* shot(const Vector3& at, const Vector3& velocity, int army,
                     const CollisionShape& shape = {}) {
        auto p = std::make_unique<Projectile>();
        p->set_position(at);
        p->velocity = velocity;
        p->set_army(army);
        p->set_default_collision_shape(shape);
        return static_cast<Projectile*>(reg.find(reg.register_entity(std::move(p))));
    }

    void step(Projectile& p) {
        p.update(0.1, reg, L);
        reg.advance_coords();
    }
};

/// What a shot or a beam meets first: a unit of `army` on `layer`; and whether it stops there or
/// goes on to the enemy's aircraft behind it.
struct InTheWay {
    const char* what;
    int army;
    const char* layer;
    bool ignores_ally;
    bool stops_there;
};

} // namespace

TEST_CASE("a shot goes through an aircraft that isn't its army's enemy, as Moho's CheckCollision",
          "[collision]") {
    // Steam's exe at 0x006A468D: a shot that IgnoresAlly passes what is on the Air layer, unless
    // that is its army's enemy, before any script is asked. Retail's Unit.lua refuses only its
    // own army's shots, so an ally's gunship in the way took the AA meant for the enemy's.
    for (const InTheWay& c : {InTheWay{"an ally's gunship", 1, "Air", true, false},
                              InTheWay{"a neutral's aircraft", 3, "Air", true, false},
                              InTheWay{"its own army's aircraft", 0, "Air", true, false},
                              InTheWay{"an ally's landed aircraft", 1, "Land", true, true},
                              InTheWay{"the enemy's aircraft", 2, "Air", true, true},
                              InTheWay{"an ally's gunship, the weapon saying IgnoresAlly = false",
                                       1, "Air", false, true}}) {
        CAPTURE(c.what);
        AlliedArmies w;
        const EntityId in_way = w.unit({100, 0, 104}, c.army, c.layer); // z 103..105
        const EntityId enemy = w.unit({100, 0, 108}, 2, "Air");         // z 107..109
        Projectile* shot = w.shot({100, 1, 100}, {0, 0, 100}, 0);
        shot->ignores_ally = c.ignores_ally;
        w.step(*shot);
        REQUIRE(shot->impact_waiting());
        CHECK(shot->impact_entity_id == (c.stops_there ? in_way : enemy));
    }
}

TEST_CASE("a shot still hits the aircraft it was fired at, as Moho's CheckCollision",
          "[collision]") {
    // 0x006A463D: its target skips the tests of the launcher, of itself and of allies
    AlliedArmies w;
    const EntityId ally = w.unit({100, 0, 104}, 1, "Air");
    w.unit({100, 0, 108}, 2, "Air");
    Projectile* shot = w.shot({100, 1, 100}, {0, 0, 100}, 0);
    shot->target_entity_id = ally;
    w.step(*shot);
    REQUIRE(shot->impact_waiting());
    CHECK(shot->impact_entity_id == ally);
}

TEST_CASE("a shot that barely moves meets an ally's aircraft, as Moho's CheckCollision",
          "[collision]") {
    // A step under 0.01 is Moho's short move (Steam's exe 0x006A42C9), whose sphere gather has no
    // IgnoresAlly test (0x006A4391 to 0x006A43E4)
    AlliedArmies w;
    const EntityId ally = w.unit({100, 0, 100}, 1, "Air");
    Projectile* shot = w.shot({100, 1, 98.998f}, {0, 0, 0.05f}, 0); // 0.005 a tick
    w.step(*shot);
    REQUIRE(shot->impact_waiting());
    CHECK(shot->impact_entity_id == ally);
}

TEST_CASE("a shot that moves under 0.01 meets what reaches within 1 of it, where it is, as "
          "Moho's CheckCollision",
          "[collision]") {
    for (const f32 speed : {0.05f, 0.2f}) {
        for (const bool ahead : {false, true}) {
            CAPTURE(speed, ahead);
            EntityRegistry reg;
            reg.init_spatial_grid(512, 512);
            const EntityId near = add_unit(reg, {100, 0, 100}, box(1, 1, 1, 1));
            Projectile* shot = add_shot(reg, {100, 1, 98.5f}, {0, 0, speed});
            const bool short_step = speed < 0.1f;
            osc::sim::ProjectileSpeculativeStep spec;
            if (ahead) {
                CHECK(shot->speculate_step(0.1, 1, reg, nullptr, nullptr, nullptr, 0, spec) ==
                      !short_step);
            }
            shot->update(0.1, reg, nullptr, nullptr, 1, nullptr, ahead ? &spec : nullptr, 0);
            REQUIRE(shot->impact_waiting() == short_step);
            if (short_step) {
                CHECK(shot->impact_entity_id == near);
                CHECK(shot->impact_interpolation == 0.0f);
                CHECK(shot->pending_position().z == 98.5f);
                shot->advance_coords();
                CHECK(shot->frame_velocity().z == 0.0f);
            }
        }
    }
}

TEST_CASE("a shot that moves under 0.01 passes its launcher, with none anything not a unit, and "
          "takes the first unit in reach before other entities, as Moho's CheckCollision",
          "[collision]") {
    enum class Meets { Nothing, Unit, Other };
    struct Case {
        const char* what;
        bool unit_near;
        bool other_near;
        bool launched_by_near;
        bool launched;
        Meets meets;
    };
    for (const Case& c :
         {Case{"an entity, launched from afar", false, true, false, true, Meets::Other},
          Case{"an entity, no launcher", false, true, false, false, Meets::Nothing},
          Case{"its launcher", true, false, true, true, Meets::Nothing},
          Case{"a unit, launched from afar", true, false, false, true, Meets::Unit},
          Case{"a unit, no launcher", true, false, false, false, Meets::Unit},
          Case{"a unit farther than an entity", true, true, false, true, Meets::Unit}}) {
        CAPTURE(c.what);
        EntityRegistry reg;
        reg.init_spatial_grid(512, 512);
        const EntityId far = add_unit(reg, {200, 0, 200}, box(1, 1, 1, 1));
        EntityId unit{};
        if (c.unit_near) {
            unit = add_unit(reg, {100, 0, 100}, box(1, 1, 1, 1));
        }
        EntityId other{};
        if (c.other_near) {
            Projectile* missile = add_shot(reg, {100, 1, 98.0f}, {});
            missile->set_collision_shape(sphere(0.25f));
            other = missile->entity_id();
        }
        const EntityId launcher = !c.launched ? EntityId{} : c.launched_by_near ? unit : far;
        Projectile* shot = add_shot(reg, {100, 1, 98.5f}, {0, 0, 0.05f}, launcher);
        fly(reg, *shot);
        REQUIRE(shot->impact_waiting() == (c.meets != Meets::Nothing));
        if (c.meets != Meets::Nothing) {
            CHECK(shot->impact_entity_id == (c.meets == Meets::Unit ? unit : other));
        }
    }
}

TEST_CASE("a shot that moves under 0.01 into the ground asks nothing in reach, as Moho's "
          "CheckCollision",
          "[collision]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    const osc::map::Terrain terrain(
        osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 1024)), 0.0f,
        false);
    for (const f32 above : {0.002f, 0.02f}) {
        CAPTURE(above);
        EntityRegistry reg;
        reg.init_spatial_grid(64, 64);
        run_lua(L, "asked = 0");
        const EntityId near = add_unit(reg, {20, 8, 20.8f}, box(0.5f, 1, 0.5f, 1));
        reg.find(near)->set_lua_table_ref(
            script_of(L, "{ OnCollisionCheck = function() asked = asked + 1 return true end }"));
        Projectile* shot = add_shot(reg, {20, 8 + above, 20}, {0, -0.05f, 0});
        shot->set_lua_table_ref(script_of(L, "{}"));
        shot->update(0.1, reg, L, &terrain, 1);
        REQUIRE(shot->impact_waiting());
        const bool into_ground = above < 0.005f;
        CHECK(shot->impact_kind == (into_ground ? "Terrain" : "Unit"));
        CHECK(global_number(L, "asked") == (into_ground ? 0 : 1));
    }
}

TEST_CASE("what a shot that moves under 0.01 meets stands, its detonate band untested, as Moho's "
          "CheckCollision",
          "[collision]") {
    const osc::map::Terrain terrain(
        osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0)), 0.0f, false);
    for (const bool near : {false, true}) {
        CAPTURE(near);
        EntityRegistry reg;
        reg.init_spatial_grid(64, 64);
        EntityId unit{};
        if (near) {
            unit = add_unit(reg, {20, 0, 20.8f}, box(0.5f, 1, 0.5f, 1));
        }
        Projectile* shot = add_shot(reg, {20, 1, 20}, {0, -0.05f, 0});
        shot->detonate_below_height = 3.0f;
        shot->update(0.1, reg, nullptr, &terrain, 1);
        REQUIRE(shot->impact_waiting());
        CHECK(shot->impact_kind == (near ? "Unit" : "Air"));
        CHECK(shot->impact_entity_id == unit);
    }
}

TEST_CASE("a shot sent at a projectile with no collision shape meets it within the root of its "
          "speed squared and a half, and nothing else, as Moho's CheckCollision",
          "[collision]") {
    struct Case {
        const char* what;
        f32 off;
        bool shaped;
        bool meets_target;
    };
    for (const Case& c :
         {Case{"in reach", 0.75f, false, true}, Case{"out of reach", 0.78f, false, false},
          Case{"in reach, with a shape", 0.75f, true, false}}) {
        for (const bool ahead : {false, true}) {
            CAPTURE(c.what, ahead);
            EntityRegistry reg;
            reg.init_spatial_grid(512, 512);
            const EntityId in_way = add_unit(reg, {100, 0, 101.6f}, box(0.2f, 1, 0.2f, 1));
            Projectile* torpedo = add_flying(reg, {100 + c.off, 1, 101}, {0.3f, 0, 0});
            if (c.shaped) {
                torpedo->set_collision_shape(sphere(0.1f));
            }
            Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 20});
            shot->target_entity_id = torpedo->entity_id();
            osc::sim::ProjectileSpeculativeStep spec;
            if (ahead) {
                CHECK(shot->speculate_step(0.1, 1, reg, nullptr, nullptr, nullptr, 0, spec) ==
                      c.shaped);
            }
            shot->update(0.1, reg, nullptr, nullptr, 1, nullptr, ahead ? &spec : nullptr, 0);
            if (c.meets_target) {
                REQUIRE(shot->impact_waiting());
                CHECK(shot->impact_entity_id == torpedo->entity_id());
                CHECK(shot->impact_kind == "Projectile");
                CHECK(shot->impact_interpolation == 0.5f);
                CHECK(shot->pending_position().z == 102.0f);
            } else if (c.shaped) {
                REQUIRE(shot->impact_waiting());
                CHECK(shot->impact_entity_id == in_way);
            } else {
                CHECK_FALSE(shot->impact_waiting());
            }
        }
    }
}

TEST_CASE("a shot whose detonate band takes the place of what it struck tells OnImpact what it "
          "struck, as Moho's CheckCollision",
          "[collision]") {
    for (const bool ahead : {false, true}) {
        CAPTURE(ahead);
        osc::lua::LuaState state;
        lua_State* L = state.raw();
        const osc::map::Terrain terrain(
            osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0)), 0.0f,
            false);
        EntityRegistry reg;
        reg.init_spatial_grid(64, 64);
        const EntityId plane = add_unit(reg, {20, 5, 20}, box(1, 1, 1, 1));
        reg.find(plane)->set_lua_table_ref(
            script_of(L, "{ name = 'plane', OnCollisionCheck = function() return true end }"));
        Projectile* flak = add_shot(reg, {20, 2, 20}, {0, 300, 0});
        flak->detonate_above_override = 10.0f;
        flak->set_lua_table_ref(script_of(
            L,
            "{ OnImpact = function(self, kind, other) struck = kind .. ' ' .. other.name end }"));
        osc::sim::ProjectileSpeculativeStep spec;
        if (ahead) {
            REQUIRE(flak->speculate_step(0.1, 1, reg, nullptr, &terrain, nullptr, 0, spec));
        }
        flak->update(0.1, reg, L, &terrain, 1, nullptr, ahead ? &spec : nullptr, 0);
        REQUIRE(flak->impact_waiting());
        CHECK(flak->impact_kind == "Air");
        CHECK(flak->pending_position().y == Approx(10.0f));
        CHECK(flak->impact_entity_id == plane);
        reg.advance_coords();
        flak->update(0.1, reg, L, &terrain, 2);
        CHECK(global_string(L, "struck") == "Air plane");
    }
}

TEST_CASE("a shot meets what launched it unless that is a unit, as Moho's CheckCollision",
          "[collision]") {
    for (const bool unit : {false, true}) {
        CAPTURE(unit);
        EntityRegistry reg;
        reg.init_spatial_grid(512, 512);
        EntityId launcher{};
        if (unit) {
            launcher = add_unit(reg, {100, 0, 103}, box(1, 1, 1, 1));
        } else {
            auto e = std::make_unique<osc::sim::Entity>();
            e->set_position({100, 1, 103});
            e->set_default_collision_shape(box(1, 1, 1));
            launcher = reg.register_entity(std::move(e));
        }
        const EntityId behind = add_unit(reg, {100, 0, 106}, box(1, 1, 1, 1));
        Projectile* shot = add_shot(reg, {100, 1, 100}, {0, 0, 80}, launcher);
        fly(reg, *shot);
        REQUIRE(shot->impact_waiting());
        CHECK(shot->impact_entity_id == (unit ? behind : launcher));
    }
}

TEST_CASE("a shot crossing the water's surface hears OnLayerChange before OnEnterWater or "
          "OnExitWater, as Moho's SetCurrentLayer",
          "[collision]") {
    for (const bool faf : {false, true}) {
        for (const bool entering : {false, true}) {
            CAPTURE(faf, entering);
            osc::lua::LuaState state;
            lua_State* L = state.raw();
            const osc::map::Terrain terrain(
                osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0)),
                10.0f, true);
            EntityRegistry reg;
            reg.init_spatial_grid(64, 64);
            reg.set_faf_exe(faf);
            run_lua(L, "heard = ''");
            Projectile* shot =
                add_shot(reg, {20, entering ? 12.0f : 8.0f, 20}, {0, entering ? -40.0f : 40.0f, 0});
            shot->in_water = !entering;
            shot->set_lua_table_ref(script_of(L, R"({
                OnLayerChange = function(self, new, old) heard = heard .. new .. ' from ' .. old .. '; ' end,
                OnEnterWater = function() heard = heard .. 'in' end,
                OnExitWater = function() heard = heard .. 'out' end,
            })"));
            shot->update(0.1, reg, L, &terrain, 1);
            CHECK(global_string(L, "heard") ==
                  (entering ? "Water from Air; in" : "Air from Water; out"));
        }
    }
}

TEST_CASE("a shell goes through an ally's missile in the air, not under the water, as Moho's "
          "CheckCollision",
          "[collision]") {
    // A projectile is on the Air layer above the water. Retail's artillery and anti-missile shots
    // took an ally's tactical missile in their way (its Projectile.lua refuses only its own
    // army's).
    for (const bool under : {false, true}) {
        CAPTURE(under);
        AlliedArmies w;
        Projectile* missile = w.shot({100, 1, 104}, {}, 1, box(0.5f, 0.5f, 0.5f));
        missile->in_water = under;
        const EntityId enemy = w.unit({100, 0, 108}, 2, "Air");
        Projectile* shell = w.shot({100, 1, 100}, {0, 0, 100}, 0);
        w.step(*shell);
        REQUIRE(shell->impact_waiting());
        CHECK(shell->impact_entity_id == (under ? missile->entity_id() : enemy));
    }
}

TEST_CASE("a beam goes through an aircraft that isn't its unit's enemy, as Moho's "
          "GetClosestCollision",
          "[collision]") {
    // Steam's exe at 0x006DD4C4: once the struck unit's OnCollisionCheckWeapon agrees, a unit on
    // the Air layer that isn't the enemy of the beam's unit is passed when the weapon
    // IgnoresAlly. Only units: a projectile in its way still stops it. The beam reaches its
    // weapon's range, as far as the centre of what it strikes (CreateCollisionBeamHelper).
    const auto beam_reach = [](AlliedArmies& w, bool ignores_ally) {
        const EntityId shooter = add_unit(w.reg, {100, 1, 100}, CollisionShape{});
        static_cast<Unit*>(w.reg.find(shooter))->set_size_y(0); // its muzzle (bone -1) at 1 up
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->max_range = 20;
        gun->ignores_ally = ignores_ally;
        static_cast<Unit*>(w.reg.find(shooter))->add_weapon(std::move(gun));
        auto beam = std::make_unique<osc::sim::Entity>();
        beam->set_collision_beam(true);
        beam->set_beam_launcher_id(shooter);
        beam->beam_setup().weapon = 0;
        beam->beam_setup().length = 20;
        const EntityId beam_id = w.reg.register_entity(std::move(beam));
        osc::sim::check_collision_beam(w.sim, w.L, beam_id);
        return w.reg.find(beam_id)->beam_endpoint().z;
    };
    for (const InTheWay& c : {InTheWay{"an ally's gunship", 1, "Air", true, false},
                              InTheWay{"a neutral's aircraft", 3, "Air", true, false},
                              InTheWay{"an ally's landed aircraft", 1, "Land", true, true},
                              InTheWay{"the enemy's aircraft", 2, "Air", true, true},
                              InTheWay{"an ally's gunship, the weapon saying IgnoresAlly = false",
                                       1, "Air", false, true}}) {
        CAPTURE(c.what);
        AlliedArmies w;
        const EntityId first = w.unit({100, 0, 104}, c.army, c.layer); // z 103..105
        const EntityId behind = w.unit({100, 0, 108}, 2, "Air");       // z 107..109
        for (const EntityId id : {first, behind}) {
            static_cast<Unit*>(w.reg.find(id))->set_size_y(2); // its centre at 1 up
        }
        CHECK(beam_reach(w, c.ignores_ally) == Approx(c.stops_there ? 104.0f : 108.0f));
    }
    AlliedArmies w;
    w.shot({100, 1, 104}, {}, 1, box(0.5f, 0.5f, 0.5f)); // an ally's missile: z 103.5..104.5
    static_cast<Unit*>(w.reg.find(w.unit({100, 0, 108}, 2, "Air")))->set_size_y(2);
    CHECK(beam_reach(w, true) == Approx(104.0f)); // as far as the missile's position
}

TEST_CASE("a weapon's shots carry its IgnoresAlly, as Moho's PROJ_Create", "[collision]") {
    DrawScene scene;
    for (const bool ignores_ally : {true, false}) {
        CAPTURE(ignores_ally);
        osc::sim::Weapon gun;
        gun.muzzle_velocity = 25;
        gun.projectile_bp_id = "/shell";
        gun.ignores_ally = ignores_ally;
        for (const Projectile* shot : scene.fire(gun, {0, 0, 1})) {
            CHECK(shot->ignores_ally == ignores_ally);
        }
    }
}

TEST_CASE("LineColliderGrid skips props, catches boundary grazes, and updates in O(1)",
          "[collision]") {
    using osc::sim::LineColliderGrid;
    EntityRegistry reg;
    LineColliderGrid grid;
    grid.init(512, 512);

    // Props and NONE-shape entities are never indexed.
    auto rock = std::make_unique<osc::sim::Prop>();
    rock->set_position({15.0f, 0.0f, 32.0f});
    rock->set_default_collision_shape(box(2, 2, 2));
    const EntityId rock_id = reg.register_entity(std::move(rock));
    grid.add_or_update(*reg.find(rock_id));

    const EntityId shapeless_id = add_unit(reg, {15.0f, 0.0f, 32.0f}, CollisionShape{});
    grid.add_or_update(*reg.find(shapeless_id));
    CHECK(grid.empty());

    // Boundary-grazing collider: center sits in cell cx=1 (x=23.8), while the
    // vertical sweep stays strictly inside cell cx=0 (x=15.9). Distance is 7.9u
    // (<= MAX_INLINE_REACH = 8.0u), so the +-8u fattened corridor must visit it.
    const EntityId grazer_id = add_unit(reg, {23.8f, 0.0f, 32.0f}, sphere(7.9f));
    grid.add_or_update(*reg.find(grazer_id));

    // Large collider (> 8.0u reach) stored in the disjoint large_colliders_ list.
    const EntityId shield_id = add_unit(reg, {100.0f, 0.0f, 130.0f}, sphere(30.0f));
    grid.add_or_update(*reg.find(shield_id));
    CHECK(grid.size() == 2);
    CHECK(grid.large_count() == 1);

    std::vector<EntityId> ids;
    grid.collect_along_segment_ids(15.9f, 0.0f, 15.9f, 64.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{grazer_id});

    grid.collect_along_segment_ids(95.0f, 100.0f, 105.0f, 100.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{shield_id});

    // Moving across a 16u cell boundary updates the cell in place; the old cell is emptied.
    osc::sim::Entity* grazer = reg.find(grazer_id);
    grazer->set_position({200.0f, 0.0f, 200.0f});
    grazer->advance_coords();
    grid.update_position(*grazer);
    grid.collect_along_segment_ids(15.9f, 0.0f, 15.9f, 64.0f, ids, true);
    CHECK(ids.empty());
    grid.collect_along_segment_ids(198.0f, 198.0f, 202.0f, 202.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{grazer_id});

    // Migrating between inline cells and large_colliders_ keeps zero duplicates.
    grazer->set_collision_shape(sphere(18.0f));
    grid.add_or_update(*grazer);
    CHECK(grid.size() == 2);
    CHECK(grid.large_count() == 2);
    grid.collect_along_segment_ids(185.0f, 200.0f, 190.0f, 200.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{grazer_id});

    // Shrinking back to inline reach and clearing shape to NONE.
    grazer->set_collision_shape(box(1, 1, 1));
    grid.add_or_update(*grazer);
    CHECK(grid.large_count() == 1);
    grazer->set_collision_shape(CollisionShape{});
    grid.add_or_update(*grazer);
    CHECK(grid.size() == 1);

    // Out-of-bounds clamped entities (x < 0 and x > map_width) are still found.
    const EntityId oob_lo = add_unit(reg, {-25.0f, 0.0f, -10.0f}, box(2, 2, 2));
    const EntityId oob_hi = add_unit(reg, {540.0f, 0.0f, 530.0f}, box(2, 2, 2));
    grid.add_or_update(*reg.find(oob_lo));
    grid.add_or_update(*reg.find(oob_hi));
    grid.collect_along_segment_ids(-30.0f, -15.0f, 20.0f, 35.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{oob_lo});
    grid.collect_along_segment_ids(500.0f, 490.0f, 550.0f, 540.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{oob_hi});

    // A destroyed entity stays until it is removed, and swap-and-pop removal keeps peers intact.
    const EntityId peer_a = add_unit(reg, {40.0f, 0.0f, 40.0f}, box(1, 1, 1));
    const EntityId peer_b = add_unit(reg, {41.0f, 0.0f, 41.0f}, box(1, 1, 1));
    const EntityId peer_c = add_unit(reg, {42.0f, 0.0f, 42.0f}, box(1, 1, 1));
    grid.add_or_update(*reg.find(peer_a));
    grid.add_or_update(*reg.find(peer_b));
    grid.add_or_update(*reg.find(peer_c));
    reg.find(peer_b)->mark_destroyed();
    grid.add_or_update(*reg.find(peer_b));
    grid.collect_along_segment_ids(39.0f, 39.0f, 43.0f, 43.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{peer_a, peer_b, peer_c});

    grid.remove(peer_a);
    grid.remove(peer_b);
    grid.collect_along_segment_ids(39.0f, 39.0f, 43.0f, 43.0f, ids, true);
    CHECK(ids == std::vector<EntityId>{peer_c});

    // Non-finite query endpoints return empty without UB.
    const f32 nan = std::numeric_limits<f32>::quiet_NaN();
    grid.collect_along_segment_ids(nan, 0.0f, 10.0f, 10.0f, ids, true);
    CHECK(ids.empty());
}

TEST_CASE("LineColliderGrid matches brute-force line_contact across sweeps", "[collision]") {
    using osc::sim::LineColliderGrid;
    EntityRegistry reg;
    LineColliderGrid grid;
    grid.init(512, 512);

    osc::sim::SimRandom rng;
    rng.seed(1337);
    std::vector<EntityId> all_units;

    // 220 non-prop units spanning inline shapes (including near-8u grazers) and large shields.
    for (int i = 0; i < 220; ++i) {
        const f32 x = rng.range(-16.0f, 528.0f);
        const f32 z = rng.range(-16.0f, 528.0f);
        CollisionShape s;
        if (i % 15 == 0) {
            s = sphere(rng.range(10.0f, 32.0f));
        } else if (i % 5 == 0) {
            s = sphere(rng.range(4.0f, 7.95f));
        } else {
            s = box(rng.range(0.5f, 3.0f), 2.0f, rng.range(0.5f, 3.0f));
        }
        auto u = std::make_unique<Unit>();
        u->set_position({x, 0.0f, z});
        u->set_orientation(osc::sim::euler_to_quat(rng.range(0.0f, 6.283185f), 0.0f, 0.0f));
        u->set_default_collision_shape(s);
        const EntityId id = reg.register_entity(std::move(u));
        grid.add_or_update(*reg.find(id));
        all_units.push_back(id);
    }

    // 100 props at overlapping coordinates must never appear in query results.
    for (int i = 0; i < 100; ++i) {
        auto rock = std::make_unique<osc::sim::Prop>();
        rock->set_position({rng.range(0.0f, 512.0f), 0.0f, rng.range(0.0f, 512.0f)});
        rock->set_default_collision_shape(box(2.0f, 2.0f, 2.0f));
        const EntityId id = reg.register_entity(std::move(rock));
        grid.add_or_update(*reg.find(id));
    }
    CHECK(grid.size() == all_units.size());

    struct Sweep {
        f32 x0, z0, x1, z1;
    };
    std::vector<Sweep> sweeps = {
        {0.0f, 0.0f, 512.0f, 512.0f},     // ++ full diagonal
        {512.0f, 512.0f, 0.0f, 0.0f},     // -- reversed diagonal
        {0.0f, 512.0f, 512.0f, 0.0f},     // +- anti-diagonal
        {512.0f, 0.0f, 0.0f, 512.0f},     // -+ reversed anti-diagonal
        {-20.0f, 100.0f, 530.0f, 100.0f}, // horizontal
        {256.0f, -20.0f, 256.0f, 530.0f}, // vertical
        {128.0f, 128.0f, 128.0f, 128.0f}, // zero-length segment
        {16.0f, 0.0f, 16.0f, 512.0f},     // exact cell seam
    };
    for (int i = 0; i < 32; ++i) {
        const f32 x0 = rng.range(-20.0f, 530.0f);
        const f32 z0 = rng.range(-20.0f, 530.0f);
        const f32 len = (i % 2 == 0) ? rng.range(1.0f, 8.0f) : rng.range(40.0f, 200.0f);
        const f32 ang = rng.range(0.0f, 6.283185f);
        sweeps.push_back({x0, z0, x0 + std::cos(ang) * len, z0 + std::sin(ang) * len});
    }

    std::vector<EntityId> got_ids;
    std::vector<osc::sim::Entity*> got_ptrs;
    for (const Sweep& sw : sweeps) {
        grid.collect_along_segment_ids(sw.x0, sw.z0, sw.x1, sw.z1, got_ids, true);
        grid.collect_along_segment(sw.x0, sw.z0, sw.x1, sw.z1, got_ptrs);

        // Zero duplicates, zero props, and ptr/id overloads return the exact same set.
        CHECK(std::adjacent_find(got_ids.begin(), got_ids.end()) == got_ids.end());
        REQUIRE(got_ptrs.size() == got_ids.size());
        std::vector<EntityId> ptr_ids;
        ptr_ids.reserve(got_ptrs.size());
        for (const osc::sim::Entity* e : got_ptrs) {
            CHECK_FALSE(e->is_prop());
            ptr_ids.push_back(e->entity_id());
        }
        std::sort(ptr_ids.begin(), ptr_ids.end());
        CHECK(ptr_ids == got_ids);

        // Every unit whose 3D shape intersects the segment MUST be in got_ids.
        const Vector3 from{sw.x0, 0.0f, sw.z0};
        const Vector3 to{sw.x1, 0.0f, sw.z1};
        for (const EntityId id : all_units) {
            const osc::sim::Entity* e = reg.find(id);
            if (osc::sim::line_contact(e->collision_shape(), e->position(), e->orientation(), from,
                                       to)) {
                CHECK(std::binary_search(got_ids.begin(), got_ids.end(), id));
            }
        }
    }

    // Diagonal corridor skips far off-diagonal corner units that an AABB would visit.
    LineColliderGrid corner_grid;
    corner_grid.init(512, 512);
    const EntityId corner = add_unit(reg, {10.0f, 0.0f, 500.0f}, box(1, 1, 1));
    corner_grid.add_or_update(*reg.find(corner));
    corner_grid.collect_along_segment_ids(0.0f, 0.0f, 512.0f, 512.0f, got_ids, true);
    CHECK(got_ids.empty());
}

TEST_CASE("A unit's cached world bounds match collision_bounds bit for bit", "[collision]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    EntityRegistry& reg = sim.entity_registry();
    reg.init_spatial_grid(512, 512);

    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_position({100.0f, 0.0f, 100.0f});
    u->set_orientation(osc::sim::euler_to_quat(0.35f, 0.0f, 0.0f));
    u->set_default_collision_shape(box(1.0f, 1.0f, 1.0f));
    const EntityId id = reg.register_entity(std::move(u));
    const Unit* owner = static_cast<const Unit*>(reg.find(id));

    Vector3 cmin{}, cmax{};
    REQUIRE(owner->has_reliable_world_aabb_y());
    REQUIRE(owner->cached_world_aabb(cmin, cmax));
    const auto ref = osc::sim::collision_bounds(*owner);
    REQUIRE(ref);
    CHECK(cmin.x == ref->first.x);
    CHECK(cmin.y == ref->first.y);
    CHECK(cmin.z == ref->first.z);
    CHECK(cmax.x == ref->second.x);
    CHECK(cmax.y == ref->second.y);
    CHECK(cmax.z == ref->second.z);
}

namespace {

struct ScriptedShot {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    Projectile* shot = nullptr;

    ScriptedShot(const Vector3& at, const Vector3& velocity) {
        osc::lua::register_sim_bindings(lua, sim);
        osc::lua::register_moho_bindings(lua, sim);
        REQUIRE(lua.do_string("__blueprints = {shell = {Physics = {}}}").ok());
        sim.entity_registry().init_spatial_grid(512, 512);
        auto p = std::make_unique<Projectile>();
        p->set_blueprint_id("shell");
        p->set_position(at);
        p->velocity = velocity;
        const EntityId id = sim.entity_registry().register_entity(std::move(p));
        shot = static_cast<Projectile*>(sim.entity_registry().find(id));
        osc::sim::create_projectile_object(lua.raw(), *shot, false, true);
        lua_setglobal(lua.raw(), "shot");
        lua_settop(lua.raw(), 0);
    }

    void step(u32 tick, const osc::map::Terrain* terrain = nullptr) {
        shot->update(0.1, sim.entity_registry(), lua.raw(), terrain, tick);
        sim.entity_registry().advance_coords();
    }

    Vector3 velocity() {
        run_lua(lua.raw(), "vx, vy, vz = moho.projectile_methods.GetVelocity(shot)");
        return {static_cast<f32>(global_number(lua.raw(), "vx")),
                static_cast<f32>(global_number(lua.raw(), "vy")),
                static_cast<f32>(global_number(lua.raw(), "vz"))};
    }

    f32 speed() {
        run_lua(lua.raw(), "speed = moho.projectile_methods.GetCurrentSpeed(shot)");
        return static_cast<f32>(global_number(lua.raw(), "speed"));
    }
};

} // namespace

TEST_CASE("a shot's GetVelocity and GetCurrentSpeed are its move over its last tick, none as "
          "it is made, as Moho's Entity::GetVelocity",
          "[collision][impact]") {
    ScriptedShot s({0, 1, 10}, {100, 0, 0});
    const Vector3 made = s.velocity();
    CHECK(made.x == 0.0f);
    CHECK(made.y == 0.0f);
    CHECK(made.z == 0.0f);
    CHECK(s.speed() == 0.0f);
    s.step(1);
    const Vector3 flying = s.velocity();
    CHECK(flying.x == 10.0f);
    CHECK(flying.y == 0.0f);
    CHECK(flying.z == 0.0f);
    CHECK(s.speed() == 10.0f);
}

TEST_CASE("a shot's velocity on the tick it strikes is its move over the part of its step it "
          "made, as Moho's",
          "[collision][impact]") {
    ScriptedShot s({0, 1, 10}, {100, 0, 0});
    add_unit(s.sim.entity_registry(), {25, 0, 10}, box(1, 1, 1, 1));
    s.step(1);
    s.step(2);
    s.step(3);
    REQUIRE(s.shot->impact_waiting());
    CHECK(s.shot->impact_interpolation == 0.5f);
    CHECK(s.shot->position().x == 24.0f);
    CHECK(s.velocity().x == 8.0f);
    CHECK(s.speed() == 8.0f);
}

TEST_CASE("a script's SetPosition, SetOrientation or Warp of a shot sets its velocity scale "
          "back to 1, as Moho's",
          "[collision][impact]") {
    for (const char* move :
         {"moho.entity_methods.SetPosition(shot, {30, 1, 10})",
          "moho.entity_methods.SetOrientation(shot, {0, 0, 0, 1})", "Warp(shot, {30, 1, 10})"}) {
        ScriptedShot s({0, 1, 10}, {100, 0, 0});
        add_unit(s.sim.entity_registry(), {25, 0, 10}, box(1, 1, 1, 1));
        s.step(1);
        s.step(2);
        s.step(3);
        REQUIRE(s.shot->velocity_scale == 2.0f);
        run_lua(s.lua.raw(), move);
        s.sim.entity_registry().advance_coords();
        CHECK(s.shot->velocity_scale == 1.0f);
    }
}

TEST_CASE("a shot's line reaches a tenth of its step back, and on FAF's exe its constant by "
          "0.01, as Moho's CheckCollision",
          "[collision][impact]") {
    for (const bool faf : {false, true}) {
        ScriptedShot s({0, 1, 10}, {100, 0, 0});
        s.sim.set_faf_exe(faf);
        add_unit(s.sim.entity_registry(), {0.75f, 1, 10}, box(0.5f, 1, 1));
        s.step(1);
        REQUIRE(s.shot->impact_waiting());
        CHECK(std::bit_cast<u32>(s.shot->impact_interpolation) ==
              (faf ? 0x3d0f5c2au : 0x3e000000u));
    }
}

TEST_CASE("a shot that strikes turns only as far along its step as it went, as Moho's "
          "MotionTick",
          "[collision][impact]") {
    const auto spinning = [](EntityRegistry& reg) {
        Projectile* p = add_shot(reg, {0, 1, 10}, {100, 0, 0});
        p->angular_velocity = {0, 0, 3};
        return p;
    };
    EntityRegistry open;
    open.init_spatial_grid(512, 512);
    Projectile* unhit = spinning(open);
    EntityRegistry walled;
    walled.init_spatial_grid(512, 512);
    add_unit(walled, {25, 0, 10}, box(1, 1, 1, 1));
    Projectile* struck = spinning(walled);
    for (u32 tick = 1; tick <= 2; ++tick) {
        unhit->update(0.1, open, nullptr, nullptr, tick);
        open.advance_coords();
        struck->update(0.1, walled, nullptr, nullptr, tick);
        walled.advance_coords();
    }
    const Quaternion was = struck->orientation();
    unhit->update(0.1, open, nullptr, nullptr, 3);
    struck->update(0.1, walled, nullptr, nullptr, 3);
    REQUIRE(struck->impact_waiting());
    const Quaternion full = unhit->pending_orientation();
    const Quaternion turned = osc::sim::quat_lerp_moho(was, full, struck->impact_interpolation);
    const Quaternion got = struck->pending_orientation();
    CHECK(bits(got.x) == bits(turned.x));
    CHECK(bits(got.y) == bits(turned.y));
    CHECK(bits(got.z) == bits(turned.z));
    CHECK(bits(got.w) == bits(turned.w));
    CHECK(bits(got.z) != bits(full.z));
}

TEST_CASE("a shot's velocity on the tick it bounces is its move over 0.95 of the part of its step "
          "it made, as Moho's MotionTick",
          "[collision][impact]") {
    osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 1000));
    const osc::map::Terrain terrain(std::move(hm), 0.0f, false);
    ScriptedShot struck({20, 9, 20}, {0, -20, 0});
    struck.shot->bounce_limit = 0;
    struck.step(1, &terrain);
    REQUIRE(struck.shot->impact_waiting());
    const f32 part = struck.shot->impact_interpolation;
    ScriptedShot bounced({20, 9, 20}, {0, -20, 0});
    bounced.shot->bounce_limit = 1;
    bounced.step(1, &terrain);
    REQUIRE(bounced.shot->bounce_pending);
    CHECK(bounced.shot->position().y == Approx(struck.shot->position().y + 0.05f));
    CHECK(bounced.velocity().y == (bounced.shot->position().y - 9.0f) * (1.0f / (part * 0.95f)));
}

TEST_CASE("shots strike a turned box and a sphere where retail's do, at retail's velocity and "
          "turn, bit for bit",
          "[collision][impact]") {
    // Retail 3599, SCMP_009: Strikers at (100, 100) and, with a sphere of 0.8 at 0.3, at
    // (120, 100); Gauss shells, one spun by SetLocalAngularVelocity(1.3, 2.1, 0.7).
    const auto f = [](u32 b) { return std::bit_cast<f32>(b); };
    struct Shot {
        u32 start[3];
        Vector3 velocity;
        Vector3 spin;
        bool sphere;
        u32 at[3];
        u32 rot[4];
        u32 vel[3];
        u32 speed;
    };
    const Shot shots[] = {
        {{0x42b96148, 0x40c2254d, 0x42c2b852},
         {20, 0, 7.5f},
         {},
         false,
         {0x42c73994, 0x40c2254d, 0x42c7e96e},
         {0, 0x3f3504f3, 0, 0x3f3504f3},
         {0x3fd262f9, 0, 0x3f1dc9c9},
         0x3fe0b155},
        {{0x42d76148, 0x40c039c8, 0x42cbdc29},
         {-20, 0, -5},
         {1.3f, 2.1f, 0.7f},
         false,
         {0x42c8e08d, 0x40c039c8, 0x42c83bfa},
         {0x3e81cf7e, 0x3f64dc34, 0xbd9bc5c8, 0x3eb91e48},
         {0xbfdcb981, 0, 0xbedcb9d9},
         0x3fe3848f},
        {{0x42e3428f, 0x409fd548, 0x42cb6b85},
         {17.5f, 0, -5},
         {},
         true,
         {0x42ee6f4d, 0x409fd548, 0x42c83a2a},
         {0, 0x3f3504f3, 0, 0x3f3504f3},
         {0x3f937e85, 0, 0xbea89115},
         0x3f99657d},
    };
    for (const Shot& shot : shots) {
        ScriptedShot s({f(shot.start[0]), f(shot.start[1]), f(shot.start[2])}, shot.velocity);
        s.shot->set_orientation({0, f(0x3f3504f3), 0, f(0x3f3504f3)});
        s.shot->place_now();
        s.shot->angular_velocity = shot.spin;
        auto striker = std::make_unique<Unit>();
        if (shot.sphere) {
            striker->set_position({120, f(0x409212b9), 100});
            striker->set_orientation({f(0xbb7fffd3), 0, f(0x3b4662ef), f(0x3f7fff33)});
            CollisionShape round = sphere(0.8f);
            round.cy = 0.3f;
            striker->set_default_collision_shape(round);
        } else {
            striker->set_position({100, f(0x40b98176), 100});
            striker->set_orientation({f(0xbc05abbb), f(0x3e4b65bc), f(0xbc9405fd), f(0x3f7ad906)});
            striker->set_default_collision_shape(
                box(0.7f * 0.5f, 0.5f * 0.5f, 0.9f * 0.5f, 0.5f * 0.5f));
        }
        striker->set_army(1);
        s.sim.entity_registry().register_entity(std::move(striker));
        for (u32 tick = 1; tick <= 4 && !s.shot->impact_waiting(); ++tick) {
            s.step(tick);
        }
        REQUIRE(s.shot->impact_waiting());
        const Vector3& at = s.shot->position();
        CHECK(bits(at.x) == shot.at[0]);
        CHECK(bits(at.y) == shot.at[1]);
        CHECK(bits(at.z) == shot.at[2]);
        const Quaternion& rot = s.shot->orientation();
        CHECK(bits(rot.x) == shot.rot[0]);
        CHECK(bits(rot.y) == shot.rot[1]);
        CHECK(bits(rot.z) == shot.rot[2]);
        CHECK(bits(rot.w) == shot.rot[3]);
        const Vector3 vel = s.velocity();
        CHECK(bits(vel.x) == shot.vel[0]);
        CHECK(bits(vel.y) == shot.vel[1]);
        CHECK(bits(vel.z) == shot.vel[2]);
        CHECK(bits(s.speed()) == shot.speed);
    }
}

namespace {

/// Where Moho's SetTransform puts `u`'s shape: its position plus its local centre by MultQuadVec.
Vector3 primitive_centre(const Unit& u) {
    const CollisionShape& s = u.collision_shape();
    const Vector3 turned = osc::sim::mult_quad_vec(u.orientation(), {s.cx, s.cy, s.cz});
    return {u.position().x + turned.x, u.position().y + turned.y, u.position().z + turned.z};
}

void check_same_bits(const Vector3& got, const Vector3& want) {
    CHECK(bits(got.x) == bits(want.x));
    CHECK(bits(got.y) == bits(want.y));
    CHECK(bits(got.z) == bits(want.z));
}

std::vector<Quaternion> turns() {
    return {{0.0f, 0.0f, 0.0f, 1.0f},
            {-0.0081586195f, 0.1986303f, -0.018069261f, 0.97987401f},
            osc::sim::euler_to_quat(0.35f, 0.0f, 0.0f),
            osc::sim::euler_to_quat(2.3f, 0.21f, -0.13f),
            osc::sim::euler_to_quat(-1.1f, -0.4f, 0.6f)};
}

/// A unit near the origin, where the last bits of a turned offset aren't rounded away.
const Unit& turned_unit(EntityRegistry& reg, const CollisionShape& shape, const Quaternion& turn) {
    auto u = std::make_unique<Unit>();
    u->set_position({0.0625f, 0.03125f, 0.09375f});
    u->set_orientation(turn);
    u->set_default_collision_shape(shape);
    return static_cast<const Unit&>(*reg.find(reg.register_entity(std::move(u))));
}

/// Moho's AxisAlignedBoundsFromBox as faf-re reads it: the box's axes by VAxes3, its eight
/// corners by Box3::ComputeVertices, their extremes, then ContAlignedBox3's centre and
/// half-diagonal along its unit axes.
std::pair<Vector3, Vector3> moho_box_bounds(const Vector3& centre, const Quaternion& q,
                                            const Vector3& half) {
    const f32 tw = q.w * 2.0f;
    const f32 tx = q.x * 2.0f;
    const f32 ty = q.y * 2.0f;
    const f32 tz = q.z * 2.0f;
    const f32 xx = tx * q.x;
    const f32 yy = ty * q.y;
    const f32 zz = tz * q.z;
    const f32 xw = tw * q.x;
    const f32 wy = tw * q.y;
    const f32 wz = tw * q.z;
    const f32 xy = ty * q.x;
    const f32 xz = tz * q.x;
    const f32 yz = tz * q.y;
    const f32 axis[3][3] = {{1.0f - (zz + yy), wz + xy, xz - wy},
                            {xy - wz, 1.0f - (zz + xx), yz + xw},
                            {wy + xz, yz - xw, 1.0f - (yy + xx)}};
    const f32 extent[3] = {half.x, half.y, half.z};
    const f32 c[3] = {centre.x, centre.y, centre.z};
    f32 least[3];
    f32 most[3];
    for (int corner = 0; corner < 8; ++corner) {
        for (int lane = 0; lane < 3; ++lane) {
            f32 v = c[lane];
            for (int i = 0; i < 3; ++i) {
                const f32 along = extent[i] * axis[i][lane];
                v = ((corner >> i) & 1) != 0 ? v + along : v - along;
            }
            least[lane] = corner == 0 ? v : std::min(least[lane], v);
            most[lane] = corner == 0 ? v : std::max(most[lane], v);
        }
    }
    f32 middle[3];
    f32 diagonal[3];
    for (int lane = 0; lane < 3; ++lane) {
        middle[lane] = 0.5f * (least[lane] + most[lane]);
        diagonal[lane] = 0.5f * (most[lane] - least[lane]);
    }
    f32 lo[3];
    f32 hi[3];
    for (int lane = 0; lane < 3; ++lane) {
        const f32 radius =
            ((lane == 0 ? 1.0f : 0.0f) * diagonal[0] + (lane == 1 ? 1.0f : 0.0f) * diagonal[1]) +
            (lane == 2 ? 1.0f : 0.0f) * diagonal[2];
        lo[lane] = middle[lane] - radius;
        hi[lane] = middle[lane] + radius;
    }
    return {{lo[0], lo[1], lo[2]}, {hi[0], hi[1], hi[2]}};
}

void check_bounds(const osc::sim::Entity& u, const Vector3& lo, const Vector3& hi) {
    const auto bounds = osc::sim::collision_bounds(u);
    REQUIRE(bounds);
    check_same_bits(bounds->first, lo);
    check_same_bits(bounds->second, hi);

    Vector3 both_lo;
    Vector3 both_hi;
    osc::sim::OrientedBox both_box;
    bool is_box = false;
    REQUIRE(osc::sim::collision_bounds_and_box(u, both_lo, both_hi, both_box, is_box));
    check_same_bits(both_lo, lo);
    check_same_bits(both_hi, hi);
    check_same_bits(both_box.centre, osc::sim::collision_centre(u));

    f32 x0 = 0;
    f32 z0 = 0;
    f32 x1 = 0;
    f32 z1 = 0;
    REQUIRE(osc::sim::collision_bounds_xz(u, x0, z0, x1, z1));
    CHECK(bits(x0) == bits(lo.x));
    CHECK(bits(z0) == bits(lo.z));
    CHECK(bits(x1) == bits(hi.x));
    CHECK(bits(z1) == bits(hi.z));

    REQUIRE(u.has_reliable_world_aabb_y());
    Vector3 cached_lo;
    Vector3 cached_hi;
    REQUIRE(u.cached_world_aabb(cached_lo, cached_hi));
    check_same_bits(cached_lo, lo);
    check_same_bits(cached_hi, hi);
}

void check_centred(const Unit& u, const Vector3& lo, const Vector3& hi) {
    check_same_bits(osc::sim::collision_centre(u), primitive_centre(u));
    check_bounds(u, lo, hi);
}

} // namespace

TEST_CASE("A turned unit's offset box is centred where Moho's MultQuadVec puts it",
          "[collision][centre]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    CollisionShape shape = box(0.7f, 0.45f, 1.1f, 0.83f);
    shape.cx = 0.37f;
    shape.cz = -0.59f;
    for (const Quaternion& turn : turns()) {
        INFO("turn " << turn.x << ' ' << turn.y << ' ' << turn.z << ' ' << turn.w);
        const Unit& u = turned_unit(reg, shape, turn);
        const auto oriented = osc::sim::collision_box(u);
        REQUIRE(oriented);
        check_same_bits(oriented->centre, primitive_centre(u));
        const auto [lo, hi] =
            moho_box_bounds(primitive_centre(u), turn, {shape.sx, shape.sy, shape.sz});
        check_centred(u, lo, hi);
    }
}

TEST_CASE("A turned unit's offset sphere is centred where Moho's MultQuadVec puts it",
          "[collision][centre]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    CollisionShape shape = sphere(0.9f);
    shape.cx = 0.37f;
    shape.cy = 0.83f;
    shape.cz = -0.59f;
    for (const Quaternion& turn : turns()) {
        INFO("turn " << turn.x << ' ' << turn.y << ' ' << turn.z << ' ' << turn.w);
        const Unit& u = turned_unit(reg, shape, turn);
        const Vector3 c = primitive_centre(u);
        const f32 r = shape.sx;
        check_centred(u, {c.x - r, c.y - r, c.z - r}, {c.x + r, c.y + r, c.z + r});
    }
}

TEST_CASE("A broken orientation still leaves a unit's cached bounds unreliable",
          "[collision][centre]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    CollisionShape shape = box(0.7f, 0.45f, 1.1f, 0.83f);
    shape.cx = 0.37f;
    CHECK_FALSE(
        turned_unit(reg, shape, {0.0f, std::nanf(""), 0.0f, 1.0f}).has_reliable_world_aabb_y());
    CHECK_FALSE(turned_unit(reg, shape, {0.0f, 2.0f, 0.0f, 1.0f}).has_reliable_world_aabb_y());
}

TEST_CASE("A box's bounds go through its corners as Moho's AxisAlignedBoundsFromBox puts them",
          "[collision][corners]") {
    EntityRegistry reg;
    reg.init_spatial_grid(1024, 1024);
    const CollisionShape square_box = box(2.7f, 0.5f, 2.7f);
    const Quaternion unturned{0.0f, 0.0f, 0.0f, 1.0f};
    const Unit& square = turned_unit(reg, square_box, unturned);
    reg.find(square.entity_id())->set_position({66.7f, 0.0f, 66.7f});
    reg.advance_coords();
    const auto bounds = osc::sim::collision_bounds(square);
    REQUIRE(bounds);
    CHECK(bounds->first.x == 64.0f);
    CHECK(bounds->first.z == 64.0f);
    check_bounds(square, bounds->first, bounds->second);

    osc::u32 word = 11;
    const auto pick = [&word](f32 lo, f32 hi) {
        word = word * 1664525u + 1013904223u;
        return lo + (hi - lo) * static_cast<f32>((word >> 8) % 100000) / 100000.0f;
    };
    CollisionShape shape = box(1.25f, 0.75f, 2.1f, 0.6f);
    shape.cx = 0.5f;
    shape.cz = -0.25f;
    for (int i = 0; i < 1000; ++i) {
        const Quaternion turn =
            osc::sim::euler_to_quat(pick(-3.2f, 3.2f), pick(-0.6f, 0.6f), pick(-0.6f, 0.6f));
        const Unit& u = turned_unit(reg, shape, turn);
        auto& moving = *reg.find(u.entity_id());
        for (int step = 0; step < 2; ++step) {
            moving.set_position({pick(4.0f, 1020.0f), pick(0.0f, 80.0f), pick(4.0f, 1020.0f)});
            reg.advance_coords();
            const auto [lo, hi] =
                moho_box_bounds(primitive_centre(u), turn, {shape.sx, shape.sy, shape.sz});
            INFO("at " << u.position().x << ", " << u.position().y << ", " << u.position().z
                       << " turn " << turn.x << ' ' << turn.y << ' ' << turn.z << ' ' << turn.w);
            check_bounds(u, lo, hi);
        }
    }
}
