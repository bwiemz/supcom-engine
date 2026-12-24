#include <catch2/catch_test_macros.hpp>

#include "core/profiler.hpp"
#include "core/test_status.hpp"
#include "core/worker_pool.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <bit>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace osc;
using namespace osc::sim;

namespace {

constexpr i32 kYaw = 1;
constexpr i32 kPitch = 2;
constexpr i32 kSpinner = 3;

BoneData turret_bones() {
    BoneData bd;
    bd.bones.resize(4);
    const auto put = [&](i32 at, const char* name, i32 parent, const Vector3& local,
                         const Vector3& world) {
        BoneInfo& bone = bd.bones[static_cast<size_t>(at)];
        bone.name = name;
        bone.parent_index = parent;
        bone.local_position = local;
        bone.world_position = world;
        bd.name_to_index[name] = at;
    };
    put(0, "root", -1, {}, {});
    put(kYaw, "yaw", 0, {0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
    put(kPitch, "pitch", kYaw, {0.0f, 0.5f, 1.0f}, {0.0f, 1.5f, 1.0f});
    put(kSpinner, "spinner", 0, {0.0f, 2.0f, 0.0f}, {0.0f, 2.0f, 0.0f});
    return bd;
}

struct Scene {
    BoneData bones = turret_bones();
    lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};
    std::vector<EntityId> units;

    explicit Scene(bool serial) {
        lua::register_moho_bindings(lua, sim);
        lua::register_sim_bindings(lua, sim);
        sim.set_force_serial_units(serial);
        sim.set_force_serial_projectiles(serial);
        sim.set_terrain(std::make_unique<map::Terrain>(
            map::Heightmap(256, 256, 1.0f / 128.0f, std::vector<u16>(257 * 257, 1280)), 0.0f,
            false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
    }

    EntityRegistry& registry() { return sim.entity_registry(); }

    Unit& add_turret() {
        const auto n = static_cast<i32>(units.size());
        const i32 row = n / 16;
        auto made = std::make_unique<Unit>();
        made->set_army(n % 2);
        made->set_motion_type("RULEUMT_None");
        made->set_layer("Land");
        made->set_bone_data(&bones);
        made->set_size_xz(2.0f, 2.0f);
        made->set_size_y(3.0f);
        made->set_collision_shape({CollisionShapeType::BOX, 0.0f, 1.5f, 0.0f, 1.0f, 1.5f, 1.0f});
        made->set_max_health(100.0f);
        made->set_health(100.0f);
        made->set_position(
            {40.0f + static_cast<f32>(n % 16) * 8.0f, 10.0f, 40.0f + static_cast<f32>(row) * 8.0f});
        auto gun = std::make_unique<Weapon>();
        gun->weapon_index = 0;
        gun->max_range = 60.0f;
        gun->dummy = true;
        made->add_weapon(std::move(gun));

        auto spin = std::make_unique<RotateManipulator>();
        spin->set_bone_index(kSpinner);
        spin->set_axis({0.0f, 1.0f, 0.0f});
        spin->set_speed(50.0f + static_cast<f32>(n));
        made->add_manipulator(std::move(spin));
        auto aim = std::make_unique<AimManipulator>();
        aim->set_yaw_bone(kYaw);
        aim->set_pitch_bone(kPitch);
        aim->set_firing_arc(-180.0f, 180.0f, 40.0f, -45.0f, 45.0f, 40.0f);
        aim->set_target({n % 3 == 0 ? 220.0f : 20.0f, 11.0f, n % 5 < 2 ? 20.0f : 120.0f}, 0.1f);
        made->add_manipulator(std::move(aim));

        Unit& unit = *made;
        units.push_back(registry().register_entity(std::move(made)));
        return unit;
    }

    Entity& add_beam(const Unit& launcher, u32 check_interval) {
        auto made = std::make_unique<Entity>();
        made->set_collision_beam(true);
        made->set_beam_enabled(true);
        made->set_beam_launcher_id(launcher.entity_id());
        made->beam_setup().muzzle_bone = kPitch;
        made->beam_setup().check_interval = check_interval;
        made->beam_setup().length = 60.0f;
        Entity& beam = *made;
        registry().register_entity(std::move(made));
        return beam;
    }

    Projectile& add_shot(const Vector3& at, const Vector3& velocity) {
        auto made = std::make_unique<Projectile>();
        made->set_army(0);
        made->set_position(at);
        made->velocity = velocity;
        Projectile& shot = *made;
        registry().register_entity(std::move(made));
        return shot;
    }

    void give_script(Entity& e, const char* name, i32 n) {
        lua_State* L = lua.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &e);
        lua_rawset(L, -3);
        lua_pushstring(L, "n");
        lua_pushnumber(L, n);
        lua_rawset(L, -3);
        lua_pushstring(L, name);
        lua_rawget(L, LUA_GLOBALSINDEX);
        lua_setmetatable(L, -2);
        lua_pushstring(L, (std::string(name) + "s").c_str());
        lua_rawget(L, LUA_GLOBALSINDEX);
        lua_pushvalue(L, -2);
        lua_rawseti(L, -2, n);
        lua_pop(L, 1);
        e.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    std::string global(const char* name) {
        lua_getglobal(lua.raw(), name);
        const char* s = lua_tostring(lua.raw(), -1);
        std::string value = s ? s : "";
        lua_pop(lua.raw(), 1);
        return value;
    }

    u64 tick() {
        auto& profiler = Profiler::instance();
        const auto batches = [&] {
            for (u32 i = 0; i < profiler.zone_count(); ++i) {
                const ProfileZoneStats& zone = profiler.zone_stats()[i];
                if (std::strcmp(zone.name, "Sim::entities_manips_par") == 0) {
                    return zone.total_calls;
                }
            }
            return u64{0};
        };
        const bool was = profiler.enabled();
        profiler.set_enabled(true);
        const u64 before = batches();
        profiler.begin_frame();
        sim.tick();
        profiler.end_frame();
        profiler.set_enabled(was);
        return batches() - before;
    }

    std::vector<u32> state() {
        std::vector<u32> out{sim.beat_checksum().total()};
        const auto put = [&](f32 v) { out.push_back(std::bit_cast<u32>(v)); };
        for (const EntityId id : units) {
            const Entity* e = registry().find(id);
            if (!e) {
                out.push_back(0);
                continue;
            }
            const auto& unit = static_cast<const Unit&>(*e);
            put(unit.health());
            for (i32 bone = 0; bone < 4; ++bone) {
                const BonePose at = unit.bone_world_transform(bone);
                for (const f32 v : {at.position.x, at.position.y, at.position.z, at.rotation.x,
                                    at.rotation.y, at.rotation.z, at.rotation.w}) {
                    put(v);
                }
            }
        }
        return out;
    }
};

struct Setup {
    Setup() {
        WorkerPool::instance().set_enabled(true);
        test_status::reset();
        test_status::set_count_lua_failures(true);
    }
    ~Setup() {
        test_status::set_count_lua_failures(false);
        test_status::reset();
    }
};

} // namespace

TEST_CASE("Units' manipulators tick in one parallel batch across the beams and shots in the walk",
          "[sim][parallel][manipulators]") {
    const Setup setup;
    for (const bool beams : {true, false}) {
        INFO((beams ? "beams" : "shots"));
        Scene scene(false);
        for (i32 i = 0; i < 64; ++i) {
            const Unit& unit = scene.add_turret();
            if (i % 8 != 7) {
                continue;
            }
            if (beams) {
                scene.add_beam(unit, 0);
            } else {
                scene.add_shot({40.0f + static_cast<f32>(i), 60.0f, 40.0f}, {0.0f, 0.0f, 5.0f});
            }
        }
        scene.registry().advance_coords();
        for (i32 t = 0; t < 5; ++t) {
            CHECK(scene.tick() == 1);
        }
    }
}

TEST_CASE("Beams and shots whose scripts reach units waiting for the batch leave what they do "
          "without the pool",
          "[sim][parallel][manipulators]") {
    const Setup setup;
    const char* scripts = R"(
        heard, hits, shot_hits, deaths = '', 0, 0, 0
        turrets, beams, shots = {}, {}, {}
        local function say(...)
            for _, v in ipairs(arg) do heard = heard .. ' ' .. tostring(v) end
        end
        local function say_bone(unit, bone)
            local at = unit:GetPosition(bone)
            local x, y, z = unit:GetBoneDirection(bone)
            say(string.format('%.9g %.9g %.9g %.9g %.9g %.9g', at[1], at[2], at[3], x, y, z))
        end
        local function class(methods, base)
            methods.__index = function(_, key)
                local own = rawget(methods, key)
                if own ~= nil then return own end
                return base[key] or moho.entity_methods[key]
            end
            return methods
        end
        local function strike(by, unit)
            say_bone(unit, 'pitch')
            local other = turrets[math.mod(unit.n * 7 + by.n, 96)]
            if other and not other.dead then
                if math.mod(hits, 5) == 0 then other:SetStunned(0.3) end
                if math.mod(hits, 7) == 0 then other:SetOrientation({0, 0.6, 0, 0.8}, true) end
                say_bone(other, 'spinner')
            end
            Damage(by, unit, 20, 'Normal')
        end
        turret = class({
            OnCollisionCheck = function() return true end,
            OnCollisionCheckWeapon = function() return true end,
            OnDamage = function(self, instigator, amount)
                self:AdjustHealth(self, -amount)
                if self:GetHealth() <= 0 and not self.dead then
                    self.dead = true
                    self:Kill()
                end
            end,
            OnKilled = function(self)
                deaths = deaths + 1
                say_bone(self, 'spinner')
                self:Destroy()
            end,
            OnDestroy = function(self) say('gone', self.n) end,
        }, moho.unit_methods)
        beam = class({
            OnImpact = function(self, type, target)
                if type == 'Unit' and not target.dead then
                    hits = hits + 1
                    strike(self, target)
                end
            end,
        }, moho.entity_methods)
        shot = class({
            OnImpact = function(self, type, target)
                if type == 'Unit' and not target.dead then
                    shot_hits = shot_hits + 1
                    strike(self, target)
                end
                self:Destroy()
            end,
        }, moho.projectile_methods)
    )";

    struct Run {
        std::vector<std::vector<u32>> states;
        std::string heard, hits, shot_hits, deaths;
        u64 batches = 0;
    };
    const auto play = [&](bool serial) {
        Scene scene(serial);
        REQUIRE(scene.lua.do_string(scripts).ok());
        i32 beams = 0;
        i32 shots = 0;
        for (i32 i = 0; i < 96; ++i) {
            Unit& unit = scene.add_turret();
            scene.give_script(unit, "turret", i);
            if (i % 4 == 3) {
                Entity& beam = scene.add_beam(unit, static_cast<u32>(i % 3) * 2);
                scene.give_script(beam, "beam", beams++);
            }
            if (i % 2 == 0) {
                const Vector3 over{40.0f + static_cast<f32>(i % 16) * 8.0f, 30.0f,
                                   20.0f + static_cast<f32>(i % 7)};
                Projectile& shot = scene.add_shot(over, {0.0f, -4.0f, 12.0f});
                shot.ballistic_accel = -1.0f;
                scene.give_script(shot, "shot", shots++);
                if (i % 4 == 0) {
                    shot.tracking = true;
                    shot.turn_rate = 90.0f;
                    shot.velocity_align = true;
                    shot.target_entity_id = scene.units[static_cast<size_t>(i / 2)];
                    shot.target_point = 0;
                }
            }
        }
        scene.bones.target_bones = {kPitch};
        scene.registry().advance_coords();
        Run run;
        for (i32 t = 0; t < 60; ++t) {
            run.batches += scene.tick();
            run.states.push_back(scene.state());
        }
        run.heard = scene.global("heard");
        run.hits = scene.global("hits");
        run.shot_hits = scene.global("shot_hits");
        run.deaths = scene.global("deaths");
        return run;
    };

    const Run serial = play(true);
    const Run pooled = play(false);
    INFO("beam hits " << serial.hits << ", shot hits " << serial.shot_hits << ", deaths "
                      << serial.deaths << ", batches " << pooled.batches);
    CHECK(test_status::failure_count() == 0);
    CHECK(std::stoi(serial.hits) > 50);
    CHECK(std::stoi(serial.shot_hits) > 10);
    CHECK(std::stoi(serial.deaths) > 5);
    CHECK(serial.batches == 0);
    CHECK(pooled.batches > 30);
    CHECK(pooled.heard == serial.heard);
    for (size_t t = 0; t < serial.states.size(); ++t) {
        INFO("tick " << t);
        CHECK(pooled.states[t] == serial.states[t]);
    }
}
