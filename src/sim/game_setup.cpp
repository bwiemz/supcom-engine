#include "sim/game_setup.hpp"

#include "sim/command_codec.hpp"

#include <algorithm>

namespace osc::sim {

namespace {

void write_int(ByteWriter& w, int v) {
    w.u32v(static_cast<u32>(v));
}
int read_int(ByteReader& r) {
    return static_cast<int>(r.u32v());
}

} // namespace

bool cheats_allowed(const GameOptionsConfig& options) {
    bool allowed = false;
    for (const auto& [key, value] : options.values) {
        if (key == kCheatsFlagOption) {
            return value.bool_value;
        }
        if (key == "CheatsEnabled") {
            allowed = value.type == GameOptionValue::Type::String && value.string_value == "true";
        }
    }
    return allowed;
}

void set_cheats_allowed(GameOptionsConfig& options, bool allowed) {
    std::erase_if(options.values,
                  [](const auto& entry) { return entry.first == kCheatsFlagOption; });
    if (cheats_allowed(options) != allowed) {
        options.configured = true;
        options.set_bool(kCheatsFlagOption, allowed);
    }
}

std::vector<std::string> session_army_names(const GameSetup& setup,
                                            const std::vector<std::string>& scenario_armies) {
    std::vector<std::string> names;
    if (setup.slots.empty()) {
        const size_t count = setup.army_count > 0 ? std::min(static_cast<size_t>(setup.army_count),
                                                             scenario_armies.size())
                                                  : scenario_armies.size();
        names.assign(scenario_armies.begin(),
                     scenario_armies.begin() + static_cast<std::ptrdiff_t>(count));
        return names;
    }
    names.resize(setup.slots.size());
    const auto taken = [&](const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    // First each slot's own army...
    for (size_t i = 0; i < setup.slots.size(); ++i) {
        const int slot = setup.slots[i].slot;
        if (slot >= 1 && slot <= static_cast<int>(scenario_armies.size()) &&
            !taken(scenario_armies[static_cast<size_t>(slot - 1)]))
            names[i] = scenario_armies[static_cast<size_t>(slot - 1)];
    }
    // ...then the first army free for one with none, or one the scenario
    // hasn't (the lobby offers only its armies'), so no slot loses its own
    // to it. (Replays before version 9 have no slots: their armies are the
    // scenario's, in order.)
    for (size_t i = 0; i < names.size(); ++i) {
        if (!names[i].empty()) continue;
        const auto free = std::find_if(scenario_armies.begin(), scenario_armies.end(),
                                       [&](const std::string& n) { return !taken(n); });
        if (free == scenario_armies.end()) {
            names.resize(i); // none left: the armies from here on don't play
            break;
        }
        names[i] = *free;
    }
    return names;
}

void write_game_setup(ByteWriter& w, const GameSetup& s) {
    w.str(s.scenario);
    w.u64v(s.seed);
    write_int(w, s.army_count);

    w.u32v(static_cast<u32>(s.slots.size()));
    for (const auto& slot : s.slots) {
        w.u8v(slot.configured ? 1 : 0);
        w.u8v(slot.human ? 1 : 0);
        write_int(w, slot.faction);
        write_int(w, slot.team);
        write_int(w, slot.start_spot);
        write_int(w, slot.player_color);
        write_int(w, slot.army_color);
        write_int(w, slot.handicap);
        w.str(slot.ai_personality);
        write_int(w, slot.slot);
    }

    w.u8v(s.options.configured ? 1 : 0);
    w.u32v(static_cast<u32>(s.options.values.size()));
    for (const auto& [key, value] : s.options.values) {
        w.str(key);
        w.u8v(static_cast<u8>(value.type));
        switch (value.type) {
        case GameOptionValue::Type::String: w.str(value.string_value); break;
        case GameOptionValue::Type::Number: w.f64v(value.number_value); break;
        case GameOptionValue::Type::Boolean: w.u8v(value.bool_value ? 1 : 0); break;
        }
    }
    w.u32v(static_cast<u32>(s.options.restricted_categories.size()));
    for (const auto& category : s.options.restricted_categories) w.str(category);

    w.u32v(static_cast<u32>(s.ai_armies.size()));
    for (int army : s.ai_armies) write_int(w, army);
    w.str(s.ai_personality);
    w.f64v(s.cheat_mult);
    w.f64v(s.build_mult);
    w.str(s.mods);
    w.str(s.campaign_info);
    w.u8v(s.tutorial ? 1 : 0);
    w.u8v(s.moho_random ? 1 : 0);
    w.u8v(s.moho_pathing ? 1 : 0);
    w.u8v(s.civilians ? 1 : 0);
}

bool read_game_setup(ByteReader& r, GameSetup& s, u32 version) {
    s = GameSetup{};
    s.scenario = r.str();
    s.seed = r.u64v();
    s.army_count = read_int(r);

    // Counts come from the file: read until they are met or the bytes run
    // out, never reserving for them up front.
    const u32 slots = r.u32v();
    for (u32 i = 0; i < slots && r.ok(); ++i) {
        ArmySlotConfig slot;
        slot.configured = r.u8v() != 0;
        slot.human = r.u8v() != 0;
        slot.faction = read_int(r);
        slot.team = read_int(r);
        slot.start_spot = read_int(r);
        slot.player_color = read_int(r);
        slot.army_color = read_int(r);
        slot.handicap = read_int(r);
        slot.ai_personality = r.str();
        if (version >= 9) slot.slot = read_int(r); // before: none
        s.slots.push_back(std::move(slot));
    }

    s.options.configured = r.u8v() != 0;
    const u32 values = r.u32v();
    for (u32 i = 0; i < values && r.ok(); ++i) {
        std::string key = r.str();
        GameOptionValue value;
        switch (r.u8v()) {
        case 0:
            value.type = GameOptionValue::Type::String;
            value.string_value = r.str();
            break;
        case 1:
            value.type = GameOptionValue::Type::Number;
            value.number_value = r.f64v();
            break;
        case 2:
            value.type = GameOptionValue::Type::Boolean;
            value.bool_value = r.u8v() != 0;
            break;
        default: r.fail(); break;
        }
        s.options.values.emplace_back(std::move(key), std::move(value));
    }
    const u32 restricted = r.u32v();
    for (u32 i = 0; i < restricted && r.ok(); ++i)
        s.options.restricted_categories.push_back(r.str());

    const u32 ai = r.u32v();
    for (u32 i = 0; i < ai && r.ok(); ++i) s.ai_armies.push_back(read_int(r));
    s.ai_personality = r.str();
    s.cheat_mult = r.f64v();
    s.build_mult = r.f64v();
    if (version >= 10) s.mods = r.str(); // before: none
    if (version >= 12) {                 // before: none
        s.campaign_info = r.str();
        s.tutorial = r.u8v() != 0;
    }
    if (version >= 14) {
        s.moho_random = r.u8v() != 0;
    }
    if (version >= 16) { // before: none, played on the grid
        s.moho_pathing = r.u8v() != 0;
    } else {
        s.moho_pathing = false;
    }
    if (version >= 19) {
        s.civilians = r.u8v() != 0;
    }
    return r.ok();
}

} // namespace osc::sim
