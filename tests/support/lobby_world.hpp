#pragma once

#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/net_lobby.hpp"
#include "sim/sim_state.hpp"
#include "ui/ui_control.hpp"

extern "C" {
#include <lua.h>
}

#include <chrono>
#include <string>
#include <thread>

namespace osc::test::lobby_world {

inline const char* kTestComm = R"(
    TestComm = {
        Hosting = function(self) self.hosted = true end,
        ConnectionToHostEstablished = function(self, me, name, host)
            self.me, self.myname, self.host = me, name, host
        end,
        EstablishedPeers = function(self, uid, peers)
            self.established = self.established or {}
            self.established[uid] = peers
        end,
        DataReceived = function(self, data)
            self.got = self.got or {}
            table.insert(self.got, data)
        end,
        PeerDisconnected = function(self, name, id) self.left = {name, id} end,
        Ejected = function(self, reason) self.ejected = reason end,
        ConnectionFailed = function(self, reason) self.failed = reason end,
        LaunchFailed = function(self, reason) self.launch_failed = reason end,
    }
    TestComm.__index = TestComm
    setmetatable(TestComm, {__index = moho.lobby_methods})
    function NewLobby(name) return InternalCreateLobby(TestComm, 'UDP', 0, 8, name, nil, nil) end
    function Has(list, value)
        for _, v in list or {} do if v == value then return true end end
        return false
    end
)";

struct World {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    osc::ui::UIControlRegistry ui_registry;
    World() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_ui_bindings(state, ui_registry);
        REQUIRE(state.do_string(kTestComm));
    }
    ~World() { osc::lua::close_net_lobbies(state.raw()); }
    bool run(const std::string& code) {
        auto r = state.do_string(code);
        UNSCOPED_INFO(code << (r.ok() ? std::string() : "\n" + r.error().message));
        return r.ok();
    }
    bool until(const std::string& condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            osc::lua::pump_net_lobbies(state.raw(), osc::lua::net_lobby_clock_ms());
            if (!run("__done = (" + condition + ") and true or false")) {
                return false;
            }
            lua_getglobal(state.raw(), "__done");
            const bool done = lua_toboolean(state.raw(), -1) != 0;
            lua_pop(state.raw(), 1);
            if (done) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        UNSCOPED_INFO("timed out waiting for: " << condition);
        return false;
    }
};

struct MpGuard {
    MpGuard() { osc::lua::mp_teardown(); }
    ~MpGuard() { osc::lua::mp_teardown(); }
    MpGuard(const MpGuard&) = delete;
    MpGuard& operator=(const MpGuard&) = delete;
};

} // namespace osc::test::lobby_world
