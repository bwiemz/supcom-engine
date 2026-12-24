#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "core/game_state.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/session_clients.hpp"
#include "sim/sim_state.hpp"
#include "ui/console.hpp"
#include "ui/keymap.hpp"
#include "ui/ui_control.hpp"
#include "ui/ui_dispatch.hpp"

#include <GLFW/glfw3.h>

#include <string>
#include <vector>

extern "C" {
#include <lua.h>
}

using osc::u32;
using osc::ui::Console;
using osc::ui::KeyMapRegistry;
using osc::ui::parse_console_command;
using Tokens = std::vector<std::string>;

namespace {

Tokens tokens_of(std::string_view line, std::string* rest = nullptr) {
    Tokens t;
    std::string r;
    parse_console_command(line, t, r);
    if (rest) *rest = r;
    return t;
}

} // namespace

TEST_CASE("Console lines parse as Moho's CON_ParseCommand", "[ui][console]") {
    // The lines as constants: MSVC's preprocessor mangles raw strings with
    // escapes inside a macro's arguments.
    // Retail's key actions: a quote mid-token is a character.
    const std::string retail_action = R"(UI_Lua import("/lua/ui/uimain.lua").EscapeHandler())";
    const std::string retail_code = R"(import("/lua/ui/uimain.lua").EscapeHandler())";
    CHECK(tokens_of(retail_action) == Tokens{"UI_Lua", retail_code});
    CHECK(tokens_of("  foo   bar\tbaz ") == Tokens{"foo", "bar", "baz"});
    // A token opened by a quote runs to the next one, with escapes.
    const std::string quoted = R"(say "hello world" x)";
    const std::string escaped = R"(a "b \"c\" \\d" e)";
    const std::string unescaped = R"(b "c" \d)";
    const std::string unclosed = R"("unclosed to the end)";
    const std::string leading_quote = R"(\"x y)";
    CHECK(tokens_of(quoted) == Tokens{"say", "hello world", "x"});
    CHECK(tokens_of(escaped) == Tokens{"a", unescaped, "e"});
    CHECK(tokens_of(unclosed) == Tokens{"unclosed to the end"});
    CHECK(tokens_of(leading_quote) == Tokens{"\"x", "y"});
    // `;` ends a command; `#` and `//` end the line (a lone `/` doesn't).
    std::string rest;
    CHECK(tokens_of("a 1; b 2", &rest) == Tokens{"a", "1"});
    CHECK(rest == " b 2");
    const std::string quoted_semicolon = R"(a "x;y" z)";
    CHECK(tokens_of(quoted_semicolon) == Tokens{"a", "x;y", "z"});
    CHECK(tokens_of("a # b") == Tokens{"a"});
    CHECK(tokens_of("a // b") == Tokens{"a"});
    CHECK(tokens_of("a/b /c") == Tokens{"a/b", "/c"});
    CHECK(tokens_of("").empty());
}

TEST_CASE("The console runs each command of a line, by name in any case", "[ui][console]") {
    Console console;
    std::vector<Tokens> ran;
    console.add("Echo", [&](lua_State*, const Tokens& args) { ran.push_back(args); });
    CHECK(console.has("echo"));
    CHECK_FALSE(console.has("Nope"));
    console.execute(nullptr, "echo 1; ECHO 2 3;; nope 4; Echo \"5 6\"");
    REQUIRE(ran.size() == 3);
    CHECK(ran[0] == Tokens{"echo", "1"});
    CHECK(ran[1] == Tokens{"ECHO", "2", "3"});
    CHECK(ran[2] == Tokens{"Echo", "5 6"});
    ran.clear();
    console.execute(nullptr, "# only a comment");
    console.execute(nullptr, "");
    CHECK(ran.empty());
}

TEST_CASE("Key chords parse and bind as Moho's CUIKeyHandler", "[ui][keymap]") {
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    KeyMapRegistry km;
    CHECK(km.key_name(0x1B) == "Unknown1B");
    REQUIRE(lua.do_string(R"(names = { ['1B'] = 'Esc', ['10'] = 'Shift', ['41'] = 'A',
                                       ['0x70'] = 'F1', ['6B'] = 'NumPlus', ['100'] = 'Bad' })")
                .ok());
    lua_getglobal(L, "names");
    km.set_key_names(L, -1);
    lua_pop(L, 1);
    CHECK(km.key_name(0x1B) == "Esc");
    CHECK(km.key_name(0x70) == "F1");

    CHECK(km.parse("Esc") == 0x1B);
    CHECK(km.parse("esc") == 0x1B);
    const auto ctrl_shift_a =
        static_cast<osc::i32>(0x41u | KeyMapRegistry::kCtrl | KeyMapRegistry::kShift);
    CHECK(km.parse("Ctrl-Shift-A") == ctrl_shift_a);
    CHECK(km.parse("shift-CTRL-a") == ctrl_shift_a);
    CHECK(km.parse("Alt-F1") == static_cast<osc::i32>(0x70u | KeyMapRegistry::kAlt));
    CHECK(km.parse("Nope") == -1);
    CHECK(km.parse("Ctrl-Nope") == -1);
    CHECK(km.parse("") == 0);
    CHECK(km.parse("Meta-A") == 0x41); // an unknown modifier is warned about, not kept

    CHECK(KeyMapRegistry::chord(GLFW_KEY_ESCAPE, 0) == 0x1Bu);
    CHECK(KeyMapRegistry::chord(GLFW_KEY_A, GLFW_MOD_SHIFT | GLFW_MOD_CONTROL) ==
          static_cast<u32>(ctrl_shift_a));
    CHECK(KeyMapRegistry::chord(GLFW_KEY_KP_ADD, GLFW_MOD_ALT) == (0x6Bu | KeyMapRegistry::kAlt));

    REQUIRE(lua.do_string(R"(
        first = { Esc = { action = 'UI_Lua one()' }, ['Ctrl-Shift-A'] = { action = 'two', keyRepeat = true },
                  A = {} }
        second = { esc = { action = 'three' } }
    )")
                .ok());
    lua_getglobal(L, "first");
    km.add(L, -1);
    lua_pop(L, 1);
    REQUIRE(km.action(0x1B));
    CHECK(*km.action(0x1B) == "UI_Lua one()");
    REQUIRE(km.action(static_cast<u32>(ctrl_shift_a)));
    CHECK(*km.action(static_cast<u32>(ctrl_shift_a)) == "two");
    CHECK(km.repeats(static_cast<u32>(ctrl_shift_a)));
    CHECK_FALSE(km.repeats(0x1B));
    REQUIRE(km.action(0x41)); // bound, to nothing
    CHECK(km.action(0x41)->empty());
    CHECK(km.action(0x10) == nullptr);
    // A later table overwrites a chord; removing a table unbinds its chords.
    lua_getglobal(L, "second");
    km.add(L, -1);
    lua_pop(L, 1);
    CHECK(*km.action(0x1B) == "three");
    lua_getglobal(L, "first");
    km.remove(L, -1);
    lua_pop(L, 1);
    CHECK(km.action(0x1B) == nullptr);
    CHECK(km.action(static_cast<u32>(ctrl_shift_a)) == nullptr);
    CHECK_FALSE(km.repeats(static_cast<u32>(ctrl_shift_a)));
    CHECK(km.size() == 0);
}

TEST_CASE("The sim rate: an integer game speed, 10^(rate/10) times normal", "[ui][console]") {
    osc::GameStateManager mgr;
    CHECK(mgr.sim_rate() == 0);
    CHECK(mgr.speed() == 1.0);
    mgr.set_sim_rate(10);
    CHECK_THAT(mgr.speed(), Catch::Matchers::WithinRel(10.0, 1e-12));
    mgr.set_sim_rate(-10);
    CHECK_THAT(mgr.speed(), Catch::Matchers::WithinRel(0.1, 1e-12));
    mgr.set_sim_rate(-11);
    CHECK(mgr.sim_rate() == -10);
    mgr.set_sim_rate(60);
    CHECK(mgr.sim_rate() == 50);
    // A new game starts at normal speed, its rate and speed together.
    mgr.transition_to(osc::GameState::GAME, nullptr);
    CHECK(mgr.sim_rate() == 0);
    CHECK(mgr.speed() == 1.0);

    // Through the console and the Lua globals, as retail reaches it.
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    Console console;
    osc::lua::register_console_commands(console);
    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &mgr);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "__osc_console");
    lua_pushlightuserdata(L, &console);
    lua_rawset(L, LUA_REGISTRYINDEX);
    const auto rate_after = [&](const char* code) {
        REQUIRE(lua.do_string(code).ok());
        return mgr.sim_rate();
    };
    CHECK(rate_after("ConExecute('WLD_ResetSimRate')") == 0);
    CHECK(rate_after("ConExecute('WLD_IncreaseSimRate') ConExecute('wld_increasesimrate')") == 2);
    CHECK(rate_after("ConExecute('WLD_DecreaseSimRate')") == 1);
    CHECK(rate_after("ConExecute('WLD_GameSpeed -4')") == -4);
    CHECK(rate_after("ConExecute('WLD_GameSpeed')") == -4); // usage only
    CHECK(rate_after("SetGameSpeed(0)") == 0);              // retail's cutscenes: normal speed
    CHECK(rate_after("SetGameSpeed(3)") == 3);
    REQUIRE(lua.do_string("assert(GetGameSpeed() == 3)").ok());
    CHECK(rate_after("ConExecute('UI_Lua SetGameSpeed(5)')") == 5);
    CHECK(rate_after("ConExecuteSave('UI_Lua SetGameSpeed(6) ; WLD_DecreaseSimRate')") == 5);
}

TEST_CASE("GetSimRate answers the game speed the sim runs at", "[ui][console]") {
    // Moho's client manager's GetSimRate: the game speed GetGameSpeed
    // answers, lowered to a slower client's (none is here). Not the ticks
    // per second: it had answered 10 at every speed.
    osc::GameStateManager mgr;
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &mgr);
    lua_rawset(L, LUA_REGISTRYINDEX);
    mgr.transition_to(osc::GameState::GAME, nullptr); // GetSimRate answers in a session only
    CHECK(lua.do_string("assert(GetSimRate() == 0, GetSimRate())").ok());
    mgr.set_sim_rate(4);
    CHECK(lua.do_string("assert(GetSimRate() == 4 and GetGameSpeed() == 4, GetSimRate())").ok());
    CHECK(lua.do_string("SetGameSpeed(-3) assert(GetSimRate() == -3, GetSimRate())").ok());
}

TEST_CASE("The original's game speed stops at +10 and FAF's at +50, and a script's request is kept",
          "[ui][console]") {
    osc::GameStateManager mgr;
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    Console console;
    osc::lua::register_console_commands(console);
    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &mgr);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "__osc_console");
    lua_pushlightuserdata(L, &console);
    lua_rawset(L, LUA_REGISTRYINDEX);
    mgr.transition_to(osc::GameState::GAME, nullptr);
    const auto answer = [&](const char* function) {
        lua_getglobal(L, function);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        const auto rate = static_cast<int>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return rate;
    };
    for (const bool faf : {false, true}) {
        CAPTURE(faf);
        sim.set_faf_exe(faf);
        const int limit = faf ? 50 : 10;

        REQUIRE(lua.do_string("ConExecute('WLD_GameSpeed 60')").ok());
        CHECK(answer("GetGameSpeed") == limit);
        CHECK(mgr.sim_rate() == limit);
        REQUIRE(lua.do_string("ConExecute('WLD_IncreaseSimRate')").ok());
        CHECK(answer("GetGameSpeed") == limit);
        REQUIRE(lua.do_string("ConExecute('WLD_GameSpeed -60')").ok());
        CHECK(answer("GetGameSpeed") == -10);
        REQUIRE(lua.do_string("for i = 1, 70 do ConExecute('WLD_IncreaseSimRate') end").ok());
        CHECK(answer("GetGameSpeed") == limit);
        CHECK(mgr.sim_rate() == limit);

        REQUIRE(lua.do_string("SetGameSpeed(60)").ok());
        CHECK(answer("GetGameSpeed") == 60);
        CHECK(answer("GetSimRate") == limit);
        CHECK_THAT(mgr.speed(), Catch::Matchers::WithinRel(faf ? 1e5 : 10.0, 1e-12));
        REQUIRE(lua.do_string("ConExecute('WLD_DecreaseSimRate')").ok());
        CHECK(answer("GetGameSpeed") == 59);
        REQUIRE(lua.do_string("SetGameSpeed(-20)").ok());
        CHECK(answer("GetGameSpeed") == -20);
        CHECK(answer("GetSimRate") == -20);
        CHECK_THAT(mgr.speed(), Catch::Matchers::WithinRel(0.01, 1e-12));

        mgr.set_sim_rate(50);
        CHECK(answer("GetGameSpeed") == 50);
        CHECK(answer("GetSimRate") == 50);
    }
}

TEST_CASE("In a single-player game each speed asked for is heard by uimain, as Moho's client "
          "manager tells it",
          "[ui][console]") {
    osc::GameStateManager mgr;
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    Console console;
    osc::lua::register_console_commands(console);
    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &mgr);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "__osc_console");
    lua_pushlightuserdata(L, &console);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(lua.do_string("heard = {}\n"
                          "function NoteGameSpeedChanged(client, speed)\n"
                          "    table.insert(heard, client .. ':' .. speed)\n"
                          "end\n"
                          "lines = {}\n"
                          "AddConsoleOutputReciever(function(text) table.insert(lines, text) end)\n"
                          "SetGameSpeed(4)")
                .ok());
    osc::lua::pump_speed_changes(L);
    REQUIRE(lua.do_string("assert(table.getn(heard) == 0, 'no game: ' .. table.getn(heard))").ok());

    mgr.transition_to(osc::GameState::GAME, nullptr);
    REQUIRE(lua.do_string("SetGameSpeed(0) SetGameSpeed(2) SetGameSpeed(2)\n"
                          "ConExecute('WLD_IncreaseSimRate') ConExecute('WLD_ResetSimRate')\n"
                          "ConExecute('WLD_ResetSimRate') ConExecute('WLD_GameSpeed -3')\n"
                          "ConExecute('WLD_GameSpeed 60') SetGameSpeed(60)")
                .ok());
    REQUIRE(lua.do_string("assert(table.getn(heard) == 0, 'heard as the frame pumps')").ok());
    osc::lua::pump_speed_changes(L);
    CHECK(lua.do_string("local all = table.concat(heard, ' ')\n"
                        "assert(all == '1:0 1:2 1:2 1:3 1:0 1:-3 1:10 1:60', all)")
              .ok());
    osc::lua::pump_speed_changes(L);
    CHECK(lua.do_string("assert(table.getn(heard) == 8, table.getn(heard))").ok());
    CHECK(lua.do_string(
                 "ConExecute('WLD_GameSpeed')\n"
                 "assert(lines[1] == 'WLD_GameSpeed <int> - set current game speed', lines[1])")
              .ok());
}

TEST_CASE("ConTextMatches lists the console's names starting with the text", "[ui][console]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    Console console;
    for (const char* name : {"UI_Lua", "ui_ShowRenameDialog", "UI_TrackUnit", "WLD_GameSpeed"}) {
        console.add(name, [](lua_State*, const std::vector<std::string>&) {});
    }
    CHECK(console.matches("ui_") == Tokens{"UI_Lua", "ui_ShowRenameDialog", "UI_TrackUnit"});
    CHECK(console.matches("UI_T") == Tokens{"UI_TrackUnit"});
    CHECK(console.matches("").empty());
    CHECK(console.matches("x").empty());

    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_console");
    lua_pushlightuserdata(L, &console);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(lua.do_string("local m = ConTextMatches('wld') "
                          "assert(table.getn(m) == 1 and m[1] == 'WLD_GameSpeed') "
                          "assert(table.getn(ConTextMatches('')) == 0)")
                .ok());
}

TEST_CASE("UIDispatch: grave/tilde opens console without paired CHAR closing it", "[ui][console]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    osc::ui::KeyMapRegistry keymap;
    osc::ui::UIDispatch dispatch;
    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_keymap_registry");
    lua_pushlightuserdata(L, &keymap);
    lua_rawset(L, LUA_REGISTRYINDEX);

    // Mirror FA's uimain.lua:ToggleConsole() + console.lua's Edit control whose
    // OnCharPressed(96) closes the console and drops keyboard focus.
    REQUIRE(lua.do_string(R"(
        console_open = false
        console_edit = setmetatable({}, { __index = moho.edit_methods })
        InternalCreateEdit(console_edit, GetFrame(0))
        console_edit.OnCharPressed = function(self, charcode)
            if charcode == 96 then
                moho.control_methods.AbandonKeyboardFocus(self)
                console_open = false
                return true
            end
            return false
        end
        function import(path)
            if path == '/lua/ui/uimain.lua' then
                return {
                    ToggleConsole = function()
                        console_open = not console_open
                        if console_open then
                            console_edit:AcquireFocus()
                        else
                            moho.control_methods.AbandonKeyboardFocus(console_edit)
                        end
                    end
                }
            end
            return {}
        end
    )")
                .ok());

    // First grave keypress: GLFW sends KEY_DOWN(96) followed by CHAR(96) in the same frame.
    dispatch.on_key(GLFW_KEY_GRAVE_ACCENT, GLFW_PRESS, 0);
    dispatch.on_char(96);
    dispatch.dispatch_events(L, registry);
    CHECK(lua.do_string("assert(console_open == true)").ok());
    CHECK(registry.keyboard_focus() != nullptr);

    // Typing after opening works normally.
    dispatch.on_key(GLFW_KEY_A, GLFW_PRESS, 0);
    dispatch.on_char('a');
    dispatch.dispatch_events(L, registry);
    CHECK(lua.do_string("assert(console_edit:GetText() == 'a')").ok());

    // Second grave keypress while focused closes the console via OnCharPressed(96).
    dispatch.on_key(GLFW_KEY_GRAVE_ACCENT, GLFW_PRESS, 0);
    dispatch.on_char(96);
    dispatch.dispatch_events(L, registry);
    CHECK(lua.do_string("assert(console_open == false)").ok());
    CHECK(registry.keyboard_focus() == nullptr);
}
