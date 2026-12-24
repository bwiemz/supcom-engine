#pragma once

#include "blueprints/footprint.hpp"
#include "core/types.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct lua_State;

namespace osc::blueprints {

enum class BlueprintType {
    Unit,
    Projectile,
    Prop,
    Mesh,
    Beam,
    Emitter,
    TrailEmitter,
};

const char* blueprint_type_name(BlueprintType type);

struct BlueprintEntry {
    BlueprintType type;
    std::string id;     ///< Lowercase blueprint ID (e.g., "uel0001")
    std::string source; ///< Source file path
    int lua_ref = -1;   ///< Lua registry reference to the blueprint table
    u32 ordinal = 0;    ///< Order of first registration, as Moho's RBlueprint ordinal
};

/// Central registry of all loaded blueprints.
/// Stores blueprints as Lua table references — does NOT parse into C++ structs.
class BlueprintStore {
public:
    explicit BlueprintStore(lua_State* L);
    ~BlueprintStore();

    /// Called by Register*Blueprint C functions.
    /// Reads BlueprintId from the table at stack_index and stores it.
    void register_blueprint(lua_State* L, BlueprintType type, int stack_index);

    /// Find a blueprint by ID.
    const BlueprintEntry* find(std::string_view id) const;

    /// The effect blueprint of `type` (Emitter, Beam or TrailEmitter) a
    /// script names `name`, as Moho's effects find theirs: by the name as
    /// STR_InitFilename canonicalizes it (lowercase, `\` read as `/`), among
    /// the registered blueprints of that type (RRuleGameRules's
    /// GetEmitterBlueprint, GetBeamBlueprint and GetTrailBlueprint). Null for
    /// a name none is registered under: Moho makes no effect of it, and never
    /// reads the file it names.
    const BlueprintEntry* find_effect(std::string_view name, BlueprintType type) const;

    /// Get all blueprints of a given type.
    std::vector<const BlueprintEntry*> get_all(BlueprintType type) const;

    /// Count blueprints of a given type.
    size_t count(BlueprintType type) const;

    /// Total number of blueprints.
    size_t total_count() const { return blueprints_.size(); }

    /// The blueprints with a table in the bound Lua state: those registered
    /// since the store was made or last rebound (a rebind keeps the earlier
    /// ones, without their tables).
    size_t registered_count() const;

    /// The Lua state its tables are in (null between games).
    lua_State* lua_state() const { return L_; }

    /// Monotonically incremented whenever entries or their Lua refs change
    /// (register_blueprint, copy_lua_tables, rebind). Downstream caches use
    /// this instead of polling for unregistered entries left over from rebind.
    u64 mutation_epoch() const { return mutation_epoch_; }

    /// Push the Lua table for a blueprint onto the stack.
    /// Uses the main lua_State (L_). For coroutine safety, use the overload
    /// that takes an explicit lua_State*.
    void push_lua_table(const BlueprintEntry& entry) const;

    /// Push the Lua table for a blueprint onto a specific lua_State's stack.
    /// Use this when called from a coroutine context.
    void push_lua_table(const BlueprintEntry& entry, lua_State* L) const;

    /// Read a string field from a blueprint's Lua table (uses main L_).
    std::optional<std::string> get_string_field(
        const BlueprintEntry& entry, const char* field) const;
    /// Read a string field — coroutine-safe overload.
    std::optional<std::string> get_string_field(
        const BlueprintEntry& entry, const char* field, lua_State* L) const;

    /// Read a number field from a blueprint's Lua table (uses main L_).
    std::optional<double> get_number_field(
        const BlueprintEntry& entry, const char* field) const;
    /// Read a number field — coroutine-safe overload.
    std::optional<double> get_number_field(
        const BlueprintEntry& entry, const char* field, lua_State* L) const;

    /// Log statistics about loaded blueprints.
    void log_statistics() const;

    /// Swap each blueprint's table for a copy made as Moho's SCR_Copy makes
    /// the one a sim or session state gets from the rules' state.
    void copy_lua_tables(lua_State* L);

    /// Create the __blueprints Lua global table mapping bp IDs → bp tables.
    /// Must be called after all blueprints are registered.
    void expose_to_lua(lua_State* L) const;

    /// Re-bind to a new Lua state after sim reload, or to none (null) once
    /// the old one is closed and no other is made yet.
    /// Clears all lua_ref values (old state is dead — do NOT unref), and the
    /// footprint classes. Caller must re-run load_blueprints() afterward to
    /// repopulate them.
    void rebind(lua_State* new_L);

    /// The footprint classes /lua/footprints.lua specs (SpecFootprints), in
    /// spec order; each one's index is its place.
    const std::vector<NamedFootprint>& footprint_classes() const { return footprint_classes_; }
    void add_footprint_class(NamedFootprint fp) {
        fp.index = static_cast<i32>(footprint_classes_.size());
        footprint_classes_.push_back(std::move(fp));
    }

    /// Whether a game file exists: a mesh blueprint's LODs fall back to the
    /// files named after its source.
    void set_file_exists(std::function<bool(const std::string&)> exists) {
        file_exists_ = std::move(exists);
    }

private:
    lua_State* L_;
    u64 mutation_epoch_ = 1;
    u32 next_ordinal_ = 0;
    std::unordered_map<std::string, BlueprintEntry> blueprints_;
    std::vector<NamedFootprint> footprint_classes_;
    std::function<bool(const std::string&)> file_exists_;
};

/// Push the table of blueprint `id` from the Lua state's blueprints and
/// return true; push nothing and return false when there is none. The id is
/// matched in any case, as Moho's lookups canonicalize it (retail's scripts
/// write 'XEA3204'; the tables are keyed lowercase). Every engine read of a
/// blueprint table by id goes through here (tools/check_blueprint_lookups.py).
bool push_blueprint(lua_State* L, std::string_view id);

/// Push the table of every blueprint, keyed by lowercase id, and return
/// true; push nothing and return false before expose_to_lua has made it. For
/// walking or freezing the whole table only: look one up with push_blueprint.
bool push_blueprints(lua_State* L);

} // namespace osc::blueprints
