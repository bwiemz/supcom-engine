// Tests for the deterministic sim RNG. Lockstep multiplayer relies on every
// client producing the same random stream from the same seed.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "sim/sim_random.hpp"

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"

extern "C" {
#include <lua.h>
}

#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

using osc::sim::SimRandom;

namespace {

std::mt19937 reference_mt(osc::u32 seed) {
    return std::mt19937(seed);
}

} // namespace

TEST_CASE("SimRandom is deterministic for a given seed", "[simrand]") {
    SimRandom a(12345), b(12345);
    for (int i = 0; i < 100; ++i) REQUIRE(a.next_u64() == b.next_u64());
}

TEST_CASE("SimRandom diverges for different seeds", "[simrand]") {
    SimRandom a(1), b(2);
    bool any_diff = false;
    for (int i = 0; i < 8; ++i) any_diff |= (a.next_u64() != b.next_u64());
    REQUIRE(any_diff);
}

TEST_CASE("SimRandom range stays in bounds and reseed resets the stream",
          "[simrand]") {
    SimRandom r(7);
    for (int i = 0; i < 1000; ++i) {
        osc::f32 v = r.range(-3.0f, 3.0f);
        REQUIRE(v >= -3.0f);
        REQUIRE(v < 3.0f);
    }
    SimRandom a(99), b(1);
    b.seed(99);
    REQUIRE(a.next_u64() == b.next_u64());
}

// --- Distributions (M196): our own integer arithmetic, so every platform
// draws the same values (std:: distributions differ between standard
// libraries even from the same engine and seed). ------------------------------

TEST_CASE("SimRandom doubles are in [0, 1) and reproducible", "[simrand]") {
    SimRandom r(2024);
    for (int i = 0; i < 10000; ++i) {
        const double v = r.next_double();
        REQUIRE(v >= 0.0);
        REQUIRE(v < 1.0);
    }
    SimRandom a(5), b(5);
    for (int i = 0; i < 100; ++i) REQUIRE(a.next_double() == b.next_double());
}

TEST_CASE("SimRandom integers cover an inclusive range", "[simrand]") {
    SimRandom r(77);
    bool seen[7] = {};
    for (int i = 0; i < 2000; ++i) {
        const auto v = r.next_int(1, 6);
        REQUIRE(v >= 1);
        REQUIRE(v <= 6);
        seen[v] = true;
    }
    for (int face = 1; face <= 6; ++face) CHECK(seen[face]);
    CHECK(r.next_int(3, 3) == 3);
    // The widest range doesn't overflow.
    const auto wide = r.next_int(INT64_MIN, INT64_MAX);
    (void)wide;
    for (int i = 0; i < 100; ++i) {
        const auto v = r.next_int(-5, 5);
        REQUIRE(v >= -5);
        REQUIRE(v <= 5);
    }
}

TEST_CASE("SimRandom's stream is pinned", "[simrand]") {
    // Changing these values changes every game and every replay: do it only
    // on purpose.
    SimRandom r(42);
    CHECK(r.next_u64() == 0xBDD732262FEB6E95ull);
    SimRandom d(42);
    CHECK(d.next_double() == 0.7415648787718233);
    SimRandom n(42);
    CHECK(n.next_int(1, 100) == 14);
}

TEST_CASE("Moho's random stream is std::mt19937's, seeded with the seed's low word", "[simrand]") {
    SimRandom r;
    r.set_mt19937(true);
    r.seed(5489);
    auto ref = reference_mt(5489);
    for (int i = 0; i < 9999; ++i) {
        REQUIRE(r.next_u32() == ref());
    }
    CHECK(r.next_u32() == 4123659995u);

    SimRandom wide;
    wide.set_mt19937(true);
    wide.seed(0xABCD000000000007ull);
    auto low = reference_mt(7);
    for (int i = 0; i < 10; ++i) {
        REQUIRE(wide.next_u32() == low());
    }
}

TEST_CASE("Moho's random stream turns its words into numbers as CRandomStream does", "[simrand]") {
    auto ref = reference_mt(42);
    SimRandom r;
    r.set_mt19937(true);
    r.seed(42);
    const osc::u32 w0 = ref();
    CHECK(r.next_double() == static_cast<double>(static_cast<float>(w0) * 0x1p-32f));
    const osc::u32 w1 = ref();
    CHECK(r.next_int(1, 6) == 1 + static_cast<osc::i64>((osc::u64{6} * w1) >> 32));
    const osc::u32 w2 = ref();
    CHECK(r.range(-2.0f, 3.0f) == -2.0f + SimRandom::mul_word(5.0f, w2) * 0x1p-32f);
    const osc::u64 hi = ref();
    const osc::u64 lo = ref();
    CHECK(r.next_u64() == ((hi << 32) | lo));

    CHECK(SimRandom::mul_word(0x800005p-24f, 1481428173u) == 740714560.0f);
    CHECK(SimRandom::mul_word(1.0f, 0xFFFFFFFFu) == 4294967296.0f);
    CHECK(SimRandom::mul_word(-3.0f, 0x80000001u) == -6442450944.0f);
}

TEST_CASE("Moho's random stream draws normals as CRandomStream::FRandGaussian does", "[simrand]") {
    SimRandom r;
    r.set_mt19937(true);
    r.seed(1);
    const auto bits = [](float v) { return std::bit_cast<osc::u32>(v); };
    CHECK(bits(r.gaussian()) == 0x3e1fcfafu);
    CHECK(r.words_drawn() == 4);
    CHECK(bits(r.gaussian()) == 0x3e9ce06bu);
    CHECK(r.words_drawn() == 4);
    CHECK(bits(r.gaussian()) == 0xbf116b0eu);
    CHECK(bits(r.gaussian()) == 0xbed94927u);
    CHECK(r.words_drawn() == 10);
    r.seed(1);
    CHECK(bits(r.gaussian()) == 0x3e1fcfafu);
}

TEST_CASE("A saved game keeps the normal its random stream holds back", "[simrand][save]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    SimRandom& r = sim.entity_registry().sim_random();
    r.set_mt19937(true);
    r.seed(1);
    (void)r.gaussian();

    osc::lua::LuaState lua2;
    osc::sim::SimState loaded(lua2.raw(), nullptr);
    REQUIRE(osc::sim::load_sim_state(loaded, osc::sim::save_sim_state(sim)).empty());
    SimRandom& again = loaded.entity_registry().sim_random();
    CHECK(std::bit_cast<osc::u32>(again.gaussian()) == 0x3e9ce06bu);
    CHECK(again.words_drawn() == 4);
}

// --- Scripts' randomness (M196) ----------------------------------------------

namespace {

// A sim Lua state wired as a session wires it.
struct SimLua {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    explicit SimLua(osc::u64 seed) {
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_sim_bindings(lua, sim);
        sim.set_seed(seed);
    }
    double number(const std::string& code) {
        auto r = lua.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
        const double v = lua_tonumber(lua.raw(), -1);
        lua_pop(lua.raw(), 1);
        return v;
    }
};

} // namespace

TEST_CASE("Sim scripts' Random draws from the session's seeded stream", "[simrand][lua]") {
    SimLua a(7), b(7);
    for (int i = 0; i < 20; ++i) {
        const double x = a.number("return Random()");
        REQUIRE(x >= 0.0);
        REQUIRE(x < 1.0);
        REQUIRE(x == b.number("return Random()"));
    }
    SimRandom expect(7);
    SimLua c(7);
    CHECK(c.number("return Random()") ==
          static_cast<double>(static_cast<float>(expect.next_double())));
    CHECK(c.number("return Random(1, 6)") == static_cast<double>(expect.next_int(1, 6)));

    for (int i = 0; i < 200; ++i) {
        const double one = a.number("return Random(5)"); // math.random's 1..n
        REQUIRE(one >= 1);
        REQUIRE(one <= 5);
        const double two = a.number("return Random(-3, 3)");
        REQUIRE(two >= -3);
        REQUIRE(two <= 3);
    }
    CHECK(a.number("return Random(4, 4)") == 4);
}

TEST_CASE("Sim math.random and math.randomseed leave the session's stream alone",
          "[simrand][lua]") {
    const bool mt = GENERATE(false, true);
    CAPTURE(mt);
    SimLua s(11);
    s.sim.set_moho_random(mt);
    SimLua plain(11);
    plain.sim.set_moho_random(mt);
    const osc::u64 state = s.sim.random().state();
    const osc::u64 rng = s.sim.checksum_parts().rng;
    s.number("math.randomseed(123) return 0");
    s.number("return math.random()");
    s.number("return math.random(10)");
    s.number("return math.random(20, 30)");
    CHECK(s.sim.random().state() == state);
    CHECK(s.sim.random().words_drawn() == 0);
    CHECK(s.sim.checksum_parts().rng == rng);
    for (int i = 0; i < 5; ++i) {
        CHECK(s.number("return Random()") == plain.number("return Random()"));
    }

    // The UI state's math.random never moves the sim's stream.
    const osc::u64 before = s.sim.random().state();
    osc::lua::LuaState ui;
    REQUIRE(ui.do_string("local x = math.random() local y = math.random(5)").ok());
    CHECK(s.sim.random().state() == before);
}

TEST_CASE("Sim math.random is a SimRandom of its own, seeded 1 until math.randomseed",
          "[simrand][lua]") {
    SimLua s(11);
    SimRandom expect(1);
    CHECK(s.number("return math.random()") == expect.range(0.0f, 1.0f));
    CHECK(s.number("return math.random(10)") == static_cast<double>(expect.next_int(1, 10)));
    CHECK(s.number("return math.random(20, 30)") == static_cast<double>(expect.next_int(20, 30)));
    CHECK(s.number("return math.random(-2147483648, 1073741824)") ==
          static_cast<double>(static_cast<float>(expect.next_int(INT32_MIN, 1073741824))));
    s.number("math.randomseed(9.9) return 0");
    SimRandom nine(9);
    CHECK(s.number("return math.random()") == nine.range(0.0f, 1.0f));
    CHECK(s.number("return math.random(1000)") == static_cast<double>(nine.next_int(1, 1000)));
    s.number("math.randomseed(-9.9) return 0");
    SimRandom minus_nine(static_cast<osc::u64>(osc::i64{-9}));
    CHECK(s.number("return math.random()") == minus_nine.range(0.0f, 1.0f));
    const double zero = s.number("math.randomseed(0) return math.random()");
    CHECK(zero == SimRandom(0).range(0.0f, 1.0f));
    CHECK(zero == s.number("math.randomseed(0/0) return math.random()"));
    CHECK(zero == s.number("math.randomseed(1e30) return math.random()"));
}

TEST_CASE("Sim math.random repeats after math.randomseed, each sim's state on its own",
          "[simrand][lua]") {
    SimLua a(11);
    SimLua b(11);
    const char* three = "return math.random(1000) * 1000000 + math.random(1000) * 1000 "
                        "+ math.random(1000)";
    a.number("math.randomseed(77) return 0");
    const double first = a.number(three);
    CHECK(a.number(three) != first);
    a.number("math.randomseed(77) return 0");
    CHECK(b.number("return math.random()") == SimRandom(1).range(0.0f, 1.0f));
    CHECK(a.number(three) == first);
    a.number("math.randomseed(77) return 0");
    CHECK(a.number("local three = function() " + std::string(three) +
                   " end return coroutine.wrap(three)()") == first);
}

TEST_CASE("Sim math.random refuses what Lua 5.0's does, in its words, drawing nothing",
          "[simrand][lua]") {
    SimLua s(11);
    const auto error = [&s](const std::string& call) {
        const auto r = s.lua.do_string("local ok, why = pcall(function() " + call +
                                       " end) assert(not ok) return why");
        REQUIRE(r.ok());
        std::string why = lua_tostring(s.lua.raw(), -1);
        lua_pop(s.lua.raw(), 1);
        return why;
    };
    CHECK(error("math.random(0)").find("interval is empty") != std::string::npos);
    CHECK(error("math.random(3, 2)").find("interval is empty") != std::string::npos);
    CHECK(error("math.random(1, 2, 3)").find("wrong number of arguments") != std::string::npos);
    CHECK(error("math.random('x')").find("number expected") != std::string::npos);
    CHECK(error("math.randomseed()").find("number expected") != std::string::npos);
    CHECK(s.number("return math.random()") == SimRandom(1).range(0.0f, 1.0f));
}

TEST_CASE("With Moho's random stream sim scripts' Random draws as Moho's does", "[simrand][lua]") {
    SimLua s(42);
    s.sim.set_moho_random(true);
    auto ref = reference_mt(42);
    CHECK(s.number("return Random()") == static_cast<double>(static_cast<float>(ref()) * 0x1p-32f));
    CHECK(s.number("return Random(6)") == static_cast<double>(1 + ((osc::u64{6} * ref()) >> 32)));
    CHECK(s.number("return Random(10, 20)") ==
          static_cast<double>(10 + ((osc::u64{11} * ref()) >> 32)));
    s.number("math.randomseed(9) return 0");
    CHECK(s.number("return Random(100)") ==
          static_cast<double>(1 + ((osc::u64{100} * ref()) >> 32)));
}

namespace {

/// Moho's Random(min, max) of a word: every step wraps as u32, the result read back signed.
double moho_random(osc::i32 min, osc::i32 max, osc::u32 word) {
    const osc::u32 span = static_cast<osc::u32>(max) + 1u - static_cast<osc::u32>(min);
    const auto offset = static_cast<osc::u32>((osc::u64{span} * word) >> 32);
    return static_cast<float>(static_cast<osc::i32>(static_cast<osc::u32>(min) + offset));
}

} // namespace

TEST_CASE("Random takes its bounds as Moho's does, out of order too, a word each time",
          "[simrand][lua]") {
    const bool mt = GENERATE(true, false);
    CAPTURE(mt);
    SimLua s(42);
    s.sim.set_moho_random(mt);
    SimRandom expect(42);
    expect.set_mt19937(mt);
    expect.seed(42);
    struct Call {
        const char* code;
        osc::i32 min;
        osc::i32 max;
    };
    for (const Call& call : {Call{"Random(1, 0)", 1, 0}, Call{"Random(5, 3)", 5, 3},
                             Call{"Random(0)", 1, 0}, Call{"Random(-1)", 1, -1},
                             Call{"Random(3, -3.9)", 3, -3}, Call{"Random(0/0)", 1, INT32_MIN}}) {
        CAPTURE(call.code);
        CHECK(s.number(std::string("return ") + call.code) ==
              moho_random(call.min, call.max, expect.next_u32()));
        CHECK(s.sim.random().digest() == expect.digest());
    }
    for (const Call& call : {Call{"Random(6)", 1, 6}, Call{"Random(1, 1)", 1, 1},
                             Call{"Random(-3.9, 7.9)", -3, 7}, Call{"Random(10, 20)", 10, 20}}) {
        CAPTURE(call.code);
        CHECK(s.number(std::string("return ") + call.code) ==
              static_cast<double>(expect.next_int(call.min, call.max)));
        CHECK(s.sim.random().digest() == expect.digest());
    }
}

TEST_CASE("Random refuses a third argument and what is no number, and draws nothing then",
          "[simrand][lua]") {
    SimLua s(42);
    s.sim.set_moho_random(true);
    const auto error = [&s](const std::string& call) {
        const auto r = s.lua.do_string("local ok, why = pcall(function() return " + call +
                                       " end) return not ok and why or 'no error'");
        REQUIRE(r.ok());
        std::string why = lua_tostring(s.lua.raw(), -1);
        lua_pop(s.lua.raw(), 1);
        return why;
    };
    CHECK(error("Random(1, 2, 3)")
              .find("Random([[min,] max])\n  expected between 0 and 2 args, but got 3") !=
          std::string::npos);
    CHECK(error("Random('6')").find("attempt to use as integer a string value") !=
          std::string::npos);
    CHECK(error("Random(nil)").find("attempt to use as integer a nil value") != std::string::npos);
    CHECK(error("Random(1, {})").find("attempt to use as integer a table value") !=
          std::string::npos);
    CHECK(s.sim.random().words_drawn() == 0);
    CHECK(error("Random(1, 2)") == "no error");
    CHECK(s.sim.random().words_drawn() == 1);
}

TEST_CASE("The sim's GetGameTimeSeconds is the tick as a float times a float's 0.1",
          "[lua][time]") {
    SimLua s(1);
    s.sim.set_victory_condition("sandbox");
    struct Row {
        osc::u32 tick;
        osc::u32 seconds;
    };
    for (const Row& row :
         {Row{0, 0x00000000u}, Row{1, 0x3DCCCCCDu}, Row{9, 0x3F666667u}, Row{10, 0x3F800000u},
          Row{13, 0x3FA66667u}, Row{25, 0x40200000u}, Row{26, 0x40266667u}}) {
        CAPTURE(row.tick);
        while (s.sim.tick_count() < row.tick) {
            s.sim.tick();
        }
        const auto seconds = static_cast<float>(s.number("return GetGameTimeSeconds()"));
        CHECK(std::bit_cast<osc::u32>(seconds) == row.seconds);
    }
}

TEST_CASE("Moho's random stream is in the sync checksum's rng part", "[simrand][checksum]") {
    SimLua a(3);
    SimLua b(3);
    a.sim.set_moho_random(true);
    b.sim.set_moho_random(true);
    CHECK(a.sim.checksum_parts().rng == b.sim.checksum_parts().rng);
    for (int i = 0; i < 700; ++i) {
        a.sim.random().next_u32();
        INFO("draw " << i);
        REQUIRE(a.sim.checksum_parts().rng != b.sim.checksum_parts().rng);
        b.sim.random().next_u32();
        REQUIRE(a.sim.checksum_parts().rng == b.sim.checksum_parts().rng);
    }
}

TEST_CASE("GenerateArmyStart takes an army's start from two words of Moho's stream, and "
          "InternalCreateArmy its new army's from two more",
          "[simrand][lua]") {
    SimLua s(42);
    s.sim.set_moho_random(true);
    std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1280);
    osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
    s.sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    s.sim.add_army("ARMY_1", "ARMY_1");
    s.sim.add_army("ARMY_2", "ARMY_2");
    const auto bits = [](float v) { return std::bit_cast<osc::u32>(v); };
    CHECK(s.sim.random().words_drawn() == 0);
    s.number("GenerateArmyStart(1) return 0");
    s.number("GenerateArmyStart(2) return 0");
    CHECK(s.sim.random().words_drawn() == 4);
    CHECK(bits(s.sim.get_army(0)->start_position().x) == 0x42cc9c93u);
    CHECK(bits(s.sim.get_army(0)->start_position().z) == 0x433cbb65u);
    CHECK(bits(s.sim.get_army(1)->start_position().x) == 0x435c4e68u);
    CHECK(bits(s.sim.get_army(1)->start_position().z) == 0x427cab76u);

    s.number("InternalCreateArmy('ARMY_3') return 0");
    CHECK(s.sim.random().words_drawn() == 6);
    REQUIRE(s.sim.get_army(2) != nullptr);
    CHECK(bits(s.sim.get_army(2)->start_position().x) == 0x432f8329u);
    CHECK(bits(s.sim.get_army(2)->start_position().z) == 0x433947ddu);
    s.number("InternalCreateArmy('ARMY_3') return 0");
    CHECK(s.sim.random().words_drawn() == 6);
}

TEST_CASE("SimRandom::digest includes Gaussian spare presence and exact value bits",
          "[simrand][checksum]") {
    const auto bits = [](osc::f32 v) { return std::bit_cast<osc::u32>(v); };
    const auto sync_raw_to = [](SimRandom& dst, const SimRandom& target, bool mt) {
        if (mt) {
            while (dst.words_drawn() < target.words_drawn()) {
                (void)dst.next_u32();
            }
            REQUIRE(dst.words_drawn() == target.words_drawn());
        } else {
            while (dst.state() != target.state()) {
                (void)dst.next_u32();
            }
            REQUIRE(dst.state() == target.state());
        }
    };

    for (const bool mt : {false, true}) {
        INFO("mt=" << mt);
        // 1. Cached spare vs same underlying generator draw count with no spare.
        SimRandom cached;
        SimRandom plain;
        cached.set_mt19937(mt);
        plain.set_mt19937(mt);
        cached.seed(42);
        plain.seed(42);
        (void)cached.gaussian();
        sync_raw_to(plain, cached, mt);

        CHECK(cached.digest() != plain.digest());
        const osc::u32 spare_bits = bits(cached.gaussian());
        const osc::u32 plain_bits = bits(plain.gaussian());
        CHECK(spare_bits != plain_bits);

        // 2. Consuming the spare leaves stale gaussian_ behind; digest must ignore it and match a
        //    generator at the same draw count that never cached a spare.
        SimRandom stale;
        SimRandom clean;
        stale.set_mt19937(mt);
        clean.set_mt19937(mt);
        stale.seed(123);
        clean.seed(123);
        (void)stale.gaussian();
        (void)stale.gaussian(); // has_gaussian_ is now false, gaussian_ still holds the spare
        sync_raw_to(clean, stale, mt);
        CHECK(stale.digest() == clean.digest());
        CHECK(bits(stale.gaussian()) == bits(clean.gaussian()));

        // Reseeding clears has_gaussian_ without zeroing gaussian_; stale bits must not leak.
        stale.seed(99);
        clean.seed(99);
        CHECK(stale.digest() == clean.digest());

        // 3. Same underlying generator state with has_gaussian_ == true on both, but differing
        //    spare float bits (via saved snapshot mutation), must produce distinct digests.
        osc::lua::LuaState lua_src;
        osc::sim::SimState src(lua_src.raw(), nullptr);
        SimRandom& src_rng = src.entity_registry().sim_random();
        src_rng.set_mt19937(mt);
        src_rng.seed(7);
        (void)src_rng.gaussian();

        SimRandom peek;
        peek.set_mt19937(mt);
        peek.seed(7);
        (void)peek.gaussian();
        const osc::u32 orig_spare_bits = bits(peek.gaussian());

        std::vector<osc::u8> snap = osc::sim::save_sim_state(src);
        std::vector<osc::u8> mutated = snap;
        // Locate the serialized (f32 gaussian_, bool has_gaussian_ = 1) sequence at the end of
        // StateIO::save(SimState) before save_path_maps (which writes a single 0 byte with no map).
        osc::u8 needle[5];
        std::memcpy(needle, &orig_spare_bits, 4);
        needle[4] = 1;
        size_t match_pos = mutated.size();
        size_t match_count = 0;
        for (size_t i = 0; i + sizeof(needle) <= mutated.size(); ++i) {
            if (std::memcmp(mutated.data() + i, needle, sizeof(needle)) == 0) {
                match_pos = i;
                ++match_count;
            }
        }
        REQUIRE(match_count == 1);
        const osc::u32 flipped_bits = orig_spare_bits ^ 1u;
        std::memcpy(mutated.data() + match_pos, &flipped_bits, 4);

        osc::lua::LuaState lua_orig;
        osc::lua::LuaState lua_mut;
        osc::sim::SimState loaded_orig(lua_orig.raw(), nullptr);
        osc::sim::SimState loaded_mut(lua_mut.raw(), nullptr);
        REQUIRE(osc::sim::load_sim_state(loaded_orig, snap).empty());
        REQUIRE(osc::sim::load_sim_state(loaded_mut, mutated).empty());

        SimRandom& r_orig = loaded_orig.entity_registry().sim_random();
        SimRandom& r_mut = loaded_mut.entity_registry().sim_random();
        CHECK(r_orig.state() == r_mut.state());
        CHECK(r_orig.words_drawn() == r_mut.words_drawn());
        CHECK(r_orig.digest() != r_mut.digest());
        CHECK(bits(r_orig.gaussian()) == orig_spare_bits);
        CHECK(bits(r_mut.gaussian()) == flipped_bits);
        // Once the spare is consumed on both, digests match again.
        CHECK(r_orig.digest() == r_mut.digest());
    }
}

TEST_CASE("SimRandom::digest distinguishes all 2,000 Gaussian spare pairs for SplitMix64 and "
          "MT19937",
          "[simrand][checksum]") {
    const auto bits = [](osc::f32 v) { return std::bit_cast<osc::u32>(v); };
    for (const bool mt : {false, true}) {
        INFO("mt=" << mt);
        int differing_next_draws = 0;
        int digest_collisions = 0;
        int stale_mismatches = 0;
        for (osc::u64 seed = 1; seed <= 2000; ++seed) {
            SimRandom a;
            SimRandom b;
            a.set_mt19937(mt);
            b.set_mt19937(mt);
            a.seed(seed);
            b.seed(seed);

            (void)a.gaussian(); // caches spare
            if (mt) {
                while (b.words_drawn() < a.words_drawn()) {
                    (void)b.next_u32();
                }
            } else {
                while (b.state() != a.state()) {
                    (void)b.next_u32();
                }
            }

            const osc::u64 da = a.digest();
            const osc::u64 db = b.digest();
            const osc::u32 ga = bits(a.gaussian());
            const osc::u32 gb = bits(b.gaussian());
            if (ga != gb) {
                ++differing_next_draws;
                if (da == db) {
                    ++digest_collisions;
                }
            }

            // After consuming a's spare, a has stale gaussian_ with has_gaussian_ == false;
            // a fresh generator advanced to the same draw count must match a's digest.
            SimRandom c;
            c.set_mt19937(mt);
            c.seed(seed);
            if (mt) {
                while (c.words_drawn() < a.words_drawn()) {
                    (void)c.next_u32();
                }
            } else {
                while (c.state() != a.state()) {
                    (void)c.next_u32();
                }
            }
            if (a.digest() != c.digest()) {
                ++stale_mismatches;
            }
        }
        CHECK(differing_next_draws == 2000);
        CHECK(digest_collisions == 0);
        CHECK(stale_mismatches == 0);
    }
}
