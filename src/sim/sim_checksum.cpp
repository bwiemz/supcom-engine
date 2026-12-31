#include "sim/sim_state.hpp"

#include "core/worker_pool.hpp"
#include "map/terrain.hpp"
#include "sim/fnv.hpp"
#include "sim/manipulator.hpp"
#include "sim/path_search.hpp"
#include "sim/path_tables.hpp"
#include "sim/platoon.hpp"
#include "sim/projectile.hpp"
#include "sim/shield.hpp"
#include "sim/unit.hpp"

#include <algorithm>
#include <bit>
#include <string_view>
#include <utility>
#include <vector>

namespace osc::sim {

namespace {

/// A vector, x then y then z.
void mix_vec(Fnv& f, const Vector3& v) {
    f.mix_f32(v.x);
    f.mix_f32(v.y);
    f.mix_f32(v.z);
}

/// A string, its length then its bytes.
void mix_str(Fnv& f, std::string_view str) {
    f.mix(static_cast<u64>(str.size()));
    for (const char ch : str) f.mix(static_cast<u8>(ch));
}

/// An army: its state, its economy, its platoons and its influence map.
void mix_army(Fnv& armies, const ArmyBrain& a) {
    armies.mix(static_cast<u64>(a.state()));
    const auto& econ = a.economy();
    for (const auto* res : {&econ.mass, &econ.energy}) {
        armies.mix_f32(res->stored);
        armies.mix_f32(res->max_storage);
        armies.mix_f32(static_cast<f32>(res->income));
        armies.mix_f32(static_cast<f32>(res->requested));
    }
    // Its live platoons in creation order (their unique names, DisbandOnIdle
    // and units decide which the next tick's cleanup destroys, and so which AI
    // threads run on).
    for (const Platoon* p : a.live_platoons()) {
        if (!p || p->destroyed()) continue;
        armies.mix(p->platoon_id());
        mix_str(armies, p->unique_name());
        armies.mix(p->disband_on_idle() ? 1u : 0u);
        armies.mix(static_cast<u64>(p->unit_ids().size()));
        for (const EntityId id : p->unit_ids()) {
            armies.mix(id);
        }
    }
    // Its influence map's entries (M207b), as Moho mixes their strengths.
    if (const InfluenceMap* map = a.influence_map()) {
        armies.mix(static_cast<u64>(map->entry_count()));
        map->for_each_entry([&](const InfluenceMap::EntryView& v) {
            armies.mix(v.id);
            armies.mix_f32(v.strength);
        });
    }
}

void mix_quat(Fnv& f, const Quaternion& q) {
    f.mix_f32(q.x);
    f.mix_f32(q.y);
    f.mix_f32(q.z);
    f.mix_f32(q.w);
}

bool same_place(const Vector3& p, const Quaternion& q, const Vector3& p2, const Quaternion& q2) {
    return p.x == p2.x && p.y == p2.y && p.z == p2.z && q.x == q2.x && q.y == q2.y && q.z == q2.z &&
           q.w == q2.w;
}

/// What every entity has: its id, army, committed place and facing, the pending and last ones
/// where they differ from it, health and completion.
void mix_entity(Fnv& entities, const Entity& e) {
    entities.mix(e.entity_id());
    entities.mix(static_cast<u64>(static_cast<u32>(e.army())));
    entities.mix(e.destroyed() ? 1u : 0u);
    mix_vec(entities, e.position());
    mix_quat(entities, e.orientation());
    const bool pending =
        !same_place(e.pending_position(), e.pending_orientation(), e.position(), e.orientation());
    const bool moved =
        !same_place(e.last_position(), e.last_orientation(), e.position(), e.orientation());
    entities.mix((pending ? 2u : 0u) | (moved ? 1u : 0u));
    if (pending) {
        mix_vec(entities, e.pending_position());
        mix_quat(entities, e.pending_orientation());
    }
    if (moved) {
        mix_vec(entities, e.last_position());
        mix_quat(entities, e.last_orientation());
    }
    entities.mix_f32(e.health());
    entities.mix_f32(e.fraction_complete());
    // Its collision-cell link: the cells it is in, and the link's order,
    // which decides the order a rect query and crowd steering find it in,
    // though its place is the same (EntityRegistry::fingerprint has the count)
    const CellLink& link = e.cell_link();
    entities.mix(link.seq);
    if (link.seq != 0) {
        entities.mix((u64{link.x} << 48) | (u64{link.z} << 32) | (u64{link.w} << 16) | link.h);
    }
}

/// A projectile's flight: its velocity, its target and where it homes,
/// its lifetime and whether it tracks.
void mix_projectile(Fnv& projectiles, const Projectile& p) {
    projectiles.mix(p.entity_id());
    mix_vec(projectiles, p.velocity);
    projectiles.mix(p.target_entity_id);
    // The target point it homes on, unless the centre.
    if (p.target_point != -1)
        projectiles.mix(0x5450543a00000000ull | static_cast<u32>(p.target_point)); // "TPT:"
    mix_vec(projectiles, p.target_position);
    projectiles.mix(p.lifetime_end);
    projectiles.mix(p.tracking ? 2u : 0u);
}

/// What mix_unit_script_state sorts, kept unit to unit.
struct UnitScratch {
    std::vector<std::pair<std::string_view, f64>> stats;
    std::vector<std::string_view> names;
};

/// A unit's player settings (pause, fire state, modes), and its factory's
/// assist and sacrifice work.
void mix_unit_settings(Fnv& units, const Unit& u) {
    // The player's settings: a pause or fire state that differs between
    // peers is a desync before it moves anything.
    units.mix(u.entity_id());
    units.mix(u.script_bits());
    units.mix(static_cast<u64>(static_cast<u32>(u.fire_state())));
    units.mix((u.is_paused() ? 1u : 0u) | (u.auto_mode() ? 2u : 0u) | (u.repeat_queue() ? 4u : 0u) |
              (u.auto_surface_mode() ? 8u : 0u) | (u.is_dying() ? 16u : 0u) |
              (u.is_being_built() ? 32u : 0u) | (u.factory_assist_build() ? 64u : 0u));
    // An assist build's roll-off, only while under way.
    if (u.assist_rolloff_wait() != 0)
        units.mix(0x524f4c4c00000000ull | static_cast<u32>(u.assist_rolloff_wait())); // "ROLL"
    if (!u.assist_pending_bp().empty()) {
        units.mix(0x50454e4400000000ull); // "PEND"
        mix_str(units, u.assist_pending_bp());
    }
    if (u.sacrifice_order() != 0) {
        units.mix(0x5341435200000000ull | u.sacrifice_order()); // "SACR"
    }
}

/// A unit's flight: its attack runs and circling, a carrier's storage and
/// landings, an idle aircraft's landing, its last vertical motion event.
void mix_unit_flight(Fnv& units, const Unit& u) {
    // A winged aircraft's attack run, only while under way.
    if (const AirCombatState& ac = u.air_combat(); ac.flying || ac.state != 0) {
        units.mix(0x4149524300000000ull | ac.state); // "AIRC"
        units.mix(ac.timeout_tick);
        units.mix(static_cast<u64>(static_cast<u32>(ac.sustained_turn_ticks)));
        if (ac.flying) {
            mix_vec(units, u.air_velocity());
        }
        // A hovering aircraft's circle, once drawn, and where it is
        // drawn about.
        const Vector3& around = ac.circle_anchor;
        if (ac.circle_reverse || ac.circle_elevation != 0.0f || ac.circle_radius_ratio != 1.0f ||
            around.x != 0 || around.y != 0 || around.z != 0) {
            units.mix(0x4349524300000000ull | (ac.circle_reverse ? 1u : 0u)); // "CIRC"
            units.mix_f32(ac.circle_elevation);
            units.mix_f32(ac.circle_radius_ratio);
            mix_vec(units, around);
        }
    }
    // What a carrier keeps inside (M206q), only when it keeps something.
    if (!u.stored_ids().empty()) {
        units.mix(0x53544f5200000000ull | u.stored_ids().size()); // "STOR"
        for (const EntityId id : u.stored_ids()) {
            units.mix(id);
        }
    }
    // Landing on carriers (M206s), only while under way: a carrier's
    // reservations and retrieve, a unit's landing.
    if (!u.storage_reserved_ids().empty() || u.next_storage_point() != 0 ||
        u.storage_overflow() != 0 || u.retrieve_phase() != 0 || u.landing_phase() != 0) {
        units.mix(0x4c414e4400000000ull); // "LAND"
        units.mix(static_cast<u64>(u.storage_reserved_ids().size()));
        for (const EntityId id : u.storage_reserved_ids()) {
            units.mix(id);
        }
        units.mix(u.next_storage_point());
        units.mix(static_cast<u64>(static_cast<u32>(u.storage_overflow())));
        units.mix(u.retrieve_phase());
        for (const EntityId id : u.retrieve_ids()) {
            units.mix(id);
        }
        units.mix(static_cast<u64>(static_cast<u32>(u.retrieve_wait())));
        units.mix(u.landing_phase());
        units.mix(static_cast<u64>(static_cast<u32>(u.landing_wait())));
    }
    // An idle aircraft's landing (AutoLandTime), only once its orders
    // ran out: since when, whether it comes down, where, and the place
    // it reserved.
    if (const Unit::IdleLanding& il = u.idle_landing();
        il.idle_since != 0 || il.descending || il.target.x != 0 || il.target.y != 0 ||
        il.target.z != 0 || !il.layer.empty() || il.reserved.x1 != il.reserved.x0 ||
        il.reserved.z1 != il.reserved.z0 || il.reserved.x0 != 0 || il.reserved.z0 != 0) {
        units.mix(0x49444c4500000000ull | (il.descending ? 1u : 0u)); // "IDLE"
        units.mix(il.idle_since);
        mix_vec(units, il.target);
        mix_str(units, il.layer);
        units.mix(path::pack_cell({il.reserved.x0, il.reserved.z0}));
        units.mix(path::pack_cell({il.reserved.x1, il.reserved.z1}));
    }
    if (const Unit::OrderReservation& res = u.order_reservation(); res.held) {
        units.mix(0x47414e4300000000ull | res.order); // "GANC"
        units.mix(path::pack_cell({res.reserved.x0, res.reserved.z0}));
        units.mix(path::pack_cell({res.reserved.x1, res.reserved.z1}));
    }
    // A walk off a build site (step_aside), only on one.
    if (u.stepping_aside()) {
        units.mix(0x4153494400000000ull); // "ASID"
    }
    // Its last vertical motion event (OnMotionVertEventChange tells the
    // next against it), only off Top.
    if (u.vert_event() != "Top") {
        units.mix(0x5645525400000000ull); // "VERT"
        mix_str(units, u.vert_event());
    }
}

/// What a unit's scripts set: its stun, hull facing, statistics, named
/// states, flags, multipliers, veterancy, enhancements and collision
/// detectors.
void mix_unit_script_state(Fnv& units, const Unit& u, UnitScratch& scratch) {
    // A stun, only while it lasts.
    if (u.stun_ticks() > 0)
        units.mix(0x5354554e00000000ull | static_cast<u32>(u.stun_ticks())); // "STUN"
    if (u.formation_lead()) {
        units.mix(0x4c45414400000000ull ^ u.formation_lead().key()); // "LEAD"
    }
    // The hull's facing work (CalcMoveCommon), only while set: a slaved
    // turn's hysteresis, a parked attack's facing, a turn in place.
    if (u.slaved_turning() || u.turned_in_place() || u.attack_facing().x != 0 ||
        u.attack_facing().y != 0 || u.attack_facing().z != 0) {
        units.mix(0x4641434500000000ull | (u.slaved_turning() ? 1u : 0u) | // "FACE"
                  (u.turned_in_place() ? 2u : 0u));
        mix_vec(units, u.attack_facing());
    }
    // Its statistics (KILLS and the rest its scripts keep), by name.
    if (const auto& st = u.stats(); !st.empty()) {
        const size_t n = st.size();
        units.mix(0x5354415400000000ull | n); // "STAT"
        if (n == 1) {
            const auto& [name, value] = *st.begin();
            mix_str(units, name);
            units.mix(std::bit_cast<u64>(value));
        } else if (n == 2) {
            auto it0 = st.begin();
            auto it1 = std::next(it0);
            if (it1->first < it0->first) std::swap(it0, it1);
            mix_str(units, it0->first);
            units.mix(std::bit_cast<u64>(it0->second));
            mix_str(units, it1->first);
            units.mix(std::bit_cast<u64>(it1->second));
        } else {
            scratch.stats.assign(st.begin(), st.end());
            std::sort(scratch.stats.begin(), scratch.stats.end());
            for (const auto& [name, value] : scratch.stats) {
                mix_str(units, name);
                units.mix(std::bit_cast<u64>(value));
            }
        }
    }
    // Its named states (Moving, Busy...), in strict ASCII lexicographical order.
    {
        u64 bits = u.unit_state_bits();
        const auto* custom = u.custom_unit_states();
        if (!custom || custom->empty()) {
            if (bits != 0) {
                units.mix(0x5553544100000000ull | static_cast<u64>(std::popcount(bits))); // "USTA"
                while (bits != 0) {
                    const auto idx = static_cast<unsigned>(std::countr_zero(bits));
                    mix_str(units, unit_state_name(static_cast<UnitState>(idx)));
                    bits &= bits - 1;
                }
            }
        } else {
            scratch.names.clear();
            while (bits != 0) {
                const auto idx = static_cast<unsigned>(std::countr_zero(bits));
                scratch.names.push_back(unit_state_name(static_cast<UnitState>(idx)));
                bits &= bits - 1;
            }
            for (const std::string& s : *custom) scratch.names.push_back(s);
            std::sort(scratch.names.begin(), scratch.names.end());
            units.mix(0x5553544100000000ull | scratch.names.size()); // "USTA"
            for (const auto name : scratch.names) mix_str(units, name);
        }
    }
    // Flags its scripts set, only those off their defaults.
    const u64 flags = (u.busy() ? 1u : 0u) | (u.block_command_queue() ? 2u : 0u) |
                      (u.can_take_damage() ? 0u : 4u) | (u.can_be_killed() ? 0u : 8u) |
                      (u.is_crashing() ? 16u : 0u) | (u.teleporting() ? 32u : 0u) |
                      (u.jostled() ? 64u : 0u) |
                      (u.motion_state() == Unit::MotionState::Crashed ? 128u : 0u);
    if (flags != 0) units.mix(0x464c414700000000ull | flags); // "FLAG"
    // Speed, acceleration and turn multipliers, only off 1.
    if (u.speed_mult() != 1.0f || u.accel_mult() != 1.0f || u.turn_mult() != 1.0f) {
        units.mix(0x4d554c5400000000ull); // "MULT"
        units.mix_f32(u.speed_mult());
        units.mix_f32(u.accel_mult());
        units.mix_f32(u.turn_mult());
    }
    // Its veterancy and last attacker, only once set; its enhancements.
    if (u.vet_level() != 0 || u.last_attacker_id()) {
        units.mix(0x5645544c00000000ull | u.vet_level()); // "VETL"
        units.mix(u.last_attacker_id());
    }
    if (!u.enhancements().empty()) {
        units.mix(0x454e484300000000ull | u.enhancements().size()); // "ENHC"
        for (const auto& [slot, name] : u.enhancements()) {
            mix_str(units, slot);
            mix_str(units, name);
        }
    }
    // Its collision detectors' bones: each contact told once (OnAnimCollision).
    if (u.has_collision_detector()) {
        for (const auto& m : u.manipulators()) {
            if (m->kind() != Manipulator::Kind::CollisionDetector || m->is_destroyed()) continue;
            const auto* detector = static_cast<const CollisionDetectorManipulator*>(m.get());
            units.mix(0x434f4c4400000000ull | (detector->enabled() ? 1u : 0u) | // "COLD"
                      (detector->terrain_check() ? 2u : 0u));
            for (const auto& watch : detector->watched()) {
                units.mix(static_cast<u64>(static_cast<u32>(watch.bone)) << 2 |
                          (watch.below_foot_height ? 1u : 0u) | (watch.below_surface ? 2u : 0u));
            }
        }
    }
}

/// A unit's layer and depth, its transport and cargo, its work (build,
/// reclaim, repair, capture, silos) and its economy.
void mix_unit_work(Fnv& units, const Unit& u) {
    mix_str(units, u.layer());
    // A sub's depth and dive (M206o), only when under or on its way, so
    // other units hash as before.
    if (u.sub_elevation() != 0.0f || u.diving() || u.surfacing()) {
        units.mix_f32(u.sub_elevation());
        units.mix((u.diving() ? 1u : 0u) | (u.surfacing() ? 2u : 0u));
    }
    units.mix(u.transport_id());
    units.mix(static_cast<u64>(u.cargo_ids().size()));
    // Who holds which of a transport's attach points (M206l).
    if (const auto* slots = u.built_transport_slots()) {
        for (const auto& slot : slots->slots()) {
            units.mix(slot.unit_id);
            units.mix(static_cast<u64>(static_cast<u32>(slot.bone)));
        }
    }
    units.mix(u.build_target_id());
    units.mix(u.reclaim_target_id());
    if (u.reclaim_wait() != 0) {
        units.mix(0x52574149u); // "RWAI"
        units.mix(static_cast<u64>(static_cast<u32>(u.reclaim_wait())));
    }
    if (!u.builder_on_target() || u.arm_awaited()) {
        units.mix(0x41524d54u); // "ARMT"
        units.mix((u.builder_on_target() ? 1u : 0u) | (u.arm_awaited() ? 2u : 0u));
    }
    units.mix(u.repair_target_id());
    if (u.repair_inherits_work()) {
        units.mix(0x52455031u);
    }
    units.mix(u.capture_target_id());
    // A unit being captured: how many capture it, its captors' pace (only
    // then, so other units hash as before)
    if (u.captor_count() != 0) {
        units.mix(0x43415054u); // "CAPT"
        units.mix(static_cast<u64>(static_cast<u32>(u.captor_count())));
    }
    units.mix_f32(u.work_progress());
    units.mix(static_cast<u64>(static_cast<u32>(u.nuke_silo_ammo())));
    units.mix(static_cast<u64>(static_cast<u32>(u.tactical_silo_ammo())));
    units.mix(static_cast<u64>(static_cast<u32>(u.silo_build().weapon)));
    units.mix_f32(u.silo_build().progress());
    if (u.silo_build().stage != Unit::SiloStage::Idle) {
        units.mix(0x5354474bu); // "STGK"
        units.mix(static_cast<u64>(u.silo_build().stage));
        units.mix_f32(u.silo_build().segments);
    }
    const auto& econ = u.economy();
    units.mix_f32(static_cast<f32>(econ.consumption_mass));
    units.mix_f32(static_cast<f32>(econ.consumption_energy));
    units.mix_f32(static_cast<f32>(econ.production_mass));
    units.mix_f32(static_cast<f32>(econ.production_energy));
    if (econ.produced_mass != 0 || econ.produced_energy != 0 || econ.reclaimed_mass != 0 ||
        econ.reclaimed_energy != 0) {
        units.mix(0x50524f44u); // "PROD": the last output GetEconData can read
        units.mix_f32(static_cast<f32>(econ.produced_mass));
        units.mix_f32(static_cast<f32>(econ.produced_energy));
        units.mix_f32(static_cast<f32>(econ.reclaimed_mass));
        units.mix_f32(static_cast<f32>(econ.reclaimed_energy));
    }
    if (econ.spent_mass != 0 || econ.spent_energy != 0) {
        units.mix(0x5350454eu); // "SPEN"
        units.mix_f32(static_cast<f32>(econ.spent_mass));
        units.mix_f32(static_cast<f32>(econ.spent_energy));
    }
    if (const EconValue& held = econ.consumption_request.granted;
        held.mass != 0 || held.energy != 0) {
        units.mix(0x47524e54u); // "GRNT"
        units.mix_f32(held.mass);
        units.mix_f32(held.energy);
    }
    // Docked at a staging platform (M206r), only then: its tank and its
    // repair's ask.
    if (u.refuel_started() || econ.dock_repair_energy != 0 || econ.dock_repair_mass != 0) {
        units.mix(0x4655454c00000000ull); // "FUEL"
        units.mix_f32(u.fuel_ratio());
        units.mix_f32(static_cast<f32>(econ.dock_repair_energy));
        units.mix_f32(static_cast<f32>(econ.dock_repair_mass));
    }
}

/// One order in a unit's queue, with the progress it keeps. `need_unpack`:
/// the unit packs up before it acts (AI.NeedUnpack).
void mix_command(Fnv& orders, const UnitCommand& cmd, bool need_unpack) {
    orders.mix(static_cast<u64>(cmd.type));
    orders.mix(cmd.target_id);
    mix_vec(orders, cmd.target_pos);
    orders.mix(cmd.command_id);
    mix_str(orders, cmd.blueprint_id);
    if (cmd.blip) {
        orders.mix(0x424c4950u); // "BLIP"
        orders.mix(cmd.blip);
    }
    orders.mix((cmd.launched ? 1u : 0u) | (cmd.started ? 2u : 0u) | (cmd.approached ? 4u : 0u));
    orders.mix(cmd.beacon_id);
    orders.mix(cmd.assigned_id);
    // A factory rolling its unit off, only then (as the cargo below).
    if (cmd.rolloff_wait != 0) {
        orders.mix(0x524f4c4cu); // "ROLL"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.rolloff_wait)));
    }
    // A factory build raised past one unit, only then: what it still
    // makes, and what it goes round with.
    if (cmd.count != 1 || cmd.max_count != 1) {
        orders.mix(0x434e5453u); // "CNTS"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.count)) << 32 |
                   static_cast<u32>(cmd.max_count));
    }
    // A task waiting out its army's unit cap or a pause, only then.
    if (cmd.task_wait != 0) {
        orders.mix(0x43415057u); // "CAPW"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.task_wait)));
    }
    // A mobile build that found units on its site, only then.
    if (cmd.site_tries != 0) {
        orders.mix(0x53495445u); // "SITE"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.site_tries)));
    }
    if (cmd.sacrifice_wait != 0) {
        orders.mix(0x53414357u); // "SACW"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.sacrifice_wait)));
    }
    // An AssistMove under way, only then.
    if (cmd.assist_phase != AssistPhase::Start) {
        orders.mix(0x41534d56u); // "ASMV"
        orders.mix(static_cast<u64>(cmd.assist_phase));
    }
    // A refuel under way (M206r), only once it has a slot or waits.
    if (cmd.dock_phase != DockPhase::Reserve || cmd.dock_wait != 0) {
        orders.mix(0x444f434bu); // "DOCK"
        orders.mix(static_cast<u64>(cmd.dock_phase));
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.dock_wait)));
    }
    // An order a NeedUnpack unit has begun (its pack-up done), only
    // then: other units' orders hash as before.
    if (cmd.begun && need_unpack) orders.mix(0x4245474eu); // "BEGN"
    // A guard's fight and its way home, only then.
    if (cmd.from_guard || cmd.guard_returning) {
        orders.mix(0x47415244u); // "GARD"
        orders.mix((cmd.from_guard ? 1u : 0u) | (cmd.guard_returning ? 2u : 0u));
    }
    // A guard's or patrol's fight's leash, only once it has one.
    const Vector3& anchor = cmd.leash_anchor_pos;
    if (cmd.leash_armed || cmd.leash_anchor_id || anchor.x != 0 || anchor.y != 0 || anchor.z != 0) {
        orders.mix(0x4c455348u); // "LESH"
        orders.mix(cmd.leash_armed ? 1u : 0u);
        orders.mix(cmd.leash_anchor_id);
        mix_vec(orders, cmd.leash_anchor_pos);
    }
    if (cmd.from_patrol || !cmd.patrol_claimed.empty()) {
        orders.mix(0x5054524cu); // "PTRL"
        orders.mix(cmd.from_patrol ? 1u : 0u);
        orders.mix(static_cast<u64>(cmd.patrol_claimed.size()));
        for (const EntityId id : cmd.patrol_claimed) {
            orders.mix(id);
        }
    }
    const Vector3& from = cmd.patrol_from;
    if (from.x != 0 || from.y != 0 || from.z != 0) {
        orders.mix(0x5046524du); // "PFRM"
        mix_vec(orders, from);
    }
    // A carrier's launch under way (M206q), only then.
    if (cmd.launch_wait >= 0) {
        orders.mix(0x4c4e4348u); // "LNCH"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.launch_wait)));
        orders.mix(static_cast<u64>(cmd.launch_queue.size()));
        for (const EntityId id : cmd.launch_queue) {
            orders.mix(id);
        }
    }
    // A formation's slot, pace and facing, only for a formation order.
    if (cmd.formed || cmd.speed_cap != 0 || cmd.has_facing || !cmd.formation.empty()) {
        orders.mix(0x464f524du | (cmd.formed ? 1ull << 32 : 0u) | // "FORM"
                   (cmd.has_facing ? 2ull << 32 : 0u));
        orders.mix_f32(cmd.speed_cap);
        orders.mix_f32(cmd.facing);
        mix_str(orders, cmd.formation);
    }
    if (cmd.form_attack || cmd.has_slot) {
        orders.mix(0x46415454u | (cmd.has_slot ? 1ull << 32 : 0u) | // "FATT"
                   (cmd.form_attack ? 2ull << 32 : 0u) | (cmd.formation_dropped ? 4ull << 32 : 0u));
    }
    if (cmd.target_point >= 0) {
        orders.mix(0x54504e54u); // "TPNT"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.target_point)));
    }
    // A factory-issued order, and the goal its move settled on, only then.
    if (cmd.from_factory || cmd.goal_prepared) {
        orders.mix(0x46414354u | (cmd.goal_prepared ? 1ull << 32 : 0u)); // "FACT"
        if (cmd.goal_prepared) {
            mix_vec(orders, cmd.prepared_goal);
            mix_vec(orders, cmd.prepared_for);
        }
    }
    // A winged attack within reach, flying its runs, only then.
    if (cmd.engaged) orders.mix(0x454e4744u); // "ENGD"
    // A patrol's or guard's wait before it next looks about, only
    // while it waits.
    if (cmd.patrol_scan != 0) {
        orders.mix(0x5053434eu); // "PSCN"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.patrol_scan)));
    }
    if (cmd.handout_wait >= 0 || cmd.guard_prepared || cmd.guard_ward_unfinished ||
        cmd.silo_assist) {
        orders.mix(0x484e4457u); // "HNDW"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.handout_wait)) |
                   (cmd.guard_prepared ? 1ull << 32 : 0ull) |
                   (cmd.guard_ward_unfinished ? 1ull << 33 : 0ull) |
                   (cmd.silo_assist ? 1ull << 34 : 0ull));
    }
    if (cmd.patrol_runs != 0 || cmd.patrol_moving) {
        orders.mix(0x5052554eu); // "PRUN"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.patrol_runs)) |
                   (cmd.patrol_moving ? 1ull << 32 : 0u));
    }
    // An attack's facing clock (its SetFacing every 9 ticks), only while
    // it runs.
    if (cmd.facing_clock != 0) {
        orders.mix(0x46434c4bu); // "FCLK"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.facing_clock)));
    }
    if (cmd.backoff_wait != 0) {
        orders.mix(0x424b4f46u); // "BKOF"
        orders.mix(static_cast<u64>(static_cast<u32>(cmd.backoff_wait)));
    }
    if (cmd.goal_aim.x != 0.0f || cmd.goal_aim.y != 0.0f || cmd.goal_aim.z != 0.0f) {
        orders.mix(0x41494d47u); // "AIMG"
        mix_vec(orders, cmd.goal_aim);
    }
    // A specific unload's cargo; only when set, so other orders hash
    // as before it existed.
    if (!cmd.unload_ids.empty()) {
        orders.mix(static_cast<u64>(cmd.unload_ids.size()));
        for (const EntityId id : cmd.unload_ids) {
            orders.mix(id);
        }
    }
}

/// A unit's orders: its queue, a transport's pickup, a factory's rally
/// orders.
void mix_orders(Fnv& orders, const Unit& u) {
    orders.mix(u.entity_id());
    orders.mix(static_cast<u64>(u.command_queue().size()));
    for (const UnitCommand& cmd : u.command_queue()) mix_command(orders, cmd, u.need_unpack());
    // A transport's pickup and a unit's beam up (M206m), only while
    // under way.
    if (u.pickup_running() || u.beam_up_ticks() > 0) {
        orders.mix(0x5049434bu); // "PICK"
        orders.mix((u.pickup_running() ? 1u : 0u) | (u.pickup_ready() ? 2u : 0u));
        orders.mix(static_cast<u64>(static_cast<u32>(u.pickup_ticks())));
        orders.mix(static_cast<u64>(u.pickup_ids().size()));
        for (const EntityId id : u.pickup_ids()) {
            orders.mix(id);
        }
        orders.mix(static_cast<u64>(u.pickup_called().size()));
        for (const EntityId id : u.pickup_called()) {
            orders.mix(id);
        }
        orders.mix(static_cast<u64>(static_cast<u32>(u.beam_up_ticks())));
    }
    if (!u.load_requested().empty()) {
        orders.mix(0x4c4f4144u); // "LOAD"
        orders.mix(static_cast<u64>(u.load_requested().size()));
        for (const EntityId id : u.load_requested()) {
            orders.mix(id);
        }
    }
    // A factory's rally orders (M206j), only where it has some.
    if (!u.rally_orders().empty()) {
        orders.mix(0x52414c4cu); // "RALL": apart from the queue above
        orders.mix(static_cast<u64>(u.rally_orders().size()));
        for (const UnitCommand& cmd : u.rally_orders()) {
            orders.mix(static_cast<u64>(cmd.type));
            orders.mix(cmd.target_id);
            mix_vec(orders, cmd.target_pos);
            orders.mix(cmd.command_id);
        }
    }
}

void mix_formation(Fnv& orders, u32 command, const Formation& formation) {
    orders.mix(0x4c41594f00000000ull | command); // "LAYO"
    mix_vec(orders, {formation.x, formation.pace, formation.z});
    orders.mix(static_cast<u64>(formation.units.size()) << 32 |
               static_cast<u32>(formation.max_size));
    for (const EntityId id : formation.units) {
        orders.mix(id);
    }
    for (const auto* spots : {&formation.offsets, &formation.places}) {
        orders.mix(static_cast<u64>(spots->size()));
        for (const auto& [id, at] : *spots) {
            orders.mix(id);
            orders.mix_f32(at[0]);
            orders.mix_f32(at[1]);
        }
    }
    orders.mix(static_cast<u64>(formation.weights.size()));
    for (const auto& [id, weight] : formation.weights) {
        orders.mix(id);
        orders.mix_f32(weight);
    }
    orders.mix(static_cast<u64>(formation.taken.size()));
    for (const Formation::Taken& t : formation.taken) {
        orders.mix_f32(t.x);
        orders.mix_f32(t.z);
        orders.mix(static_cast<u64>(static_cast<u32>(t.size)));
    }
    for (const FormationGroup& g : formation.groups) {
        orders.mix(static_cast<u64>(g.units.size()) << 1 | (g.air ? 1u : 0u));
        for (const EntityId id : g.units) {
            orders.mix(id);
        }
        mix_vec(orders, {g.x, g.extent_x, g.z});
        orders.mix_f32(g.extent_z);
    }
}

/// A unit's movement: its navigator, velocity, heading and height, and
/// Moho pathing's state when it is on.
void mix_navigation(Fnv& navigation, const Unit& u, bool moho_pathing) {
    navigation.mix(u.entity_id());
    navigation.mix(static_cast<u64>(u.navigator().status()));
    mix_vec(navigation, u.navigator().goal());
    mix_vec(navigation, u.velocity());
    navigation.mix_f32(u.heading());
    navigation.mix_f32(u.elevation_target());
    navigation.mix_f32(u.told_speed());
    u.navigator().fingerprint_gear(navigation);
    // Moho pathing's (--moho-pathing), only with it on: its navigator and finder.
    if (moho_pathing) {
        navigation.mix(0x4d4f484f00000000ull); // "MOHO"
        u.navigator().fingerprint_moho(navigation);
    }
}

/// A weapon: its target, ground target, clocks, the values its scripts
/// may change, and its aim spot.
void mix_weapon(Fnv& weapons, const Weapon& w) {
    weapons.mix(w.target_entity_id);
    if (w.target_blip) {
        weapons.mix(w.target_blip);
    }
    weapons.mix((w.has_ground_target ? 1u : 0u) | (w.enabled ? 2u : 0u));
    if (w.has_ground_target) mix_vec(weapons, w.ground_target);
    weapons.mix(w.fire_clock);
    // When it next looks for a target.
    weapons.mix(w.target_check_clock);
    // A ground attack's order and shots (AttackGroundTries), only
    // while it has them.
    if (w.ground_from_order || w.shots_at_target != 0 || w.last_order_point) {
        weapons.mix(0x47524e44u | (w.ground_from_order ? 1ull << 32 : 0u) | // "GRND"
                    (w.last_order_point ? 2ull << 32 : 0u));
        weapons.mix(w.shots_at_target);
        if (w.last_order_point) mix_vec(weapons, *w.last_order_point);
    }
    // What its scripts may change (ChangeMaxRadius, ChangeRateOfFire,
    // ChangeDamage, SetFireTargetLayerCaps...).
    weapons.mix_f32(w.max_range);
    weapons.mix_f32(w.min_range);
    weapons.mix_f32(w.rate_of_fire);
    weapons.mix_f32(w.damage);
    weapons.mix_f32(w.damage_radius);
    weapons.mix(w.fire_target_layer_caps);
    // Its aim spot, unless it is the centre of its target now: off
    // that, where it shoots, and whether it draws a new one.
    if (w.aim_spot != -1 || w.aim_spot_target != w.target_key()) {
        weapons.mix(0x41494d5300000000ull); // "AIMS"
        weapons.mix(static_cast<u32>(w.aim_spot));
        weapons.mix(w.aim_spot_target);
    }
}

} // namespace

std::array<u64, SimState::ChecksumParts::kCount> SimState::ChecksumParts::values() const {
    return {rng,     armies,      entities, units,          orders, navigation,
            weapons, projectiles, shields,  economy_events, terrain};
}

u32 SimState::ChecksumParts::total() const {
    Fnv f;
    for (const u64 part : values()) f.mix(part);
    return static_cast<u32>(f.h ^ (f.h >> 32));
}

SimState::ChecksumParts SimState::checksum_parts() const {
    ChecksumParts parts;
    parts.rng = sim_random_.digest();
    parts.terrain = terrain_ ? terrain_->heightmap().digest() : 0;

    auto compute_armies_and_aux = [&]() {
        Fnv armies;
        armies.mix(tick_count_);
        for (const auto& a : armies_) mix_army(armies, *a);
        if (!blips_.empty()) {
            armies.mix(0x424c495000000000ull | blips_.size()); // "BLIP"
            for (const auto& [id, blip] : blips_) {
                armies.mix(id);
                armies.mix(blip.source);
                armies.mix((blip.fake ? 1u : 0u) | (blip.destroyed ? 2u : 0u));
                mix_vec(armies, blip.jam_offset);
                armies.mix(blip.in_use);
                for (const u8 flags : blip.flags) {
                    armies.mix(flags);
                }
            }
        }
        parts.armies = armies.h;

        Fnv events;
        economy_events_.for_each([&](const EconomyEvent& evt) {
            events.mix(evt.unit_id());
            events.mix_f32(static_cast<f32>(evt.progress()));
            events.mix((evt.is_done() ? 1u : 0u) | (evt.is_cancelled() ? 2u : 0u));
        });
        parts.economy_events = events.h;

        Fnv threads;
        thread_manager_.for_each_live([&](u64 serial, i32 wake) {
            threads.mix(serial);
            threads.mix(static_cast<u64>(static_cast<u32>(wake)));
        });
        parts.threads = threads.h;
    };

    auto compute_entities_proj_shields = [&]() {
        Fnv entities, projectiles, shields;
        entity_registry_.for_each_non_prop_readonly([&](const Entity& e) {
            mix_entity(entities, e);
            if (e.is_projectile()) mix_projectile(projectiles, static_cast<const Projectile&>(e));
            if (e.is_shield()) {
                shields.mix(e.entity_id());
                shields.mix(static_cast<const Shield&>(e).is_on ? 1u : 0u);
            }
        });
        entity_registry_.mix_prop_checksums(entities, mix_entity);
        // What the registry keeps beside its entities: the next link's order,
        // the walk's order and the id pools (who gets which id next)
        entity_registry_.fingerprint(entities);
        parts.entities = entities.h;
        parts.projectiles = projectiles.h;
        parts.shields = shields.h;
    };

    auto compute_units = [&]() {
        Fnv units;
        UnitScratch scratch;
        entity_registry_.for_each_unit_readonly([&](const Entity& e) {
            const auto& u = static_cast<const Unit&>(e);
            mix_unit_settings(units, u);
            mix_unit_flight(units, u);
            mix_unit_script_state(units, u, scratch);
            mix_unit_work(units, u);
        });
        parts.units = units.h;
    };

    auto compute_orders = [&]() {
        Fnv orders;
        entity_registry_.for_each_unit_readonly(
            [&](const Entity& e) { mix_orders(orders, static_cast<const Unit&>(e)); });
        for (const auto& [command, formation] : formations_) {
            mix_formation(orders, command, formation);
        }
        parts.orders = orders.h;
    };

    auto compute_navigation = [&]() {
        Fnv navigation;
        entity_registry_.for_each_unit_readonly([&](const Entity& e) {
            mix_navigation(navigation, static_cast<const Unit&>(e), moho_pathing_);
        });
        // Each army's searches, waiting and in flight, and each footprint
        // class's dirty clusters: Moho pathing's, only with it on (the tables'
        // background work runs either way, but only its searches read them).
        if (moho_pathing_ && path_tables_) {
            navigation.mix(0x5041544800000000ull); // "PATH"
            for (const auto& a : armies_) a->path_queue().fingerprint(navigation);
            path_tables_->fingerprint(navigation);
        }
        parts.navigation = navigation.h;
    };

    auto compute_weapons = [&]() {
        Fnv weapons;
        entity_registry_.for_each_unit_readonly([&](const Entity& e) {
            const auto& u = static_cast<const Unit&>(e);
            weapons.mix(e.entity_id());
            for (const auto& w : u.weapons()) mix_weapon(weapons, *w);
            // The enemies a patrol of it picks from: when they were listed, and how many.
            if (const auto [looked_at, count] = u.near_enemies_seen(); looked_at != 0) {
                weapons.mix((u64{looked_at} << 32) | count);
            }
        });
        parts.weapons = weapons.h;
    };

    if (entity_registry_.count() >= 512 && WorkerPool::instance().workers() > 0) {
        WorkerPool::instance().parallel_for(6, 1, [&](size_t lo, size_t hi) {
            for (size_t task = lo; task < hi; ++task) {
                switch (task) {
                case 0: compute_units(); break;
                case 1: compute_entities_proj_shields(); break;
                case 2: compute_navigation(); break;
                case 3: compute_orders(); break;
                case 4: compute_weapons(); break;
                case 5: compute_armies_and_aux(); break;
                }
            }
        });
    } else {
        compute_armies_and_aux();
        compute_entities_proj_shields();
        compute_units();
        compute_orders();
        compute_navigation();
        compute_weapons();
    }
    return parts;
}

} // namespace osc::sim
