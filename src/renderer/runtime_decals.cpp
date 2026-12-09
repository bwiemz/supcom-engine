#include "renderer/runtime_decals.hpp"

#include "renderer/decal_math.hpp"
#include "sim/decal.hpp"
#include "sim/world_snapshot.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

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


void RuntimeDecals::LodBounds::add(f32 x, f32 z, f32 cutoff) {
    const f32 eff = cutoff <= 0.0f ? std::numeric_limits<f32>::infinity() : cutoff;
    if (!any) {
        min_x = max_x = x;
        min_z = max_z = z;
        max_cutoff = eff;
        any = true;
        return;
    }
    min_x = std::min(min_x, x);
    max_x = std::max(max_x, x);
    min_z = std::min(min_z, z);
    max_z = std::max(max_z, z);
    max_cutoff = std::max(max_cutoff, eff);
}

void RuntimeDecals::clear() {
    decals_.clear();
    splats_.clear();
    timed_decals_.clear();
    timed_splats_.clear();
    dead_decals_ = 0;
    dead_splats_ = 0;
    taken_.clear();
    merge_stamp_ = 0;
    prev_tombstones_.clear();
    prev_unsettled_seen_.clear();
    cur_unsettled_seen_.clear();
    new_tombstones_.clear();
    last_table_gen_ = 0;
    split_active_ = false;
    last_tick_.reset();
    last_focus_ = -1;
    ++generation_;
    ++decal_erase_generation_;
    ++splat_generation_;
    ++splat_erase_generation_;
    decal_bounds_ = {};
    splat_bounds_ = {};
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
    // A full pass: every effect seen is stamped (and added when new); the
    // rest, once the pass ends, are dropped and their entries removed.
    const auto begin_pass = [this]() {
        if (++merge_stamp_ == 0) merge_stamp_ = 1;
    };
    const auto take = [this](u32 id, const sim::DecalSpec& spec) {
        const auto [entry, inserted] = taken_.try_emplace(id);
        if (inserted) entry->slot = add_spec(id, spec);
        entry->stamp = merge_stamp_;
    };
    const auto end_pass = [this]() {
        taken_.retain([this](u32 /*id*/, Taken& e) {
            if (e.stamp == merge_stamp_) return true;
            if (e.slot != kNoSlot) mark_removed(e.slot);
            return false;
        });
    };
    const auto drop = [this](u32 id) {
        const std::optional<Taken> gone = taken_.erase(id);
        if (gone && gone->slot != kNoSlot) mark_removed(gone->slot);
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
            // Only unsettled_decals and new_tombstones_ can alter live visibility;
            // each removal finds its entry by id in O(1).
            cur_unsettled_seen_.clear();
            for (const sim::DecalRecord& rec : snap.unsettled_decals) {
                if (!rec.decal || !army_sees(rec.seen_by)) continue;
                cur_unsettled_seen_.push_back(rec.id);
                const auto [entry, inserted] = taken_.try_emplace(rec.id);
                if (inserted) entry->slot = add_spec(rec.id, *rec.decal);
            }
            for (u32 id : new_tombstones_) {
                if (!std::binary_search(cur_unsettled_seen_.begin(), cur_unsettled_seen_.end(),
                                        id)) {
                    drop(id);
                }
            }
            for (u32 id : prev_unsettled_seen_) {
                if (!std::binary_search(cur_unsettled_seen_.begin(), cur_unsettled_seen_.end(),
                                        id)) {
                    drop(id);
                }
            }
            prev_tombstones_ = snap.decal_tombstones;
            prev_unsettled_seen_.swap(cur_unsettled_seen_);
        } else {
            // Full 2-way ascending merge over (table \ tombstones) and unsettled_decals.
            begin_pass();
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
                if (from_unsettled) cur_unsettled_seen_.push_back(rec.id);
                take(rec.id, *rec.decal);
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
            end_pass();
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
        begin_pass();
        for (const sim::EffectRecord& fx : snap.effects) {
            if (!fx.decal) continue;
            if (!army_sees(fx.seen_by)) continue;
            take(fx.id, *fx.decal);
        }
        end_pass();
    }

    // ProcessRemovals, this beat's.
    if (new_tick) fade(snap.tick);
    last_tick_ = snap.tick;
    last_focus_ = focus_army;
}

u32 RuntimeDecals::add_spec(u32 id, const sim::DecalSpec& spec) {
    Decal d;
    d.id = id;
    d.splat = spec.splat;
    d.remove_tick = spec.remove_tick;
    d.fidelity = spec.fidelity;
    if (spec.splat) {
        d.info.type = map::DecalType::Albedo;
    } else {
        const std::optional<map::DecalType> type = decal_type_named(spec.type);
        if (!type) return kNoSlot;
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
        const u32 index = static_cast<u32>(splats_.size());
        if (d.remove_tick != 0) {
            earliest_splat_fade_tick_ = std::min(earliest_splat_fade_tick_, d.remove_tick);
            timed_splats_.push_back(index);
        }
        add_lod_point(d, splat_bounds_);
        splats_.push_back(std::move(d));
        ++splat_generation_;
        return kSplatBit | index;
    }
    const u32 index = static_cast<u32>(decals_.size());
    if (d.remove_tick != 0) {
        earliest_decal_fade_tick_ = std::min(earliest_decal_fade_tick_, d.remove_tick);
        timed_decals_.push_back(index);
    }
    add_lod_point(d, decal_bounds_);
    decals_.push_back(std::move(d));
    ++generation_;
    return index;
}

void RuntimeDecals::add_lod_point(const Decal& d, LodBounds& bounds) {
    if (d.splat) {
        // The splat renderer's LOD point: its first corner.
        const std::array<f32, 2> xz = decal_corner(d.info, 0.0f, 0.0f);
        bounds.add(xz[0], xz[1], d.info.cut_off_lod);
        return;
    }
    // The decal renderer's: the middle of its footprint's bounds.
    f32 min_x = 0;
    f32 min_z = 0;
    f32 max_x = 0;
    f32 max_z = 0;
    renderer::decal_bounds(d.info, min_x, min_z, max_x, max_z);
    bounds.add((min_x + max_x) * 0.5f, (min_z + max_z) * 0.5f, d.info.cut_off_lod);
}

void RuntimeDecals::mark_removed(u32 slot) {
    const bool splat = (slot & kSplatBit) != 0;
    const u32 index = slot & ~kSplatBit;
    std::vector<Decal>& list = splat ? splats_ : decals_;
    Decal& d = list[index];
    if (!d.live) return;
    d.live = false;
    // Already faded to nothing: its tombstone only awaits compaction.
    if (d.expired) return;
    if (d.remove_tick == 0) (splat ? timed_splats_ : timed_decals_).push_back(index);
    d.remove_tick = 1;
    (splat ? earliest_splat_fade_tick_ : earliest_decal_fade_tick_) = 1;
}

void RuntimeDecals::fade(u32 tick) {
    // MoveAlphaTowardZero, once the tick passes a decal's removal tick; at
    // 0 it is gone: a tombstone in place, the list compacted once a quarter
    // of it is dead. Only the timed entries can fade, each on its own.
    const auto step = [tick](std::vector<Decal>& list, std::vector<u32>& timed, f32 by,
                             u32& earliest_fade, size_t& dead) {
        if (tick <= earliest_fade) return size_t{0};
        u32 next_earliest = ~0u;
        size_t expired = 0;
        for (size_t k = 0; k < timed.size();) {
            Decal& d = list[timed[k]];
            if (tick <= d.remove_tick) {
                next_earliest = std::min(next_earliest, d.remove_tick);
                ++k;
                continue;
            }
            d.alpha = std::max(d.alpha - by, 0.0f);
            if (d.alpha == 0.0f) {
                d.expired = true;
                ++dead;
                ++expired;
                timed[k] = timed.back();
                timed.pop_back();
                continue;
            }
            next_earliest = std::min(next_earliest, d.remove_tick);
            ++k;
        }
        earliest_fade = next_earliest;
        return expired;
    };
    if (step(decals_, timed_decals_, kDecalFade, earliest_decal_fade_tick_, dead_decals_) > 0 &&
        dead_decals_ * kCompactDenominator >= decals_.size()) {
        compact(false);
    }
    if (step(splats_, timed_splats_, kSplatFade, earliest_splat_fade_tick_, dead_splats_) > 0 &&
        dead_splats_ * kCompactDenominator >= splats_.size()) {
        compact(true);
    }
}

void RuntimeDecals::compact(bool splats) {
    std::vector<Decal>& list = splats ? splats_ : decals_;
    std::vector<u32>& timed = splats ? timed_splats_ : timed_decals_;
    LodBounds& bounds = splats ? splat_bounds_ : decal_bounds_;
    const u32 tag = splats ? kSplatBit : 0u;
    timed.clear();
    bounds = {};
    size_t w = 0;
    for (size_t r = 0; r < list.size(); ++r) {
        Decal& d = list[r];
        Taken* entry = taken_.find(d.id);
        const bool owns = entry && entry->slot == (tag | static_cast<u32>(r));
        if (d.expired) {
            // Gone; its id stays taken while the effect lives on unseen-faded.
            if (owns) entry->slot = kNoSlot;
            continue;
        }
        if (owns) entry->slot = tag | static_cast<u32>(w);
        if (d.remove_tick != 0) timed.push_back(static_cast<u32>(w));
        add_lod_point(d, bounds);
        if (w != r) list[w] = std::move(d);
        ++w;
    }
    list.erase(list.begin() + static_cast<std::ptrdiff_t>(w), list.end());
    if (splats) {
        dead_splats_ = 0;
        ++splat_generation_;
        ++splat_erase_generation_;
    } else {
        dead_decals_ = 0;
        ++generation_;
        ++decal_erase_generation_;
    }
}

} // namespace osc::renderer
