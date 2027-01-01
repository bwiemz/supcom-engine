// What an entity owns outside the registry must be released however it is
// removed: its structure footprint on the pathfinding grid, and (when it is
// freed at the end of the beat) its Lua table's _c_object pointer back to the
// C++ object.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "core/worker_pool.hpp"
#include "map/heightmap.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/saved_game.hpp"
#include "sim/shield.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <unordered_set>
#include <vector>

using osc::map::CellPassability;
using osc::map::Heightmap;
using osc::map::PathfindingGrid;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

constexpr osc::u32 kMapSize = 64;

Heightmap flat_heightmap() {
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1), 1000);
    return Heightmap(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
}

CellPassability cell_at(const PathfindingGrid& grid, osc::f32 x, osc::f32 z) {
    osc::u32 gx = 0, gz = 0;
    grid.world_to_grid(x, z, gx, gz);
    return grid.get(gx, gz);
}

/// The _c_object of the Lua global table `name` (null if absent or cut).
void* table_object(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    void* const object = lua_touserdata(L, -1);
    lua_pop(L, 2);
    return object;
}

Unit* spawn_structure(SimState& sim, osc::f32 x, osc::f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_position({x, 0.0f, z});
    u->add_category("STRUCTURE");
    u->set_footprint_size(4.0f, 4.0f);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

} // namespace

TEST_CASE("obstacle cells stay blocked while any footprint covers them",
          "[nav][m183]") {
    PathfindingGrid grid(flat_heightmap(), 0.0f, false, /*cell_size=*/2);
    grid.mark_obstacle(10.0f, 10.0f, 4.0f, 4.0f); // x 8..12
    grid.mark_obstacle(12.0f, 10.0f, 4.0f, 4.0f); // x 10..14
    REQUIRE(cell_at(grid, 11.0f, 10.0f) == CellPassability::Obstacle);

    grid.clear_obstacle(10.0f, 10.0f, 4.0f, 4.0f);
    CHECK(cell_at(grid, 9.0f, 10.0f) == CellPassability::Passable);
    CHECK(cell_at(grid, 11.0f, 10.0f) == CellPassability::Obstacle);
    CHECK(cell_at(grid, 13.0f, 10.0f) == CellPassability::Obstacle);

    grid.clear_obstacle(12.0f, 10.0f, 4.0f, 4.0f);
    CHECK(cell_at(grid, 11.0f, 10.0f) == CellPassability::Passable);
    CHECK(cell_at(grid, 13.0f, 10.0f) == CellPassability::Passable);

    // Clearing again (or clearing what was never marked) is harmless.
    grid.clear_obstacle(12.0f, 10.0f, 4.0f, 4.0f);
    CHECK(cell_at(grid, 13.0f, 10.0f) == CellPassability::Passable);
}

TEST_CASE("a footprint blocks the cells whose centres it covers", "[nav]") {
    PathfindingGrid grid(flat_heightmap(), 0.0f, false, /*cell_size=*/2);
    grid.mark_obstacle(40.0f, 40.0f, 5.0f, 5.0f); // x 37.5..42.5
    CHECK(cell_at(grid, 37.25f, 40.0f) == CellPassability::Passable);
    CHECK(cell_at(grid, 38.5f, 40.0f) == CellPassability::Obstacle);
    CHECK(cell_at(grid, 41.5f, 40.0f) == CellPassability::Obstacle);
    CHECK(cell_at(grid, 42.75f, 40.0f) == CellPassability::Passable);

    grid.mark_obstacle(20.5f, 20.5f, 0.8f, 0.8f);
    CHECK(cell_at(grid, 20.5f, 20.5f) == CellPassability::Obstacle);
    CHECK(cell_at(grid, 18.5f, 20.5f) == CellPassability::Passable);
    CHECK(cell_at(grid, 22.5f, 20.5f) == CellPassability::Passable);
}

TEST_CASE("a removed structure stops blocking paths", "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sim.set_terrain(std::make_unique<osc::map::Terrain>(flat_heightmap(), 0.0f, false));
    sim.build_pathfinding_grid();
    auto& grid = *sim.pathfinding_grid();

    auto* factory = spawn_structure(sim, 20.0f, 20.0f);
    const osc::sim::EntityId id = factory->entity_id();
    sim.occupy_footprint(*factory);
    sim.occupy_footprint(*factory); // idempotent
    REQUIRE(sim.occupies_footprint(id));
    REQUIRE(cell_at(grid, 20.0f, 20.0f) == CellPassability::Obstacle);

    // Any removal path (reclaim, sacrifice, Lua Destroy) ends here.
    sim.entity_registry().unregister_entity(id);
    CHECK_FALSE(sim.occupies_footprint(id));
    CHECK(cell_at(grid, 20.0f, 20.0f) == CellPassability::Passable);
}

TEST_CASE("non-structures never occupy the grid", "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sim.set_terrain(std::make_unique<osc::map::Terrain>(flat_heightmap(), 0.0f, false));
    sim.build_pathfinding_grid();

    auto u = std::make_unique<Unit>();
    u->set_position({30.0f, 0.0f, 30.0f});
    u->set_footprint_size(2.0f, 2.0f); // mobile unit: no STRUCTURE category
    auto* tank = u.get();
    sim.entity_registry().register_entity(std::move(u));
    sim.occupy_footprint(*tank);
    CHECK_FALSE(sim.occupies_footprint(tank->entity_id()));
    CHECK(cell_at(*sim.pathfinding_grid(), 30.0f, 30.0f) == CellPassability::Passable);
}

TEST_CASE("C++-side removal severs the Lua table's pointer to the entity",
          "[lifetime][m183]") {
    LuaGuard g;
    lua_State* L = g.L;
    SimState sim(L, nullptr);

    auto u = std::make_unique<Unit>();
    auto* raw = u.get();
    const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(u));

    // The unit's Lua table, as create_unit_core builds it.
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, -3);
    lua_pushvalue(L, -1);
    lua_setglobal(L, "unit_table"); // a script keeps a handle
    raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));

    // e.g. reclaim / sacrifice / projectile impact -- no entity_Destroy.
    sim.entity_registry().unregister_entity(id);
    // Moho deletes a destroyed entity at the end of the beat: until then its
    // handle still reaches it.
    CHECK(table_object(L, "unit_table") == raw);

    sim.tick();                                      // its end frees it, cutting the handle first
    CHECK(table_object(L, "unit_table") == nullptr); // stale handle reads as destroyed
}

TEST_CASE("a crashed aircraft is removed from the registry", "[lifetime][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sim.set_terrain(std::make_unique<osc::map::Terrain>(flat_heightmap(), 0.0f, false));
    sim.build_pathfinding_grid();

    auto u = std::make_unique<Unit>();
    u->set_layer("Air");
    u->set_motion_type("RULEUMT_Air");
    u->set_position({32.0f, 40.0f, 32.0f});
    u->set_current_altitude(40.0f);
    u->set_current_airspeed(10.0f);
    auto* plane = u.get();
    const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(u));
    const size_t before = sim.entity_registry().count();

    plane->begin_dying(); // killed in flight; with no script it goes on landing
    tick_until([&] { sim.tick(); }, "the crashed aircraft is removed", 300,
               [&] { return sim.entity_registry().find(id) == nullptr; });

    CHECK(sim.entity_registry().count() == before - 1);
}

TEST_CASE("an expired projectile's Lua table no longer points at it",
          "[lifetime]") {
    // UEF build effects keep projectile handles in a trash bag and Destroy
    // them from Lua after the projectile's own lifetime has run out.
    LuaGuard g;
    lua_State* L = g.L;
    SimState sim(L, nullptr);

    auto p = std::make_unique<osc::sim::Projectile>();
    p->set_lifetime(0.04f, 0);
    auto* raw = p.get();
    const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(p));
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, -3);
    lua_pushvalue(L, -1);
    lua_setglobal(L, "proj_table");
    raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));

    raw->update(0.1, sim.entity_registry(), L, nullptr); // lifetime runs out
    raw->update(0.1, sim.entity_registry(), L, nullptr);
    REQUIRE(raw->destroyed());

    sim.tick(); // freed at the beat's end, its handle cut first
    CHECK(sim.entity_registry().find(id) == nullptr);
    CHECK(table_object(L, "proj_table") == nullptr);
}

TEST_CASE("an unregistered entity stays allocated until the tick's garbage collection",
          "[lifetime]") {
    // Scripts destroy a unit from inside its own callbacks (a structure
    // finishing an upgrade replaces itself) while C++ is still in that
    // unit's update; the object must outlive the call.
    osc::sim::EntityRegistry registry;
    auto u = std::make_unique<Unit>();
    auto* raw = u.get();
    const osc::sim::EntityId id = registry.register_entity(std::move(u));

    registry.unregister_entity(id);
    CHECK(registry.find(id) == nullptr); // gone for every lookup at once
    CHECK_FALSE(raw->in_registry());     // ...but still safe to touch
    CHECK(raw->entity_id() == id);

    registry.collect_garbage();
    CHECK(registry.count() == 0);
}

TEST_CASE("A chain of attached entities follows its root in the tick it moves", "[sim][attach]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto spawn = [&](osc::f32 x) {
        auto u = std::make_unique<Unit>();
        u->set_position({x, 0.0f, 0.0f});
        auto* p = u.get();
        sim.entity_registry().register_entity(std::move(u));
        return p;
    };
    // A chain: a on b on c.
    Unit* c = spawn(100.0f);
    Unit* b = spawn(50.0f);
    Unit* a = spawn(10.0f);
    b->set_parent(c->entity_id(), -1);
    a->set_parent(b->entity_id(), -1);
    sim.tick();
    CHECK(b->position().x == 100.0f);
    CHECK(a->position().x == 100.0f);

    // A parent that only turns: its children turn with it.
    const osc::sim::Quaternion turned{0.0f, 0.7071f, 0.0f, 0.7071f};
    c->set_orientation(turned);
    sim.tick();
    CHECK(b->orientation().y == osc::sim::quat_normalized_moho(turned).y);
    CHECK(a->orientation().y == osc::sim::quat_normalized_moho(turned).y);

    // A cycle, which Moho's AttachTo refuses, doesn't hold the walk up.
    Unit* d = spawn(1.0f);
    Unit* e = spawn(2.0f);
    d->set_parent(e->entity_id(), -1);
    e->set_parent(d->entity_id(), -1);
    sim.tick();
    CHECK(d->position().x == 2.0f);
    CHECK(e->position().x == 2.0f);
}

TEST_CASE("An attached entity sits at its parent bone, then its offset (M211k)", "[sim][attach]") {
    // Moho's CalculateAttachedTransform: the parent bone's world transform
    // (a unit's bone -1 is its centre, half its height up), then the parent
    // offset in that bone's frame, as a shield sits on its generator.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    const osc::sim::Quaternion quarter{0.0f, 0.70710678f, 0.0f, 0.70710678f}; // +x turns to -z
    auto owned = std::make_unique<Unit>();
    Unit* unit = owned.get();
    unit->set_position({10.0f, 0.0f, 20.0f});
    unit->set_orientation(quarter);
    unit->set_size_y(4.0f);
    sim.entity_registry().register_entity(std::move(owned));
    auto child_owned = std::make_unique<osc::sim::Shield>();
    osc::sim::Shield* shield = child_owned.get();
    sim.entity_registry().register_entity(std::move(child_owned));

    // Bone -1: the centre (0, 2, 0) up, then (1, -1, 0) turned to (0, -1, -1)
    shield->set_parent(unit->entity_id(), -1);
    shield->set_parent_offset({1.0f, -1.0f, 0.0f});
    sim.tick();
    CHECK(shield->position().x == Catch::Approx(10.0f).margin(1e-4));
    CHECK(shield->position().y == Catch::Approx(1.0f).margin(1e-4));
    CHECK(shield->position().z == Catch::Approx(19.0f).margin(1e-4));
    CHECK(shield->orientation().y == Catch::Approx(quarter.y));

    // A bone: its place in the world (model units times the scale), and the
    // offset along its turn
    osc::sim::BoneData bones;
    bones.model_scale = 2.0f;
    osc::sim::BoneInfo muzzle;
    muzzle.local_position = muzzle.world_position = {0.0f, 3.0f, 1.0f};
    muzzle.local_rotation = muzzle.world_rotation = quarter;
    bones.bones.push_back(muzzle);
    unit->set_bone_data(&bones);
    shield->set_parent(unit->entity_id(), 0);
    shield->set_parent_offset({1.0f, 0.0f, 0.0f});
    sim.tick();
    // (0, 6, 2) turned: (2, 6, 0); the offset turned twice: (-1, 0, 0)
    CHECK(shield->position().x == Catch::Approx(11.0f).margin(1e-4));
    CHECK(shield->position().y == Catch::Approx(6.0f).margin(1e-4));
    CHECK(shield->position().z == Catch::Approx(20.0f).margin(1e-4));
    unit->set_bone_data(nullptr);

    // Another entity's bone -1 is its own place (no half height), turned as
    // it is: the shield took the bone's turn, a quarter on a quarter, so
    // (0, 0, 2) is (0, 0, -2)
    shield->clear_parent();
    auto script_owned = std::make_unique<osc::sim::Shield>();
    osc::sim::Shield* script = script_owned.get();
    sim.entity_registry().register_entity(std::move(script_owned));
    script->set_parent(shield->entity_id(), -1);
    script->set_parent_offset({0.0f, 0.0f, 2.0f});
    sim.tick();
    CHECK(script->position().x == Catch::Approx(11.0f).margin(1e-4));
    CHECK(script->position().y == Catch::Approx(6.0f).margin(1e-4));
    CHECK(script->position().z == Catch::Approx(18.0f).margin(1e-4));
}

TEST_CASE("An attached entity's turn is made unit length, as CalculateAttachedTransform's",
          "[sim][attach]") {
    // UAC1401's root bone in its SCM, and its dome entity in retail 3599's /synclog.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    osc::sim::BoneData bones;
    osc::sim::BoneInfo root;
    root.local_rotation = root.world_rotation = {std::bit_cast<osc::f32>(0x33b504f3u), 0.0f, 0.0f,
                                                 std::bit_cast<osc::f32>(0x3f7fffffu)};
    bones.bones.push_back(root);
    auto owned = std::make_unique<Unit>();
    Unit* unit = owned.get();
    unit->set_position({253.5f, 0.0f, 245.5f});
    unit->set_bone_data(&bones);
    sim.entity_registry().register_entity(std::move(owned));
    auto dome_owned = std::make_unique<osc::sim::Shield>();
    osc::sim::Shield* dome = dome_owned.get();
    sim.entity_registry().register_entity(std::move(dome_owned));
    dome->set_parent(unit->entity_id(), 0);
    sim.tick();
    CHECK(std::bit_cast<osc::u32>(dome->orientation().w) == 0x3f800000u);
    CHECK(std::bit_cast<osc::u32>(dome->orientation().x) == 0x33b504f4u);
}

TEST_CASE("A unit's bone -1 is half its height straight up, however it is tilted",
          "[sim][attach]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto owned = std::make_unique<Unit>();
    Unit* unit = owned.get();
    unit->set_position({10.0f, 0.0f, 20.0f});
    unit->set_orientation({0.25881904f, 0.0f, 0.0f, 0.96592583f});
    unit->set_size_y(4.0f);
    sim.entity_registry().register_entity(std::move(owned));
    auto child_owned = std::make_unique<osc::sim::Shield>();
    osc::sim::Shield* child = child_owned.get();
    sim.entity_registry().register_entity(std::move(child_owned));
    child->set_parent(unit->entity_id(), -1);
    sim.tick();
    CHECK(child->position().x == 10.0f);
    CHECK(child->position().y == 2.0f);
    CHECK(child->position().z == 20.0f);
}

namespace {

osc::f32 bits(osc::u32 b) {
    return std::bit_cast<osc::f32>(b);
}

/// Bone `index` of a mesh, its inverse bind as CAniSkel's: offset, then turn (w, x, y, z).
osc::sim::BoneData mesh_bone(size_t index, osc::f32 scale, std::array<osc::u32, 3> at,
                             std::array<osc::u32, 4> turn) {
    osc::sim::BoneData bones;
    bones.model_scale = scale;
    bones.bones.resize(index + 1);
    bones.bones[index].inverse_bind = {
        {bits(at[0]), bits(at[1]), bits(at[2])},
        {bits(turn[1]), bits(turn[2]), bits(turn[3]), bits(turn[0])}};
    return bones;
}

template <typename T>
T* add(SimState& sim, osc::sim::Vector3 at, osc::sim::Quaternion facing = {}) {
    auto owned = std::make_unique<T>();
    T* e = owned.get();
    e->set_position(at);
    e->set_orientation(facing);
    sim.entity_registry().register_entity(std::move(owned));
    return e;
}

} // namespace

TEST_CASE("What hangs on a prop's bone sits as the original game's", "[sim][attach]") {
    // Pine06_Big_GroupA's bone 3 and Cactus01_s1's root in their SCMs; the original game's
    // GetPosition and GetOrientation of each child.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    const osc::sim::BoneData pine = mesh_bone(3, 0.08f, {0xc1c23097u, 0x41e15b03u, 0xb3cfef8au},
                                              {0x3f25f669u, 0x3f25f669u, 0x3e908f7cu, 0x3e908f7cu});
    const osc::sim::BoneData cactus =
        mesh_bone(0, 0.018f, {0x80000000u, 0x80000000u, 0x80000000u},
                  {0x3f3504f3u, 0x3f3504f3u, 0x80000000u, 0x80000000u});
    auto* group = add<osc::sim::Prop>(sim, {702.5f, 11.6523438f, 416.5f},
                                      {0.0f, 0.258819044f, 0.0f, 0.965925813f});
    group->set_bone_data(&pine);
    auto* bare = add<osc::sim::Shield>(sim, {});
    bare->set_parent(group->entity_id(), 3);
    auto* boxed = add<osc::sim::Prop>(sim, {});
    boxed->set_default_collision_shape(
        {osc::sim::CollisionShapeType::BOX, 0.0f, 0.125f, 0.0f, 0.05f, 0.125f, 0.05f});
    boxed->set_parent(group->entity_id(), 3);
    auto* rooted = add<osc::sim::Prop>(sim, {});
    rooted->set_bone_data(&cactus);
    rooted->set_parent(group->entity_id(), 3, 0);
    sim.tick();

    CHECK(bare->position().x == 703.694946f);
    CHECK(bare->position().y == 11.6523438f);
    CHECK(bare->position().z == 419.224274f);
    CHECK(bare->orientation().x == -0.699277401f);
    CHECK(bare->orientation().y == -0.104933947f);
    CHECK(bare->orientation().z == -0.104933947f);
    CHECK(bare->orientation().w == 0.699277401f);
    CHECK(boxed->position().x == 703.658264f);
    CHECK(boxed->position().y == 11.6523438f);
    CHECK(boxed->position().z == 419.343781f);
    CHECK(rooted->position().x == 703.694946f);
    CHECK(rooted->position().z == 419.224274f);
    CHECK(std::bit_cast<osc::u32>(rooted->orientation().x) == 0u);
    CHECK(rooted->orientation().y == -0.148398995f);
    CHECK(std::bit_cast<osc::u32>(rooted->orientation().z) == 0u);
    CHECK(rooted->orientation().w == 0.988927603f);
}

TEST_CASE("A prop hung by its own bone from a unit's sits as the original game's",
          "[sim][attach]") {
    // URL0001's root and Cactus01_Group1's bone 5 in their SCMs; the original game's
    // GetPosition and GetOrientation of the group.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    osc::sim::BoneData acu;
    acu.model_scale = 0.16f;
    osc::sim::BoneInfo root;
    root.local_position = root.world_position = {0.0f, bits(0x410449bau), 0.0f};
    root.local_rotation = root.world_rotation = {bits(0xb4200000u), 0.0f, 0.0f, 1.0f};
    acu.bones.push_back(root);
    const osc::sim::BoneData group_bones =
        mesh_bone(5, 0.018f, {0x3fba0a11u, 0xc16ce3f0u, 0xb29366d2u},
                  {0x3f263cf5u, 0x3f263cf4u, 0xbe8f49d3u, 0xbe8f49d3u});
    auto* unit = add<Unit>(sim, {672.5f, 18.6796875f, 346.5f});
    unit->set_bone_data(&acu);
    auto* group = add<osc::sim::Prop>(sim, {});
    group->set_bone_data(&group_bones);
    group->set_parent(unit->entity_id(), 0, 5);
    sim.tick();

    CHECK(group->position().x == 672.526184f);
    CHECK(group->position().y == 19.7360649f);
    CHECK(group->position().z == 346.5f);
    CHECK(group->orientation().x == 0.649367452f);
    CHECK(group->orientation().y == -0.279860139f);
    CHECK(group->orientation().z == -0.279860079f);
    CHECK(group->orientation().w == 0.64936775f);
}

TEST_CASE("A prop's bone in the world is its mesh's rest bone, as the original game's",
          "[sim][attach]") {
    // Cactus01_Group1's bones 1 and 5 in its SCM; the original game's GetPosition(bone).
    LuaGuard g;
    SimState sim(g.L, nullptr);
    osc::sim::BoneData bones = mesh_bone(5, 0.018f, {0x3fba0a11u, 0xc16ce3f0u, 0xb29366d2u},
                                         {0x3f263cf5u, 0x3f263cf4u, 0xbe8f49d3u, 0xbe8f49d3u});
    bones.bones[1].inverse_bind = {
        {bits(0xc02fa4b2u), bits(0xc09ea6f4u), bits(0xb2a8ea1fu)},
        {bits(0x3f326e66u), bits(0x3df401aeu), bits(0x3df401aeu), bits(0x3f326e64u)}};
    auto* group = add<osc::sim::Prop>(sim, {722.5f, 22.0722656f, 376.5f});
    group->set_bone_data(&bones);

    const osc::sim::Vector3 one = group->bone_world_transform(1).position;
    CHECK(one.x == 722.576233f);
    CHECK(one.y == 22.0722656f);
    CHECK(one.z == 376.43222f);
    const osc::sim::Vector3 five = group->bone_world_transform(5).position;
    CHECK(five.x == 722.28833f);
    CHECK(five.y == 22.0722656f);
    CHECK(five.z == 376.335999f);
}

TEST_CASE("EntityRegistry flat live_ and dense live_by_moho_ survive churn, unread stale pointers, "
          "and post-OnDestroy holds semantics",
          "[lifetime][ids]") {
    osc::sim::EntityRegistry reg;
    reg.init_spatial_grid(128, 128);

    // Null, tombstone sentinel, and non-entity pointers are rejected without dereferencing.
    int not_an_entity = 42;
    CHECK_FALSE(reg.holds(nullptr));
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    CHECK_FALSE(reg.holds(reinterpret_cast<const void*>(uintptr_t{1})));
    CHECK_FALSE(reg.holds(&not_an_entity));

    // Post-OnDestroy invariant: holds() stays true inside the unregister hook and turns false
    // after.
    bool held_inside_hook = false;
    reg.set_unregister_hook([&](osc::sim::Entity& e) { held_inside_hook = reg.holds(&e); });
    auto first = std::make_unique<Unit>();
    first->set_army(0);
    first->set_position({10.0f, 0.0f, 10.0f});
    const void* first_ptr = first.get();
    const osc::sim::EntityId first_id = reg.register_entity(std::move(first));
    REQUIRE(reg.holds(first_ptr));
    REQUIRE(reg.live_id(first_id.moho()) == first_id);

    reg.unregister_entity(first_id);
    CHECK(held_inside_hook);
    CHECK_FALSE(reg.holds(first_ptr));
    CHECK(reg.live_id(first_id.moho()) == osc::sim::EntityId{});
    reg.collect_garbage();
    // Unread-safe lookup on a freed pointer address must not dereference.
    CHECK_FALSE(reg.holds(first_ptr));
    reg.set_unregister_hook({});

    // Churn across multiple families and armies to exercise rehashes and tombstones.
    std::vector<std::pair<osc::sim::EntityId, const void*>> active;
    for (int round = 0; round < 40; ++round) {
        for (int k = 0; k < 20; ++k) {
            std::unique_ptr<osc::sim::Entity> e;
            if (k % 3 == 0) {
                auto u = std::make_unique<Unit>();
                u->set_army(k % 4);
                u->set_position({static_cast<osc::f32>(10 + (k % 8) * 8), 0.0f,
                                 static_cast<osc::f32>(10 + (round % 8) * 8)});
                e = std::move(u);
            } else if (k % 3 == 1) {
                auto p = std::make_unique<osc::sim::Projectile>();
                p->set_army(k % 4);
                e = std::move(p);
            } else {
                e = std::make_unique<osc::sim::Prop>();
            }
            const void* raw = e.get();
            const osc::sim::EntityId id = reg.register_entity(std::move(e));
            active.emplace_back(id, raw);
        }
        for (int k = 0; k < 15 && !active.empty(); ++k) {
            const size_t idx = static_cast<size_t>(round * 3 + k * 5) % active.size();
            const auto [id, raw] = active[idx];
            active.erase(active.begin() + static_cast<std::ptrdiff_t>(idx));
            reg.unregister_entity(id);
            CHECK_FALSE(reg.holds(raw));
            CHECK(reg.live_id(id.moho()) == osc::sim::EntityId{});
        }
        reg.collect_garbage();
        for (const auto& [id, raw] : active) {
            REQUIRE(reg.holds(raw));
            REQUIRE(reg.live_id(id.moho()) == id);
        }
    }

    // Verify zero-alloc army-masked radius iteration and early-out.
    size_t army0_count = 0;
    reg.for_each_unit_in_radius_for_armies(40.0f, 40.0f, 128.0f, osc::u32{1} << 0, false,
                                           [&](const Unit& u) {
                                               CHECK(u.army() == 0);
                                               ++army0_count;
                                               return true;
                                           });
    CHECK(army0_count > 0);
    size_t stopped = 0;
    reg.for_each_unit_in_radius_for_armies(40.0f, 40.0f, 128.0f, ~osc::u32{0}, true,
                                           [&](const Unit&) {
                                               ++stopped;
                                               return false;
                                           });
    CHECK(stopped == 1);
}

TEST_CASE("ProjectilePool keeps pointers stable across slabs and defers reuse until after "
          "collect_garbage release",
          "[lifetime][projectile_pool]") {
    osc::sim::EntityRegistry reg;
    const auto& pool = reg.projectile_pool();
    CHECK(pool.slab_count() == 0);
    CHECK(pool.live_count() == 0);
    CHECK(pool.free_count() == 0);

    // 1. Multi-slab growth (> 2 * kSlabSlots) keeps every raw Projectile* stable & untagged.
    constexpr size_t kTotal = osc::sim::ProjectilePool::kSlabSlots * 2 + 76;
    std::vector<std::pair<osc::sim::EntityId, osc::sim::Projectile*>> live;
    live.reserve(kTotal);
    for (size_t i = 0; i < kTotal; ++i) {
        auto p = reg.create_projectile();
        osc::sim::Projectile* raw = p.get();
        REQUIRE(raw != nullptr);
        CHECK((reinterpret_cast<std::uintptr_t>(raw) & (alignof(osc::sim::Projectile) - 1)) == 0);
        raw->set_army(static_cast<osc::i32>(i % 4));
        raw->damage_amount = static_cast<osc::f32>(i + 1);
        raw->set_position({static_cast<osc::f32>(i), 5.0f, 1.0f});
        const osc::sim::EntityId id = reg.register_entity(std::move(p));
        live.emplace_back(id, raw);
    }
    CHECK(pool.slab_count() == 3);
    CHECK(pool.live_count() == kTotal);
    CHECK(pool.free_count() == 0);
    for (size_t i = 0; i < kTotal; ++i) {
        const auto [id, raw] = live[i];
        REQUIRE(reg.find(id) == raw);
        REQUIRE(reg.holds(raw));
        CHECK(raw->damage_amount == static_cast<osc::f32>(i + 1));
        CHECK(raw->position().x == static_cast<osc::f32>(i));
    }

    // 2. Dropping an unregistered ProjectilePtr returns its slot cleanly to the free list.
    const void* orphan_addr = nullptr;
    {
        auto orphan = reg.create_projectile();
        orphan_addr = orphan.get();
        CHECK(pool.live_count() == kTotal + 1);
    }
    CHECK(pool.live_count() == kTotal);
    CHECK(pool.free_count() == 1);
    {
        auto reused = reg.create_projectile();
        CHECK(reused.get() == orphan_addr);
        CHECK(pool.free_count() == 0);
    }
    CHECK(pool.free_count() == 1);

    // 3. Deferred reuse strictly AFTER collect_garbage's release callback.
    constexpr size_t kBatch = 10;
    std::unordered_set<const void*> freed_addrs;
    std::vector<osc::sim::EntityId> unregistered_ids;
    for (size_t i = 0; i < kBatch; ++i) {
        const auto [id, raw] = live[i];
        freed_addrs.insert(raw);
        unregistered_ids.push_back(id);
        reg.unregister_entity(id);
        CHECK(reg.find(id) == nullptr);
        CHECK_FALSE(reg.holds(raw));
    }
    // Slots remain live in graveyard_ until collect_garbage runs.
    CHECK(pool.live_count() == kTotal);
    CHECK(pool.free_count() == 1);

    size_t released_in_cb = 0;
    bool reused_prematurely = false;
    std::vector<osc::sim::ProjectilePtr> allocated_during_cb;
    reg.collect_garbage([&](osc::sim::Entity& e) {
        ++released_in_cb;
        CHECK_FALSE(e.in_registry());
        // Allocating inside release_script_handle MUST NOT reuse a graveyard slot.
        auto probe = reg.create_projectile();
        if (freed_addrs.count(probe.get()) > 0) reused_prematurely = true;
        allocated_during_cb.push_back(std::move(probe));
    });
    CHECK(released_in_cb == kBatch);
    CHECK_FALSE(reused_prematurely);
    allocated_during_cb.clear();

    // After collect_garbage returns, every graveyard projectile slot is back in free_list_.
    CHECK(pool.live_count() == kTotal - kBatch);
    CHECK(pool.free_count() >= kBatch);
    size_t reused_from_freed = 0;
    std::vector<osc::sim::ProjectilePtr> fresh;
    fresh.reserve(pool.free_count());
    const size_t avail = pool.free_count();
    for (size_t i = 0; i < avail; ++i) {
        auto p = reg.create_projectile();
        if (freed_addrs.count(p.get()) > 0) ++reused_from_freed;
        CHECK(p->entity_id() == osc::sim::EntityId{});
        CHECK_FALSE(p->in_registry());
        CHECK(p->damage_amount == 0.0f);
        fresh.push_back(std::move(p));
    }
    CHECK(reused_from_freed == kBatch);
}

TEST_CASE("Unit hot/cold lazy sidecars and pooled Projectiles round-trip through StateIO",
          "[lifetime][savegame]") {
    // Verify sizeof(Unit) reflects hot/cold splitting (down from 5,312 B -> 4,256 B -> 3,088 B
    // with libstdc++ after Wave 7 Entity/Navigator/Unit cold sidecars and CategoryBits-only
    // categories). MSVC's standard-library members are larger, so its Unit is ~3,232-3,256 B;
    // each budget keeps comfortable headroom (88 B on libstdc++).
#if defined(_MSC_VER)
    CHECK(sizeof(Unit) <= 3344);
#else
    CHECK(sizeof(Unit) <= 3176);
#endif

    LuaGuard g1;
    SimState sim(g1.L, nullptr);
    sim.set_terrain(std::make_unique<osc::map::Terrain>(flat_heightmap(), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    osc::sim::GameSetup setup;
    setup.scenario = "/maps/test/test_scenario.lua";
    setup.seed = 9;
    sim.set_game_setup(setup);

    // Default unit: cold accessors return defaults.
    auto u_def = std::make_unique<Unit>();
    u_def->set_army(0);
    u_def->set_position({12.0f, 0.0f, 12.0f});
    CHECK(u_def->armor_type() == "Default");
    CHECK(u_def->nuke_silo_ammo() == 0);
    CHECK(u_def->tactical_silo_ammo() == 0);
    CHECK(u_def->enhancements().empty());
    CHECK(u_def->build_restriction().empty());
    CHECK(u_def->stats().empty());
    CHECK(u_def->adjacent_unit_ids().empty());
    CHECK(u_def->air_facing().x == 0.0f);
    CHECK(u_def->recoil_impulse().x == 0.0f);
    CHECK_FALSE(u_def->has_economy());
    CHECK(u_def->economy_ro().resource_consumed == 0.0);
    CHECK(u_def->cargo_ids().empty());
    CHECK(u_def->vert_event() == "Top");
    const osc::sim::EntityId def_id = sim.entity_registry().register_entity(std::move(u_def));

    // Fully populated cold-sidecar unit.
    auto u_full = std::make_unique<Unit>();
    u_full->set_army(0);
    u_full->set_position({24.0f, 0.0f, 24.0f});
    u_full->set_target_blip_id(def_id);
    u_full->set_armor_type("Commander");
    u_full->add_category("MOBILE");
    u_full->add_category("TECH3");
    // Lazy UnitEconomy
    u_full->economy().production_mass = 12.5;
    u_full->economy().production_active = true;
    // TransportCold
    u_full->add_cargo(def_id);
    // VertEvent
    u_full->set_vert_event("Hover", nullptr);
    // SiloCold
    {
        auto launcher = std::make_unique<osc::sim::Weapon>();
        launcher->counted_projectile = true;
        launcher->projectile_bp_id = "missile";
        launcher->nuke_weapon = true;
        launcher->max_projectile_storage = 3;
        launcher->blip_lane_mark.entity = def_id;
        launcher->blip_lane_mark.held = true;
        u_full->add_weapon(std::move(launcher));
    }
    u_full->give_nuke_silo_ammo(2);
    u_full->give_tactical_silo_ammo(5);
    REQUIRE(u_full->order_silo_build(true));
    // EnhanceCold
    u_full->add_enhancement("LeftArm", "AdvancedCoolingUpgrade");
    // StructureCold
    for (int i = 0; i < 100; ++i) { // as many as its scripts add and take away
        u_full->add_build_restriction(osc::sim::CategoryExpr::name("NO" + std::to_string(i)));
        u_full->remove_build_restriction(osc::sim::CategoryExpr::name("TECH1"));
    }
    u_full->add_build_restriction(osc::sim::CategoryExpr::name("EXPERIMENTAL"));
    const osc::sim::CategoryExpr restriction = u_full->build_restriction();
    u_full->add_adjacent(def_id);
    u_full->set_raised_platforms(
        {0.0f, 0.0f, 2.0f, 4.0f, 0.0f, 2.0f, 4.0f, 4.0f, 2.0f, 0.0f, 4.0f, 2.0f});
    u_full->set_raised_platform_candidates({def_id});
    osc::sim::TransportLayout layout;
    layout.class_generic_up_to = 2;
    layout.class2_attach_size = 3;
    u_full->set_transport_layout(layout);
    // RareLuaCold
    u_full->set_stat("Kills", 7.5);
    u_full->hide_bone(3);
    u_full->set_unit_state("CustomColdState", true);
    u_full->add_intel("CustomIntel", 42.0f);
    u_full->enable_intel("CustomIntel");
    // AirFlightCold
    u_full->set_air_velocity({3.0f, 0.0f, -2.0f});
    u_full->set_air_facing({1.0f, 0.0f, 0.0f});
    {
        osc::sim::AirCombatRules acr;
        acr.winged = true;
        acr.engage_distance = 65.0f;
        acr.ground_collision_offset = 1.6f;
        u_full->set_air_combat_rules(acr);
    }
    // MotionFxCold
    u_full->set_roll_physics(0.75f, 0.35f);
    u_full->add_recoil_impulse({1.0f, 0.0f, 2.0f});
    const osc::sim::EntityId full_id = sim.entity_registry().register_entity(std::move(u_full));

    // Pooled projectiles.
    std::vector<osc::sim::EntityId> proj_ids;
    for (int i = 0; i < 4; ++i) {
        auto p = sim.entity_registry().create_projectile();
        p->set_army(0);
        p->set_position({10.0f + static_cast<osc::f32>(i), 5.0f, 20.0f});
        p->velocity = {2.0f, 0.5f, -1.0f};
        p->damage_amount = 125.0f + static_cast<osc::f32>(i);
        p->set_lifetime(8.0f, 0);
        proj_ids.push_back(sim.entity_registry().register_entity(std::move(p)));
    }
    REQUIRE(sim.entity_registry().projectile_pool().live_count() == 4);

    std::vector<osc::u8> snap;
    const std::string save_err = osc::sim::save_snapshot(sim, snap);
    INFO(save_err);
    REQUIRE(save_err.empty());

    LuaGuard g2;
    SimState restored(g2.L, nullptr);
    restored.set_terrain(std::make_unique<osc::map::Terrain>(flat_heightmap(), 0.0f, false));
    restored.build_pathfinding_grid();
    restored.add_army("ARMY_1", "ARMY_1");
    restored.set_game_setup(setup);
    const std::string load_err = osc::sim::load_snapshot(restored, snap);
    INFO(load_err);
    REQUIRE(load_err.empty());

    const auto* r_def = dynamic_cast<const Unit*>(restored.entity_registry().find(def_id));
    REQUIRE(r_def != nullptr);
    CHECK(r_def->armor_type() == "Default");
    CHECK(r_def->nuke_silo_ammo() == 0);
    CHECK(r_def->enhancements().empty());
    CHECK(r_def->stats().empty());
    CHECK_FALSE(r_def->has_economy());
    CHECK(r_def->vert_event() == "Top");

    const auto* r_full = dynamic_cast<const Unit*>(restored.entity_registry().find(full_id));
    REQUIRE(r_full != nullptr);
    CHECK(r_full->armor_type() == "Commander");
    CHECK(r_full->has_category("MOBILE"));
    CHECK(r_full->has_category("TECH3"));
    CHECK(r_full->categories().count("TECH3") == 1);
    CHECK(r_full->has_economy());
    CHECK(r_full->economy_ro().production_mass == 12.5);
    CHECK(r_full->economy_ro().production_active);
    CHECK(r_full->cargo_ids() == std::vector<osc::sim::EntityId>{def_id});
    CHECK(r_full->vert_event() == "Hover");
    CHECK(r_full->air_combat_rules().winged);
    CHECK(r_full->air_combat_rules().engage_distance == 65.0f);
    CHECK(r_full->air_combat_rules().ground_collision_offset == 1.6f);
    CHECK(r_full->nuke_silo_ammo() == 2);
    CHECK(r_full->tactical_silo_ammo() == 5);
    CHECK(r_full->silo_build_count(true) == 1);
    CHECK(r_full->has_enhancement("AdvancedCoolingUpgrade"));
    CHECK_FALSE(r_full->build_restriction().empty());
    CHECK(r_full->build_restriction() == restriction);
    CHECK(r_full->build_restriction().matches({"NO0"}));
    CHECK_FALSE(r_full->build_restriction().matches({"NO0", "TECH1"}));
    CHECK(r_full->adjacent_unit_ids().count(def_id) == 1);
    CHECK(r_full->has_raised_platforms());
    CHECK(r_full->raised_platform_candidates() == std::vector<osc::sim::EntityId>{def_id});
    CHECK(r_full->get_stat("Kills") == 7.5);
    CHECK(r_full->is_bone_hidden(3));
    CHECK(r_full->has_unit_state("CustomColdState"));
    CHECK(r_full->is_intel_enabled("CustomIntel"));
    CHECK(r_full->get_intel_radius("CustomIntel") == 42.0f);
    CHECK(r_full->air_dv().x == 3.0f);
    CHECK(r_full->air_dv().z == -2.0f);
    CHECK(r_full->air_facing().x == 1.0f);
    CHECK(r_full->recoil_impulse().x != 0.0f);
    CHECK(r_full->target_blip_id() == def_id);
    REQUIRE(r_full->weapon_count() == 1);
    CHECK(r_full->weapons().front()->blip_lane_mark.entity == def_id);
    CHECK(r_full->weapons().front()->blip_lane_mark.held);

    // Restored projectiles are pool-backed and preserve all fields.
    CHECK(restored.entity_registry().projectile_pool().live_count() == 4);
    for (int i = 0; i < 4; ++i) {
        const auto* rp =
            dynamic_cast<const osc::sim::Projectile*>(restored.entity_registry().find(proj_ids[i]));
        REQUIRE(rp != nullptr);
        CHECK(rp->position().x == 10.0f + static_cast<osc::f32>(i));
        CHECK(rp->velocity.x == 2.0f);
        CHECK(rp->damage_amount == 125.0f + static_cast<osc::f32>(i));
    }
}

TEST_CASE("W7-S2 parallel unit prepass, kinematics, and pure manipulators match forced-serial",
          "[lifetime][pool][wave7]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    // Shared bone skeleton (root, turret yaw, barrel pitch, spinner) for Aim/Rotate/Slide tests.
    osc::sim::BoneData bd;
    bd.bones.resize(4);
    bd.bones[0].name = "root";
    bd.bones[0].parent_index = -1;
    bd.bones[1].name = "yaw";
    bd.bones[1].parent_index = 0;
    bd.bones[1].local_position = {0.0f, 1.0f, 0.0f};
    bd.bones[1].world_position = {0.0f, 1.0f, 0.0f};
    bd.bones[2].name = "pitch";
    bd.bones[2].parent_index = 1;
    bd.bones[2].local_position = {0.0f, 0.5f, 1.0f};
    bd.bones[2].world_position = {0.0f, 1.5f, 1.0f};
    bd.bones[3].name = "spinner";
    bd.bones[3].parent_index = 0;
    bd.bones[3].local_position = {0.0f, 2.0f, 0.0f};
    bd.bones[3].world_position = {0.0f, 2.0f, 0.0f};

    const auto run_sim = [&](bool force_serial) {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_units(force_serial);
        // Sloped heightmap so ground_stance/snap_stance and air track_lift_ground vary spatially.
        std::vector<osc::u16> heights(257 * 257, 1000);
        for (size_t z = 0; z < 257; ++z) {
            for (size_t x = 0; x < 257; ++x) {
                heights[z * 257 + x] = static_cast<osc::u16>(1000 + ((x * 5 + z * 3) % 400));
            }
        }
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 10.0f, true));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        // Props along the path of moving units to exercise prop broadphase/OBB hits & misses.
        for (int i = 0; i < 8; ++i) {
            auto prop = std::make_unique<osc::sim::Prop>();
            prop->set_position({45.0f + static_cast<osc::f32>(i) * 16.0f, 10.0f, 40.0f});
            prop->set_collision_shape(
                {osc::sim::CollisionShapeType::BOX, 0.0f, 1.0f, 0.0f, 1.5f, 1.5f, 1.5f});
            sim.entity_registry().register_entity(std::move(prop));
        }

        // Raised-platform structure.
        {
            auto plat = std::make_unique<Unit>();
            plat->set_army(0);
            plat->set_motion_type("RULEUMT_None");
            plat->set_position({80.0f, 10.0f, 80.0f});
            plat->set_collision_shape(
                {osc::sim::CollisionShapeType::BOX, 0.0f, 1.0f, 0.0f, 6.0f, 2.0f, 6.0f});
            plat->set_raised_platforms(
                {-4.0f, -4.0f, 1.5f, 4.0f, -4.0f, 1.5f, -4.0f, 4.0f, 1.5f, 4.0f, 4.0f, 1.5f});
            sim.entity_registry().register_entity(std::move(plat));
        }

        // 64 active units (> kUnitParallelThreshold = 32): ground coasting, surface-collision,
        // flying aircraft, seabed unit (excluded from deferred manips), plus pure Rotate/Slide/Aim
        // manipulators and an attached child shield on unit 0.
        std::vector<Unit*> units;
        for (int i = 0; i < 64; ++i) {
            auto u = std::make_unique<Unit>();
            u->set_army(i % 2);
            u->set_bone_data(&bd);
            u->set_size_xz(1.5f, 1.5f);
            u->set_size_y(1.2f);
            u->set_max_health(200.0f);
            u->set_health(200.0f);
            u->set_collision_shape(
                {osc::sim::CollisionShapeType::BOX, 0.0f, 0.6f, 0.0f, 1.5f, 1.2f, 1.5f});
            const int row = i / 16;
            const osc::f32 x = 40.0f + static_cast<osc::f32>(i % 16) * 10.0f;
            const osc::f32 z = 40.0f + static_cast<osc::f32>(row) * 18.0f;
            if (i < 16) {
                u->set_motion_type("RULEUMT_Air");
                u->set_layer("Air");
                u->set_air_class(true);
                u->set_max_airspeed(18.0f);
                u->set_position({x, 28.0f, z});
            } else {
                u->set_motion_type(i == 16 ? "RULEUMT_Amphibious" : "RULEUMT_Land");
                u->set_layer(i == 16 ? "Seabed" : "Land");
                u->set_max_speed(4.0f);
                osc::sim::Unit::Drive d{};
                d.max_accel = 3.0f;
                d.max_brake = 2.0f;
                u->set_drive(d);
                u->set_position({x, 12.0f, z});
                u->set_surface_collision(true);
                if (i % 2 == 0) {
                    u->add_impulse({0.25f, 0.0f, 0.1f}, false);
                }
            }

            // Pure manipulators: Rotate + Slide + Aim (non-builder-arm).
            auto rot = std::make_unique<osc::sim::RotateManipulator>();
            rot->set_bone_index(3);
            rot->set_axis({0, 1, 0});
            rot->set_speed(120.0f);
            rot->set_target_speed(120.0f);
            u->add_manipulator(std::move(rot));

            auto slide = std::make_unique<osc::sim::SlideManipulator>();
            slide->set_bone_index(2);
            slide->set_goal(0.0f, 0.25f, 0.5f);
            slide->set_speed(2.0f);
            u->add_manipulator(std::move(slide));

            if (i % 3 == 0) {
                auto aim = std::make_unique<osc::sim::AimManipulator>();
                aim->set_yaw_bone(1);
                aim->set_pitch_bone(2);
                aim->set_firing_arc(-180.0f, 180.0f, 90.0f, -45.0f, 45.0f, 90.0f);
                aim->set_target({120.0f, 15.0f, 120.0f}, 0.1f);
                u->add_manipulator(std::move(aim));
            }

            auto* raw = u.get();
            sim.entity_registry().register_entity(std::move(u));
            units.push_back(raw);
        }

        // Attached child following unit[20]'s spinner bone (verifies on-demand parent flush).
        auto child = std::make_unique<osc::sim::Shield>();
        auto* child_raw = child.get();
        sim.entity_registry().register_entity(std::move(child));
        child_raw->set_parent(units[20]->entity_id(), 3);

        sim.entity_registry().advance_coords();
        std::vector<osc::u32> checksums;
        for (int t = 0; t < 15; ++t) {
            sim.tick();
            checksums.push_back(sim.beat_checksum().total());
        }
        std::vector<osc::u32> pose_bits;
        for (Unit* u : units) {
            const auto wp = u->bone_world_position(2);
            pose_bits.push_back(std::bit_cast<osc::u32>(wp.x));
            pose_bits.push_back(std::bit_cast<osc::u32>(wp.y));
            pose_bits.push_back(std::bit_cast<osc::u32>(wp.z));
        }
        const auto cp = child_raw->position();
        pose_bits.push_back(std::bit_cast<osc::u32>(cp.x));
        pose_bits.push_back(std::bit_cast<osc::u32>(cp.y));
        pose_bits.push_back(std::bit_cast<osc::u32>(cp.z));
        return std::tuple{std::move(checksums), std::move(pose_bits)};
    };

    const auto [s_csums, s_poses] = run_sim(true);
    const auto [p_csums, p_poses] = run_sim(false);
    CHECK(p_csums == s_csums);
    CHECK(p_poses == s_poses);
}

TEST_CASE("Wave 9: deferred Thrust/Slaver/Seabed manipulators and interleaved shields match "
          "serial bit-for-bit",
          "[sim][parallel][manipulators]") {
    osc::sim::BoneData bd;
    bd.model_scale = 1.0f;
    bd.bones.resize(4);
    bd.bones[0].name = "root";
    bd.bones[0].parent_index = -1;
    bd.bones[1].name = "yaw";
    bd.bones[1].parent_index = 0;
    bd.bones[1].local_position = {0.0f, 1.0f, 0.0f};
    bd.bones[1].world_position = {0.0f, 1.0f, 0.0f};
    bd.bones[2].name = "pitch";
    bd.bones[2].parent_index = 1;
    bd.bones[2].local_position = {0.0f, 0.5f, 1.0f};
    bd.bones[2].world_position = {0.0f, 1.5f, 1.0f};
    bd.bones[3].name = "thruster";
    bd.bones[3].parent_index = 0;
    bd.bones[3].local_position = {0.0f, 0.2f, -1.0f};
    bd.bones[3].world_position = {0.0f, 0.2f, -1.0f};

    const auto run_sim = [&](bool force_serial) {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_units(force_serial);
        std::vector<osc::u16> heights(129 * 129, 1000);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 10.0f, true));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        std::vector<Unit*> units;
        std::vector<osc::sim::Shield*> shields;
        for (int i = 0; i < 48; ++i) {
            auto u = std::make_unique<Unit>();
            u->set_army(0);
            u->set_bone_data(&bd);
            u->set_size_xz(1.5f, 1.5f);
            u->set_size_y(1.2f);
            u->set_max_health(200.0f);
            u->set_health(200.0f);
            const osc::f32 x = 20.0f + static_cast<osc::f32>(i % 12) * 8.0f;
            const int row = i / 12;
            const osc::f32 z = 20.0f + static_cast<osc::f32>(row) * 8.0f;
            if (i % 4 == 0) {
                u->set_motion_type("RULEUMT_Air");
                u->set_layer("Air");
                u->set_air_class(true);
                u->set_max_airspeed(16.0f);
                u->set_position({x, 22.0f, z});
                auto thr = std::make_unique<osc::sim::ThrustManipulator>();
                thr->set_bone_index(3);
                thr->set_rest({0.0f, 0.0f, 1.0f});
                u->add_manipulator(std::move(thr));
                CHECK(u->can_defer_pure_manipulators());
            } else if (i % 4 == 1) {
                u->set_motion_type("RULEUMT_Land");
                u->set_layer("Land");
                u->set_position({x, 10.0f, z});
                auto rot = std::make_unique<osc::sim::RotateManipulator>();
                rot->set_bone_index(1);
                rot->set_axis({0, 1, 0});
                rot->set_speed(90.0f);
                rot->set_target_speed(90.0f);
                u->add_manipulator(std::move(rot));
                auto slv = std::make_unique<osc::sim::SlaverManipulator>();
                slv->set_master_bone(1);
                slv->set_slave_bone(3);
                slv->set_max_rate(180.0f);
                u->add_manipulator(std::move(slv));
                CHECK(u->can_defer_pure_manipulators());
            } else if (i % 4 == 2) {
                u->set_motion_type("RULEUMT_Amphibious");
                u->set_layer("Seabed");
                u->set_position({x, 8.0f, z});
                auto aim = std::make_unique<osc::sim::AimManipulator>();
                aim->set_yaw_bone(1);
                aim->set_pitch_bone(2);
                aim->set_firing_arc(-180.0f, 180.0f, 90.0f, -45.0f, 45.0f, 90.0f);
                aim->set_target({100.0f, 12.0f, 100.0f}, 0.1f);
                u->add_manipulator(std::move(aim));
                CHECK(u->can_defer_pure_manipulators());
                CHECK_FALSE(u->bone_affected_by_manipulators(0));
                CHECK(u->bone_affected_by_manipulators(1));
                CHECK(u->bone_affected_by_manipulators(2));
            } else {
                u->set_motion_type("RULEUMT_Land");
                u->set_layer("Land");
                u->set_position({x, 10.0f, z});
                auto aim = std::make_unique<osc::sim::AimManipulator>();
                aim->set_yaw_bone(1);
                aim->set_pitch_bone(2);
                aim->set_firing_arc(-180.0f, 180.0f, 120.0f, -45.0f, 45.0f, 120.0f);
                aim->set_target({90.0f, 14.0f, 90.0f}, 0.1f);
                u->add_manipulator(std::move(aim));
                CHECK(u->can_defer_pure_manipulators());
            }
            Unit* raw = u.get();
            sim.entity_registry().register_entity(std::move(u));
            units.push_back(raw);

            // Interleave shields right after each unit: bone 0 (unaffected by Aim) and bone 3
            // (affected by Thrust/Slaver, exercising on-demand flush).
            auto sh = std::make_unique<osc::sim::Shield>();
            osc::sim::Shield* sh_raw = sh.get();
            sim.entity_registry().register_entity(std::move(sh));
            sh_raw->set_parent(raw->entity_id(), (i % 2 == 0) ? 0 : 3);
            shields.push_back(sh_raw);
        }

        sim.entity_registry().advance_coords();
        std::vector<osc::u32> csums;
        for (int t = 0; t < 15; ++t) {
            sim.tick();
            csums.push_back(sim.beat_checksum().total());
        }
        std::vector<osc::u32> bits_out;
        for (Unit* u : units) {
            for (int b : {0, 2, 3}) {
                const auto wp = u->bone_world_position(b);
                bits_out.push_back(std::bit_cast<osc::u32>(wp.x));
                bits_out.push_back(std::bit_cast<osc::u32>(wp.y));
                bits_out.push_back(std::bit_cast<osc::u32>(wp.z));
            }
        }
        for (osc::sim::Shield* s : shields) {
            const auto sp = s->position();
            bits_out.push_back(std::bit_cast<osc::u32>(sp.x));
            bits_out.push_back(std::bit_cast<osc::u32>(sp.y));
            bits_out.push_back(std::bit_cast<osc::u32>(sp.z));
        }
        return std::tuple{std::move(csums), std::move(bits_out)};
    };

    const auto [s_csums, s_bits] = run_sim(true);
    const auto [p_csums, p_bits] = run_sim(false);
    CHECK(p_csums == s_csums);
    CHECK(p_bits == s_bits);
}

TEST_CASE("The target world's epoch counts every seabed unit posed, on the pool or not",
          "[sim][parallel][manipulators]") {
    osc::sim::BoneData bd;
    bd.bones.resize(1);
    bd.bones[0].parent_index = -1;
    const auto epoch_after = [&](bool force_serial) {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_units(force_serial);
        std::vector<osc::u16> heights(129 * 129, 1000);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 10.0f, true));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        for (int i = 0; i < 512; ++i) {
            const int row = i / 32;
            auto u = std::make_unique<Unit>();
            u->set_army(0);
            u->set_bone_data(&bd);
            u->set_max_health(200.0f);
            u->set_health(200.0f);
            u->set_motion_type("RULEUMT_Amphibious");
            u->set_layer("Seabed");
            u->set_position({4.0f + static_cast<osc::f32>(i % 32) * 3.5f, 7.8125f,
                             4.0f + static_cast<osc::f32>(row) * 7.0f});
            auto turn = std::make_unique<osc::sim::RotateManipulator>();
            turn->set_bone_index(0);
            turn->set_axis({0, 1, 0});
            turn->set_speed(90.0f);
            turn->set_target_speed(90.0f);
            u->add_manipulator(std::move(turn));
            sim.entity_registry().register_entity(std::move(u));
        }
        for (int t = 0; t < 60; ++t) {
            sim.tick();
        }
        return sim.target_world_epoch();
    };
    const osc::u64 serial = epoch_after(true);
    CHECK(serial > 512 * 60);
    CHECK(epoch_after(false) == serial);
}

TEST_CASE("Wave 9: stationary mobile fast path settles cleanly and exits on slaved weapon or "
          "impulse",
          "[sim][unit]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    std::vector<osc::u16> heights(65 * 65, 1000);
    osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 2.0f, true));
    sim.build_pathfinding_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");

    auto owned = std::make_unique<Unit>();
    Unit* u = owned.get();
    u->set_army(0);
    u->set_motion_type("RULEUMT_Land");
    u->set_layer("Land");
    u->set_max_speed(3.0f);
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    u->set_position({20.0f, 7.8125f, 20.0f});
    // Default StagingRules must not allocate air_flight_ or block the stationary fast path.
    u->set_staging_rules(osc::sim::StagingRules{});
    auto w = std::make_unique<osc::sim::Weapon>();
    w->slaved_to_body = true;
    w->slaved_arc_range = 10.0f;
    w->max_range = 30.0f;
    osc::sim::Weapon* w_raw = w.get();
    u->add_weapon(std::move(w));
    sim.entity_registry().register_entity(std::move(owned));

    // Tick 1 settles initial surface_collision_ = true; afterwards unit enters stationary fast
    // path.
    sim.tick();
    sim.tick();
    CHECK(u->is_stationary_step_fast_path());

    // Acquiring a target on a slaved weapon immediately exits the stationary fast path.
    w_raw->ground_target = {40.0f, 7.8125f, 20.0f};
    w_raw->has_ground_target = true;
    CHECK_FALSE(u->is_stationary_step_fast_path());
    w_raw->has_ground_target = false;
    CHECK(u->is_stationary_step_fast_path());

    // An impulse also immediately exits the stationary fast path.
    u->add_impulse({0.5f, 0.0f, 0.0f}, false);
    CHECK_FALSE(u->is_stationary_step_fast_path());
}

TEST_CASE("Each walk keeps its live entities, in order, after removals of one kind or another",
          "[entity][lifetime]") {
    using Ids = std::vector<osc::sim::EntityId>;
    osc::sim::EntityRegistry reg;
    Ids units;
    Ids props;
    Ids shots;
    for (int i = 0; i < 3; ++i) {
        units.push_back(reg.register_entity(std::make_unique<Unit>()));
        props.push_back(reg.register_entity(std::make_unique<osc::sim::Prop>()));
        shots.push_back(reg.register_entity(std::make_unique<osc::sim::Projectile>()));
    }
    const auto seen = [](Ids& out) {
        return [&out](const osc::sim::Entity& e) { out.push_back(e.entity_id()); };
    };
    const auto check = [&] {
        Ids walked_units;
        Ids walked_props;
        Ids walked_others;
        Ids walked_all;
        reg.for_each_unit(seen(walked_units));
        reg.for_each_prop(seen(walked_props));
        reg.for_each_non_prop(seen(walked_others));
        reg.for_each(seen(walked_all));
        CHECK(walked_units == units);
        CHECK(walked_props == props);
        CHECK(walked_others.size() == units.size() + shots.size());
        CHECK(walked_all.size() == units.size() + props.size() + shots.size());
        CHECK(reg.unit_places() == units.size());
    };
    for (Ids* kind : {&shots, &props, &units, &shots}) {
        reg.unregister_entity((*kind)[1]);
        kind->erase(kind->begin() + 1);
        reg.collect_garbage();
        check();
    }
}
