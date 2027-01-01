#include "sim/world_snapshot.hpp"

#include "core/worker_pool.hpp"
#include "core/profiler.hpp"
#include "map/intel_grid.hpp"

#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/entity_registry.hpp"
#include "sim/ieffect.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <type_traits>

namespace osc::sim {

IntelType parse_intel_type(std::string_view name) {
    switch (name.size()) {
    case 4: return name == "Omni" ? IntelType::Omni : IntelType::Unknown;
    case 5:
        if (name == "Radar") return IntelType::Radar;
        if (name == "Sonar") return IntelType::Sonar;
        if (name == "Cloak") return IntelType::Cloak;
        if (name == "Spoof") return IntelType::Spoof;
        return IntelType::Unknown;
    case 6: return name == "Vision" ? IntelType::Vision : IntelType::Unknown;
    case 10: return name == "CloakField" ? IntelType::CloakField : IntelType::Unknown;
    case 11: return name == "WaterVision" ? IntelType::WaterVision : IntelType::Unknown;
    case 12:
        if (name == "RadarStealth") return IntelType::RadarStealth;
        if (name == "SonarStealth") return IntelType::SonarStealth;
        return IntelType::Unknown;
    case 17:
        if (name == "RadarStealthField") return IntelType::RadarStealthField;
        if (name == "SonarStealthField") return IntelType::SonarStealthField;
        return IntelType::Unknown;
    default: return IntelType::Unknown;
    }
}

InternedString intel_type_interned(IntelType type) {
    static const std::array<InternedString, 13> kNames = {
        InternedString(),
        InternedString("Vision"),
        InternedString("WaterVision"),
        InternedString("Radar"),
        InternedString("Sonar"),
        InternedString("Omni"),
        InternedString("RadarStealth"),
        InternedString("RadarStealthField"),
        InternedString("SonarStealth"),
        InternedString("SonarStealthField"),
        InternedString("Cloak"),
        InternedString("CloakField"),
        InternedString("Spoof"),
    };
    const auto idx = static_cast<size_t>(type);
    return idx < kNames.size() ? kNames[idx] : InternedString();
}

void DecalSplatCache::clear() {
    table.reset();
    id_to_slot.clear();
    slot_mask = 0;
    slot_gen = 1;
    generation = 0;
    last_sim = nullptr;
    last_tick = 0;
    last_reload_epoch = 0;
    last_change_seq = 0;
    last_lookers = 0;
    dead_count = 0;
    alive_scratch.clear();
    tombstoned_ids.clear();
    tracked_unsettled_ids.clear();
    pending_settled.clear();
}

bool DecalSplatCache::find_slot(u32 id, u32& out_index) const {
    if (slot_mask == 0) return false;
    u32 pos = (id * 2654435761u) & slot_mask;
    for (;;) {
        const Slot& s = id_to_slot[pos];
        if (s.generation != slot_gen) return false;
        if (s.id == id) {
            out_index = s.index;
            return true;
        }
        pos = (pos + 1u) & slot_mask;
    }
}

void DecalSplatCache::rebuild_index() {
    const size_t n = table ? table->entries.size() : 0;
    if (n == 0) {
        slot_mask = 0;
        return;
    }
    size_t cap = 64;
    while (cap < n * 2) cap <<= 1u;
    if (id_to_slot.size() < cap) {
        id_to_slot.assign(cap, Slot{});
        slot_gen = 1;
    } else if (++slot_gen == 0) {
        std::fill(id_to_slot.begin(), id_to_slot.end(), Slot{});
        slot_gen = 1;
    }
    slot_mask = static_cast<u32>(id_to_slot.size() - 1);
    for (u32 i = 0; i < static_cast<u32>(n); ++i) {
        const u32 id = table->entries[i].id;
        u32 pos = (id * 2654435761u) & slot_mask;
        while (id_to_slot[pos].generation == slot_gen) {
            pos = (pos + 1u) & slot_mask;
        }
        id_to_slot[pos] = {id, i, slot_gen};
    }
}

namespace {

Vector3 lerp(const Vector3& a, const Vector3& b, f32 t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

/// Normalized lerp along the shorter arc (q and -q are the same rotation).
Quaternion nlerp(const Quaternion& a, const Quaternion& b, f32 t) {
    const f32 dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const f32 s = dot < 0.0f ? -1.0f : 1.0f;
    Quaternion r{a.x + (s * b.x - a.x) * t, a.y + (s * b.y - a.y) * t,
                 a.z + (s * b.z - a.z) * t, a.w + (s * b.w - a.w) * t};
    const f32 len = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
    if (len > 1e-8f) {
        r.x /= len;
        r.y /= len;
        r.z /= len;
        r.w /= len;
    }
    return r;
}

IconClass icon_class(const Unit& u) {
    static const CategoryName kCommand{"COMMAND"}, kEngineer{"ENGINEER"},
        kConstruction{"CONSTRUCTION"}, kStructure{"STRUCTURE"}, kAir{"AIR"}, kNaval{"NAVAL"},
        kLand{"LAND"};
    if (u.has_category(kCommand)) return IconClass::Commander;
    if (u.has_category(kEngineer) || u.has_category(kConstruction)) return IconClass::Engineer;
    if (u.has_category(kStructure)) return IconClass::Structure;
    if (u.has_category(kAir)) return IconClass::Air;
    if (u.has_category(kNaval)) return IconClass::Naval;
    if (u.has_category(kLand)) return IconClass::Land;
    return IconClass::Generic;
}

/// Where a beam meets bone `bone` of `e` (M214a): a unit's bone as posed; a
/// collision beam's start (bone 0) or far end (bone 1, what SetBeamFx ties
/// a beam's end to); else where the entity is.
Vector3 beam_point(const Entity& e, i32 bone) {
    if (e.is_collision_beam()) return bone == 1 ? e.beam_endpoint() : e.position();
    if (e.is_unit() && bone >= 0) return static_cast<const Unit&>(e).bone_world_position(bone);
    return e.position();
}

/// The way bone `bone` of `e` faces (its +Z): a unit's bone as posed, else
/// the entity's own facing.
Vector3 beam_axis(const Entity& e, i32 bone) {
    if (e.is_unit()) return static_cast<const Unit&>(e).bone_world_forward(bone);
    const Quaternion& q = e.orientation();
    return {2.0f * (q.x * q.z + q.w * q.y), 2.0f * (q.y * q.z - q.w * q.x),
            1.0f - 2.0f * (q.x * q.x + q.y * q.y)};
}

/// A beam effect's reach at capture (M214a).
void capture_beam(const SimState& sim, const IEffect& fx, EffectRecord& r) {
    const EntityRegistry& reg = sim.entity_registry();
    const Entity* from = fx.entity_id() ? reg.find(fx.entity_id()) : nullptr;
    if (!from || from->destroyed()) return;
    switch (fx.type()) {
    case EffectType::BEAM_ENTITY_TO_ENTITY: {
        const Entity* to = fx.target_entity_id() ? reg.find(fx.target_entity_id()) : nullptr;
        if (!to || to->destroyed()) return;
        r.beam = EffectRecord::BeamReach::Ends;
        r.beam_start = beam_point(*from, fx.bone_index());
        r.beam_end = beam_point(*to, fx.target_bone_index());
        return;
    }
    case EffectType::BEAM_EMITTER:
        // On a collision beam (a weapon's), from its start to its far end,
        // while it fires.
        if (from->is_collision_beam()) {
            if (!from->beam_enabled()) return;
            r.beam = EffectRecord::BeamReach::Ends;
            r.beam_start = beam_point(*from, 0);
            r.beam_end = beam_point(*from, 1);
            return;
        }
        [[fallthrough]];
    case EffectType::ATTACHED_EMITTER:
        r.beam = EffectRecord::BeamReach::Along;
        r.beam_start = beam_point(*from, fx.bone_index());
        r.beam_dir = beam_axis(*from, fx.bone_index());
        return;
    default: return;
    }
}

/// A trail's point at capture (M214b): its offset (OffsetEmitter, the
/// POSITION_* params) in its bone's frame, as Moho's
/// CEfxEmitter::InterpolatePosition places it; an entity that isn't a unit
/// has only its own frame.
void capture_anchor(const SimState& sim, const IEffect& fx, EffectRecord& r) {
    if (fx.type() != EffectType::TRAIL_EMITTER || !fx.entity_id()) return;
    const Entity* e = sim.entity_registry().find(fx.entity_id());
    if (!e || e->destroyed()) return;
    const Vector3 local{fx.offset_x(), fx.offset_y(), fx.offset_z()};
    r.anchored = true;
    if (e->is_unit()) {
        r.anchor = static_cast<const Unit&>(*e).bone_world_point(fx.bone_index(), local);
        return;
    }
    const Vector3 turned = quat_rotate(e->orientation(), local);
    r.anchor = {e->position().x + turned.x, e->position().y + turned.y, e->position().z + turned.z};
}

/// A particle emitter's frame at capture (M214c), as Moho's
/// CEfxEmitter::InterpolatePosition finds it: an attached emitter's bone (its
/// entity's own frame for a bone it lacks), an At-emitter's matrix from when
/// it was made; with neither, the world's.
void capture_frame(const SimState& sim, const IEffect& fx, EffectRecord& r) {
    const EffectType t = fx.type();
    if (t != EffectType::EMITTER_AT_ENTITY && t != EffectType::EMITTER_AT_BONE &&
        t != EffectType::ATTACHED_EMITTER && t != EffectType::LIGHT_PARTICLE &&
        t != EffectType::LIGHT_PARTICLE_INTEL) {
        return;
    }
    if (fx.has_frame()) {
        r.framed = true;
        r.frame_position = fx.frame_position();
        r.frame_rotation = fx.frame_rotation();
        return;
    }
    if (!fx.entity_id()) {
        r.framed = true; // the offset is its place in the world
        return;
    }
    const Entity* e = sim.entity_registry().find(fx.entity_id());
    if (!e || e->destroyed()) return;
    r.framed = true;
    if (e->is_unit()) {
        const auto& u = static_cast<const Unit&>(*e);
        const BoneData* bd = u.bone_data();
        if (bd && bd->is_valid(fx.bone_index())) {
            const BonePose pose = u.bone_world_transform(fx.bone_index());
            r.frame_position = pose.position;
            r.frame_rotation = pose.rotation;
        } else {
            r.frame_position = u.pending_position();
            r.frame_rotation = u.pending_orientation();
        }
        return;
    }
    r.frame_position = e->position();
    r.frame_rotation = e->orientation();
}

/// Fused beam + frame capture for ATTACHED_EMITTER: resolves the owning entity
/// and bone transform once instead of doing 2 registry lookups and 4 bone walks.
void capture_attached_emitter(const SimState& sim, const IEffect& fx, EffectRecord& r) {
    if (fx.has_frame()) {
        r.framed = true;
        r.frame_position = fx.frame_position();
        r.frame_rotation = fx.frame_rotation();
        if (fx.entity_id()) capture_beam(sim, fx, r);
        return;
    }
    if (!fx.entity_id()) {
        r.framed = true;
        return;
    }
    const Entity* e = sim.entity_registry().find(fx.entity_id());
    if (!e || e->destroyed()) return;
    r.framed = true;
    r.beam = EffectRecord::BeamReach::Along;
    if (e->is_unit()) {
        const auto& u = static_cast<const Unit&>(*e);
        const i32 bone = fx.bone_index();
        const BoneData* bd = u.bone_data();
        if (bd && bd->is_valid(bone)) {
            const BonePose pose = u.bone_world_transform(bone);
            r.frame_position = pose.position;
            r.frame_rotation = pose.rotation;
            r.beam_start = pose.position;
            r.beam_dir = quat_rotate(pose.rotation, Vector3{0.0f, 0.0f, 1.0f});
        } else {
            r.frame_position = u.pending_position();
            r.frame_rotation = u.pending_orientation();
            r.beam_start = bone >= 0 ? u.pending_position() : e->position();
            r.beam_dir = quat_rotate(u.pending_orientation(), Vector3{0.0f, 0.0f, 1.0f});
        }
        return;
    }
    r.frame_position = e->position();
    r.frame_rotation = e->orientation();
    r.beam_start = beam_point(*e, fx.bone_index());
    r.beam_dir = beam_axis(*e, fx.bone_index());
}

/// Each army's recon of `u` (M215d): read directly from `Unit`'s inline recon
/// bitmasks (kept 100% synced with `SimState::prev_entity_vis_`, zero hash lookups).
void capture_recon(const Unit& u, EntityRecord& r) {
    static_assert(SimState::MAX_VIS_ARMIES <= 32, "an army's recon is a bit of a u32");
    u32 any_mask = u.recon_any_mask();
    if (any_mask == 0) return;
    r.detected = any_mask;
    u32 los = 0;
    while (any_mask != 0) {
        const u32 a = static_cast<u32>(std::countr_zero(any_mask));
        if ((u.recon_vis_bits(a) & SimState::kReconLOS) != 0) {
            los |= (1u << a);
        }
        any_mask &= any_mask - 1u;
    }
    r.los_now = los;
}

/// `r` as a new record. An entity's is plain memory (its names interned),
/// so this is a copy; an effect's keeps its strings' buffers (an empty
/// string assigned keeps its own) rather than allocating them again.
static_assert(std::is_trivially_copyable_v<EntityRecord>, "a record is copied whole each tick");

template <class Record> void recycle(Record& r) {
    static const Record kBlank{};
    r = kBlank;
}

CommandRecord command_record(const UnitCommand& c, bool pending) {
    return {c.type,
            c.target_id,
            c.target_pos,
            c.type == CommandType::BuildMobile ? InternedPath(c.blueprint_id) : InternedPath(),
            pending,
            c.from_guard,
            c.command_id,
            static_cast<u8>(moho_command_number(c))};
}

using SideLists = CaptureScratch::SideLists;

void capture_unit(const Unit& u, EntityRecord& r, SideLists& out) {
    r.unit_id = u.interned_unit_id();
    r.icon = icon_class(u);
    r.is_mobile = u.is_mobile();
    r.footprint_size_x = u.footprint_size_x();
    r.footprint_size_z = u.footprint_size_z();
    static const CategoryName kStructure{"STRUCTURE"};
    r.is_structure = u.has_category(kStructure);
    r.skirt_size_x = u.skirt_size_x();
    r.skirt_size_z = u.skirt_size_z();
    r.skirt_offset_x = u.skirt_offset_x();
    r.skirt_offset_z = u.skirt_offset_z();
    r.is_being_built = u.is_being_built();
    r.build_target_id = u.build_target_id();
    r.focus_id = u.focus_id() ? u.focus_id() : u.focus_entity_id();
    r.reclaim_target_id = u.reclaim_target_id();
    r.repair_target_id = u.repair_target_id();
    r.capture_target_id = u.capture_target_id();
    r.work_progress = u.work_progress();
    r.vet_level = u.vet_level();
    r.cargo_count = static_cast<u32>(u.cargo_ids().size());
    r.nuke_silo_ammo = u.nuke_silo_ammo();
    r.tactical_silo_ammo = u.tactical_silo_ammo();
    r.weapon_count = u.weapon_count();

    r.auto_mode = u.auto_mode();
    r.repeat_queue = u.repeat_queue();
    r.overcharge_paused = u.overcharge_paused();
    r.auto_surface = u.auto_surface_mode();
    r.stunned = u.is_stunned();
    r.paused = u.is_paused();
    r.is_dying = u.is_dying();
    r.fuel_ratio = u.fuel_ratio();
    r.shield_ratio = u.shield_ratio();
    r.life_bar_size = u.life_bar().size;
    r.life_bar_height = u.life_bar().height;
    r.life_bar_offset = u.life_bar().offset;
    r.life_bar_render = u.life_bar().render;
    r.hide_lifebars = u.life_bar().hide;
    r.being_upgraded = u.has_unit_state(UnitState::BeingUpgraded);
    r.attached = u.attached();
    static const CategoryName kCarrier{"CARRIER"};
    const EntityId holder = u.parent_entity_id() ? u.parent_entity_id() : u.transport_id();
    const Entity* held_by = holder && u.registry() ? u.registry()->find(holder) : nullptr;
    r.in_carrier =
        held_by && held_by->is_unit() && static_cast<const Unit*>(held_by)->has_category(kCarrier);
    r.can_fly = u.can_fly();
    r.build_rate = u.build_rate();
    r.creator_id = u.creator_id();
    const auto& econ = u.economy();
    r.mass_produced = static_cast<f32>(econ.produced_mass);
    r.energy_produced = static_cast<f32>(econ.produced_energy);
    r.mass_consumed = static_cast<f32>(econ.mass_consumed());
    r.energy_consumed = static_cast<f32>(econ.energy_consumed());
    r.mass_requested = econ.maintenance_mass_per_second();
    r.energy_requested = econ.maintenance_energy_per_second();
    r.nuke_silo_max = u.silo_max_storage(true);
    r.tactical_silo_max = u.silo_max_storage(false);
    r.nuke_silo_builds = u.silo_build_count(true);
    r.tactical_silo_builds = u.silo_build_count(false);

    r.hidden_bones = u.hidden_bone_mask();
    const BoneData* bd = u.bone_data();
    r.skeleton_bones =
        bd ? static_cast<u16>(std::min<size_t>(bd->bones.size(), std::numeric_limits<u16>::max()))
           : 0u;
    // Materialize lazy unit pose inside parallel Capture::entities (1 disjoint
    // Unit* per worker), strictly BEFORE parallel Capture::effects reads bone_world_*().
    u.ensure_pose();
    if (u.has_animated_pose()) {
        const auto offset = static_cast<u32>(out.bones.size());
        const u32 count = u.append_skinning_matrices(out.bones);
        if (count > 0) {
            r.bone_offset = offset;
            r.bone_count = count;
            // W7-S1 hookup (Branch B exposes Unit::pose_serial()): auto-wires on merge,
            // returning 0 standalone so UnitRenderer falls back to std::memcmp.
            r.pose_version = [](const auto& unit) -> u32 {
                if constexpr (requires { unit.pose_serial(); }) {
                    return static_cast<u32>(unit.pose_serial());
                } else {
                    return 0u;
                }
            }(u);
        }
    }

    r.command_offset = static_cast<u32>(out.commands.size());
    for (const auto& c : u.command_queue()) {
        if (!c.from_patrol && !c.from_guard) {
            out.commands.push_back(command_record(c, false));
        }
    }
    r.command_count = static_cast<u32>(out.commands.size()) - r.command_offset;
    r.rally_offset = static_cast<u32>(out.commands.size());
    for (const auto& c : u.rally_orders()) {
        out.commands.push_back(command_record(c, false));
    }
    r.rally_count = static_cast<u32>(out.commands.size()) - r.rally_offset;

    // Only what can be drawn: a ring needs a radius. Moho's rings show an
    // intel off as well as on (its toggle hides them; UserUnit::GetIntelRanges).
    r.intel_offset = static_cast<u32>(out.intel.size());
    r.vision_radius = 0.0f;
    for (const auto& [type, state] : u.intel_states()) {
        if (state.radius >= 1.0f) {
            const IntelTypeName name(type);
            out.intel.push_back({name, state.radius, state.enabled});
            if (name.kind == IntelType::Vision) {
                r.vision_radius = state.radius;
            }
        }
    }
    r.intel_count = static_cast<u32>(out.intel.size()) - r.intel_offset;

    r.weapon_range_offset = static_cast<u32>(out.weapon_ranges.size());
    for (const auto& w : u.weapons())
        out.weapon_ranges.push_back(
            {static_cast<u32>(std::max(w->weapon_index, 0)), w->min_range, w->max_range});
    r.weapon_range_count = static_cast<u32>(out.weapon_ranges.size()) - r.weapon_range_offset;
    r.script_bits = u.script_bits();
    r.toggle_caps = u.toggle_cap_bits();

    r.adjacent_offset = static_cast<u32>(out.adjacent.size());
    out.adjacent.insert(out.adjacent.end(), u.adjacent_unit_ids().begin(),
                        u.adjacent_unit_ids().end());
    r.adjacent_count = static_cast<u32>(out.adjacent.size()) - r.adjacent_offset;
}

bool is_dynamic_prop(const Prop& p) {
    if (p.has_motor() || p.parent_entity_id() || p.scroller().has_value()) {
        return true;
    }
    const Vector3& pos = p.position();
    const Vector3& last_pos = p.last_position();
    if (pos.x != last_pos.x || pos.y != last_pos.y || pos.z != last_pos.z) {
        return true;
    }
    const Quaternion& ori = p.orientation();
    const Quaternion& last_ori = p.last_orientation();
    return ori.x != last_ori.x || ori.y != last_ori.y || ori.z != last_ori.z || ori.w != last_ori.w;
}

void fill_prop_record(const Prop& p, EntityRecord& r, std::vector<BoneMatrix>& bones_out) {
    r.id = p.entity_id();
    r.position = p.position();
    r.orientation = p.orientation();
    r.beam_end = p.beam_endpoint();
    r.snap_serial = p.snap_serial();
    r.scroll_start = p.scroll_start();
    r.scroll_end = p.scroll_end();
    r.is_prop = true;
    r.is_collision_beam = p.is_collision_beam();
    r.beam_enabled = p.beam_enabled();
    r.is_wreckage = p.is_wreckage();
    r.army = p.army();
    r.blueprint_id = p.interned_blueprint_id();
    r.mesh_override = p.interned_mesh_override();
    r.mesh_changes = p.mesh_changes();
    r.viz = static_cast<u8>(
        static_cast<u8>(p.viz_focus_player()) | static_cast<u8>(p.viz_allies()) << 2 |
        static_cast<u8>(p.viz_enemies()) << 4 | static_cast<u8>(p.viz_neutrals()) << 6);
    r.scale_x = p.scale_x();
    r.scale_y = p.scale_y();
    r.scale_z = p.scale_z();
    r.fraction_complete = p.fraction_complete();
    r.health = p.health();
    r.max_health = p.max_health();
    r.custom_name = p.interned_custom_name();
    r.strategic_underlay = p.interned_strategic_underlay();
    if (!p.pose.empty()) {
        r.bone_offset = static_cast<u32>(bones_out.size());
        r.bone_count = static_cast<u32>(p.pose.size());
        bones_out.insert(bones_out.end(), p.pose.begin(), p.pose.end());
    }
}

std::shared_ptr<const StaticPropTable> build_static_props(const EntityRegistry& reg, u64 gen) {
    PROFILE_ZONE("Capture::static_props");
    std::vector<const Prop*> static_live;
    std::vector<EntityId> dynamic_ids;
    reg.for_each_prop([&](const Entity& e) {
        if (e.destroyed()) return;
        const auto& prop = static_cast<const Prop&>(e);
        if (is_dynamic_prop(prop)) {
            prop.set_in_static_snapshot(false);
            prop.set_in_dynamic_props(true);
            dynamic_ids.push_back(prop.entity_id());
        } else {
            prop.set_in_static_snapshot(true);
            prop.set_in_dynamic_props(false);
            static_live.push_back(&prop);
        }
    });
    const auto by_id = [](const Prop* a, const Prop* b) { return a->entity_id() < b->entity_id(); };
    if (!std::is_sorted(static_live.begin(), static_live.end(), by_id)) {
        std::sort(static_live.begin(), static_live.end(), by_id);
    }

    auto table = std::make_shared<StaticPropTable>();
    table->generation = gen;
    table->entities.resize(static_live.size());

    constexpr size_t kChunk = 256;
    std::vector<std::vector<BoneMatrix>> chunk_bones((static_live.size() + kChunk - 1) / kChunk);
    WorkerPool::instance().for_each(static_live.size(), kChunk, [&](size_t begin, size_t end) {
        auto& local_bones = chunk_bones[begin / kChunk];
        for (size_t i = begin; i < end; ++i) {
            EntityRecord& r = table->entities[i];
            fill_prop_record(*static_live[i], r, local_bones);
        }
    });
    for (size_t c = 0; c < chunk_bones.size(); ++c) {
        auto& local_bones = chunk_bones[c];
        if (local_bones.empty()) continue;
        const auto base = static_cast<u32>(table->bones.size());
        const size_t begin = c * kChunk;
        const size_t end = std::min(begin + kChunk, static_live.size());
        for (size_t i = begin; i < end; ++i) {
            if (table->entities[i].bone_count > 0) {
                table->entities[i].bone_offset += base;
            }
        }
        table->bones.insert(table->bones.end(), local_bones.begin(), local_bones.end());
    }
    assert(
        std::is_sorted(table->entities.begin(), table->entities.end(),
                       [](const EntityRecord& a, const EntityRecord& b) { return a.id < b.id; }));
    reg.set_cached_static_props(table, std::move(dynamic_ids));
    return table;
}

} // namespace

const EntityRecord* StaticPropTable::find(EntityId id) const {
    const auto it = std::lower_bound(entities.begin(), entities.end(), id,
                                     [](const EntityRecord& e, EntityId v) { return e.id < v; });
    return it != entities.end() && it->id == id ? &*it : nullptr;
}

const EntityRecord* WorldSnapshot::find(EntityId id) const {
    const auto it = std::lower_bound(entities.begin(), entities.end(), id,
                                     [](const EntityRecord& e, EntityId v) { return e.id < v; });
    if (it != entities.end() && it->id == id) {
        return &*it;
    }
    if (static_props && !is_static_prop_tombstoned(id)) {
        if (const EntityRecord* prop = static_props->find(id)) {
            return prop;
        }
    }
    return find_blip(id);
}

const EntityRecord* WorldSnapshot::find_unit(EntityId id) const {
    if (has_valid_kind_indices()) {
        const auto it =
            std::lower_bound(unit_indices.begin(), unit_indices.end(), id,
                             [this](u32 idx, EntityId v) { return entities[idx].id < v; });
        if (it != unit_indices.end() && entities[*it].id == id) {
            return &entities[*it];
        }
        return find_blip(id);
    }
    const EntityRecord* r = find(id);
    return r && r->is_unit ? r : nullptr;
}

const EntityRecord* WorldSnapshot::find_blip(EntityId id) const {
    const auto it = std::lower_bound(blips.begin(), blips.end(), id,
                                     [](const EntityRecord& e, EntityId v) { return e.id < v; });
    return it != blips.end() && it->id == id ? &*it : nullptr;
}

std::span<const CommandRecord> WorldSnapshot::orders_of(const EntityRecord& e) const {
    const auto it = std::lower_bound(pending_queues.begin(), pending_queues.end(), e.id,
                                     [](const PendingQueue& q, EntityId v) { return q.id < v; });
    if (it == pending_queues.end() || it->id != e.id) {
        return commands_of(e);
    }
    return {pending_commands.data() + it->offset, it->count};
}

void WorldSnapshot::clear() {
    tick = 0;
    serial = 0;
    previous.clear();
    previous_serial = 0;
    entities.clear();
    static_props.reset();
    static_prop_tombstones.clear();
    unit_indices.clear();
    projectile_indices.clear();
    beam_indices.clear();
    dynamic_prop_indices.clear();
    kind_indices_built = false;
    kind_indexed_count = 0;
    bones.clear();
    commands.clear();
    intel.clear();
    weapon_ranges.clear();
    adjacent.clear();
    effects.clear();
    emitter_effect_indices.clear();
    beam_effect_indices.clear();
    trail_effect_indices.clear();
    effect_indices_built = false;
    effect_indexed_count = 0;
    decal_table.reset();
    decal_tombstones.clear();
    unsettled_decals.clear();
    decal_split_active = false;
    armies.clear();
    sight.clear();
    player_result = 0;
    no_rush_radius = 0;
    fake_blips.clear();
    deposits.clear();
    pending_commands.clear();
    pending_queues.clear();
    pending_serial = 0;
}

/// The jammers' fakes each army senses where they fall and doesn't know
/// fake (Moho's UpdateBlip for a fake): sensed by its sight or omni, by
/// radar above the water or sonar in it (the jammer's stealth counting);
/// known fake in its sight, under its omni, or off the playable area.
static void capture_fake_blips(const std::vector<SimState::HeldFake>& held, WorldSnapshot& out) {
    // Those the army senses and can't tell from real
    for (const SimState::HeldFake& f : held) {
        if (!f.sensed || f.known_fake) continue;
        out.fake_blips.push_back(
            {f.jammer, static_cast<u8>(f.viewer), static_cast<u8>(f.index), f.position});
    }
}

bool SightMap::sees_ground(f32 x, f32 z) const {
    if (everywhere) return true;
    const auto gx = static_cast<i64>(std::floor(x / static_cast<f32>(vision_cell)));
    const auto gz = static_cast<i64>(std::floor(z / static_cast<f32>(vision_cell)));
    if (gx < 0 || gz < 0 || gx >= vision_width || gz >= vision_height) return false;
    return vision[static_cast<size_t>(gz) * vision_width + static_cast<size_t>(gx)] != 0;
}

bool SightMap::sees(f32 x, f32 y, f32 z) const {
    if (everywhere) return true;
    if (y >= water_surface) return sees_ground(x, z);
    const auto gx = static_cast<i64>(std::floor(x / static_cast<f32>(water_cell)));
    const auto gz = static_cast<i64>(std::floor(z / static_cast<f32>(water_cell)));
    if (gx < 0 || gz < 0 || gx >= water_width || gz >= water_height) return false;
    return water[static_cast<size_t>(gz) * water_width + static_cast<size_t>(gx)] != 0;
}

void SightMap::clear() {
    army = -1;
    everywhere = false;
    vision.clear();
    water.clear();
    vision_width = vision_height = water_width = water_height = 0;
}

void capture_sight(const SimState& sim, i32 army, SightMap& out) {
    out.clear();
    const map::IntelGrids* grids = sim.intel_grids();
    if (!grids || army < 0 || static_cast<u32>(army) >= grids->armies()) return;
    out.army = army;
    out.everywhere = !grids->fog_of_war();
    out.water_surface = sim.water_surface();
    if (out.everywhere) return;
    const u32 sharers = sim.intel_sharers(static_cast<u32>(army));
    // Its grids and its allies', each cell seen in any
    const auto flatten = [&](map::IntelLayer layer, u32& cell, u32& width, u32& height,
                             std::vector<u8>& seen) {
        const map::IntelGrid& own = grids->grid(static_cast<u32>(army), layer);
        cell = own.cell_size();
        width = own.width();
        height = own.height();
        seen.assign(static_cast<size_t>(width) * height, 0);
        for (u32 a = 0; a < grids->armies(); ++a) {
            if ((sharers >> a & 1u) == 0) continue;
            const std::vector<i8>& cells = grids->grid(a, layer).cells();
            if (cells.size() != seen.size()) continue;
            for (size_t i = 0; i < cells.size(); ++i) seen[i] |= static_cast<u8>(cells[i] != 0);
        }
    };
    flatten(map::IntelLayer::Vision, out.vision_cell, out.vision_width, out.vision_height,
            out.vision);
    flatten(map::IntelLayer::Water, out.water_cell, out.water_width, out.water_height, out.water);
}

namespace {

void fill_effect_record(const SimState& sim, const IEffect& fx, EffectRecord& r) {
    const bool same_id = r.id == fx.id();
    const EffectType t = fx.type();
    r.id = fx.id();
    r.type = t;
    r.blueprint_path = fx.interned_blueprint_path();
    r.entity_id = fx.entity_id();
    r.target_entity_id = fx.target_entity_id();
    r.offset_x = fx.offset_x();
    r.offset_y = fx.offset_y();
    r.offset_z = fx.offset_z();
    r.scale = fx.scale();
    const u32 ov_serial = fx.overrides_serial();
    if (ov_serial != 0) {
        if (!same_id || r.overrides_serial != ov_serial) {
            r.emitter_params_set = fx.emitter_params_set();
            for (size_t i = 0; i < r.emitter_params.size(); ++i)
                r.emitter_params[i] = fx.emitter_param(static_cast<u8>(i));
            r.curve_ops = fx.curve_ops();
            r.overrides_serial = ov_serial;
        }
    } else if (r.overrides_serial != 0) {
        r.emitter_params_set = 0;
        r.emitter_params.fill(0.0f);
        r.curve_ops.clear();
        r.overrides_serial = 0;
    }
    r.light_size = fx.light_size();
    r.light_lifetime = fx.light_duration();
    if (r.glow_texture != fx.glow_texture()) r.glow_texture = fx.glow_texture();
    if (r.ramp_texture != fx.ramp_texture()) r.ramp_texture = fx.ramp_texture();
    r.thickness = static_cast<f32>(fx.thickness());
    r.length = static_cast<f32>(fx.length());
    if (r.decal.get() != fx.decal().get()) r.decal = fx.decal();
    r.seen_by = fx.seen_by();

    if (r.beam != EffectRecord::BeamReach::None) {
        r.beam = EffectRecord::BeamReach::None;
        r.beam_start = {};
        r.beam_end = {};
        r.beam_dir = {};
    }
    if (r.anchored) {
        r.anchored = false;
        r.anchor = {};
    }
    if (r.framed) {
        r.framed = false;
        r.frame_position = {};
        r.frame_rotation = {};
    }
    switch (t) {
    case EffectType::DECAL:
    case EffectType::SPLAT:
    case EffectType::ATTACHED_BEAM: break;
    case EffectType::BEAM_ENTITY_TO_ENTITY:
    case EffectType::BEAM_EMITTER: capture_beam(sim, fx, r); break;
    case EffectType::TRAIL_EMITTER: capture_anchor(sim, fx, r); break;
    case EffectType::ATTACHED_EMITTER: capture_attached_emitter(sim, fx, r); break;
    case EffectType::EMITTER_AT_ENTITY:
    case EffectType::EMITTER_AT_BONE:
    case EffectType::LIGHT_PARTICLE:
    case EffectType::LIGHT_PARTICLE_INTEL: capture_frame(sim, fx, r); break;
    }
}

/// ReconBlip::CreateInterface and SyncInterface: the unit's blueprint at the blip's place, without
/// the unit's orders, economy or the units it works on.
static void capture_blips(const SimState& sim, const std::vector<SimState::HeldFake>& held,
                          WorldSnapshot& out) {
    out.blips.clear();
    std::map<EntityId, u32> fakes;
    for (const SimState::HeldFake& f : held) {
        if (f.sensed && !f.known_fake) {
            fakes[f.blip] |= 1u << f.viewer;
        }
    }
    for (const auto& [id, blip] : sim.recon_blips()) {
        const auto fake = fakes.find(id);
        const u32 held = blip.fake ? (fake != fakes.end() ? fake->second : 0u) : blip.in_use;
        if (blip.destroyed || held == 0) {
            continue;
        }
        EntityRecord& r = out.blips.emplace_back();
        r.id = id;
        r.is_unit = true;
        r.army = blip.army;
        r.held = held;
        r.position = blip.position;
        r.orientation = blip.orientation;
        r.build_rate = 1.0f;
        const EntityRecord* unit = out.find_unit(blip.source);
        if (!unit) {
            r.blueprint_id = InternedString(blip.blueprint_id);
            continue;
        }
        r.blueprint_id = unit->blueprint_id;
        r.unit_id = unit->unit_id;
        r.icon = unit->icon;
        r.is_mobile = unit->is_mobile;
        r.is_structure = unit->is_structure;
        r.footprint_size_x = unit->footprint_size_x;
        r.footprint_size_z = unit->footprint_size_z;
        r.skirt_size_x = unit->skirt_size_x;
        r.skirt_size_z = unit->skirt_size_z;
        r.skirt_offset_x = unit->skirt_offset_x;
        r.skirt_offset_z = unit->skirt_offset_z;
        r.strategic_underlay = unit->strategic_underlay;
        r.is_being_built = unit->is_being_built;
        r.health = unit->health;
        r.max_health = unit->max_health;
        r.fraction_complete = unit->fraction_complete;
        r.stunned = unit->stunned;
        r.attached = unit->attached;
        r.is_dying = unit->is_dying;
    }
}

void capture_world_impl(const SimState& sim, WorldSnapshot& out, i32 sight_army,
                        DecalSplatCache* decal_cache, CaptureScratch* scratch) {
    CaptureScratch local_scratch;
    CaptureScratch& sc = scratch ? *scratch : local_scratch;

    out.tick = sim.tick_count();
    out.bones.clear();
    out.commands.clear();
    out.intel.clear();
    out.weapon_ranges.clear();
    out.adjacent.clear();
    out.armies.clear();
    out.fake_blips.clear();
    const std::vector<SimState::HeldFake> held_fakes = sim.held_fakes();
    capture_fake_blips(held_fakes, out);
    out.deposits.assign(sim.resource_deposits().begin(), sim.resource_deposits().end());

    // Stationary props live in a versioned COW StaticPropTable shared across
    // beats. Single prop creations/mutations/destructions accumulate in a small
    // dynamic overlay + tombstone list until compaction (kStaticPropCompactThreshold),
    // avoiding 49k-prop table rebuilds during late-game wreck/reclaim churn.
    constexpr size_t kStaticPropCompactThreshold = 512;
    const EntityRegistry& reg = sim.entity_registry();
    const u64 prop_gen = reg.static_prop_gen();
    auto static_table = reg.cached_static_props();
    std::vector<const Entity*>& live = sc.live_entities;
    live.clear();
    if (live.capacity() < out.entities.size() + 64) live.reserve(out.entities.size() + 64);
    reg.for_each_non_prop([&](const Entity& e) {
        if (!e.destroyed()) live.push_back(&e);
    });
    const size_t non_prop_count = live.size();
    bool need_rebuild = !static_table || static_table->generation != prop_gen ||
                        reg.static_prop_tombstones().size() >= kStaticPropCompactThreshold;
    if (!need_rebuild) {
        const size_t stationary_dynamic = reg.collect_live_dynamic_props(live, is_dynamic_prop);
        if (reg.static_prop_tombstones().size() + stationary_dynamic >=
            kStaticPropCompactThreshold) {
            need_rebuild = true;
            live.resize(non_prop_count);
        }
    }
    if (need_rebuild) {
        if (static_table && static_table->generation == prop_gen) {
            reg.bump_static_prop_gen();
        }
        static_table = build_static_props(reg, reg.static_prop_gen());
        reg.collect_live_dynamic_props(live, is_dynamic_prop);
    }
    out.static_props = std::move(static_table);
    out.static_prop_tombstones = reg.static_prop_tombstones();
    // The registry walks in the order entities were made, and Moho's ids
    // aren't made in order.
    std::sort(live.begin(), live.end(),
              [](const Entity* a, const Entity* b) { return a->entity_id() < b->entity_id(); });
    const size_t old_size = out.entities.size();
    out.entities.resize(live.size());
    constexpr size_t kChunk = 256;
    const size_t num_chunks = (live.size() + kChunk - 1) / kChunk;
    if (sc.sides.size() < num_chunks) sc.sides.resize(num_chunks);
    for (size_t c = 0; c < num_chunks; ++c) {
        SideLists& s = sc.sides[c];
        s.begin = 0;
        s.end = 0;
        s.bones.clear();
        s.commands.clear();
        s.intel.clear();
        s.weapon_ranges.clear();
        s.adjacent.clear();
    }
    {
        PROFILE_ZONE("Capture::entities");
        WorkerPool::instance().parallel_for(live.size(), kChunk, [&](size_t begin, size_t end) {
            SideLists& side = sc.sides[begin / kChunk];
            side.begin = begin;
            side.end = end;
            for (size_t i = begin; i < end; ++i) {
                const Entity& e = *live[i];
                const bool plain = e.is_prop();
                EntityRecord& r = out.entities[i];
                if (i < old_size && plain && r.is_prop) {
                    r.bone_offset = 0;
                    r.bone_count = 0;
                } else {
                    recycle(r);
                }
                if (plain) {
                    fill_prop_record(static_cast<const Prop&>(e), r, side.bones);
                    continue;
                }
                r.id = e.entity_id();
                r.position = e.position();
                r.orientation = e.orientation();
                r.beam_end = e.beam_endpoint();
                r.snap_serial = e.snap_serial();
                if (e.is_projectile()) {
                    const auto& p = static_cast<const Projectile&>(e);
                    r.step_scale = p.velocity_scale;
                    if (p.launch_tick != 0 && p.launch_tick == sim.tick_count()) {
                        r.launched = true;
                        r.launch_position = p.launch_position;
                        r.launch_orientation = p.launch_orientation;
                    }
                }
                r.scroll_start = e.scroll_start();
                r.scroll_end = e.scroll_end();
                r.is_unit = e.is_unit();
                r.is_prop = false;
                r.is_projectile = e.is_projectile();
                r.is_shield = e.is_shield();
                r.is_collision_beam = e.is_collision_beam();
                r.beam_enabled = e.beam_enabled();
                r.is_wreckage = e.is_wreckage();
                r.army = e.army();
                r.blueprint_id = e.interned_blueprint_id();
                r.mesh_override = e.interned_mesh_override();
                r.mesh_changes = e.mesh_changes();
                r.viz = static_cast<u8>(
                    static_cast<u8>(e.viz_focus_player()) | static_cast<u8>(e.viz_allies()) << 2 |
                    static_cast<u8>(e.viz_enemies()) << 4 | static_cast<u8>(e.viz_neutrals()) << 6);
                r.scale_x = e.scale_x();
                r.scale_y = e.scale_y();
                r.scale_z = e.scale_z();
                r.fraction_complete = e.fraction_complete();
                r.health = e.health();
                r.max_health = e.max_health();
                r.custom_name = e.interned_custom_name();
                r.strategic_underlay = e.interned_strategic_underlay();
                if (e.is_unit()) {
                    capture_unit(static_cast<const Unit&>(e), r, side);
                    capture_recon(static_cast<const Unit&>(e), r);
                }
                if (e.is_shield()) {
                    const auto& s = static_cast<const Shield&>(e);
                    r.shield_owner_id = s.owner_id;
                    // Retail's shield is up while it has its mesh (shield.lua's
                    // CreateShieldMesh and RemoveShield); its TurnOn is a script
                    // state, never the engine's (M215b).
                    r.shield_on = s.is_on || !e.mesh_override().empty();
                    r.shield_size = s.size;
                }
            }
        });
    }
    // The chunks' lists joined in order, each record's offsets moved on by
    // what came before its chunk
    {
        PROFILE_ZONE("Capture::join");
        size_t total_bones = 0;
        size_t total_commands = 0;
        size_t total_intel = 0;
        size_t total_weapon_ranges = 0;
        size_t total_adjacent = 0;
        for (size_t c = 0; c < num_chunks; ++c) {
            const SideLists& side = sc.sides[c];
            total_bones += side.bones.size();
            total_commands += side.commands.size();
            total_intel += side.intel.size();
            total_weapon_ranges += side.weapon_ranges.size();
            total_adjacent += side.adjacent.size();
        }
        out.bones.reserve(total_bones);
        out.commands.reserve(total_commands);
        out.intel.reserve(total_intel);
        out.weapon_ranges.reserve(total_weapon_ranges);
        out.adjacent.reserve(total_adjacent);

        for (size_t c = 0; c < num_chunks; ++c) {
            SideLists& side = sc.sides[c];
            const auto bones = static_cast<u32>(out.bones.size());
            const auto commands = static_cast<u32>(out.commands.size());
            const auto intel = static_cast<u32>(out.intel.size());
            const auto weapon_ranges = static_cast<u32>(out.weapon_ranges.size());
            const auto adjacent = static_cast<u32>(out.adjacent.size());
            for (size_t i = side.begin; i < side.end; ++i) {
                EntityRecord& r = out.entities[i];
                if (r.bone_count > 0) r.bone_offset += bones;
                if (r.is_unit) {
                    r.command_offset += commands;
                    r.rally_offset += commands;
                    r.intel_offset += intel;
                    r.weapon_range_offset += weapon_ranges;
                    r.adjacent_offset += adjacent;
                }
            }
            const auto append = [](auto& to, auto& from) {
                to.insert(to.end(), std::make_move_iterator(from.begin()),
                          std::make_move_iterator(from.end()));
            };
            append(out.bones, side.bones);
            append(out.commands, side.commands);
            append(out.intel, side.intel);
            append(out.weapon_ranges, side.weapon_ranges);
            append(out.adjacent, side.adjacent);
        }
    }
    // In id order, which find() and kind-partitioned binary searches rely on.
    assert(
        std::is_sorted(out.entities.begin(), out.entities.end(),
                       [](const EntityRecord& a, const EntityRecord& b) { return a.id < b.id; }));

    // Kind-partitioned dynamic indices (strictly ascending EntityId).
    out.unit_indices.clear();
    out.projectile_indices.clear();
    out.beam_indices.clear();
    out.dynamic_prop_indices.clear();
    for (u32 i = 0; i < static_cast<u32>(out.entities.size()); ++i) {
        const EntityRecord& r = out.entities[i];
        if (r.is_unit) out.unit_indices.push_back(i);
        else if (r.is_projectile) out.projectile_indices.push_back(i);
        else if (r.is_prop) out.dynamic_prop_indices.push_back(i);
        if (r.is_collision_beam) out.beam_indices.push_back(i);
    }
    out.kind_indices_built = true;
    out.kind_indexed_count = out.entities.size();
    capture_blips(sim, held_fakes, out);

    out.decal_table.reset();
    out.decal_tombstones.clear();
    out.unsettled_decals.clear();
    out.decal_split_active = decal_cache != nullptr;

    {
        PROFILE_ZONE("Capture::effects");
        const IEffectRegistry& reg = sim.effect_registry();
        const auto& non_decals = reg.non_decal_effects();
        std::vector<const IEffect*>& dynamic_fx = sc.dynamic_effects;
        dynamic_fx.clear();

        if (decal_cache) {
            constexpr size_t kDecalCompactThreshold = 512;
            if (decal_cache->last_sim != &sim || sim.tick_count() < decal_cache->last_tick) {
                decal_cache->clear();
            }
            decal_cache->last_sim = &sim;
            decal_cache->last_tick = sim.tick_count();

            // Non-decal effects live in their own swap-and-pop list; collect live
            // entries and sort by ascending id so ParticleSystem's splitmix64 RNG
            // sequence stays 100% bit-exact across ticks.
            dynamic_fx.reserve(non_decals.size());
            for (const IEffect* fx : non_decals) {
                if (!fx || fx->destroyed()) continue;
                dynamic_fx.push_back(fx);
            }
            if (!std::is_sorted(
                    dynamic_fx.begin(), dynamic_fx.end(),
                    [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); })) {
                std::sort(dynamic_fx.begin(), dynamic_fx.end(),
                          [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); });
            }

            u32 lookers = 0;
            for (size_t i = 0; i < sim.army_count() && i < 32; ++i) {
                const ArmyBrain* brain = sim.army_at(i);
                if (brain && !brain->is_civilian()) lookers |= 1u << i;
            }
            const u32 next_tick = sim.tick_count() + 1;
            const DecalSplatTable* cur_table = decal_cache->table.get();
            const size_t table_n = cur_table ? cur_table->entries.size() : 0;
            decal_cache->pending_settled.clear();

            const bool can_delta = cur_table != nullptr &&
                                   decal_cache->last_reload_epoch == reg.decal_reload_epoch() &&
                                   decal_cache->last_lookers == lookers &&
                                   reg.has_decal_changes_since(decal_cache->last_change_seq);

            if (can_delta) {
                // O(decal_deltas + unsettled): apply only decal additions, mutations,
                // and removals recorded since last_change_seq.
                for (const IEffectRegistry::DecalChange& ch :
                     reg.decal_changes_since(decal_cache->last_change_seq)) {
                    u32 slot = 0;
                    if (ch.removed) {
                        if (decal_cache->find_slot(ch.id, slot) &&
                            decal_cache->alive_scratch[slot] != 0) {
                            decal_cache->alive_scratch[slot] = 0;
                            ++decal_cache->dead_count;
                            decal_cache->tombstoned_ids.push_back(ch.id);
                        }
                    } else {
                        decal_cache->tracked_unsettled_ids.push_back(ch.id);
                        if (decal_cache->find_slot(ch.id, slot) &&
                            decal_cache->alive_scratch[slot] != 0) {
                            const IEffect* fx = reg.find(ch.id);
                            const DecalRecord& rec = cur_table->entries[slot];
                            if (!fx || !fx->decal() || rec.decal.get() != fx->decal().get() ||
                                rec.seen_by != fx->seen_by()) {
                                decal_cache->alive_scratch[slot] = 0;
                                ++decal_cache->dead_count;
                                decal_cache->tombstoned_ids.push_back(ch.id);
                            }
                        }
                    }
                }

                auto& tracked = decal_cache->tracked_unsettled_ids;
                if (tracked.size() > 1) {
                    std::sort(tracked.begin(), tracked.end());
                    tracked.erase(std::unique(tracked.begin(), tracked.end()), tracked.end());
                }
                size_t keep_n = 0;
                for (const u32 id : tracked) {
                    const IEffect* fx = reg.find(id);
                    if (!fx || fx->destroyed()) continue;
                    const auto& dec = fx->decal();
                    if (!dec) continue;
                    u32 slot = 0;
                    if (decal_cache->find_slot(id, slot) && decal_cache->alive_scratch[slot] != 0) {
                        const DecalRecord& rec = cur_table->entries[slot];
                        if (rec.decal.get() == dec.get() && rec.seen_by == fx->seen_by()) {
                            continue;
                        }
                        decal_cache->alive_scratch[slot] = 0;
                        ++decal_cache->dead_count;
                        decal_cache->tombstoned_ids.push_back(id);
                    }
                    const bool settled = decal_sight_settled(
                        *dec, fx->seen_by(), fx->created_tick(), next_tick, lookers);
                    if (settled) {
                        decal_cache->pending_settled.push_back({id, dec, fx->seen_by()});
                    } else {
                        out.unsettled_decals.push_back({id, dec, fx->seen_by()});
                    }
                    tracked[keep_n++] = id;
                }
                tracked.resize(keep_n);
            } else {
                // Full decal resync (first tick, StateIO::load, lookers change, or log wrap):
                // scans only decal_effects_, never non-decals.
                decal_cache->alive_scratch.assign(table_n, 0);
                decal_cache->tombstoned_ids.clear();
                decal_cache->tracked_unsettled_ids.clear();
                for (const IEffect* fx : reg.decal_effects()) {
                    if (!fx || fx->destroyed()) continue;
                    const auto& dec = fx->decal();
                    if (!dec) continue;
                    u32 slot = 0;
                    if (cur_table && decal_cache->find_slot(fx->id(), slot)) {
                        const DecalRecord& rec = cur_table->entries[slot];
                        if (rec.decal.get() == dec.get() && rec.seen_by == fx->seen_by()) {
                            decal_cache->alive_scratch[slot] = 1;
                            continue;
                        }
                    }
                    const bool settled = decal_sight_settled(
                        *dec, fx->seen_by(), fx->created_tick(), next_tick, lookers);
                    if (settled) {
                        decal_cache->pending_settled.push_back({fx->id(), dec, fx->seen_by()});
                    } else {
                        out.unsettled_decals.push_back({fx->id(), dec, fx->seen_by()});
                    }
                    decal_cache->tracked_unsettled_ids.push_back(fx->id());
                }
                decal_cache->dead_count = 0;
                for (size_t i = 0; i < table_n; ++i) {
                    if (decal_cache->alive_scratch[i] == 0) {
                        ++decal_cache->dead_count;
                        decal_cache->tombstoned_ids.push_back(cur_table->entries[i].id);
                    }
                }
            }

            const bool rebuild = (!cur_table && !decal_cache->pending_settled.empty()) ||
                                 (decal_cache->dead_count + decal_cache->pending_settled.size() >=
                                  kDecalCompactThreshold);
            if (rebuild) {
                auto next_table = std::make_shared<DecalSplatTable>();
                next_table->generation = ++decal_cache->generation;
                next_table->entries.reserve(table_n - decal_cache->dead_count +
                                            decal_cache->pending_settled.size());
                if (cur_table) {
                    for (size_t i = 0; i < table_n; ++i) {
                        if (decal_cache->alive_scratch[i] != 0) {
                            next_table->entries.push_back(cur_table->entries[i]);
                        }
                    }
                }
                for (DecalRecord& rec : decal_cache->pending_settled) {
                    next_table->entries.push_back(std::move(rec));
                }
                if (!std::is_sorted(
                        next_table->entries.begin(), next_table->entries.end(),
                        [](const DecalRecord& a, const DecalRecord& b) { return a.id < b.id; })) {
                    std::sort(
                        next_table->entries.begin(), next_table->entries.end(),
                        [](const DecalRecord& a, const DecalRecord& b) { return a.id < b.id; });
                }
                decal_cache->table = std::move(next_table);
                decal_cache->rebuild_index();
                decal_cache->alive_scratch.assign(decal_cache->table->entries.size(), 1);
                decal_cache->dead_count = 0;
                decal_cache->tombstoned_ids.clear();
                // Retain only still-unsettled ids; pending_settled are now in table.
                decal_cache->tracked_unsettled_ids.clear();
                decal_cache->tracked_unsettled_ids.reserve(out.unsettled_decals.size());
                for (const DecalRecord& rec : out.unsettled_decals) {
                    decal_cache->tracked_unsettled_ids.push_back(rec.id);
                }
                out.decal_table = decal_cache->table;
            } else {
                out.decal_table = decal_cache->table;
                if (!decal_cache->tombstoned_ids.empty()) {
                    if (!std::is_sorted(decal_cache->tombstoned_ids.begin(),
                                        decal_cache->tombstoned_ids.end())) {
                        std::sort(decal_cache->tombstoned_ids.begin(),
                                  decal_cache->tombstoned_ids.end());
                    }
                    out.decal_tombstones = decal_cache->tombstoned_ids;
                }
                // Newly settled decals waiting for the next batch compaction ride
                // in unsettled_decals so they render immediately on this tick.
                if (!decal_cache->pending_settled.empty()) {
                    out.unsettled_decals.insert(
                        out.unsettled_decals.end(),
                        std::make_move_iterator(decal_cache->pending_settled.begin()),
                        std::make_move_iterator(decal_cache->pending_settled.end()));
                }
            }
            if (!std::is_sorted(
                    out.unsettled_decals.begin(), out.unsettled_decals.end(),
                    [](const DecalRecord& a, const DecalRecord& b) { return a.id < b.id; })) {
                std::sort(out.unsettled_decals.begin(), out.unsettled_decals.end(),
                          [](const DecalRecord& a, const DecalRecord& b) { return a.id < b.id; });
            }
            decal_cache->last_reload_epoch = reg.decal_reload_epoch();
            decal_cache->last_change_seq = reg.decal_change_seq();
            decal_cache->last_lookers = lookers;
        } else {
            const auto& decals = reg.decal_effects();
            dynamic_fx.reserve(non_decals.size() + decals.size());
            for (const IEffect* fx : non_decals) {
                if (!fx || fx->destroyed()) continue;
                dynamic_fx.push_back(fx);
            }
            for (const IEffect* fx : decals) {
                if (!fx || fx->destroyed()) continue;
                dynamic_fx.push_back(fx);
            }
            if (!std::is_sorted(
                    dynamic_fx.begin(), dynamic_fx.end(),
                    [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); })) {
                std::sort(dynamic_fx.begin(), dynamic_fx.end(),
                          [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); });
            }
        }

        out.effects.resize(dynamic_fx.size());
        constexpr size_t kEffectChunk = 128;
        WorkerPool::instance().parallel_for(
            dynamic_fx.size(), kEffectChunk, [&](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i) {
                    fill_effect_record(sim, *dynamic_fx[i], out.effects[i]);
                }
            });

        out.emitter_effect_indices.clear();
        out.beam_effect_indices.clear();
        out.trail_effect_indices.clear();
        for (u32 i = 0; i < static_cast<u32>(out.effects.size()); ++i) {
            const EffectRecord& r = out.effects[i];
            if (r.framed) out.emitter_effect_indices.push_back(i);
            if (r.beam != EffectRecord::BeamReach::None || r.type == EffectType::BEAM_EMITTER ||
                r.type == EffectType::ATTACHED_BEAM ||
                r.type == EffectType::BEAM_ENTITY_TO_ENTITY ||
                r.type == EffectType::ATTACHED_EMITTER) {
                out.beam_effect_indices.push_back(i);
            }
            if (r.type == EffectType::TRAIL_EMITTER) out.trail_effect_indices.push_back(i);
        }
        out.effect_indices_built = true;
        out.effect_indexed_count = out.effects.size();
    }

    for (size_t i = 0; i < sim.army_count(); ++i) {
        ArmyRecord& a = out.armies.emplace_back();
        const ArmyBrain* brain = sim.army_at(i);
        if (!brain) continue;
        a.valid = true;
        a.has_color = brain->has_color();
        a.r = brain->color_r();
        a.g = brain->color_g();
        a.b = brain->color_b();
        const auto& econ = brain->economy();
        a.mass = {econ.mass.stored, econ.mass.max_storage, econ.mass.income, econ.mass.requested};
        a.energy = {econ.energy.stored, econ.energy.max_storage, econ.energy.income,
                    econ.energy.requested};
        a.mass_efficiency = brain->mass_efficiency();
        a.energy_efficiency = brain->energy_efficiency();
        for (i32 j = 0; j < static_cast<i32>(sim.army_count()) && j < 32; ++j) {
            if (j == static_cast<i32>(i)) {
                continue;
            }
            if (brain->is_ally(j)) {
                a.allies |= 1u << j;
            } else if (brain->is_enemy(j)) {
                a.enemies |= 1u << j;
            }
        }
        a.no_rush_x = brain->start_position().x + brain->no_rush_offset().x;
        a.no_rush_z = brain->start_position().z + brain->no_rush_offset().z;
    }

    {
        PROFILE_ZONE("Capture::sight");
        capture_sight(sim, sight_army, out.sight);
    }
    out.player_result = sim.player_result();
    out.no_rush_radius = sim.no_rush_active() ? sim.no_rush_radius() : 0.0f;
    out.debug_lines = sim.debug_lines();
    out.debug_lines.insert(out.debug_lines.end(), sim.debug_canvas().lines().begin(),
                           sim.debug_canvas().lines().end());
    capture_pending(sim, out);
}

} // namespace

void capture_world(const SimState& sim, WorldSnapshot& out, i32 sight_army) {
    capture_world_impl(sim, out, sight_army, nullptr, nullptr);
}

void capture_world(const SimState& sim, WorldSnapshot& out, i32 sight_army,
                   DecalSplatCache& decal_cache, CaptureScratch* scratch) {
    capture_world_impl(sim, out, sight_army, &decal_cache, scratch);
}

void capture_pending(const SimState& sim, WorldSnapshot& out) {
    out.pending_commands.clear();
    out.pending_queues.clear();
    out.pending_serial = sim.command_scheduler().submitted();
    if (sim.playback()) {
        return;
    }
    for (const auto& [id, queue] : sim.queues_with_pending()) {
        const auto offset = static_cast<u32>(out.pending_commands.size());
        for (size_t i = 0; i < queue.orders.size(); ++i) {
            if (!queue.orders[i].from_patrol && !queue.orders[i].from_guard) {
                out.pending_commands.push_back(command_record(queue.orders[i], queue.pending[i]));
            }
        }
        out.pending_queues.push_back(
            {id, offset, static_cast<u32>(out.pending_commands.size()) - offset});
    }
}

std::vector<std::string> world_blueprints(const SimState& sim) {
    std::vector<std::string> ids;
    sim.entity_registry().for_each([&](const Entity& e) {
        if (e.destroyed() || e.blueprint_id().empty()) return;
        if (e.is_unit() || e.is_prop() || e.is_projectile()) ids.push_back(e.blueprint_id());
    });
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

void WorldHistory::capture(const SimState& sim) {
    capture_staged(sim);
    publish();
}

void WorldHistory::capture_staged(const SimState& sim) {
    stage_world(sim);
    stage_events(sim);
}

void WorldHistory::stage_world(const SimState& sim) {
    WorldSnapshot& now = snaps_[staged_];
    capture_world(sim, now, sight_army_.load(), decal_cache_, &capture_scratch_);
    static std::atomic<u64> next_serial{0};
    now.serial = ++next_serial;
    // Each entity's record in the capture it will follow (both ascending by
    // id): the current one, which becomes the previous when this is published.
    const WorldSnapshot& before = snaps_[cur_];
    PROFILE_ZONE("Capture::previous");
    now.previous.assign(now.entities.size(), WorldSnapshot::kNoPrevious);
    now.previous_serial = 0;
    if (captured_ > 0 && before.serial != 0) {
        size_t j = 0;
        const auto before_static = before.static_prop_entities();
        for (size_t i = 0; i < now.entities.size(); ++i) {
            const EntityRecord& e = now.entities[i];
            while (j < before.entities.size() && before.entities[j].id < e.id) ++j;
            if (j < before.entities.size() && before.entities[j].id == e.id &&
                before.entities[j].snap_serial == e.snap_serial) {
                now.previous[i] = static_cast<u32>(j);
            } else if (e.is_prop && !before_static.empty() &&
                       !before.is_static_prop_tombstoned(e.id)) {
                // Prop just transitioned from static -> dynamic: pair against its
                // previous static record so even its first falling/moving tick
                // interpolates smoothly.
                const auto it =
                    std::lower_bound(before_static.begin(), before_static.end(), e.id,
                                     [](const EntityRecord& s, EntityId v) { return s.id < v; });
                if (it != before_static.end() && it->id == e.id &&
                    it->snap_serial == e.snap_serial) {
                    const auto idx = static_cast<size_t>(it - before_static.begin());
                    if (idx < WorldSnapshot::kPrevInStaticBit) {
                        now.previous[i] = WorldSnapshot::kPrevInStaticBit | static_cast<u32>(idx);
                    }
                }
            }
        }
        now.previous_serial = before.serial;
    }
    staged_ready_ = true;
}

void WorldHistory::stage_events(const SimState& sim) {
    // The sim forgets its events once the tick is over: keep them until
    // the renderer shows them.
    for (const auto& d : sim.death_events())
        staged_events_.deaths.push_back({d.x, d.y, d.z, d.scale, d.army});
    for (const auto& s : sim.camera_shake_events())
        staged_events_.shakes.push_back({s.x, s.z, s.radius, s.max_shake, s.min_shake});
    for (const auto& f : sim.camera_follow_events()) {
        staged_events_.camera_follows.push_back({f.source, f.projectile, f.timeout});
    }
    for (const auto& f : sim.intel_flush_events())
        staged_events_.intel_flushes.push_back({f.x0, f.z0, f.x1, f.z1, f.forgotten});
    for (const auto& r : sim.sound_requests())
        staged_events_.sounds.push_back(
            {sim.tick_count(), r.bank, r.cue, r.lod_cutoff, r.pos, r.underwater, r.entity_id});
}

namespace {
template <typename T> void drain_vector(std::vector<T>& to, std::vector<T>& from) {
    if (from.empty()) return;
    if (to.empty()) {
        to.swap(from);
        return;
    }
    to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
    from.clear();
}
} // namespace

void WorldEvents::append_from(WorldEvents& src) {
    if (&src == this) return;
    append_render_from(src);
    drain_vector(sounds, src.sounds);
}

void WorldEvents::append_render_from(WorldEvents& src) {
    if (&src == this) return;
    drain_vector(deaths, src.deaths);
    drain_vector(shakes, src.shakes);
    drain_vector(camera_follows, src.camera_follows);
    drain_vector(intel_flushes, src.intel_flushes);
}

bool WorldHistory::publish() {
    if (!staged_ready_) return false;
    const int freed = older_;
    older_ = prev_;
    prev_ = cur_;
    cur_ = staged_;
    staged_ = freed;
    staged_ready_ = false;
    ++captured_;
    events_.append_from(staged_events_);
    return true;
}

void WorldHistory::set_sight_army(i32 army, const SimState* sim) {
    if (army == sight_army_) return;
    sight_army_ = army;
    // (The previous too: a frame drawn behind the newest draws from it.)
    if (sim && captured_ > 0) {
        capture_sight(*sim, army, snaps_[cur_].sight);
        if (captured_ > 1) snaps_[prev_].sight = snaps_[cur_].sight;
    }
}

void WorldHistory::refresh_pending(const SimState& sim) {
    WorldSnapshot& cur = snaps_[cur_];
    if (captured_ == 0 || cur.tick != sim.tick_count() ||
        cur.pending_serial == sim.command_scheduler().submitted()) {
        return;
    }
    capture_pending(sim, cur);
}

void WorldHistory::clear() {
    for (auto& s : snaps_) s.clear();
    captured_ = 0;
    staged_ready_ = false;
    events_.clear();
    staged_events_.clear();
    decal_cache_.clear();
    capture_scratch_.clear();
}

FrameView::Pair FrameView::lookup(EntityId id) const {
    if (!cur_) return {};
    const EntityRecord* to = cur_->find(id);
    if (!to) return {};
    return pair_for(*to);
}

FrameView::Pair FrameView::pair_for(const EntityRecord& e) const {
    if (!prev_) return {nullptr, &e};
    // Stationary props live in StaticPropTable and never interpolate.
    if (cur_ && cur_->is_static_prop_record(e)) return {nullptr, &e};
    // One of the newest tick's records, whose previous record the history
    // has found already: no search (std::less orders any two pointers).
    if (cur_ && prev_->serial != 0 && cur_->previous_serial == prev_->serial &&
        cur_->previous.size() == cur_->entities.size() && !cur_->entities.empty()) {
        const EntityRecord* first = cur_->entities.data();
        const std::less<const EntityRecord*> before;
        if (!before(&e, first) && before(&e, first + cur_->entities.size())) {
            const u32 j = cur_->previous[static_cast<size_t>(&e - first)];
            if (j == WorldSnapshot::kNoPrevious) return {nullptr, &e};
            if ((j & WorldSnapshot::kPrevInStaticBit) != 0) {
                const u32 idx = j & ~WorldSnapshot::kPrevInStaticBit;
                const auto prev_static = prev_->static_prop_entities();
                if (idx < prev_static.size() && prev_static[idx].id == e.id &&
                    !prev_->is_static_prop_tombstoned(e.id)) {
                    return {&prev_static[idx], &e};
                }
            } else if (j < prev_->entities.size() && prev_->entities[j].id == e.id) {
                // (A copy edited since could have moved it: then search.)
                return {&prev_->entities[j], &e};
            }
        }
    }
    const EntityRecord* from = prev_->find(e.id);
    if (from && from->snap_serial != e.snap_serial) from = nullptr;
    return {from, &e};
}

f64 FrameView::time() const {
    if (!cur_) return 0.0;
    if (!prev_ || prev_->serial == 0 || prev_->tick >= cur_->tick)
        return static_cast<f64>(cur_->tick) + static_cast<f64>(alpha_);
    return static_cast<f64>(prev_->tick) + 1.0 +
           static_cast<f64>(alpha_) * static_cast<f64>(cur_->tick - prev_->tick);
}

// UserEntity::GetInterpolatedTransform: last to current by clamp(mCurImpactValue * alpha).

Vector3 FrameView::position(const EntityRecord& e) const {
    const Pair p = pair_for(e);
    const f32 a = std::clamp(alpha_ * e.step_scale, 0.0f, 1.0f);
    if (p.from) {
        return lerp(p.from->position, e.position, a);
    }
    return e.launched ? lerp(e.launch_position, e.position, a) : e.position;
}

Quaternion FrameView::orientation(const EntityRecord& e) const {
    const Pair p = pair_for(e);
    const f32 a = std::clamp(alpha_ * e.step_scale, 0.0f, 1.0f);
    if (p.from) {
        return nlerp(p.from->orientation, e.orientation, a);
    }
    return e.launched ? nlerp(e.launch_orientation, e.orientation, a) : e.orientation;
}

Vector3 FrameView::beam_end(const EntityRecord& e) const {
    const Pair p = pair_for(e);
    return p.from ? lerp(p.from->beam_end, e.beam_end, alpha_) : e.beam_end;
}

Scroll FrameView::scroll(const EntityRecord& e) const {
    return {e.scroll_start.u + (e.scroll_end.u - e.scroll_start.u) * alpha_,
            e.scroll_start.v + (e.scroll_end.v - e.scroll_start.v) * alpha_};
}

Vector3 FrameView::position(const Entity& e) const {
    const Pair p = lookup(e.entity_id());
    if (!p.to) return e.position();
    return position(*p.to);
}

Quaternion FrameView::orientation(const Entity& e) const {
    const Pair p = lookup(e.entity_id());
    if (!p.to) return e.orientation();
    return orientation(*p.to);
}

Vector3 FrameView::beam_end(const Entity& e) const {
    const Pair p = lookup(e.entity_id());
    if (!p.to) return e.beam_endpoint();
    return beam_end(*p.to);
}

bool FrameView::bones(const EntityRecord& e, std::vector<BoneMatrix>& out) const {
    if (!cur_ || e.bone_count == 0) return false;
    const auto to = cur_->bones_of(e);
    out.assign(to.begin(), to.end());
    const Pair p = pair_for(e);
    // A changed bone count is a different skeleton: nothing to blend from.
    if (!p.from || p.from == &e || p.from->bone_count != e.bone_count) return true;
    const auto from = prev_->bones_of(*p.from);
    for (size_t b = 0; b < out.size(); ++b)
        for (size_t i = 0; i < 16; ++i)
            out[b][i] = from[b][i] + (to[b][i] - from[b][i]) * alpha_;
    return true;
}

bool FrameView::bones(EntityId id, std::vector<BoneMatrix>& out) const {
    if (!cur_) return false;
    const EntityRecord* to = cur_->find(id);
    return to ? bones(*to, out) : false;
}

} // namespace osc::sim
