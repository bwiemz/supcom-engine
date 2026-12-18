// --notify-upgrade-test: an upgrade's new unit takes over from the old one,
// as Moho's NotifyUpgrade hands it over (faf-re Unit.cpp,
// cfunc_NotifyUpgradeL). Retail's UpgradingState calls it from OnStopBuild
// as the upgrade finishes, then destroys the old unit.
//
// A UEF T1 land factory, half its health gone, in a platoon's Attack squad,
// repeating its queue, with a rally point, an engineer guarding it, and two
// tanks queued behind its upgrade, becomes a T2 factory:
// 1. which has the two tank orders, and not the upgrade;
// 2. whose rally point is the old one's;
// 3. which stands in the old one's place in the platoon, in its squad;
// 4. which repeats its queue, its script told OnStartRepeatQueue;
// 5. at half its health;
// 6. which the engineer guards from then on, going on with its damage;
// 12. and once that is mended, with what it builds.
// 13. The guard of an extractor ends with its upgrade.
// While the upgrade runs, the guarding engineer and one told to repair the
// unfinished T2 help it as Moho's CUnitRepairTask does (Repairing, not
// Building), while one guarding an engineer that builds a structure builds
// it (Building).
//
// NotifyUpgrade had been a no-op: every upgrade lost its queue, rally,
// platoon slot, repeat flag, damage and guards.

#include "integration_tests.hpp"
#include "intel_probe.hpp"
#include "tick_until.hpp"

#include "core/test_status.hpp"
#include "lua/lua_state.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
}

#include <string>

namespace osc::test {

void test_notify_upgrade(TestContext& ctx) {
    spdlog::info("=== NOTIFY UPGRADE TEST: the new unit takes over from the old ===");
    int pass = 0, fail = 0;
    const auto record = [&](bool ok, const std::string& what) {
        if (ok) {
            pass++;
            spdlog::info("[PASS] {}", what);
        } else {
            fail++;
            test_status::fail("[FAIL] {}", what);
        }
    };
    // `code` (Lua) passes when it runs without an error.
    const auto check = [&](const std::string& what, const char* code) {
        auto r = ctx.lua_state.do_string(code);
        record(static_cast<bool>(r), r ? what : what + ": " + r.error().message);
        return static_cast<bool>(r);
    };
    const auto global_number = [&](const char* name) {
        lua_State* L = ctx.lua_state.raw();
        lua_pushstring(L, name);
        lua_rawget(L, LUA_GLOBALSINDEX);
        const f64 v = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : 0.0;
        lua_pop(L, 1);
        return v;
    };

    ctx.sim.tick();
    if (!check("setup", R"(
        local brain = GetArmyBrain('ARMY_1')
        brain:GiveStorage('MASS', 50000)
        brain:GiveStorage('ENERGY', 500000)
        brain:GiveResource('MASS', 50000)
        brain:GiveResource('ENERGY', 500000)
        local x, z = brain:GetArmyStartPos()
        local fx, fz = x + 30, z + 30
        local fy = GetTerrainHeight(fx, fz)
        __up_t1 = CreateUnitHPR('ueb0101', 'ARMY_1', fx, fy, fz, 0, 0, 0)
        __up_t1:SetBuildRate(400)
        __up_eng = CreateUnitHPR('uel0105', 'ARMY_1', fx + 6, GetTerrainHeight(fx + 6, fz), fz,
                                 0, 0, 0)
        IssueGuard({__up_eng}, __up_t1)
        __up_platoon = brain:MakePlatoon('upgrade test', '')
        brain:AssignUnitsToPlatoon(__up_platoon, {__up_t1}, 'Attack', 'None')
        __up_t1:SetHealth(nil, __up_t1:GetMaxHealth() / 2)
        __up_rally = {fx + 20, GetTerrainHeight(fx + 20, fz + 10), fz + 10}
        IssueClearFactoryCommands({__up_t1})
        IssueFactoryRallyPoint({__up_t1}, __up_rally)
        __up_t1:SetRepeatQueue(true)
        IssueUpgrade({__up_t1}, 'ueb0201')
        IssueBuildFactory({__up_t1}, 'uel0201', 2)
        __up_fixer = CreateUnitHPR('uel0105', 'ARMY_1', fx - 6, GetTerrainHeight(fx - 6, fz), fz,
                                   0, 0, 0)
        local bx, bz = fx, fz - 25
        __up_builder = CreateUnitHPR('uel0105', 'ARMY_1', bx, GetTerrainHeight(bx, bz), bz,
                                     0, 0, 0)
        __up_helper = CreateUnitHPR('uel0105', 'ARMY_1', bx + 4, GetTerrainHeight(bx + 4, bz), bz,
                                    0, 0, 0)
        IssueBuildMobile({__up_builder}, {bx + 8, GetTerrainHeight(bx + 8, bz - 8), bz - 8},
                         'ueb1101', {})
        IssueGuard({__up_helper}, __up_builder)
        __up_states = {}
        local function states(u)
            return {u:IsUnitState('Guarding'), u:IsUnitState('Repairing'),
                    u:IsUnitState('Building')}
        end
        -- The T2 factory's class hears OnStartRepeatQueue (rawset: FA's
        -- classes refuse new fields once defined).
        __up_heard = 0
        __up_fixing = false
        local cls = import('/units/UEB0201/UEB0201_script.lua').TypeClass
        local old = cls.OnStartRepeatQueue
        rawset(cls, 'OnStartRepeatQueue', function(self)
            __up_heard = __up_heard + 1
            if old then return old(self) end
        end)
        __up_marked = false
        __up_old_marked = false
        __up_created_by_t1 = false
        -- The upgrade is the T1 factory's focus while it builds; once the
        -- T1 is gone, that is the T2.
        function __up_poll_build()
            if __up_helper:IsUnitState('Building') or __up_helper:IsUnitState('Repairing') then
                __up_states.build = states(__up_helper)
                return true
            end
            return false
        end
        function __up_poll()
            if not __up_t1:BeenDestroyed() then
                __up_t2 = __up_t1:GetFocusUnit() or __up_t2
                if __up_t2 and not __up_fixing then
                    __up_fixing = true
                    IssueRepair({__up_fixer}, __up_t2)
                end
                if __up_t2 and __up_t2:GetFractionComplete() > 0.5 and not __up_states.guard then
                    __up_states.guard = states(__up_eng)
                    __up_states.repair = states(__up_fixer)
                end
                if __up_t2 and not __up_t2:BeenDestroyed() and __up_t2:IsUnitState('BeingUpgraded') then
                    __up_marked = true
                end
                if __up_t1:IsUnitState('BeingUpgraded') then
                    __up_old_marked = true
                end
                if __up_t2 and not __up_t2:BeenDestroyed() and __up_t2:GetCreator() == __up_t1 then
                    __up_created_by_t1 = true
                end
                return false
            end
            __up_t2_id = __up_t2 and tonumber(__up_t2:GetEntityId()) or -1
            return __up_t2 ~= nil and not __up_t2:BeenDestroyed()
        end
    )"))
        return;

    if (!tick_until(ctx, "the T1 factory upgraded to T2", 1500, "__up_poll()")) {
        return;
    }

    {
        const auto id = ctx.sim.entity_registry().live_id(
            static_cast<u32>(static_cast<i32>(global_number("__up_t2_id"))));
        auto* e = ctx.sim.entity_registry().find(id);
        int tanks = 0, upgrades = 0;
        if (e && e->is_unit())
            for (const auto& cmd : static_cast<sim::Unit*>(e)->command_queue()) {
                if (cmd.type == sim::CommandType::Upgrade) ++upgrades;
                if (cmd.type == sim::CommandType::BuildFactory && cmd.blueprint_id == "uel0201")
                    ++tanks;
            }
        record(tanks == 2 && upgrades == 0, "Test 1: the T2 factory has the two tank orders (" +
                                                std::to_string(tanks) + "), not the upgrade (" +
                                                std::to_string(upgrades) + ")");
    }

    check("Test 2: its rally point is the old one's", R"(
        local p = __up_t2:GetRallyPoint()
        if not p or math.abs(p[1] - __up_rally[1]) > 0.01 or math.abs(p[3] - __up_rally[3]) > 0.01 then
            error('rally ' .. (p and (p[1] .. ',' .. p[3]) or 'nil'))
        end
    )");
    check("Test 3: it stands in the old one's place in the platoon, in its squad", R"(
        local squad = __up_platoon:GetSquadUnits('Attack') or {}
        local found = false
        for _, u in squad do
            if u == __up_t2 then found = true end
            if u == __up_t1 then error('the old factory is still there') end
        end
        if not found then error('not in the Attack squad') end
    )");
    check("Test 4: it repeats its queue, told OnStartRepeatQueue", R"(
        if not __up_t2:IsRepeatQueue() then error('not repeating') end
        if __up_heard ~= 1 then error('heard ' .. __up_heard) end
    )");
    check("Test 5: at half its health", R"(
        local share = __up_t2:GetHealth() / __up_t2:GetMaxHealth()
        if math.abs(share - 0.5) > 0.01 then error('share ' .. share) end
    )");
    check("Test 6: the engineer guards the new factory, and goes on with its damage", R"(
        if __up_eng:GetGuardedUnit() ~= __up_t2 then error('guards another') end
        if not __up_eng:IsUnitState('Repairing') then error('not Repairing') end
        if __up_eng:GetFocusUnit() ~= __up_t2 then error('not at it') end
    )");
    check("Test 10: it was BeingUpgraded while built, and is no more", R"(
        if not __up_marked then error('never BeingUpgraded') end
        if __up_old_marked then error('the old factory was BeingUpgraded') end
        if __up_t2:IsUnitState('BeingUpgraded') then error('still BeingUpgraded') end
    )");
    run_lua(ctx, "__up_t2:SetHealth(nil, __up_t2:GetMaxHealth() - 1)");
    tick_until(ctx, "Test 12: the engineer helps the new factory's build", 100,
               "__up_eng:GetFocusUnit() and __up_eng:GetFocusUnit():GetUnitId() == 'uel0201'");
    check("Test 12: the engineer still guards the new factory", R"(
        if __up_eng:GetGuardedUnit() ~= __up_t2 then error('guards another') end
    )");

    run_lua(ctx, R"(
        GetArmyBrain('ARMY_1'):GiveResource('MASS', 50000)
        local at = __up_t2:GetPosition()
        local x, z = at[1], at[3] + 25
        __up_mex = CreateUnitHPR('ueb1103', 'ARMY_1', x, GetTerrainHeight(x, z), z, 0, 0, 0)
        __up_mex:SetBuildRate(400)
        __up_mex_eng = CreateUnitHPR('uel0105', 'ARMY_1', x + 4, GetTerrainHeight(x + 4, z), z,
                                     0, 0, 0)
        IssueUpgrade({__up_mex}, 'ueb1202')
        IssueGuard({__up_mex_eng}, __up_mex)
    )");
    tick_until(ctx, "the engineer guards the upgrading extractor", 50,
               "__up_mex_eng:GetGuardedUnit() == __up_mex");
    tick_until(ctx, "the extractor upgraded", 1500, "__up_mex:BeenDestroyed()");
    tick_until(ctx, "Test 13: the extractor's guard ends, its upgrade done", 50,
               "table.getn(__up_mex_eng:GetCommandQueue()) == 0");

    tick_until(ctx, "the engineer guarding a builder helps it", 1500, "__up_poll_build()");
    const auto states = [&](const char* name, const char* expect, const char* what) {
        check(what, (std::string("local s, e = __up_states.") + name + ", '" + expect + "'\n" +
                     R"(local got = s and (tostring(s[1]) .. '/' .. tostring(s[2]) .. '/' ..
                                          tostring(s[3])) or 'never seen'
                       if got ~= e then error('Guarding/Repairing/Building ' .. got) end)")
                        .c_str());
    };
    states("guard", "true/true/false",
           "Test 7: the guarding engineer helps the upgrade Repairing, not Building");
    states("repair", "false/true/false",
           "Test 8: an engineer told to repair the unfinished T2 is Repairing, not Building");
    states("build", "true/false/true",
           "Test 9: one guarding an engineer building a structure is Building");
    check("Test 11: the T1 factory was its creator", R"(
        if not __up_created_by_t1 then error('no creator') end
    )");

    spdlog::info("Notify upgrade test: {}/{} passed", pass, pass + fail);
}

} // namespace osc::test
