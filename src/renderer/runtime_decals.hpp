#pragma once

#include "core/types.hpp"
#include "renderer/effect_slots.hpp"
#include "map/terrain.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace osc::sim {
struct DecalSpec;
struct WorldSnapshot;
}

namespace osc::renderer {

/// A texture a runtime decal names, as Moho's CDecalManager resolves it
/// (ResolveDecalTexturePath): a name starting with '/' or '\' is a path;
/// any other is a file in /env/common/splats/ (a splat's) or
/// /env/common/decals/ with ".dds" added. An empty name is none.
std::string resolve_decal_texture(const std::string& name, bool splat);

/// A decal type by its name (CWldTerrainDecal::LookupDecalType over
/// sTypeDesc: "Albedo", "Alpha Normals", ...), or none for an unknown name
/// or "Undefined".
std::optional<map::DecalType> decal_type_named(std::string_view name);

/// The runtime decals and splats as the player sees them (Moho's user-side
/// CDecalManager, M212c), fed each sim tick as CWldSession::DoBeat feeds it:
/// the decals the focus army has come to see are added, those it has lost
/// (gone from the sim, or no longer seen) removed, and removals fade.
class RuntimeDecals {
public:
    struct Decal {
        u32 id = 0; ///< its effect's
        bool splat = false;
        map::DecalInfo info; ///< its type, resolved textures, placement and cutoff
        f32 alpha = 1.0f;    ///< mCurrentAlpha: 1 until it fades
        u32 remove_tick = 0; ///< fades once the tick passes it; 0: never
        bool live = true;    ///< still in the sim and seen (not removed)
        u32 fidelity = 1;    ///< its fidelity: 0 draws at graphics fidelity 0 too (M212h)
        /// Faded to nothing: a tombstone kept in place (so every index into
        /// decals()/splats() stays valid) until the list is compacted, once
        /// a quarter of it is dead. Never drawn.
        bool expired = false;
        /// A splat's corners on the terrain (CWldSplat::UpdateVertices) and
        /// its bounds, worked out the first frame it is drawn: it never
        /// moves, nor does the terrain under it (FlattenMapRect is a no-op;
        /// one that changed the terrain would have to clear them).
        mutable bool placed = false;
        mutable std::array<std::array<f32, 3>, 4> corners{};
        mutable f32 mid_x = 0.0f;
        mutable f32 mid_z = 0.0f;
        mutable f32 radius = 0.0f;
        mutable f32 min_y = 0.0f;
        mutable f32 max_y = 0.0f;
    };

    /// A splat's fade a beat, and a decal's (CDecalManager::ProcessRemovals).
    static constexpr f32 kSplatFade = 0.03f;
    static constexpr f32 kDecalFade = 0.2f;

    /// Take `snap`'s tick for `focus_army` (-1: an observer, who sees them
    /// all). Once a tick: its adds and removals, then a fade for each tick
    /// since the last. An earlier tick than the last (a new game) starts
    /// again.
    void update(const sim::WorldSnapshot& snap, i32 focus_army);
    void clear();

    /// The decals (not splats), in the order they came; expired tombstones
    /// stay in place until compaction.
    const std::vector<Decal>& decals() const { return decals_; }
    /// The splats, in the order they came (tombstones as decals()).
    const std::vector<Decal>& splats() const { return splats_; }
    /// Changes whenever a decal (not a splat) comes or the list is
    /// compacted, so the renderer knows to gather their triangles again.
    u32 generation() const { return generation_; }
    /// Changes only when decals are compacted away or cleared: between two
    /// equal values decals() only grew at its tail.
    u32 decal_erase_generation() const { return decal_erase_generation_; }
    /// Changes whenever a splat comes or the list is compacted.
    u32 splat_generation() const { return splat_generation_; }
    /// Changes only when splats are compacted away or cleared (not on
    /// append-only growth).
    u32 splat_erase_generation() const { return splat_erase_generation_; }
    /// Tombstones in decals() / splats() awaiting compaction.
    size_t dead_decals() const { return dead_decals_; }
    size_t dead_splats() const { return dead_splats_; }

    /// Conservative bounds over every entry of a list (tombstones too) for
    /// the renderer's strategic-zoom bypass before it syncs its grids: the
    /// XZ box of their LOD points (a decal's footprint middle, a splat's
    /// first corner) and the largest effective cutoff (one <= 0 never cuts
    /// off: infinity). Only grow until the list is compacted.
    struct LodBounds {
        bool any = false;
        f32 min_x = 0.0f, min_z = 0.0f, max_x = 0.0f, max_z = 0.0f;
        f32 max_cutoff = 0.0f;
        void add(f32 x, f32 z, f32 cutoff);
    };
    const LodBounds& decal_lod_bounds() const { return decal_bounds_; }
    const LodBounds& splat_lod_bounds() const { return splat_bounds_; }

    /// A list is compacted once dead * kCompactDenominator >= its size.
    static constexpr size_t kCompactDenominator = 4;

private:
    /// Where a taken effect's entry is: kSplatBit | an index into splats_,
    /// an index into decals_, or none (dropped for an unknown type, or
    /// faded away while the effect lives on); and the full pass that last
    /// saw it.
    static constexpr u32 kNoSlot = ~0u;
    static constexpr u32 kSplatBit = 0x80000000u;
    struct Taken {
        u32 slot = kNoSlot;
        u32 stamp = 0;
    };

    /// Adds a decal or splat; its slot (Taken's encoding), or none when
    /// its type is unknown.
    u32 add_spec(u32 id, const sim::DecalSpec& spec);
    /// Marks the entry at `slot` removed (no longer live): it fades from now.
    void mark_removed(u32 slot);
    /// Grows `bounds` by `d`'s LOD point and cutoff.
    static void add_lod_point(const Decal& d, LodBounds& bounds);
    void fade(u32 tick);
    void compact(bool splats);

    std::vector<Decal> decals_;
    std::vector<Decal> splats_;
    /// Indices of the entries (not yet expired) with a removal tick: the
    /// only ones a fade can touch.
    std::vector<u32> timed_decals_;
    std::vector<u32> timed_splats_;
    size_t dead_decals_ = 0;
    size_t dead_splats_ = 0;
    /// The effects taken (added, or dropped for an unknown type) and live:
    /// those the last update saw.
    FlatIdMap<Taken> taken_;
    u32 merge_stamp_ = 0;
    std::vector<u32> prev_tombstones_;
    std::vector<u32> prev_unsettled_seen_;
    std::vector<u32> cur_unsettled_seen_;
    std::vector<u32> new_tombstones_;
    u64 last_table_gen_ = 0;
    bool split_active_ = false;
    std::optional<u32> last_tick_;
    i32 last_focus_ = -1;
    u32 generation_ = 0;
    u32 decal_erase_generation_ = 0;
    u32 splat_generation_ = 0;
    u32 splat_erase_generation_ = 0;
    LodBounds decal_bounds_;
    LodBounds splat_bounds_;
    u32 earliest_decal_fade_tick_ = ~0u;
    u32 earliest_splat_fade_tick_ = ~0u;
};

} // namespace osc::renderer
