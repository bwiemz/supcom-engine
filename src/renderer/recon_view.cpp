#include "renderer/recon_view.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace osc::renderer {

void ReconView::set_focus_army(i32 army) {
    if (army == focus_) return;
    focus_ = army;
    clear();
}

void ReconView::clear() {
    memory_.clear();
    next_memory_.clear();
    seen_projectiles_.clear();
    lookup_cursor_ = 0;
    ghosts_.clear();
    fakes_.clear();
    updated_ = false;
    everything_ = true;
    allies_ = 0;
}

bool ReconView::judged(const sim::EntityRecord& e) const {
    if (!e.is_unit && !e.is_projectile) return false; // shields, beams: by sees_at
    if (e.army < 0 || e.army == focus_) return false;
    return e.army >= 32 || (allies_ >> e.army & 1u) == 0;
}

const ReconView::Memory* ReconView::find_memory(sim::EntityId id) const {
    const size_t n = memory_.size();
    if (n == 0) return nullptr;
    if (lookup_cursor_ < n) {
        const sim::EntityId cur_id = memory_[lookup_cursor_].id;
        if (cur_id == id) {
            return &memory_[lookup_cursor_];
        }
        if (cur_id < id) {
            size_t probe = lookup_cursor_ + 1;
            const size_t limit = std::min(n, lookup_cursor_ + 5);
            while (probe < limit && memory_[probe].id < id) ++probe;
            if (probe < n && memory_[probe].id == id) {
                lookup_cursor_ = probe;
                return &memory_[probe];
            }
            if (probe < limit) {
                lookup_cursor_ = probe;
                return nullptr;
            }
            const auto it = std::lower_bound(
                memory_.begin() + static_cast<std::ptrdiff_t>(probe), memory_.end(), id,
                [](const Memory& m, sim::EntityId v) { return m.id < v; });
            lookup_cursor_ = static_cast<size_t>(it - memory_.begin());
            return it != memory_.end() && it->id == id ? &*it : nullptr;
        }
    }
    const auto it = std::lower_bound(memory_.begin(), memory_.end(), id,
                                     [](const Memory& m, sim::EntityId v) { return m.id < v; });
    lookup_cursor_ = static_cast<size_t>(it - memory_.begin());
    return it != memory_.end() && it->id == id ? &*it : nullptr;
}

void ReconView::update(const sim::FrameView& view, std::span<const sim::IntelFlushRecord> flushes) {
    const sim::WorldSnapshot* cur = view.cur();
    if (!cur) return;
    if (updated_ && cur->tick == last_tick_) return;
    updated_ = true;
    last_tick_ = cur->tick;

    // The player's army's sight (none captured for it yet: it sees nothing
    // but its recon of units)
    const sim::SightMap* sight = cur->sight.army == focus_ ? &cur->sight : nullptr;
    everything_ = focus_ < 0 || focus_ >= 32 || (sight && sight->everywhere);
    fakes_.clear();
    if (everything_) {
        memory_.clear();
        next_memory_.clear();
        seen_projectiles_.clear();
        lookup_cursor_ = 0;
        ghosts_.clear();
        return;
    }
    // The jammers' fakes it senses: their jammers' records where they are.
    for (const sim::FakeBlipRecord& f : cur->fake_blips) {
        if (f.viewer != static_cast<u32>(focus_)) continue;
        const sim::EntityRecord* source = cur->find_unit(f.source);
        if (!source) continue;
        sim::EntityRecord& r = fakes_.emplace_back(*source);
        r.id = sim::fake_blip_id(f.source, f.index);
        r.position = f.position;
        r.bone_count = 0; // no pose of its own
        r.is_being_built = false;
    }
    const sim::ArmyRecord* army = cur->army(focus_);
    allies_ = army ? army->allies : 0;

    // What FlushIntelInRect took from the player's army: its blips of these
    // units, and anything it remembers in the rects that is gone.
    std::vector<sim::EntityId> forgotten;
    for (const auto& f : flushes)
        for (const auto& [id, armies] : f.forgotten)
            if ((armies >> static_cast<u32>(focus_) & 1u) != 0) forgotten.push_back(id);
    std::sort(forgotten.begin(), forgotten.end());
    const auto flushed_at = [&](const sim::Vector3& p) {
        return std::any_of(flushes.begin(), flushes.end(), [&](const sim::IntelFlushRecord& f) {
            return p.x >= static_cast<f32>(f.x0) && p.x <= static_cast<f32>(f.x1) &&
                   p.z >= static_cast<f32>(f.z0) && p.z <= static_cast<f32>(f.z1);
        });
    };
    const auto seen_there = [&](const sim::Vector3& p) {
        return sight && sight->sees(p.x, p.y, p.z);
    };

    // Two-way sorted cursor walk over previous memory_ and this tick's judged units.
    // Entities gone from the world are forgotten, except remembered structures
    // that died unseen (Moho's MaybeDead), emitted in ascending id order.
    next_memory_.clear();
    next_memory_.reserve(memory_.size());
    ghosts_.clear();
    size_t old_idx = 0;
    size_t forgot_idx = 0;
    const u32 bit = 1u << static_cast<u32>(focus_);

    const auto handle_missing = [&](Memory& old_m) {
        const bool remembered = old_m.ghost || (old_m.seen_ever && old_m.last.id);
        if (!remembered || seen_there(old_m.last.position) || flushed_at(old_m.last.position)) {
            return;
        }
        old_m.ghost = true;
        old_m.sight = Sight::Remembered;
        ghosts_.push_back(old_m.last);
        next_memory_.push_back(std::move(old_m));
    };

    const auto visit_unit = [&](const sim::EntityRecord& e) {
        if (!judged(e)) return;
        while (old_idx < memory_.size() && memory_[old_idx].id < e.id) {
            handle_missing(memory_[old_idx++]);
        }
        Memory& m = (old_idx < memory_.size() && memory_[old_idx].id == e.id)
                        ? next_memory_.emplace_back(std::move(memory_[old_idx++]))
                        : next_memory_.emplace_back();
        m.id = e.id;
        m.ghost = false; // in the world, whatever the player's army thought

        while (forgot_idx < forgotten.size() && forgotten[forgot_idx] < e.id) ++forgot_idx;
        if (forgot_idx < forgotten.size() && forgotten[forgot_idx] == e.id) {
            m.seen_ever = false;
            m.pose.clear();
            m.fraction = 1.0f;
            m.last = {};
        }

        // A unit: the sim's recon of it, cloak, stealth and layer counted (M215d).
        const bool los = (e.los_now & bit) != 0;
        const bool detected = (e.detected & bit) != 0;
        if (los) m.seen_ever = true;
        if (e.is_mobile) {
            // A mobile unit no sense detects loses its blip, and with it
            // what was seen of it.
            if (!detected) m.seen_ever = false;
            if (los) m.sight = Sight::Seen;
            else if (detected) m.sight = m.seen_ever ? Sight::SeenBlip : Sight::Blip;
            else m.sight = Sight::Hidden;
        } else if (los) {
            m.sight = Sight::Seen;
            if (e.bone_count > 0) {
                const auto bones = cur->bones_of(e);
                const bool same_pose = m.pose.size() == bones.size() &&
                                       std::memcmp(m.pose.data(), bones.data(),
                                                   bones.size() * sizeof(sim::BoneMatrix)) == 0;
                if (!same_pose) {
                    m.pose.assign(bones.begin(), bones.end());
                }
            } else if (!m.pose.empty()) {
                m.pose.clear();
            }
            m.fraction = e.fraction_complete;
            m.last = e; // as it's drawn, should it die out of sight
        } else if (m.seen_ever) {
            m.sight = Sight::Remembered;
        } else {
            m.sight = detected ? Sight::Blip : Sight::Hidden;
        }
    };

    if (cur->has_valid_kind_indices()) {
        for (const u32 idx : cur->unit_indices) {
            visit_unit(cur->entities[idx]);
        }
    } else {
        // Hand-built test snapshot: verify ascending id order before cursor walk.
        bool sorted = true;
        sim::EntityId prev_id{};
        bool have_prev = false;
        for (const sim::EntityRecord& e : cur->entities) {
            if (!e.is_unit) continue;
            if (have_prev && e.id < prev_id) {
                sorted = false;
                break;
            }
            prev_id = e.id;
            have_prev = true;
        }
        if (sorted) {
            for (const sim::EntityRecord& e : cur->entities) {
                if (e.is_unit) visit_unit(e);
            }
        } else {
            std::vector<const sim::EntityRecord*> units;
            for (const sim::EntityRecord& e : cur->entities) {
                if (e.is_unit) units.push_back(&e);
            }
            std::sort(units.begin(), units.end(),
                      [](const sim::EntityRecord* a, const sim::EntityRecord* b) {
                          return a->id < b->id;
                      });
            for (const sim::EntityRecord* e : units) visit_unit(*e);
        }
    }
    while (old_idx < memory_.size()) {
        handle_missing(memory_[old_idx++]);
    }
    memory_.swap(next_memory_);
    next_memory_.clear();
    lookup_cursor_ = 0;

    // Enemy projectiles have no cross-tick memory: store only the currently-seen
    // ones in a compact ascending EntityId vector (zero Memory/pose churn).
    seen_projectiles_.clear();
    if (sight) {
        cur->for_each_projectile([&](const sim::EntityRecord& e) {
            if (judged(e) && sight->sees(e.position.x, e.position.y, e.position.z)) {
                seen_projectiles_.push_back(e.id);
            }
        });
        if (!cur->has_valid_kind_indices() &&
            !std::is_sorted(seen_projectiles_.begin(), seen_projectiles_.end())) {
            std::sort(seen_projectiles_.begin(), seen_projectiles_.end());
        }
    }
}

bool ReconView::maybe_dead(sim::EntityId id) const {
    const Memory* m = find_memory(id);
    return m && m->ghost;
}

Sight ReconView::sight(const sim::EntityRecord& e) const {
    if (sim::is_fake_blip(e.id)) {
        return Sight::Blip; // a jammer's fake
    }
    if (everything_ || !judged(e)) return Sight::Seen;
    if (e.is_projectile) {
        return std::binary_search(seen_projectiles_.begin(), seen_projectiles_.end(), e.id)
                   ? Sight::Seen
                   : Sight::Hidden;
    }
    const Memory* m = find_memory(e.id);
    return m ? m->sight : Sight::Hidden;
}

bool ReconView::sees_at(const sim::FrameView& view, i32 army, f32 x, f32 z) const {
    if (everything_ || army == focus_) return true;
    if (army >= 0 && army < 32 && (allies_ >> army & 1u) != 0) return true;
    const sim::WorldSnapshot* cur = view.cur();
    if (!cur) return true;
    if (cur->sight.army != focus_) return false;
    return cur->sight.sees_ground(x, z);
}

const std::vector<sim::BoneMatrix>* ReconView::frozen_pose(sim::EntityId id) const {
    const Memory* m = find_memory(id);
    if (!m || m->sight != Sight::Remembered || m->pose.empty()) return nullptr;
    return &m->pose;
}

f32 ReconView::frozen_fraction(sim::EntityId id, f32 live) const {
    const Memory* m = find_memory(id);
    if (!m || m->sight != Sight::Remembered) return live;
    return m->fraction;
}

} // namespace osc::renderer
