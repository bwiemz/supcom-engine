#pragma once

#include "core/lua_copy.hpp"
#include "core/types.hpp"
#include "sim/entity_id.hpp"

#include <array>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct lua_State;

namespace osc::sim {
class SimState;
}

namespace osc::lua {

/// Registry key (UI state, or the sim's) of a pending SetFocusArmy request:
/// 0-based army or -1 for observer. While a world session runs, the UI's
/// SetFocusArmy is a request the next sim beat applies, as Moho's
/// CWldSession does; so is the sim's (FAF's), the UI's winning a tie.
inline constexpr const char* kFocusArmyRequestKey = "__osc_focus_army_request";

/// Registry key (UI state) of a selection the sim hasn't been given yet: an
/// array of entity keys. Moho's CWldSession::SetSelection hands each changed
/// selection to the sim driver (SetSyncFilterMaskB), and the next beat's
/// Sim::Sync copies it into the sim, where DebugGetSelection reads it;
/// SyncQueue carries it, with the focus request.
inline constexpr const char* kDebugSelectionKey = "__osc_debug_selection";

/// The UI state's focus army: 0-based, -1 for an observer (0 when unset).
int focus_army(lua_State* ui_L);

/// The UI's selection changed (Moho's SetSyncFilterMaskB): `ids` for the
/// sim's next Sync, in place of one still pending.
void request_debug_selection(lua_State* ui_L, const std::vector<sim::EntityId>& ids);

/// Set both states' focus army outright, as a game starts (no
/// NoteFocusArmyChanged, no Sync.FocusArmyChanged; either state may be null).
void set_focus_army(lua_State* sim_L, lua_State* ui_L, int army);

/// Plain-data deep copy between states (see core/lua_copy.hpp).
using core::copy_lua_value;

/// The <GameStats> document SubmitXMLArmyStats asks for, as Moho's Sim::Sync
/// builds it (faf-re SimTick.cpp; Steam exe 0x74EF7B): every army's
/// CArmyStats::ArmyXmlStatsNode in turn, indented two spaces. Built from the
/// army stats and the blueprints in `sim_L`, the sim's state; it changes
/// neither.
std::string army_stats_xml(lua_State* sim_L, const sim::SimState& sim);

/// Moho's SSTIArmyVariableData, as a beat's sync copies it for the UI.
struct UserArmyData {
    i32 faction = 0; ///< the brain's, 1-based
    std::array<u8, 3> color{};
    bool human = false;
    bool out_of_game = false;
    bool show_score = false;
    bool resource_sharing = false;
    std::optional<std::vector<u32>> command_sources; ///< none before the session numbers them
};

/// Moho's CWldSession::userArmies, as the last beat delivered to `ui_L` left them (before the
/// first, the sim's). Valid until the next beat or call.
const std::vector<UserArmyData>& user_armies(lua_State* ui_L);

/// Flat C++ arena carrying one beat's plain-data Sync graph from sim_L to ui_L
/// without an intermediate Lua VM or stop-the-world GC on the sim thread.
struct SyncPacket {
    enum class Tag : u8 {
        Nil = 0,
        BoolFalse,
        BoolTrue,
        Number,
        String,
        Table,
    };

    struct Value {
        Tag tag = Tag::Nil;
        u32 len = 0; // byte length for String
        union {
            double num;
            u32 offset;   // byte offset in strings
            u32 table_id; // index in tables
        };
        Value() : num(0.0) {}

        static Value make_nil() { return Value{}; }
        static Value make_bool(bool b) {
            Value v;
            v.tag = b ? Tag::BoolTrue : Tag::BoolFalse;
            return v;
        }
        static Value make_number(double d) {
            Value v;
            v.tag = Tag::Number;
            v.num = d;
            return v;
        }
        static Value make_string(u32 off, u32 n) {
            Value v;
            v.tag = Tag::String;
            v.len = n;
            v.offset = off;
            return v;
        }
        static Value make_table(u32 id) {
            Value v;
            v.tag = Tag::Table;
            v.table_id = id;
            return v;
        }
    };

    struct Entry {
        Value key;
        Value val;
    };

    struct TableDesc {
        u32 entry_offset = 0;
        u32 entry_count = 0;
        u32 array_count = 0;
        u32 hash_count = 0;
        u32 ref_count = 0; ///< >= 2 when shared or cyclic; cached during unpack
    };

    /// Deferred snapshot of SimState::sync_army()'s stats built into ui_L on deliver().
    struct ArmyStatsSnapshot {
        u32 tick = 0;
        std::vector<std::pair<std::string, f32>> floats;
        std::vector<std::pair<std::string, std::map<std::string, f64>>> blueprints;
    };

    std::vector<char> strings;
    std::vector<TableDesc> tables;
    std::vector<Entry> entries;
    Value root;

    std::optional<i32>
        focus_army_changed; ///< 0-based army (-1 observer) from Sync.FocusArmyChanged.new
    std::optional<ArmyStatsSnapshot> army_stats_tree;
    std::optional<std::vector<UserArmyData>> armies;
    i32 paused_by = -1;
    i32 pause_timeouts = 0;
    std::vector<std::string> print_lines;
    std::string xml_army_stats;

    void clear() {
        strings.clear();
        tables.clear();
        entries.clear();
        root = Value{};
        focus_army_changed.reset();
        army_stats_tree.reset();
        armies.reset();
        paused_by = -1;
        pause_timeouts = 0;
        print_lines.clear();
        xml_army_stats.clear();
    }
};

/// The sim -> user channel's beats (Moho's mSyncDataQueue): each beat's Sync table, packed out
/// of the sim state into a flat C++ arena as the beat ends, waits here for the user side; a save
/// holds none of them.
class SyncQueue {
public:
    SyncQueue();
    ~SyncQueue();
    SyncQueue(const SyncQueue&) = delete;
    SyncQueue& operator=(const SyncQueue&) = delete;

    /// Moho's Sim::Sync, after each beat: the pending selection and focus request applied, a
    /// copy of the sim's Sync queued, with the army stats document if SubmitXMLArmyStats asked
    /// for one (army_stats_xml), then ResetSyncTable(). A null ui_L leaves the UI state alone.
    void queue(lua_State* sim_L, lua_State* ui_L);
    /// Between jobs, take the UI's selection and focus request for the sim thread's next
    /// queue(), and give a UI no beat has reached yet its armies.
    void prepare_threaded(lua_State* sim_L, lua_State* ui_L);
    bool pending() const { return !packets_.empty(); }
    /// Moho's CWldSession::DoBeat: the oldest queued Sync becomes the user state's, then its
    /// OnSync(); with none queued, queue's steps run on the sim's Sync now. Answers the beat's
    /// army stats document (Moho's SSyncData::mSubmitArmyStats), empty for none: the session
    /// hands it to GPGNet after the UI's beat (gpgnet_submit_army_stats).
    std::string deliver(lua_State* sim_L, lua_State* ui_L);
    void clear();

private:
    /// The UI's part of Moho's sync filter, as Sim::Sync takes it in: the selection pending
    /// since the last Sync (Sim::mSyncFilter.maskB), then the focus request (with
    /// NoteFocusArmyChanged). From ui_L, or without it what prepare_threaded took.
    void apply_ui_filter(lua_State* sim_L, lua_State* ui_L);
    void pack_sync_table(lua_State* sim_L, int sync_idx, SyncPacket& pkt);
    void unpack_sync_table(const SyncPacket& pkt, lua_State* ui_L);

    std::deque<SyncPacket> packets_;
    std::vector<SyncPacket> free_packets_;
    std::unordered_map<const void*, u32> pack_seen_;
    std::vector<SyncPacket::Entry> pack_scratch_;
    std::vector<int> unpack_refs_;
    std::vector<u32> unpack_used_refs_;
    std::optional<int> ui_request_;
    std::optional<std::vector<sim::EntityId>> ui_selection_;
};

} // namespace osc::lua
