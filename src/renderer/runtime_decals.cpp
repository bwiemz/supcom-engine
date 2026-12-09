#include "renderer/runtime_decals.hpp"

#include "sim/decal.hpp"
#include "sim/world_snapshot.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace osc::renderer {

std::string resolve_decal_texture(const std::string& name, bool splat) {
    if (name.empty()) return {};
    // A path (Moho also takes a drive's or UNC's, which VFS paths never are).
    if (name.front() == '/' || name.front() == '\\') return name;
    return std::string(splat ? "/env/common/splats/" : "/env/common/decals/") + name + ".dds";
}

std::optional<map::DecalType> decal_type_named(std::string_view name) {
    // CWldTerrainDecal::sTypeDesc, by type number.
    static constexpr std::array<std::string_view, 10> kNames = {
        "Undefined",     "Albedo", "Normals",       "Water Mask", "Water Albedo",
        "Water Normals", "Glow",   "Alpha Normals", "Glow Mask",  "AlbedoXP"};
    for (size_t i = 1; i < kNames.size(); ++i)
        if (kNames[i] == name) return static_cast<map::DecalType>(i);
    if (name != kNames[0]) spdlog::warn("unknown decal type: {}", name);
    return std::nullopt;
}

void RuntimeDecals::clear() {
    decals_.clear();
    splats_.clear();
    taken_.clear();
    next_taken_.clear();
    prev_tombstones_.clear();
    prev_unsettled_seen_.clear();
    cur_unsettled_seen_.clear();
    new_tombstones_.clear();
    removed_scratch_.clear();
    last_table_gen_ = 0;
    split_active_ = false;
    last_tick_.reset();
    last_focus_ = -1;
    ++generation_;
    ++splat_generation_;
    ++splat_erase_generation_;
    max_decal_cutoff_lod_ = 0.0f;
    max_splat_cutoff_lod_ = 0.0f;
    earliest_decal_fade_tick_ = ~0u;
    earliest_splat_fade_tick_ = ~0u;
}

void RuntimeDecals::update(const sim::WorldSnapshot& snap, i32 focus_army) {
    if (last_tick_ && snap.tick < *last_tick_) clear(); // a new game
    const bool new_tick = !last_tick_ || snap.tick != *last_tick_;
    if (!new_tick && focus_army == last_focus_) return;

    // The beats since the last this saw fade first, as each beat faded
    // them; what changed is only known now, at this tick's beat.
    if (new_tick && last_tick_) {
        // Every fade ends within 34 beats: a longer gap needs no more.
        const u32 from = std::max(*last_tick_ + 1, snap.tick > 64 ? snap.tick - 64 : 0u);
        for (u32 t = from; t < snap.tick; ++t) fade(t);
    }

    const auto army_sees = [focus_army](u32 seen_by) {
        return focus_army < 0 ||
               (focus_army < 32 && ((seen_by >> static_cast<u32>(focus_army)) & 1u) != 0);
    };

    if (snap.has_decal_split()) {
        const sim::DecalSplatTable* table = snap.decal_table.get();
        const u64 table_gen = table ? table->generation : 0;
        bool incremental =
            split_active_ && table_gen == last_table_gen_ && focus_army == last_focus_;

        if (incremental) {
            // Verify tombstones grew monotonically (prev_tombstones_ ⊆ snap.decal_tombstones)
            // and collect newly tombstoned IDs in one linear merge.
            new_tombstones_.clear();
            const auto& cur_tomb = snap.decal_tombstones;
            size_t pi = 0;
            size_t ci = 0;
            while (pi < prev_tombstones_.size() && ci < cur_tomb.size()) {
                if (prev_tombstones_[pi] == cur_tomb[ci]) {
                    ++pi;
                    ++ci;
                } else if (cur_tomb[ci] < prev_tombstones_[pi]) {
                    new_tombstones_.push_back(cur_tomb[ci++]);
                } else {
                    // A tombstone disappeared (synthetic seen_by revert): full merge.
                    incremental = false;
                    break;
                }
            }
            if (incremental) {
                if (pi < prev_tombstones_.size()) {
                    incremental = false;
                } else {
                    while (ci < cur_tomb.size()) new_tombstones_.push_back(cur_tomb[ci++]);
                }
            }
        }

        if (incremental) {
            // Fast path: settled table is immutable and focus_army is unchanged.
            // Only unsettled_decals and new_tombstones_ can alter live visibility.
            cur_unsettled_seen_.clear();
            for (const sim::DecalRecord& rec : snap.unsettled_decals) {
                if (!rec.decal || !army_sees(rec.seen_by)) continue;
                cur_unsettled_seen_.push_back(rec.id);
                if (taken_.insert(rec.id).second) add_spec(rec.id, *rec.decal);
            }
            removed_scratch_.clear();
            for (u32 id : new_tombstones_) {
                if (!std::binary_search(cur_unsettled_seen_.begin(), cur_unsettled_seen_.end(),
                                        id) &&
                    taken_.erase(id) > 0) {
                    removed_scratch_.push_back(id);
                }
            }
            for (u32 id : prev_unsettled_seen_) {
                if (!std::binary_search(cur_unsettled_seen_.begin(), cur_unsettled_seen_.end(),
                                        id) &&
                    taken_.erase(id) > 0) {
                    removed_scratch_.push_back(id);
                }
            }
            if (!removed_scratch_.empty()) {
                std::sort(removed_scratch_.begin(), removed_scratch_.end());
                for (Decal& d : decals_) {
                    if (d.live && std::binary_search(removed_scratch_.begin(),
                                                     removed_scratch_.end(), d.id)) {
                        d.live = false;
                        d.remove_tick = 1;
                        earliest_decal_fade_tick_ = 1;
                    }
                }
                for (Decal& d : splats_) {
                    if (d.live && std::binary_search(removed_scratch_.begin(),
                                                     removed_scratch_.end(), d.id)) {
                        d.live = false;
                        d.remove_tick = 1;
                        earliest_splat_fade_tick_ = 1;
                    }
                }
            }
            prev_tombstones_ = snap.decal_tombstones;
            prev_unsettled_seen_.swap(cur_unsettled_seen_);
        } else {
            // Full 2-way ascending merge over (table \ tombstones) and unsettled_decals.
            next_taken_.clear();
            cur_unsettled_seen_.clear();
            const size_t tn = table ? table->entries.size() : 0;
            const auto& tomb = snap.decal_tombstones;
            const auto& unset = snap.unsettled_decals;
            size_t ti = 0;
            size_t bi = 0;
            size_t ui = 0;

            const auto skip_tombstoned = [&]() {
                while (ti < tn) {
                    const u32 tid = table->entries[ti].id;
                    while (bi < tomb.size() && tomb[bi] < tid) ++bi;
                    if (bi < tomb.size() && tomb[bi] == tid) {
                        ++ti;
                    } else {
                        break;
                    }
                }
            };

            const auto visit = [&](const sim::DecalRecord& rec, bool from_unsettled) {
                if (!rec.decal || !army_sees(rec.seen_by)) return;
                next_taken_.insert(rec.id);
                if (from_unsettled) cur_unsettled_seen_.push_back(rec.id);
                if (taken_.find(rec.id) == taken_.end()) add_spec(rec.id, *rec.decal);
            };

            skip_tombstoned();
            while (ti < tn || ui < unset.size()) {
                if (ti < tn && (ui >= unset.size() || table->entries[ti].id < unset[ui].id)) {
                    visit(table->entries[ti++], false);
                    skip_tombstoned();
                } else {
                    visit(unset[ui++], true);
                }
            }

            for (Decal& d : decals_) {
                if (d.live && next_taken_.find(d.id) == next_taken_.end()) {
                    d.live = false;
                    d.remove_tick = 1;
                    earliest_decal_fade_tick_ = 1;
                }
            }
            for (Decal& d : splats_) {
                if (d.live && next_taken_.find(d.id) == next_taken_.end()) {
                    d.live = false;
                    d.remove_tick = 1;
                    earliest_splat_fade_tick_ = 1;
                }
            }
            taken_.swap(next_taken_);
            prev_tombstones_ = tomb;
            prev_unsettled_seen_.swap(cur_unsettled_seen_);
            last_table_gen_ = table_gen;
            split_active_ = true;
        }
    } else {
        // Legacy fallback for snapshots without split decal table (e.g. unit tests).
        split_active_ = false;
        last_table_gen_ = 0;
        prev_tombstones_.clear();
        prev_unsettled_seen_.clear();
        next_taken_.clear();
        for (const sim::EffectRecord& fx : snap.effects) {
            if (!fx.decal) continue;
            if (!army_sees(fx.seen_by)) continue;
            next_taken_.insert(fx.id);
            if (taken_.find(fx.id) == taken_.end()) add_spec(fx.id, *fx.decal);
        }
        for (Decal& d : decals_) {
            if (d.live && next_taken_.find(d.id) == next_taken_.end()) {
                d.live = false;
                d.remove_tick = 1;
                earliest_decal_fade_tick_ = 1;
            }
        }
        for (Decal& d : splats_) {
            if (d.live && next_taken_.find(d.id) == next_taken_.end()) {
                d.live = false;
                d.remove_tick = 1;
                earliest_splat_fade_tick_ = 1;
            }
        }
        taken_.swap(next_taken_);
    }

    // ProcessRemovals, this beat's.
    if (new_tick) fade(snap.tick);
    last_tick_ = snap.tick;
    last_focus_ = focus_army;
}

void RuntimeDecals::add_spec(u32 id, const sim::DecalSpec& spec) {
    Decal d;
    d.id = id;
    d.splat = spec.splat;
    d.remove_tick = spec.remove_tick;
    d.fidelity = spec.fidelity;
    if (spec.splat) {
        d.info.type = map::DecalType::Albedo;
    } else {
        const std::optional<map::DecalType> type = decal_type_named(spec.type);
        if (!type) return;
        d.info.type = *type;
        d.info.texture2_path = resolve_decal_texture(spec.texture2, false);
    }
    d.info.texture_path = resolve_decal_texture(spec.texture1, spec.splat);
    d.info.position_x = spec.position.x;
    d.info.position_y = spec.position.y;
    d.info.position_z = spec.position.z;
    d.info.scale_x = spec.size_x;
    d.info.scale_y = 1.0f;
    d.info.scale_z = spec.size_z;
    d.info.rotation_y = spec.rotation_y;
    // Its own cutoff, or one from its size (ComputeCutoffLOD: the bounds'
    // diagonal times ren_DecalAlbedoLodCutoff or ren_DecalNormalLodCutoff,
    // both 1).
    const sim::DecalBounds b = sim::decal_bounds(spec);
    d.info.cut_off_lod =
        spec.lod > 0.0f ? spec.lod : std::hypot(b.max_x - b.min_x, b.max_z - b.min_z);
    d.info.near_cut_off_lod = 0.0f;
    if (spec.splat) {
        if (d.remove_tick != 0 && d.remove_tick < earliest_splat_fade_tick_) {
            earliest_splat_fade_tick_ = d.remove_tick;
        }
        max_splat_cutoff_lod_ = std::max(max_splat_cutoff_lod_, d.info.cut_off_lod);
        splats_.push_back(std::move(d));
        ++splat_generation_;
    } else {
        if (d.remove_tick != 0 && d.remove_tick < earliest_decal_fade_tick_) {
            earliest_decal_fade_tick_ = d.remove_tick;
        }
        max_decal_cutoff_lod_ = std::max(max_decal_cutoff_lod_, d.info.cut_off_lod);
        decals_.push_back(std::move(d));
        ++generation_;
    }
}

void RuntimeDecals::recompute_decal_max_lod() {
    f32 m = 0.0f;
    for (const Decal& d : decals_) m = std::max(m, d.info.cut_off_lod);
    max_decal_cutoff_lod_ = m;
}

void RuntimeDecals::recompute_splat_max_lod() {
    f32 m = 0.0f;
    for (const Decal& d : splats_) m = std::max(m, d.info.cut_off_lod);
    max_splat_cutoff_lod_ = m;
}

void RuntimeDecals::fade(u32 tick) {
    // MoveAlphaTowardZero, once the tick passes a decal's removal tick; at
    // 0 it is gone.
    const auto step = [&](std::vector<Decal>& list, f32 by, u32& earliest_fade) {
        if (tick <= earliest_fade) return size_t{0};
        u32 next_earliest = ~0u;
        const size_t erased = std::erase_if(list, [&](Decal& d) {
            if (d.remove_tick == 0) return false;
            if (tick <= d.remove_tick) {
                if (d.remove_tick < next_earliest) next_earliest = d.remove_tick;
                return false;
            }
            d.alpha = std::max(d.alpha - by, 0.0f);
            if (d.alpha == 0.0f) return true;
            if (d.remove_tick < next_earliest) next_earliest = d.remove_tick;
            return false;
        });
        earliest_fade = next_earliest;
        return erased;
    };
    if (step(decals_, kDecalFade, earliest_decal_fade_tick_) > 0) {
        ++generation_;
        recompute_decal_max_lod();
    }
    if (step(splats_, kSplatFade, earliest_splat_fade_tick_) > 0) {
        ++splat_generation_;
        ++splat_erase_generation_;
        recompute_splat_max_lod();
    }
}

} // namespace osc::renderer
