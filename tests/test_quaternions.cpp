// Quaternions as Moho hands them to scripts (the FAF regression run):
// EulerToQuaternion(roll, pitch, yaw) and OrientFromDir(v) as faf-re shows
// them, carrying the one vector metatable FAF extends with arithmetic.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/dmath.hpp"
#include "lua/engine_bindings.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/flight_math.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

struct SimLua {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    SimLua() {
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_sim_bindings(lua, sim);
    }
    /// The quaternion `code` returns, as {x, y, z, w}.
    std::array<double, 4> quat(const std::string& code) {
        auto r = lua.do_string("return " + code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
        lua_State* L = lua.raw();
        std::array<double, 4> q{};
        for (int k = 0; k < 4; ++k) {
            lua_rawgeti(L, -1, k + 1);
            q[static_cast<size_t>(k)] = lua_tonumber(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        return q;
    }
    bool check(const char* code) {
        auto r = lua.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        return r.ok();
    }
};

/// Moho's MultiplyQuat (faf-re QuaternionMath.cpp), x, y, z, w.
std::array<float, 4> moho_multiply(const std::array<float, 4>& a, const std::array<float, 4>& b) {
    const auto [ax, ay, az, aw] = a;
    const auto [bx, by, bz, bw] = b;
    return {((ax * bw + ay * bz) + aw * bx) - az * by, ((az * bx + ay * bw) + aw * by) - ax * bz,
            ((ax * by + az * bw) + aw * bz) - ay * bx, ((aw * bw - ax * bx) - ay * by) - az * bz};
}

/// Moho's EulerToQuaternion (faf-re MathReflection.cpp).
std::array<float, 4> moho_euler(float roll, float pitch, float yaw) {
    const auto s = [](float angle) { return osc::dmath::sin(angle * 0.5f); };
    const auto c = [](float angle) { return osc::dmath::cos(angle * 0.5f); };
    return moho_multiply(moho_multiply({0, s(yaw), 0, c(yaw)}, {s(pitch), 0, 0, c(pitch)}),
                         {0, 0, s(roll), c(roll)});
}

/// v rotated by q (x, y, z, w).
std::array<double, 3> rotate(const std::array<double, 4>& q, const std::array<double, 3>& v) {
    const double qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    // t = 2 * (q.xyz x v); v' = v + w t + q.xyz x t
    const double tx = 2 * (qy * v[2] - qz * v[1]);
    const double ty = 2 * (qz * v[0] - qx * v[2]);
    const double tz = 2 * (qx * v[1] - qy * v[0]);
    return {v[0] + qw * tx + (qy * tz - qz * ty), v[1] + qw * ty + (qz * tx - qx * tz),
            v[2] + qw * tz + (qx * ty - qy * tx)};
}

struct UnitLua {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    UnitLua() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> ground(129 * 129, 0);
        sim.set_terrain(std::make_unique<osc::map::Terrain>(
            osc::map::Heightmap(128, 128, 1.0f / 128.0f, std::move(ground)), 0.0f, false));
        sim.add_army("ARMY_1", "ARMY_1");
        lua_State* L = state.raw();
        REQUIRE(state
                    .do_string("return {BlueprintId = 'civ', Categories = {'STRUCTURE'},"
                               " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                               " SizeX = 1, SizeZ = 1}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
    }
    osc::sim::Quaternion orientation_at(osc::f32 x) {
        osc::sim::Quaternion q;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            if (e.position().x == x) {
                q = e.orientation();
            }
        });
        return q;
    }
};

} // namespace

TEST_CASE("EulerToQuaternion turns by yaw about Y, then pitch about X, then roll about Z, as Moho "
          "does",
          "[quaternion]") {
    SimLua s;
    const auto euler = [&s](float roll, float pitch, float yaw) {
        std::array<char, 96> code{};
        std::snprintf(code.data(), code.size(), "EulerToQuaternion(%.9g, %.9g, %.9g)",
                      static_cast<double>(roll), static_cast<double>(pitch),
                      static_cast<double>(yaw));
        return s.quat(code.data());
    };
    const double half_sin = osc::dmath::sin(0.15f);
    const double half_cos = osc::dmath::cos(0.15f);
    CHECK(euler(0.3f, 0, 0) == std::array<double, 4>{0, 0, half_sin, half_cos});
    CHECK(euler(0, 0.3f, 0) == std::array<double, 4>{half_sin, 0, 0, half_cos});
    CHECK(euler(0, 0, 0.3f) == std::array<double, 4>{0, half_sin, 0, half_cos});
    for (const auto& [r, p, y] : {std::array<float, 3>{0.4f, -0.2f, 2.5f},
                                  {-1.2f, 0.9f, -0.6f},
                                  {3.0f, 1.3f, 0.7f},
                                  {0.05f, -2.9f, -1.7f}}) {
        CAPTURE(r, p, y);
        const auto got = euler(r, p, y);
        const auto want = moho_euler(r, p, y);
        for (size_t k = 0; k < 4; ++k) {
            CHECK(std::bit_cast<osc::u32>(static_cast<float>(got[k])) ==
                  std::bit_cast<osc::u32>(want[k]));
        }
    }
}

TEST_CASE("OrientFromDir faces the direction it is given", "[quaternion]") {
    SimLua s;
    CHECK(s.quat("OrientFromDir(Vector(0, 0, 0))") == std::array<double, 4>{0, 0, 0, 1});
    const double h = std::sqrt(0.5);
    const auto up = s.quat("OrientFromDir(Vector(0, 5, 0))");
    CHECK(up[0] == Catch::Approx(-h));
    CHECK(up[3] == Catch::Approx(h));
    const auto down = s.quat("OrientFromDir(Vector(0, -2, 0))");
    CHECK(down[0] == Catch::Approx(h));
    // Ahead, aside, behind and slanted, through both reachable branches of
    // the matrix conversion: behind and the steep dive take the Y branch.
    for (const auto& d : {std::array<double, 3>{0, 0, 1},
                          {1, 0, 0},
                          {-1, 0, 0},
                          {0, 0, -1},
                          {1, 2, 3},
                          {-3, 0.5, -1},
                          {0.2, -4, -0.1}}) {
        const auto q = s.quat("OrientFromDir(Vector(" + std::to_string(d[0]) + ", " +
                              std::to_string(d[1]) + ", " + std::to_string(d[2]) + "))");
        const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        const auto fwd = rotate(q, {0, 0, 1});
        INFO("direction " << d[0] << ", " << d[1] << ", " << d[2]);
        for (size_t k = 0; k < 3; ++k) CHECK(fwd[k] == Catch::Approx(d[k] / len).margin(1e-5));
        CHECK(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3] ==
              Catch::Approx(1.0).margin(1e-5));
    }
}

TEST_CASE("OrientFromDir builds Moho's COORDS_Orient, bit for bit", "[quaternion]") {
    // Retail 3599's OrientFromDir (x, y, z, w).
    struct Case {
        const char* dir;
        osc::u32 want[4];
    };
    SimLua s;
    for (const Case& c :
         {Case{"1, 0, 2", {0, 0x3e6b445b, 0, 0x3f7926d9}},
          Case{"1, 0, -2", {0, 0x3f7926d9, 0, 0x3e6b445b}},
          Case{"1, 1, 1", {0xbe8f4841, 0x3ebabaa3, 0x3ded65d6, 0x3f6166e4}},
          Case{"-1, -1, 0", {0x3e8a8bd4, 0xbf273d75, 0x3e8a8bd4, 0x3f273d74}},
          Case{"0, -1, -1", {0, 0x3f6c835e, 0xbec3ef14, 0}},
          Case{"-3, 0.5, -1", {0xbd3b97a4, 0xbf4f0a3a, 0xbd82229f, 0x3f1539d8}},
          Case{"0.2, -4, -0.1", {0x3eb8f270, 0x3f1e3922, 0xbf15a012, 0x3ec3931b}},
          Case{"-0.809017003, 0, 0.587785006", {0x80000000, 0xbee87174, 0, 0x3f641900}},
          Case{"0, 5, 0", {0xbf3504f3, 0, 0, 0x3f3504f3}},
          Case{"0, -2, 0", {0x3f3504f3, 0, 0, 0x3f3504f3}},
          Case{"0, 0, 0", {0, 0, 0, 0x3f800000}}}) {
        const auto q = s.quat(std::string("OrientFromDir(Vector(") + c.dir + "))");
        INFO("OrientFromDir " << c.dir);
        for (size_t k = 0; k < 4; ++k) {
            CHECK(std::bit_cast<osc::u32>(static_cast<osc::f32>(q[k])) == c.want[k]);
        }
    }
}

TEST_CASE("CreatePropHPR takes its heading, pitch and roll in degrees", "[quaternion]") {
    SimLua s;
    const auto orientation = [&](const std::string& hpr) {
        return s.quat("moho.entity_methods.GetOrientation(CreatePropHPR('/p_prop.bp', 0, 0, 0, " +
                      hpr + "))");
    };
    const double h = std::sqrt(0.5);
    const auto expect = [](const std::array<double, 4>& got, const std::array<double, 4>& want) {
        for (size_t k = 0; k < 4; ++k) {
            CHECK(got[k] == Catch::Approx(want[k]).margin(1e-6));
        }
    };
    expect(orientation("0, 0, 0"), {0, 0, 0, 1});
    expect(orientation("90, 0, 0"), {0, h, 0, h});
    expect(orientation("180, 0, 0"), {0, 1, 0, 0});
    expect(orientation("0, 90, 0"), {h, 0, 0, h});
    expect(orientation("0, 0, 90"), {0, 0, h, h});
}

TEST_CASE("CreatePropHPR and CreateUnitHPR turn as retail's, bit for bit", "[quaternion]") {
    // Retail 3599's GetOrientation of each, made at these angles (x, y, z, w).
    struct Case {
        const char* angles;
        osc::u32 want[4];
    };
    SimLua s;
    const auto bits = [](double v) { return std::bit_cast<osc::u32>(static_cast<osc::f32>(v)); };
    for (const Case& c : {Case{"360, 0, 0", {0, 0x33bbbd2e, 0, 0x3f800000}},
                          Case{"180, 0, 0", {0, 0x3f800000, 0, 0xb33bbd2e}},
                          Case{"30, 20, 10", {0x3e41d9eb, 0x3e750aa1, 0x3d1c3301, 0x3f7398af}},
                          Case{"200, -40, 15", {0x3e37fc81, 0x3f68e534, 0x3ea012d8, 0xbe52aea1}}}) {
        const auto q =
            s.quat(std::string(
                       "moho.entity_methods.GetOrientation(CreatePropHPR('/p_prop.bp', 0, 0, 0, ") +
                   c.angles + "))");
        INFO("CreatePropHPR " << c.angles);
        for (size_t k = 0; k < 4; ++k) {
            CHECK(bits(q[k]) == c.want[k]);
        }
    }

    UnitLua w;
    osc::f32 x = 0.0f;
    for (const Case& c :
         {Case{"0, 6.283185, 0", {0, 0xb4222169, 0, 0x3f800000}},
          Case{"0.5, 0.3, 0.2", {0x3e840615, 0x3df509a1, 0x3d7113d0, 0x3f74f9da}},
          Case{"0.1, 4.0, -0.2", {0xbde41080, 0x3f66cbd3, 0xbb7426b3, 0xbed60f8e}}}) {
        x += 10.0f;
        REQUIRE(w.state
                    .do_string("CreateUnitHPR('civ', 'ARMY_1', " + std::to_string(x) + ", 0, 10, " +
                               c.angles + ")")
                    .ok());
        const osc::sim::Quaternion q = w.orientation_at(x);
        INFO("CreateUnitHPR " << c.angles);
        CHECK(bits(q.x) == c.want[0]);
        CHECK(bits(q.y) == c.want[1]);
        CHECK(bits(q.z) == c.want[2]);
        CHECK(bits(q.w) == c.want[3]);
    }
}

TEST_CASE("CreateUnit takes its quaternion as given, only a zero one as the identity",
          "[quaternion]") {
    // Retail 3599's GetOrientation of each (x, y, z, w).
    struct Case {
        osc::u32 given[4];
        osc::u32 want[4];
    };
    UnitLua w;
    lua_State* L = w.state.raw();
    osc::f32 x = 0.0f;
    for (const Case& c : {Case{{0, 0x3f2642bd, 0, 0x3f42a98a}, {0, 0x3f2642bd, 0, 0x3f42a98a}},
                          Case{{0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000},
                               {0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000}},
                          Case{{0, 0, 0x40000000, 0}, {0, 0, 0x40000000, 0}},
                          Case{{0, 0, 0, 0}, {0, 0, 0, 0x3f800000}},
                          Case{{0, 0, 0, 0x80000000}, {0, 0, 0, 0x80000000}}}) {
        x += 10.0f;
        lua_getglobal(L, "CreateUnit");
        lua_pushstring(L, "civ");
        lua_pushnumber(L, 1);
        lua_pushnumber(L, x);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 10);
        for (const osc::u32 lane : c.given) {
            lua_pushnumber(L, std::bit_cast<osc::f32>(lane));
        }
        REQUIRE(lua_pcall(L, 9, 1, 0) == 0);
        lua_pop(L, 1);
        const osc::sim::Quaternion q = w.orientation_at(x);
        INFO("given " << std::hex << c.given[0] << " " << c.given[1] << " " << c.given[2] << " "
                      << c.given[3]);
        CHECK(std::bit_cast<osc::u32>(q.x) == c.want[0]);
        CHECK(std::bit_cast<osc::u32>(q.y) == c.want[1]);
        CHECK(std::bit_cast<osc::u32>(q.z) == c.want[2]);
        CHECK(std::bit_cast<osc::u32>(q.w) == c.want[3]);
    }
}

TEST_CASE("CreateUnit2 turns the unit by its heading in degrees, bit for bit", "[quaternion]") {
    // Retail 3599's GetOrientation (x, y, z, w).
    struct Case {
        const char* heading;
        osc::u32 want[4];
    };
    UnitLua w;
    osc::f32 x = 0.0f;
    for (const Case& c :
         {Case{"90", {0, 0x3f3504f3, 0, 0x3f3504f3}},
          Case{"-30", {0x80000000, 0xbe8483ee, 0x80000000, 0x3f7746ea}},
          Case{"200", {0, 0x3f7c1c5c, 0, 0xbe31d0d5}}, Case{"45.5", {0, 0x3ec5fefa, 0, 0x3f6c155d}},
          Case{"-180", {0x80000000, 0xbf800000, 0x80000000, 0xb33bbd2e}},
          Case{"0", {0, 0, 0, 0x3f800000}}}) {
        x += 10.0f;
        REQUIRE(w.state
                    .do_string("CreateUnit2('civ', 1, 'Land', " + std::to_string(x) + ", 10, " +
                               c.heading + ")")
                    .ok());
        const osc::sim::Quaternion q = w.orientation_at(x);
        INFO("CreateUnit2 heading " << c.heading);
        CHECK(std::bit_cast<osc::u32>(q.x) == c.want[0]);
        CHECK(std::bit_cast<osc::u32>(q.y) == c.want[1]);
        CHECK(std::bit_cast<osc::u32>(q.z) == c.want[2]);
        CHECK(std::bit_cast<osc::u32>(q.w) == c.want[3]);
    }
}

TEST_CASE("A map prop turns as retail's map load turns it, bit for bit", "[quaternion]") {
    // Tree groups on SCMP_016: their .scmap rows, and retail 3599's GetOrientation (x, y, z, w).
    struct Case {
        osc::u32 rows[9];
        osc::u32 want[4];
    };
    const auto f = [](osc::u32 b) { return std::bit_cast<osc::f32>(b); };
    for (const Case& c :
         {Case{{0xbecfe854, 0, 0xbf69f18f, 0, 0x3f800000, 0, 0x3f69f18f, 0, 0xbecfe854},
               {0, 0x3f56a614, 0, 0x3f0b8189}},
          Case{{0xbf7feea4, 0, 0x3cbc8286, 0, 0x3f800000, 0, 0xbcbc8286, 0, 0xbf7feea4},
               {0, 0x3f7ffbab, 0, 0xbc3c85ba}}}) {
        const osc::f32 rows[3][3] = {{f(c.rows[0]), f(c.rows[1]), f(c.rows[2])},
                                     {f(c.rows[3]), f(c.rows[4]), f(c.rows[5])},
                                     {f(c.rows[6]), f(c.rows[7]), f(c.rows[8])}};
        const osc::sim::Quaternion q = osc::sim::map_prop_orientation(rows);
        CHECK(std::bit_cast<osc::u32>(q.x) == c.want[0]);
        CHECK(std::bit_cast<osc::u32>(q.y) == c.want[1]);
        CHECK(std::bit_cast<osc::u32>(q.z) == c.want[2]);
        CHECK(std::bit_cast<osc::u32>(q.w) == c.want[3]);
    }
}

TEST_CASE("Vectors and quaternions share the one metatable FAF extends", "[quaternion]") {
    SimLua s;
    CHECK(s.check(R"(
        local mt = getmetatable(Vector2(0, 0))
        assert(mt, 'Vector2 has no metatable')
        assert(getmetatable(Vector(1, 2, 3)) == mt, 'Vector differs')
        assert(getmetatable(EulerToQuaternion(0.1, 0.2, 0.3)) == mt, 'EulerToQuaternion differs')
        assert(getmetatable(OrientFromDir(Vector(1, 0, 0))) == mt, 'OrientFromDir differs')
        -- As FAF's utils.lua does: arithmetic on the shared metatable.
        mt.__mul = function(a, b)
            if getmetatable(a) ~= getmetatable(b) then error('mixed') end
            return 'multiplied'
        end
        assert(EulerToQuaternion(0, 0.2, 0) * OrientFromDir(Vector(0, 0, 1)) == 'multiplied')
        local v = Vector(4, 5, 6)
        assert(v.x == 4 and v.y == 5 and v.z == 6, 'named components')
    )"));
}

TEST_CASE("MinLerp blends from L to R the short way round, as Moho's QuatLERP", "[quaternion]") {
    SimLua s;
    const auto expect = [&](const std::string& code, const std::array<float, 4>& want) {
        INFO(code);
        const auto got = s.quat(code);
        for (size_t k = 0; k < 4; ++k) {
            CHECK(got[k] == static_cast<double>(want[k]));
        }
    };
    const std::string opposite = "{0, 0, 0, 1}, {0, -0.6, 0, -0.8})";
    expect("MinLerp(0.25, " + opposite, {0.0f, 0.155962586f, 0.0f, 0.987763047f});
    expect("MinLerp(0.5, " + opposite, {0.0f, 0.316227794f, 0.0f, 0.948683381f});
    expect("MinLerp(0.25, {0, 0, 0, 1}, {0, 0.6, 0, 0.8})",
           {0.0f, 0.155962586f, 0.0f, 0.987763047f});
    expect("MinLerp(-3, " + opposite, {0.0f, 0.0f, 0.0f, 1.0f});
    expect("MinLerp(7, " + opposite, {0.0f, 0.600000024f, 0.0f, 0.800000012f});
    expect("MinLerp(1, {0, 0, 0, 2}, {0.0000005, 0, 0, 2})", {0.0f, 0.0f, 0.0f, 2.0f});
    CHECK(s.check("assert(getmetatable(MinLerp(0.5, {0, 0, 0, 1}, {0, 1, 0, 0})) == "
                  "getmetatable(Vector(0, 0, 0)))"));
}

TEST_CASE("MinSlerp turns from L to R the short way round, as Moho's SLERP", "[quaternion]") {
    SimLua s;
    const auto expect = [&](const std::string& code, const std::array<float, 4>& want) {
        INFO(code);
        const auto got = s.quat(code);
        for (size_t k = 0; k < 4; ++k) {
            CHECK(got[k] == static_cast<double>(want[k]));
        }
    };
    // Worked out on an x87 at the original's 24-bit precision
    const std::string opposite = "{0, 0, 0, 1}, {0, -0.6, 0, -0.8})";
    expect("MinSlerp(0.25, " + opposite, {0.0f, 0.160182238f, 0.0f, 0.987087429f});
    expect("MinSlerp(0.5, " + opposite, {0.0f, 0.316227764f, 0.0f, 0.948683262f});
    expect("MinSlerp(0.25, {0.5, 0.5, -0.5, 0.5}, {0, -0.6, 0, -0.8})",
           {0.393332362f, 0.559300721f, -0.393332362f, 0.614623487f});
    expect("MinSlerp(-3, " + opposite, {0.0f, 0.0f, 0.0f, 0.99999994f});
    expect("MinSlerp(7, " + opposite, {0.0f, 0.599999964f, 0.0f, 0.799999952f});
    expect("MinSlerp(1, {0, 0, 0, 2}, {0.0000005, 0, 0, 2})", {0.0f, 0.0f, 0.0f, 2.0f});
    const auto near = s.quat("MinSlerp(0.5, {0, 0, 0, 1}, {0.02, 0, 0, 0.9998})");
    CHECK(near == s.quat("MinLerp(0.5, {0, 0, 0, 1}, {0.02, 0, 0, 0.9998})"));
    CHECK(s.check("assert(getmetatable(MinSlerp(0.5, {0, 0, 0, 1}, {0, 1, 0, 0})) == "
                  "getmetatable(Vector(0, 0, 0)))"));
}

TEST_CASE("PointVector is a plain table of a point and a vector", "[quaternion]") {
    SimLua s;
    CHECK(s.check(R"(
        local p = PointVector(1, 2, 3, 4, 5, 6.1)
        local want = {px = 1, py = 2, pz = 3, vx = 4, vy = 5, vz = 6.1}
        for key, value in want do
            assert(p[key] == value, key)
        end
        local fields = 0
        for key in p do fields = fields + 1 end
        assert(fields == 6, fields)
        assert(getmetatable(p) == nil, 'a metatable')
    )"));
}

TEST_CASE("MinLerp, MinSlerp and PointVector refuse what Moho's do, in either state",
          "[quaternion]") {
    SimLua s;
    osc::lua::LuaState ui;
    osc::lua::register_core_bindings(ui);
    for (osc::lua::LuaState* state : {&s.lua, &ui}) {
        const auto error_of = [&](const std::string& code) {
            const auto r = state->do_string(code);
            return r.ok() ? std::string() : r.error().message;
        };
        CHECK(error_of("MinLerp(1, {0, 0, 0, 1}, {0, 1, 0, 0})").empty());
        CHECK(error_of("MinSlerp(1, {0, 0, 0, 1}, {0, 1, 0, 0})").empty());
        CHECK(error_of("PointVector(1, 2, 3, 4, 5, 6)").empty());
        CHECK(
            error_of("MinLerp(1, {0, 0, 0, 1})")
                .ends_with("quaternion MinLerp(float alpha, quaternion L, quaternion R) - returns "
                           "minimal lerp between L and R\n  expected 3 args, but got 2"));
        CHECK(
            error_of("MinSlerp(1, {0, 0, 0, 1}, {0, 1, 0, 0}, 1)")
                .ends_with("quaternion MinSlerp(float alpha, quaternion L, quaternion R) - returns "
                           "minimal slerp between L and R\n  expected 3 args, but got 4"));
        CHECK(error_of("PointVector(1, 2, 3)")
                  .ends_with("Create a point vector(px,py,pz, vx,vy,vz)\n"
                             "  expected 6 args, but got 3"));
        for (const std::string name : {"MinLerp", "MinSlerp"}) {
            INFO(name);
            CHECK(error_of(name + "('1', {0, 0, 0, 1}, {0, 1, 0, 0})")
                      .ends_with("attempt to use as number a string value"));
            CHECK(
                error_of(name + "(1, nil, {0, 1, 0, 0})").ends_with("index expected but got nil"));
            CHECK(error_of(name + "(1, {0, 0, 0, 1}, {0, 1, 0})")
                      .ends_with("get as number expected but got nil"));
        }
        CHECK(error_of("PointVector(1, 2, 3, 4, 5, '6')")
                  .ends_with("attempt to use as number a string value"));
    }
}

TEST_CASE("The blueprints' state has the Core math functions, and its own Vector", "[quaternion]") {
    osc::lua::LuaState state;
    osc::lua::register_blueprint_bindings(state);
    const auto r = state.do_string(R"(
        local sum = VAdd({1, 2, 3}, {4, 5, 6})
        assert(sum.x == 5 and sum.y == 7 and sum.z == 9, 'named components')
        for _, name in {'EulerToQuaternion', 'OrientFromDir', 'VDist3', 'VDist3Sq', 'VDist2',
                        'VDist2Sq', 'VAdd', 'VDiff', 'VMult', 'VDot', 'VPerpDot', 'MATH_Lerp',
                        'MinLerp', 'MinSlerp', 'PointVector'} do
            assert(rawget(_G, name), name)
        end
        assert(MinLerp(0, {0, 0, 0, 1}, {0, 1, 0, 0})[4] == 1)
        assert(not pcall(Vector, 1, 2), 'three numbers')
    )");
    INFO((r.ok() ? std::string() : r.error().message));
    CHECK(r.ok());
}

TEST_CASE("MATH_Lerp takes Moho's two forms, in either state", "[quaternion]") {
    SimLua s;
    // The UI state has the core functions too (register_core_bindings).
    osc::lua::LuaState ui;
    osc::lua::register_core_bindings(ui);
    const char* code = R"(
        local function near(a, b) return math.abs(a - b) < 1e-5 end
        assert(near(MATH_Lerp(0.25, 10, 20), 12.5), 'three: ' .. MATH_Lerp(0.25, 10, 20))
        -- s from [sMin, sMax] onto [a, b]: FAF's SimPing pulse
        assert(near(MATH_Lerp(0, -0.5, 0.5, 0.3, 0.5), 0.4), 'five')
        assert(near(MATH_Lerp(0.5, 0, 1, 10, 20), 15), 'five: ' .. MATH_Lerp(0.5, 0, 1, 10, 20))
        assert(MATH_Lerp(1, 2, 3, 4) == nil, 'four gives nil')
        assert(not pcall(MATH_Lerp, 1, 2), 'two is an error')
        assert(not pcall(MATH_Lerp, 1, 2, 'x'), 'three are numbers')
    )";
    CHECK(s.check(code));
    auto r = ui.do_string(code);
    INFO((r.ok() ? std::string() : r.error().message));
    CHECK(r.ok());
}
