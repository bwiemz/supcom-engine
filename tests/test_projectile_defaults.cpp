// A projectile blueprint's Physics spreads a .bp leaves out read as Moho's
// RProjectileBlueprintPhysics defaults (faf-re): FAF's cruise missiles add
// MaxSpeedRange to MaxSpeed as they are made.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/blueprint_bindings.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/projectile.hpp"
#include "sim/projectile_script.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <array>
#include <bit>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

TEST_CASE("A projectile's omitted Physics spreads read as Moho's defaults", "[blueprints]") {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    state.set_blueprint_store(&store);
    osc::lua::register_blueprint_store_bindings(state);
    auto r = state.do_string(R"(
        -- TIFMissileCruise01: a MaxSpeed, no MaxSpeedRange.
        local cruise = {BlueprintId = 'cruise', Physics = {MaxSpeed = 12, TurnRateRange = 4}}
        RegisterProjectileBlueprint(cruise)
        local p = cruise.Physics
        assert(p.MaxSpeedRange == 0, 'MaxSpeedRange ' .. tostring(p.MaxSpeedRange))
        assert(p.MaxSpeed + p.MaxSpeedRange == 12, 'as FAF adds them')
        assert(p.DirectionXRange == 1.5 and p.DirectionZRange == 1.5 and p.DirectionYRange == 0,
               'direction spreads')
        assert(p.TurnRateRange == 4, 'its own spread lost')
        assert(p.Acceleration == 0 and p.Lifetime == 15, 'the rest of its physics')
        -- One with no Physics at all gets them too.
        local bare = {BlueprintId = 'bare'}
        RegisterProjectileBlueprint(bare)
        assert(bare.Physics and bare.Physics.LifetimeRange == 0, 'no Physics')
    )");
    INFO((r.ok() ? std::string() : r.error().message));
    CHECK(r.ok());
}

TEST_CASE("A projectile takes its blueprint's CollideSurface and CollideEntity", "[blueprints]") {
    // Moho's Projectile sets mCollideSurface and mDoCollision from them as
    // it is made: FAF's UEF build beams end on dummy projectiles made inside
    // the unit being built, which hit nothing.
    osc::lua::LuaState state;
    REQUIRE(state
                .do_string(R"(
        __blueprints = {
            dummy = {Physics = {CollideEntity = false, CollideSurface = false}},
            shell = {Physics = {MaxSpeed = 30}},
        }
    )")
                .ok());
    osc::sim::Projectile dummy;
    dummy.set_blueprint_id("dummy");
    (void)dummy.apply_blueprint_physics(state.raw());
    CHECK_FALSE(dummy.collide_entity);
    CHECK_FALSE(dummy.collide_surface);
    osc::sim::Projectile shell;
    shell.set_blueprint_id("shell");
    (void)shell.apply_blueprint_physics(state.raw());
    CHECK(shell.collide_entity);
    CHECK(shell.collide_surface);
}

TEST_CASE("A projectile the camera follows tells it, with what made it", "[blueprints]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::register_sim_bindings(lua, sim);
    osc::lua::register_moho_bindings(lua, sim);
    REQUIRE(lua.do_string(R"(
        __blueprints = {
            nuke = {Display = {CameraFollowsProjectile = true, CameraFollowTimeout = 5}},
            bomb = {Display = {CameraFollowsProjectile = true}},
            shell = {Display = {}},
        }
    )")
                .ok());
    auto launcher = std::make_unique<osc::sim::Entity>();
    const osc::sim::EntityId launcher_id =
        sim.entity_registry().register_entity(std::move(launcher));
    const auto launch = [&](const char* bp) {
        auto p = std::make_unique<osc::sim::Projectile>();
        p->set_blueprint_id(bp);
        p->launcher_id = launcher_id;
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(p));
        osc::sim::create_projectile_object(
            lua.raw(), *static_cast<osc::sim::Projectile*>(sim.entity_registry().find(id)), false,
            true);
        return id;
    };

    const osc::sim::EntityId nuke = launch("nuke");
    lua_setglobal(lua.raw(), "nuke");
    lua_settop(lua.raw(), 0);
    launch("shell");
    lua_settop(lua.raw(), 0);
    const osc::sim::EntityId bomb = launch("bomb");
    lua_settop(lua.raw(), 0);
    REQUIRE(lua.do_string("moho.projectile_methods.CreateChildProjectile(nuke, 'bomb')").ok());

    const auto& follows = sim.camera_follow_events();
    REQUIRE(follows.size() == 3);
    CHECK(follows[0].source == launcher_id);
    CHECK(follows[0].projectile == nuke);
    CHECK(follows[0].timeout == 5.0f);
    CHECK(follows[1].projectile == bomb);
    CHECK(follows[1].timeout == 1.0f);
    CHECK(follows[2].source == nuke);
}

TEST_CASE("A projectile leads its target unless its blueprint says not", "[blueprints]") {
    osc::lua::LuaState state;
    REQUIRE(state
                .do_string(R"(
        __blueprints = {
            torpedo = {Physics = {TrackTarget = true, MaxSpeed = 5}},
            dart = {Physics = {TrackTarget = true, MaxSpeed = 30, LeadTarget = false}},
        }
    )")
                .ok());
    osc::sim::Projectile torpedo;
    torpedo.set_blueprint_id("torpedo");
    (void)torpedo.apply_blueprint_physics(state.raw());
    CHECK(torpedo.lead_target);
    osc::sim::Projectile dart;
    dart.set_blueprint_id("dart");
    (void)dart.apply_blueprint_physics(state.raw());
    CHECK_FALSE(dart.lead_target);
}

TEST_CASE("A projectile a script makes lives Moho's 15 seconds unless its blueprint says",
          "[blueprints]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::register_sim_bindings(lua, sim);
    osc::lua::register_moho_bindings(lua, sim);
    REQUIRE(lua.do_string(R"(
        __blueprints = {
            shell = {Physics = {}},
            timed = {Physics = {Lifetime = 3}},
            typo = {Physics = {LifeTime = 30}},
        }
    )")
                .ok());
    lua_State* L = lua.raw();
    auto parent = std::make_unique<osc::sim::Projectile>();
    parent->set_blueprint_id("shell");
    const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(parent));
    osc::sim::create_projectile_object(
        L, *static_cast<osc::sim::Projectile*>(sim.entity_registry().find(id)), false, true);
    lua_setglobal(L, "parent");
    lua_settop(L, 0);
    const auto lifetime = [&](const std::string& bp) {
        REQUIRE(lua.do_string("child = moho.projectile_methods.CreateChildProjectile(parent, '" +
                              bp + "')")
                    .ok());
        lua_getglobal(L, "child");
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        const auto* child = static_cast<const osc::sim::Projectile*>(lua_touserdata(L, -1));
        lua_settop(L, 0);
        REQUIRE(child);
        return child->lifetime_end;
    };
    CHECK(lifetime("shell") == 150);
    CHECK(lifetime("timed") == 30);
    CHECK(lifetime("typo") == 150);
}

TEST_CASE("A projectile stays upright if its blueprint says StayUpright", "[blueprints]") {
    osc::lua::LuaState state;
    REQUIRE(state
                .do_string(R"(
        __blueprints = {
            upright = {Physics = {StayUpright = true, VelocityAlign = false}},
            tumbling = {Physics = {VelocityAlign = false}},
        }
    )")
                .ok());
    osc::sim::EntityRegistry registry;
    const auto spin = [&](const char* bp) {
        auto made = std::make_unique<osc::sim::Projectile>();
        made->set_blueprint_id(bp);
        (void)made->apply_blueprint_physics(state.raw());
        made->collide_surface = false;
        made->collide_entity = false;
        made->set_lifetime(100.0f, 0);
        made->angular_velocity = {3, 4, 0};
        auto* p = static_cast<osc::sim::Projectile*>(
            registry.find(registry.register_entity(std::move(made))));
        for (int tick = 0; tick < 5; ++tick) {
            p->update(0.1, registry, nullptr);
            registry.advance_coords();
        }
        return p->orientation();
    };
    const osc::sim::Quaternion upright = spin("upright");
    CHECK(osc::sim::quat_rotate(upright, {0, 1, 0}).y == Catch::Approx(1.0f).margin(1e-5));
    const osc::sim::Vector3 ahead = osc::sim::forward_of(upright);
    CHECK(ahead.y == Catch::Approx(0.0f).margin(1e-5));
    CHECK(ahead.z == Catch::Approx(std::cos(2.5f)).margin(1e-4));
    const osc::sim::Quaternion tumbling = spin("tumbling");
    CHECK(osc::sim::quat_rotate(tumbling, {0, 1, 0}).y < 0.5f);
}

TEST_CASE("A projectile draws its spin and spreads as Moho's Projectile, whatever its ranges",
          "[blueprints]") {
    osc::lua::LuaState state;
    REQUIRE(state
                .do_string(R"(
        __blueprints = {flash = {Physics = {RotationalVelocity = 50, StayUpright = true}}}
    )")
                .ok());
    osc::sim::SimRandom rng;
    rng.set_mt19937(true);
    rng.seed(7);
    osc::sim::Projectile made;
    made.set_blueprint_id("flash");
    (void)made.apply_blueprint_physics(state.raw(), &rng);
    CHECK(std::bit_cast<osc::u32>(made.angular_velocity.x) == 0x3f3b744au);
    CHECK(std::bit_cast<osc::u32>(made.angular_velocity.y) == 0xbef27585u);
    CHECK(std::bit_cast<osc::u32>(made.angular_velocity.z) == 0xbd08894eu);
    CHECK(rng.words_drawn() == 15);
    CHECK(rng.next_u32() == 1801189930u);
}

TEST_CASE("Spinning projectiles turn about the axes the original game's draws give them",
          "[blueprints]") {
    // Seed 7, eight Random() calls before each, made one after another. The original game's
    // GetOrientation a tick on: DebrisMisc01 along +Y (x, y, z, w), UnitTeleport01 flashes (y).
    osc::lua::LuaState state;
    REQUIRE(state
                .do_string(R"(
        __blueprints = {
            debris = {Physics = {RotationalVelocity = 360, RotationalVelocityRange = 180,
                                 VelocityAlign = false}},
            flash = {Physics = {RotationalVelocity = 50, StayUpright = true,
                                VelocityAlign = false}},
        }
    )")
                .ok());
    const std::array<std::array<osc::u32, 4>, 6> debris = {{
        {0xbebd291fu, 0x3df1b53eu, 0xbe567d05u, 0x3f65c9a4u},
        {0xbf1cf3efu, 0x3e35bd50u, 0xbe47d5d4u, 0x3f3ea27bu},
        {0xbeef262eu, 0xbca55706u, 0x3d170725u, 0x3f621a1fu},
        {0xbf453e2fu, 0xbe0c5a72u, 0x3de9f934u, 0x3f1caadbu},
        {0xbf0e1abdu, 0x3eacee66u, 0xbe00a2deu, 0x3f3fea8bu},
        {0xbecf15d2u, 0xbe514e04u, 0xbc8d3cbcu, 0x3f642933u},
    }};
    const std::array<osc::u32, 6> flash_y = {0x3d32aa3eu, 0x3d32aa3fu, 0x3d32aa3fu,
                                             0x3d32aa3fu, 0x3d32aa3fu, 0x3d32aa3fu};
    osc::sim::SimRandom rng;
    rng.set_mt19937(true);
    rng.seed(7);
    for (int i = 0; i < 120; ++i) {
        (void)rng.next_u32();
    }
    osc::sim::EntityRegistry reg;
    const auto make = [&](const char* bp, int direction_draws, osc::sim::Quaternion facing) {
        for (int i = 0; i < 8 + direction_draws; ++i) {
            (void)rng.next_u32();
        }
        auto p = std::make_unique<osc::sim::Projectile>();
        p->set_blueprint_id(bp);
        (void)p->apply_blueprint_physics(state.raw(), &rng);
        p->set_orientation(facing);
        p->collide_surface = false;
        p->collide_entity = false;
        p->set_lifetime(100.0f, 0);
        return static_cast<osc::sim::Projectile*>(reg.find(reg.register_entity(std::move(p))));
    };
    std::vector<osc::sim::Projectile*> made;
    made.reserve(debris.size() + flash_y.size());
    for (size_t i = 0; i < debris.size(); ++i) {
        made.push_back(make("debris", 0, osc::sim::coords_orient_moho({0.0f, 1.0f, 0.0f})));
    }
    for (size_t i = 0; i < flash_y.size(); ++i) {
        made.push_back(make("flash", 3, osc::sim::Quaternion{}));
    }
    for (osc::sim::Projectile* p : made) {
        p->update(0.1, reg, nullptr, nullptr, 1);
    }
    reg.advance_coords();
    const auto bits = [](float v) { return std::bit_cast<osc::u32>(v); };
    for (size_t i = 0; i < debris.size(); ++i) {
        const osc::sim::Quaternion q = made[i]->orientation();
        CHECK(bits(q.x) == debris[i][0]);
        CHECK(bits(q.y) == debris[i][1]);
        CHECK(bits(q.z) == debris[i][2]);
        CHECK(bits(q.w) == debris[i][3]);
    }
    for (size_t i = 0; i < flash_y.size(); ++i) {
        CHECK(bits(made[debris.size() + i]->orientation().y) == flash_y[i]);
    }
}

TEST_CASE("A projectile a script aims faces as retail's, bit for bit", "[blueprints]") {
    // Retail 3599's GetOrientation (x, y, z, w) of one made along (0.3, 0.5, -0.8).
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::register_sim_bindings(lua, sim);
    osc::lua::register_moho_bindings(lua, sim);
    REQUIRE(lua.do_string("__blueprints = {shell = {Physics = {}}}").ok());
    lua_State* L = lua.raw();
    auto parent = std::make_unique<osc::sim::Projectile>();
    parent->set_blueprint_id("shell");
    const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(parent));
    osc::sim::create_projectile_object(
        L, *static_cast<osc::sim::Projectile*>(sim.entity_registry().find(id)), false, true);
    lua_setglobal(L, "parent");
    lua_settop(L, 0);
    REQUIRE(lua.do_string("child = moho.entity_methods.CreateProjectile(parent, 'shell', 0, 0, 0,"
                          " 0.3, 0.5, -0.8)")
                .ok());
    lua_getglobal(L, "child");
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    const auto* child = static_cast<const osc::sim::Projectile*>(lua_touserdata(L, -1));
    lua_settop(L, 0);
    REQUIRE(child);
    const osc::sim::Quaternion q = child->pending_orientation();
    CHECK(std::bit_cast<osc::u32>(q.x) == 0xbd3f394cu);
    CHECK(std::bit_cast<osc::u32>(q.y) == 0x3f731ddcu);
    CHECK(std::bit_cast<osc::u32>(q.z) == 0x3e83d126u);
    CHECK(std::bit_cast<osc::u32>(q.w) == 0x3e305782u);
}

TEST_CASE("A projectile hears its layer as it is made, and one made under the water that "
          "DestroyOnWater is gone before its OnCreate, as Moho's Projectile",
          "[blueprints]") {
    for (const bool under : {false, true}) {
        for (const bool destroy_on_water : {false, true}) {
            CAPTURE(under, destroy_on_water);
            osc::lua::LuaState lua;
            osc::sim::SimState sim(lua.raw(), nullptr);
            osc::lua::register_sim_bindings(lua, sim);
            osc::lua::register_moho_bindings(lua, sim);
            sim.set_terrain(std::make_unique<osc::map::Terrain>(
                osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0)),
                10.0f, true));
            REQUIRE(lua.do_string(std::string("__blueprints = {shell = {Physics = "
                                              "{DestroyOnWater = ") +
                                  (destroy_on_water ? "true" : "false") + R"(}}}
                moho.projectile_methods.OnLayerChange = function(self, new, old)
                    heard = heard .. new .. ' from ' .. old .. '; '
                end
                moho.projectile_methods.OnCreate = function(self, under)
                    heard = heard .. 'made ' .. tostring(under)
                end
                heard = ''
            )")
                        .ok());
            lua_State* L = lua.raw();
            auto parent = std::make_unique<osc::sim::Projectile>();
            parent->set_position({20, under ? 5.0f : 15.0f, 20});
            const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(parent));
            osc::sim::create_projectile_object(
                L, *static_cast<osc::sim::Projectile*>(sim.entity_registry().find(id)), under,
                true);
            lua_setglobal(L, "parent");
            lua_settop(L, 0);
            REQUIRE(lua.do_string("heard = '' child = moho.entity_methods.CreateProjectile(parent, "
                                  "'shell', 0, 0, 0, 0, 0, 1)")
                        .ok());
            lua_getglobal(L, "child");
            lua_pushstring(L, "_c_object");
            lua_rawget(L, -2);
            const auto* child = static_cast<const osc::sim::Projectile*>(lua_touserdata(L, -1));
            lua_settop(L, 0);
            REQUIRE(child);
            lua_getglobal(L, "heard");
            const std::string heard = lua_tostring(L, -1);
            lua_settop(L, 0);
            const bool gone = under && destroy_on_water;
            CHECK(heard == (!under ? "Air from None; made false"
                            : gone ? "Water from None; "
                                   : "Water from None; made true"));
            CHECK(child->destroyed() == gone);
        }
    }
}

TEST_CASE("ProjectilePhysicsTemplate preserves absent fields and replays RNG bit-for-bit",
          "[blueprints]") {
    osc::sim::clear_projectile_physics_cache();
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    REQUIRE(lua.do_string(R"(
        __blueprints = {
            partial = {
                Physics = {
                    MaxSpeed = 24.5,
                    TrackTarget = true,
                    TurnRateRange = 3.5,
                },
            },
            full = {
                Physics = {
                    VelocityAlign = false,
                    StayUpright = true,
                    Acceleration = 4.25,
                    AccelerationRange = 0.75,
                    MaxSpeed = 30.0,
                    MaxSpeedRange = 2.0,
                    TrackTarget = true,
                    TurnRate = 45.0,
                    TurnRateRange = 5.0,
                    LeadTarget = false,
                    MaxZigZag = 1.5,
                    ZigZagFrequency = 0.8,
                    StayUnderwater = true,
                    DestroyOnWater = true,
                    DetonateAboveHeight = 12.0,
                    DetonateBelowHeight = 2.5,
                    CollideSurface = false,
                    CollideEntity = false,
                    UseGravity = true,
                    Lifetime = 9.0,
                    LifetimeRange = 1.25,
                    InitialSpeed = 14.0,
                    InitialSpeedRange = 1.5,
                    RotationalVelocity = 60.0,
                    RotationalVelocityRange = 15.0,
                    MinBounceCount = 1,
                    MaxBounceCount = 4,
                    BounceVelDamp = 0.65,
                },
            },
            bomb_spin = {
                Physics = {
                    RealisticOrdinance = true,
                    RotationalVelocityRange = 2.5,
                    InitialSpeed = 8.0,
                },
            },
            bomb_flat = {
                Physics = {
                    RealisticOrdinance = 1,
                    InitialSpeed = 8.0,
                    InitialSpeedRange = 2.0,
                },
            },
            no_physics = {Display = {}},
        }
    )")
                .ok());

    const auto bits = [](osc::f32 v) { return std::bit_cast<osc::u32>(v); };
    const auto make_preset = [](const char* bp, osc::sim::EntityId launcher) {
        osc::sim::Projectile p;
        p.set_blueprint_id(bp);
        p.launcher_id = launcher;
        // Pre-set non-default member values to verify absent blueprint fields stay intact.
        p.stay_upright = true;
        p.acceleration = 7.75f;
        p.turn_rate = 19.0f;
        p.lead_target = false;
        p.collide_surface = false;
        p.bounce_damping = 0.82f;
        p.bounce_limit = 5;
        return p;
    };

    const osc::sim::EntityId fake_launcher = osc::sim::EntityId::of(42, 1);

    // 1. Pre-beat-1 (uncached): run directly against Lua and record baseline.
    struct Baseline {
        osc::sim::Projectile proj;
        osc::sim::Projectile::BlueprintPhysics bp;
        osc::u64 words = 0;
        osc::u32 next = 0;
    };
    const auto run_case = [&](const char* bp, osc::sim::EntityId launcher, osc::u32 seed) {
        osc::sim::SimRandom rng;
        rng.set_mt19937(true);
        rng.seed(seed);
        Baseline out;
        out.proj = make_preset(bp, launcher);
        out.bp = out.proj.apply_blueprint_physics(lua.raw(), &rng);
        out.words = rng.words_drawn();
        out.next = rng.next_u32();
        return out;
    };

    const std::array<std::pair<const char*, osc::sim::EntityId>, 6> cases = {{
        {"partial", {}},
        {"full", {}},
        {"bomb_spin", fake_launcher},
        {"bomb_flat", fake_launcher},
        {"bomb_spin", {}},
        {"no_physics", {}},
    }};

    std::vector<Baseline> uncached;
    uncached.reserve(cases.size());
    for (size_t i = 0; i < cases.size(); ++i) {
        uncached.push_back(
            run_case(cases[i].first, cases[i].second, 100u + static_cast<osc::u32>(i)));
    }

    // Verify absent-field preservation on `partial` and zero RNG draws on `no_physics`.
    CHECK(uncached[0].proj.stay_upright == true);
    CHECK(bits(uncached[0].proj.acceleration) == bits(7.75f));
    CHECK(uncached[0].proj.lead_target == false);
    CHECK(uncached[0].proj.collide_surface == false);
    CHECK(bits(uncached[0].proj.bounce_damping) == bits(0.82f));
    CHECK(uncached[5].words == 0);
    CHECK(uncached[5].proj.bounce_limit == 5);
    CHECK(bits(uncached[5].bp.initial_speed) == bits(0.0f));

    // 2. Advance beat 1 (freezes __blueprints) and run twice per case (miss -> hit).
    sim.tick();
    REQUIRE(sim.beat_count() >= 1);

    for (int pass = 0; pass < 2; ++pass) {
        CAPTURE(pass);
        for (size_t i = 0; i < cases.size(); ++i) {
            CAPTURE(cases[i].first);
            const Baseline got =
                run_case(cases[i].first, cases[i].second, 100u + static_cast<osc::u32>(i));
            const Baseline& ref = uncached[i];
            CHECK(got.words == ref.words);
            CHECK(got.next == ref.next);
            CHECK(got.proj.velocity_align == ref.proj.velocity_align);
            CHECK(got.proj.stay_upright == ref.proj.stay_upright);
            CHECK(bits(got.proj.acceleration) == bits(ref.proj.acceleration));
            CHECK(bits(got.proj.max_speed) == bits(ref.proj.max_speed));
            CHECK(got.proj.tracking == ref.proj.tracking);
            CHECK(bits(got.proj.turn_rate) == bits(ref.proj.turn_rate));
            CHECK(got.proj.lead_target == ref.proj.lead_target);
            CHECK(bits(got.proj.max_zig_zag) == bits(ref.proj.max_zig_zag));
            CHECK(bits(got.proj.zig_zag_freq) == bits(ref.proj.zig_zag_freq));
            CHECK(got.proj.stay_underwater == ref.proj.stay_underwater);
            CHECK(got.proj.destroy_on_water == ref.proj.destroy_on_water);
            CHECK(bits(got.proj.detonate_above_height) == bits(ref.proj.detonate_above_height));
            CHECK(bits(got.proj.detonate_below_height) == bits(ref.proj.detonate_below_height));
            CHECK(got.proj.collide_surface == ref.proj.collide_surface);
            CHECK(got.proj.collide_entity == ref.proj.collide_entity);
            CHECK(got.proj.bounce_limit == ref.proj.bounce_limit);
            CHECK(bits(got.proj.bounce_damping) == bits(ref.proj.bounce_damping));
            CHECK(bits(got.proj.angular_velocity.x) == bits(ref.proj.angular_velocity.x));
            CHECK(bits(got.proj.angular_velocity.y) == bits(ref.proj.angular_velocity.y));
            CHECK(bits(got.proj.angular_velocity.z) == bits(ref.proj.angular_velocity.z));
            CHECK(got.bp.use_gravity == ref.bp.use_gravity);
            CHECK(bits(got.bp.lifetime) == bits(ref.bp.lifetime));
            CHECK(got.bp.realistic_ordinance == ref.bp.realistic_ordinance);
            CHECK(bits(got.bp.initial_speed) == bits(ref.bp.initial_speed));
            CHECK(bits(got.bp.launch_jitter.x) == bits(ref.bp.launch_jitter.x));
            CHECK(bits(got.bp.launch_jitter.y) == bits(ref.bp.launch_jitter.y));
            CHECK(bits(got.bp.launch_jitter.z) == bits(ref.bp.launch_jitter.z));
        }
    }
}

TEST_CASE("ProjectilePhysicsTemplate cache gates on beat 1 and invalidates across sims",
          "[blueprints]") {
    osc::sim::clear_projectile_physics_cache();
    {
        osc::lua::LuaState lua;
        osc::sim::SimState sim(lua.raw(), nullptr);
        REQUIRE(lua.do_string("__blueprints = {shell = {Physics = {MaxSpeed = 12}}}").ok());

        // Before beat 1, blueprint edits must be observed immediately (no caching yet).
        osc::sim::Projectile p0;
        p0.set_blueprint_id("shell");
        (void)p0.apply_blueprint_physics(lua.raw());
        CHECK(p0.max_speed == 12.0f);

        REQUIRE(lua.do_string("__blueprints.shell.Physics.MaxSpeed = 27").ok());
        osc::sim::Projectile p1;
        p1.set_blueprint_id("shell");
        (void)p1.apply_blueprint_physics(lua.raw());
        CHECK(p1.max_speed == 27.0f);

        // Beat 1 freezes __blueprints and enables caching.
        sim.tick();
        osc::sim::Projectile p2;
        p2.set_blueprint_id("shell");
        (void)p2.apply_blueprint_physics(lua.raw());
        CHECK(p2.max_speed == 27.0f);
    }

    // A new SimState increments sim_generation() and must not read the prior sim's cache.
    {
        osc::lua::LuaState lua;
        osc::sim::SimState sim(lua.raw(), nullptr);
        REQUIRE(lua.do_string("__blueprints = {shell = {Physics = {MaxSpeed = 91}}}").ok());
        sim.tick();
        osc::sim::Projectile p;
        p.set_blueprint_id("shell");
        (void)p.apply_blueprint_physics(lua.raw());
        CHECK(p.max_speed == 91.0f);
    }
}
