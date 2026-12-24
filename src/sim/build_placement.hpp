#pragma once

// Where may a structure go? The rules behind the engine's AI placement
// queries, brain:CanBuildStructureAt and brain:FindPlaceToBuild (roadmap
// M185). The AI calls FindPlaceToBuild repeatedly while queueing a base,
// ordering each build with BuildStructure before asking for the next spot, so
// a site the brain has ordered counts as taken (Moho's build reservations) --
// otherwise every call returns the same spot.

#include "blueprints/footprint.hpp"
#include "core/types.hpp"

#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct lua_State;

namespace osc::map {
class Terrain;
}

namespace osc::sim {

class ArmyBrain;
struct BuildReservation;
class EntityRegistry;
class SimState;
class Unit;
struct ResourceDeposit;
struct UnitCommand;

/// What placement needs to know about a structure blueprint.
struct PlacementRules {
    f32 size_x = 1.0f; ///< footprint, world units
    f32 size_z = 1.0f;
    /// Physics.SkirtSizeX/Z and SkirtOffsetX/Z: the pad no other structure's
    /// may overlap (none: the footprint)
    f32 skirt_x = 0.0f;
    f32 skirt_z = 0.0f;
    f32 skirt_off_x = 0.0f;
    f32 skirt_off_z = 0.0f;
    bool on_land = true;   ///< Physics.BuildOnLayerCaps
    bool on_water = false;
    bool on_seabed = false; ///< it sits on the ground under water (an extractor)
    bool on_sub = false;    ///< it floats under the surface (the Cybran HARMS)
    enum class Deposit : u8 { None, Mass, Hydrocarbon } deposit = Deposit::None;
    /// Physics.FlattenSkirt: the ground under the skirt is levelled, so only
    /// its edge must lie near the level it is cut to.
    bool flatten_skirt = false;
    /// Physics.MaxGroundVariation: how far the ground may rise or fall
    /// across the skirt (Moho's default).
    f32 max_ground_variation = 1.0f;
    /// Footprint.MinWaterDepth: water this deep over the skirt, at least,
    /// for a structure afloat, under the surface or on the seabed.
    f32 min_water_depth = 0.0f;
    /// A mobile unit's footprint (Physics.MotionType other than None): Moho's
    /// OCCUPY_Check places it by OCCUPY_MobileCheck, not BuildOnLayerCaps.
    std::optional<blueprints::Footprint> mobile;
};

/// The layers a structure is placed on (Moho's ELayer bits).
namespace placement_layer {
inline constexpr u8 Land = 1;
inline constexpr u8 Seabed = 2;
inline constexpr u8 Sub = 4;
inline constexpr u8 Water = 8;
} // namespace placement_layer

/// Moho's OCCUPY_Check for a structure centred at (x, z): the layers of its
/// BuildOnLayerCaps it may stand on there (placement_layer bits), 0 for
/// none. Its skirt must lie on the map and be flat enough (across it, or,
/// for a FlattenSkirt structure, along its edge, against the level the
/// ground is cut to); land needs it all above the water, and water, sub and
/// seabed need the water MinWaterDepth deep over its highest point.
u8 occupy_layers(const map::Terrain& terrain, const PlacementRules& r, f32 x, f32 z);

/// Where Moho's build mode puts an extractor's cursor (x, z): the centre of
/// the nearest deposit of its kind within `radius` cells of the cursor's
/// cell, else none
std::optional<std::pair<f32, f32>> deposit_snap(const std::vector<ResourceDeposit>& deposits,
                                                PlacementRules::Deposit want, f32 x, f32 z,
                                                f32 size_x, f32 size_z, f32 radius);

/// ui_ExtractSnapTolerance, 4 world units, held between 20 and 90 pixels
f32 extract_snap_radius(f32 world_per_pixel);

/// Snap a structure's center to the build grid, as Moho does: the
/// footprint's corner to the nearest whole cell, so odd footprints center on
/// a cell and even ones on a cell corner. The placement ghost and the build
/// order both use it.
inline void snap_structure_center(f32& x, f32& z, f32 size_x, f32 size_z) {
    x = std::nearbyint(x - size_x * 0.5f) + size_x * 0.5f;
    z = std::nearbyint(z - size_z * 0.5f) + size_z * 0.5f;
}

/// The sites of a structure laid along a drag from (x0, z0) to (x1, z1), as
/// Moho lays a build drag: `spacing` apart along the drag's longer axis, the
/// other following it, each snapped as snap_structure_center does; the line
/// stops short of a spacing that doesn't fit. One site for no drag.
std::vector<std::pair<f32, f32>> structure_line_sites(f32 x0, f32 z0, f32 x1, f32 z1, f32 size_x,
                                                      f32 size_z, f32 spacing);

/// Blueprint lookup (blueprints live in Lua); unknown ids get defaults.
using PlacementRulesLookup = std::function<PlacementRules(const std::string& bp_id)>;

/// The pad a structure takes, an axis-aligned rect in world units.
struct StructureSite {
    f32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;

    /// The skirt of a footprint `size_x` by `size_z` centred at (x, z), as Moho's
    /// RUnitBlueprint::GetSkirtRect: from the footprint's corner rounded to a cell
    static StructureSite of(f32 x, f32 z, f32 size_x, f32 size_z, f32 skirt_x = 0, f32 skirt_z = 0,
                            f32 off_x = 0, f32 off_z = 0);
    static StructureSite of(const PlacementRules& r, f32 x, f32 z);

    bool overlaps(const StructureSite& o) const;
    /// Moho's build-mode adjacency: an edge within 1 of the other's, and the
    /// span along it inside the other's or holding it
    bool touches(const StructureSite& o) const;
};

/// Whether a structure of any army, finished or under construction, takes
/// part of `site`; with `counts`, only one it holds true for
bool structure_overlaps(const EntityRegistry& registry, const StructureSite& site,
                        const std::function<bool(const Unit&)>& counts = {});

/// Placement checks for one army at one moment. Collects the army's pending
/// build orders once, the first time a site passes the terrain checks, so a
/// query over many candidate sites stays cheap (and one the terrain rules
/// out doesn't walk the units at all).
class StructurePlacement {
public:
    /// `scheduled`: the interface's check, Moho's USERUNIT_CanBeBuiltAt, by what
    /// `army` sees and has ordered (-1, an observer: every unit and order). Never
    /// for the sim's own queries.
    /// `moving`: an order being moved, whose own site doesn't count.
    StructurePlacement(const SimState& sim, i32 army, PlacementRulesLookup rules,
                       bool scheduled = false, u32 moving = 0);

    /// Moho's func_LocationIsFree: OCCUPY_Check (the map, the ground's
    /// flatness, the water, the deposit rule), no other structure's skirt
    /// across the site's, and the footprint's cells free in the occupancy grid.
    bool location_free(const std::string& bp_id, f32 x, f32 z) const;
    /// location_free, clear of reserved() sites (Moho's CanBuildStructureAt).
    /// The UI's, `scheduled`, asks no occupancy grid, counts only units in
    /// sight, and keeps the skirt inside_playable_margin.
    bool can_build(const std::string& bp_id, f32 x, f32 z) const;
    /// No reserved() site across the skirt `bp_id` would have at (x, z).
    bool clear_of_reserved(const std::string& bp_id, f32 x, f32 z) const;

    /// The rules for `bp_id` (cached per query object).
    const PlacementRules& rules(const std::string& bp_id) const;

private:
    /// The layers location_free leaves the structure, 0 for none.
    u8 free_site_layers(const PlacementRules& r, f32 x, f32 z) const;
    bool inside_playable_margin(const StructureSite& skirt) const;
    bool in_sight(const Unit& unit) const;
    bool on_deposit(const PlacementRules& r, f32 x, f32 z) const;
    /// A deposit under `skirt` (Moho's CSimResources::AreaHasDeposit: a
    /// deposit's cells grown by half a cell for mass, a cell and a half for
    /// a hydrocarbon). Only an extractor or a hydrocarbon plant goes there.
    bool deposit_under(const StructureSite& skirt) const;

    /// `scheduled`: ordered_sites(); else the army's brain's live build reservations
    /// (Moho's CAiBrain::CanBuildStructureAt).
    const std::vector<StructureSite>& reserved() const;
    /// The build orders Moho's session command manager holds: those of the
    /// army's units until the sim drops them, and those given and not yet run.
    std::vector<StructureSite> ordered_sites() const;

    const SimState& sim_;
    i32 army_;
    PlacementRulesLookup lookup_;
    bool scheduled_;
    u32 moving_;
    mutable std::optional<std::vector<StructureSite>> reserved_; ///< see reserved()
    mutable std::map<std::string, PlacementRules> rules_cache_;
};

const UnitCommand* reserved_order(const SimState& sim, const BuildReservation& r);
void drop_stale_build_reservations(const SimState& sim, ArmyBrain& brain);

/// A structure blueprint's placement rules, as its Physics give them (the
/// sim keeps them once read)
const PlacementRules& structure_rules(lua_State* L, const SimState& sim, const std::string& bp_id);

/// Moho's TryBuildStructureAt (faf-re unit/tasks/CUnitCallTeleport.cpp) for a script's build
/// order: the centre `bp_id` is built at for one asked at (x, z), or none.
std::optional<std::pair<f32, f32>> try_build_structure_at(const SimState& sim,
                                                          const StructurePlacement& placement,
                                                          const std::string& bp_id, f32 x, f32 z,
                                                          bool whole_map);

/// Moho's STIMap::IsWithin: (x, z) at least `border` inside the map, or
/// with `whole_map` false, inside the playable area
bool within_map(const SimState& sim, f32 x, f32 z, f32 border, bool whole_map);

/// The occupancy caps of a blueprint's footprint: a structure's
/// BuildOnLayerCaps, a mobile unit's own
u8 occupancy_caps(const PlacementRules& r);

/// Where a structure stands at (x, z): on the ground for one that can sit
/// on the seabed, else on the water's surface where there is water
f32 structure_elevation(const SimState& sim, const PlacementRules& rules, f32 x, f32 z);

} // namespace osc::sim
