// --binding-tail-test: engine calls from retail's scripts that the binding
// coverage ratchet listed as missing (M184's tail), as Moho answers them.
//
// On dry ground away from the starts: ARMY_1's platoon of a transport (in
// the scout squad, named in lower case as retail's landing AI names it), a
// marine (attack) and a second transport left unassigned, and a ferry
// beacon; ARMY_2's two power generators 60 apart, which ARMY_1 scries.
// Platoon transport orders go to squads Attack to Scout only;
// FlushIntelInRect makes ARMY_1 forget the generator in its rect (and what
// it saw of it) but not the other; PickBestAttackVector chooses among the
// brain's attack vectors.

#include "integration_tests.hpp"
#include "intel_probe.hpp"
#include "render_probe.hpp"
#include "tick_until.hpp"

#include "lua/lua_state.hpp"
#include "sim/entity_registry.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

#include <lua.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>
#include <string>

namespace osc::test {

void test_binding_tail(TestContext& ctx) {
    spdlog::info("=== BINDING TAIL TEST: retail's last missing engine calls ===");
    Tally t;
    const auto spot = quiet_spot(ctx.sim);
    if (!spot) {
        t.check(false, "dry ground 60 from every unit");
        return;
    }
    const f32 sx = spot->x;
    const f32 sz = spot->z;
    const auto check = [&](const std::string& what, const std::string& code) {
        const auto ran = ctx.lua_state.do_string(code);
        t.check(static_cast<bool>(ran), ran ? what : what + ": " + ran.error().message);
    };
    const auto first_order = [&](sim::EntityId id) -> std::optional<sim::CommandType> {
        const auto* e = ctx.sim.entity_registry().find(id);
        if (!e || !e->is_unit()) return std::nullopt;
        const auto& queue = static_cast<const sim::Unit*>(e)->command_queue();
        if (queue.empty()) return std::nullopt;
        return queue.front().type;
    };

    const sim::EntityId transport =
        spawn_unit(ctx, "__osc_bt_transport", "uea0107", "ARMY_1", {sx, sz});
    const sim::EntityId marine =
        spawn_unit(ctx, "__osc_bt_marine", "uel0106", "ARMY_1", {sx + 6, sz});
    const sim::EntityId idle = spawn_unit(ctx, "__osc_bt_idle", "uea0107", "ARMY_1", {sx - 8, sz});
    (void)spawn_unit(ctx, "__osc_bt_beacon", "ueb5102", "ARMY_1", {sx + 20, sz - 30});
    const sim::EntityId near_gen =
        spawn_unit(ctx, "__osc_bt_near", "ueb1101", "ARMY_2", {sx + 40, sz + 60});
    (void)spawn_unit(ctx, "__osc_bt_far", "ueb1101", "ARMY_2", {sx - 20, sz + 60});
    check("setup: a platoon, squads named in any case", R"(
        local brain = ArmyBrains[1]
        __osc_bt_platoon = brain:MakePlatoon('binding tail', 'none')
        brain:AssignUnitsToPlatoon(__osc_bt_platoon, {__osc_bt_transport}, 'scout', 'None')
        brain:AssignUnitsToPlatoon(__osc_bt_platoon, {__osc_bt_marine}, 'Attack', 'None')
        brain:AssignUnitsToPlatoon(__osc_bt_platoon, {__osc_bt_idle}, 'Unassigned', 'None')
        for _, name in {'Scout', 'SCOUT', 'scout'} do
            local n = table.getn(__osc_bt_platoon:GetSquadUnits(name))
            if n ~= 1 then error(name .. ' squad has ' .. n) end
        end
        if not __osc_bt_platoon:GetSquadPosition('attack') then error('no attack squad') end
    )");

    // UnloadAllAtLocation: the scout squad's transport takes one unload
    // order; the unassigned one, and the marine, none.
    check("UnloadAllAtLocation orders the squads' transports", fmt::format(R"(
        __osc_bt_unload = __osc_bt_platoon:UnloadAllAtLocation({{{}, 0, {}}})
        if type(__osc_bt_unload) ~= 'number' then error('no command: ' .. tostring(__osc_bt_unload)) end
        if not __osc_bt_platoon:IsCommandsActive(__osc_bt_unload) then error('not active') end
        if pcall(__osc_bt_platoon.UnloadAllAtLocation, __osc_bt_platoon, {{0/0, 0, 0}}) then
            error('a point that is not one was taken')
        end
    )",
                                                                           sx + 40, sz));
    t.check(first_order(transport) == sim::CommandType::TransportUnload,
            "the scout squad's transport unloads");
    t.check(!first_order(idle), "the unassigned transport has no order");
    t.check(!first_order(marine), "the marine has no unload order");

    // UseFerryBeacon: the marine (LAND) waits at the beacon; air stays.
    check("UseFerryBeacon sends the category to the beacon", R"(
        local cmd = __osc_bt_platoon:UseFerryBeacon(categories.LAND, __osc_bt_beacon)
        if type(cmd) ~= 'number' then error('no command: ' .. tostring(cmd)) end
        if __osc_bt_platoon:UseFerryBeacon(categories.NAVAL, __osc_bt_beacon) then
            error('a command for no unit')
        end
    )");
    t.check(first_order(marine) == sim::CommandType::WaitForFerry,
            "the marine waits for a ferry at the beacon");

    // FlushIntelInRect. ARMY_1 scries both generators; OnIntelChange logged.
    check("intel log", R"(
        __osc_bt_log = {}
        local brain = ArmyBrains[1]
        local original = brain.OnIntelChange
        brain.OnIntelChange = function(self, blip, recon, val)
            table.insert(__osc_bt_log, {source = blip:GetSource(), recon = recon, val = val})
            if original then return original(self, blip, recon, val) end
        end
        function __osc_bt_logged(unit, recon, val)
            for _, e in __osc_bt_log do
                if e.source == unit and e.recon == recon and e.val == val then return true end
            end
            return false
        end
    )");
    bool scrying = true;
    const auto next = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            if (scrying)
                check("scry", fmt::format("CreateVisibleAreaAtPoint(1, {0}, 0, {1}, 8, 0.1)\n"
                                          "CreateVisibleAreaAtPoint(1, {2}, 0, {1}, 8, 0.1)\n",
                                          sx + 40, sz + 60, sx - 20));
            ctx.sim.tick();
        }
    };
    const int cycle = static_cast<int>(ctx.sim.army_count()) + 1;
    next(cycle);
    check("both generators are in sight", R"(
        for _, u in {__osc_bt_near, __osc_bt_far} do
            local blip = u:GetBlip(1)
            if not blip or not blip:IsSeenEver(1) then error('not seen') end
        end
    )");
    const std::string flush = fmt::format("__osc_bt_log = {{}}\nFlushIntelInRect({}, {}, {}, {})\n",
                                          sx + 30, sz + 50, sx + 50, sz + 70);
    check("a flush in sight loses what was seen, and says so", flush + R"(
        if __osc_bt_near:GetBlip(1) then error('still held') end
        if not __osc_bt_logged(__osc_bt_near, 'LOSNow', false) then error('no LOSNow lost') end
        if not __osc_bt_far:GetBlip(1):IsSeenEver(1) then error('the other forgotten too') end
    )");
    const auto& events = ctx.sim.intel_flush_events();
    t.check(events.size() == 1 && events[0].forgotten.size() == 1 &&
                events[0].forgotten[0].first == near_gen && (events[0].forgotten[0].second & 1u),
            "the flush is handed on for the renderer: army 1 forgot the near generator");
    next(cycle);
    t.check(ctx.sim.intel_flush_events().empty(), "the tick's flushes are forgotten after it");
    check("still in sight, it is seen again", R"(
        if not __osc_bt_logged(__osc_bt_near, 'LOSNow', true) then error('no LOSNow again') end
        if not __osc_bt_near:GetBlip(1):IsSeenEver(1) then error('not seen ever') end
    )");
    scrying = false;
    tick_until(ctx, "both generators go out of sight", 20,
               "not __osc_bt_near:GetBlip(1):IsSeenNow(1) and "
               "not __osc_bt_far:GetBlip(1):IsSeenNow(1)");
    check("out of sight, both are remembered", R"(
        for _, u in {__osc_bt_near, __osc_bt_far} do
            local blip = u:GetBlip(1)
            if not blip or not blip:IsSeenEver(1) then error('forgotten') end
        end
    )");
    check("a flush out of sight forgets the one in the rect", flush + R"(
        if __osc_bt_near:GetBlip(1) then error('the near generator has a blip') end
        if table.getn(__osc_bt_log) ~= 0 then error('intel changed out of sight') end
        local far = __osc_bt_far:GetBlip(1)
        if not far or not far:IsSeenEver(1) then error('the far generator forgotten') end
    )");
    check("GetUnitsAroundPoint finds any army's units the brain knows of",
          fmt::format(R"(
        local brain = ArmyBrains[1]
        local function has(list, unit)
            for _, u in list do
                if u == unit then return true end
            end
            return false
        end
        local remembered, forgotten = {{{0}, 0, {1}}}, {{{2}, 0, {1}}}
        if not has(brain:GetUnitsAroundPoint(categories.STRUCTURE, remembered, 10), __osc_bt_far) then
            error('a remembered enemy is not found')
        end
        if not has(brain:GetUnitsAroundPoint(categories.STRUCTURE, remembered, 10, 'Enemy'), __osc_bt_far) then
            error('a remembered enemy is not an enemy')
        end
        if table.getn(brain:GetUnitsAroundPoint(categories.STRUCTURE, remembered, 10, 'Ally')) ~= 0 then
            error('an enemy is an ally')
        end
        if brain:GetNumUnitsAroundPoint(categories.STRUCTURE, remembered, 10) ~= 1 then
            error('a remembered enemy is not counted')
        end
        for _, alliance in {{'Enemy', 'Neutral'}} do
            if table.getn(brain:GetUnitsAroundPoint(categories.STRUCTURE, forgotten, 10, alliance)) ~= 0 then
                error('a forgotten ' .. alliance .. ' is found')
            end
        end
        if table.getn(brain:GetUnitsAroundPoint(categories.STRUCTURE, forgotten, 10)) ~= 0 then
            error('a forgotten enemy is found')
        end
        local idle_at = __osc_bt_idle:GetPosition()
        if not has(brain:GetUnitsAroundPoint(categories.MOBILE, idle_at, 4), __osc_bt_idle) then
            error('its own unit is not found')
        end
    )",
                      sx - 20, sz + 60, sx + 40));
    check("FlushIntelInRect takes four numbers", R"(
        if pcall(FlushIntelInRect, 1, 2, 3) then error('three taken') end
        if pcall(FlushIntelInRect, 1, 2, 3, 'x') then error('a string taken') end
    )");

    // PickBestAttackVector over ARMY_2's structures (the generators among
    // them): one of the vectors, the closest no farther than the furthest;
    // HighestValue one of them too (it values units by what they cost: it
    // once read a builder's current build, and valued every area at 0).
    check("PickBestAttackVector", R"(
        local brain = ArmyBrains[1]
        local enemy = brain:GetCurrentEnemy()
        brain:SetCurrentEnemy(ArmyBrains[2])
        brain:SetUpAttackVectorsToArmy(categories.STRUCTURE)
        local vecs = brain:GetAttackVectors()
        local p = __osc_bt_platoon
        local closest = brain:PickBestAttackVector(p, 'Attack', 'Enemy', 'Closest', nil)
        local furthest = brain:PickBestAttackVector(p, 'attack', 'ENEMY', 'COMPARE_Furthest', nil)
        local valued = brain:PickBestAttackVector(p, 'Attack', 'Enemy', 'HighestValue', nil)
        local guard = brain:PickBestAttackVector(p, 'Guard', 'Enemy', 'Closest', nil)
        local bad = pcall(brain.PickBestAttackVector, brain, p, 'Attack', 'Enemy', 'Sideways', nil)
        brain:SetCurrentEnemy(enemy)
        if not vecs or table.getn(vecs) == 0 then error('no attack vectors') end
        if not closest or not furthest then error('no vector picked') end
        local function listed(v)
            for _, w in vecs do
                if w.px == v.px and w.pz == v.pz and w.vx == v.vx and w.vz == v.vz then return true end
            end
            return false
        end
        if not listed(closest) or not listed(furthest) then error('a vector not listed') end
        local at = p:GetSquadPosition('Attack')
        local function d(v)
            local x, z = v.px + v.vx - at[1], v.pz + v.vz - at[3]
            return x * x + z * z
        end
        if d(closest) > d(furthest) then error('closest is farther than furthest') end
        if not valued or not listed(valued) then error('no valued vector, or one not listed') end
        if guard then error('a vector for an empty squad') end
        if bad then error('an unknown compare type taken') end
    )");
    check("GetAttackVectors is nil when there are none", R"(
        local brain = ArmyBrains[2]
        brain:SetUpAttackVectorsToArmy(categories.STRUCTURE)
        if brain:GetCurrentEnemy() == nil and brain:GetAttackVectors() ~= nil then
            error('vectors without an enemy')
        end
    )");

    (void)spawn_unit(ctx, "__osc_bt_factory", "ueb0101", "ARMY_1", {sx - 30, sz - 20});
    check("a factory builds a tank", R"(
        IssueBuildFactory({__osc_bt_factory}, 'uel0201', 1)
    )");
    tick_until(ctx, "the factory starts the tank", 40, "__osc_bt_factory:GetFocusUnit() ~= nil");
    check(
        "GetListOfUnits lists unfinished and busy units whatever needToBeIdle and requireBuilt say",
        R"(
        local brain = ArmyBrains[1]
        local function has(list, unit)
            for _, u in list do
                if u == unit then return true end
            end
            return false
        end
        local tank = __osc_bt_factory:GetFocusUnit()
        if not tank or not tank:IsBeingBuilt() then error('no tank being built') end
        for _, flags in {{false}, {true}, {false, true}, {false, false}, {true, true}, {true, false}} do
            local named = tostring(flags[1]) .. ', ' .. tostring(flags[2])
            if not has(brain:GetListOfUnits(categories.uel0201, unpack(flags)), tank) then
                error('the unfinished tank left out by (' .. named .. ')')
            end
            if not has(brain:GetListOfUnits(categories.ueb0101, unpack(flags)), __osc_bt_factory) then
                error('the busy factory left out by (' .. named .. ')')
            end
        end
        if pcall(brain.GetListOfUnits, brain, categories.uel0201) then
            error('a category alone taken')
        end
    )");

    const auto queued = [&](sim::EntityId id) {
        const auto* e = ctx.sim.entity_registry().find(id);
        return e && e->is_unit() ? static_cast<const sim::Unit*>(e)->command_queue().size() : 0;
    };
    check("a platoon's move for one squad", fmt::format(R"(
        __osc_bt_platoon:Stop()
        __osc_bt_platoon:MoveToLocation({{{0}, 0, {1}}}, false, 'Scout')
    )",
                                                        sx, sz + 20));
    t.check(first_order(transport) == sim::CommandType::Move, "the scout squad moves");
    t.check(!first_order(marine), "the attack squad has no order");
    t.check(!first_order(idle), "the unassigned transport has no order");
    check("an attack-move for another squad, then a move for every squad",
          fmt::format(R"(
        __osc_bt_platoon:AggressiveMoveToLocation({{{0}, 0, {1}}}, 'attack')
        __osc_bt_platoon:MoveToLocation({{{0}, 0, {2}}}, false)
        if pcall(__osc_bt_platoon.Patrol, __osc_bt_platoon, {{{0}, 0, {1}}}, 'Scouts') then
            error('an unknown squad taken')
        end
    )",
                      sx, sz + 20, sz + 30));
    t.check(first_order(marine) == sim::CommandType::AggressiveMove && queued(marine) == 2,
            "the attack squad attack-moves, then moves");
    t.check(queued(transport) == 2, "the scout squad moves twice");
    t.check(!first_order(idle), "the unassigned transport still has no order");

    (void)spawn_unit(ctx, "__osc_bt_killed", "uel0201", "ARMY_1", {sx - 30, sz + 20});
    (void)spawn_unit(ctx, "__osc_bt_destroyed", "uel0201", "ARMY_1", {sx - 20, sz + 20});
    const auto listed = [&](const char* unit) {
        return lua_true(ctx.lua_state,
                        fmt::format("(function() for _, u in ArmyBrains[1]:GetListOfUnits("
                                    "categories.uel0201, false) do if u == {} then return true end "
                                    "end return false end)()",
                                    unit));
    };
    const auto counted = [&](int tanks) {
        return lua_true(
            ctx.lua_state,
            fmt::format("ArmyBrains[1]:GetCurrentUnits(categories.uel0201) == {}", tanks));
    };
    t.check(counted(2), "GetCurrentUnits counts the finished tanks, not the one being built");
    run_lua(ctx, "__osc_bt_killed:Kill() __osc_bt_destroyed:Destroy()");
    t.check(listed("__osc_bt_killed") && listed("__osc_bt_destroyed"),
            "GetListOfUnits lists a unit killed and one destroyed this tick");
    t.check(counted(2), "GetCurrentUnits counts a unit killed and one destroyed this tick");
    tick_for(ctx, 1);
    t.check(listed("__osc_bt_killed") && !listed("__osc_bt_destroyed"),
            "GetListOfUnits lists a dying unit, not one destroyed a tick ago");
    t.check(counted(1), "GetCurrentUnits counts a dying unit, not one destroyed a tick ago");
    t.check(!lua_true(ctx.lua_state, "pcall(ArmyBrains[1].GetCurrentUnits, ArmyBrains[1])"),
            "GetCurrentUnits takes a category");

    (void)spawn_unit(ctx, "__osc_bt_builder", "uel0105", "ARMY_3", {sx + 10, sz - 15});
    (void)spawn_unit(ctx, "__osc_bt_quitter", "uel0105", "ARMY_3", {sx + 25, sz - 15});
    check("ARMY_3's engineers begin a power generator each",
          fmt::format(R"(
        SetAlliance(1, 3, 'Neutral')
        SetAlliance(2, 3, 'Neutral')
        local brain = ArmyBrains[3]
        brain:GiveStorage('MASS', 50000)
        brain:GiveStorage('ENERGY', 500000)
        brain:GiveResource('MASS', 50000)
        brain:GiveResource('ENERGY', 500000)
        IssueBuildMobile({{__osc_bt_builder}}, {{{0}, GetSurfaceHeight({0}, {2}), {2}}}, 'ueb1101', {{}})
        IssueBuildMobile({{__osc_bt_quitter}}, {{{1}, GetSurfaceHeight({1}, {2}), {2}}}, 'ueb1101', {{}})
    )",
                      sx + 10, sx + 25, sz - 12));
    tick_until(ctx, "both generators are a tenth built", 400, R"((function()
        for _, e in {__osc_bt_builder, __osc_bt_quitter} do
            local f = e:GetFocusUnit()
            if not f or f:GetFractionComplete() < 0.1 then return false end
        end
        return true
    end)())");
    check("one engineer leaves its generator unfinished, and ARMY_3 is defeated", R"(
        __osc_bt_frames = {__osc_bt_builder:GetFocusUnit(), __osc_bt_quitter:GetFocusUnit()}
        __osc_bt_builder:SetBuildRate(1)
        IssueClearCommands({__osc_bt_quitter})
        ArmyBrains[3]:OnDefeat()
    )");
    tick_for(ctx, 190);
    t.check(lua_true(ctx.lua_state, "not __osc_bt_frames[1].Dead and not __osc_bt_frames[2].Dead"),
            "ARMY_3's unfinished generators stand through the 20 s after its defeat");
    tick_until(ctx, "retail's OnDefeat then kills them with the rest of the army", 30,
               "__osc_bt_frames[1].Dead and __osc_bt_frames[2].Dead");

    spdlog::info("=== BINDING TAIL TEST: {} passed, {} failed ===", t.pass, t.fail);
}

} // namespace osc::test
