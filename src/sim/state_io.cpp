// The sim's C++ state: the registry of entities, SimState's own fields,
// and the snapshot around them (M208c-b; see state_io.hpp).

#include "sim/state_io.hpp"
#include "map/terrain.hpp"

#include "map/pathfinder.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/intel_grid.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_cache.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/prop_script.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <algorithm>
#include <functional>

namespace osc::sim {

namespace {

constexpr char kMagic[8] = {'O', 'S', 'C', 'S', 'I', 'M', '0', '1'};
constexpr u32 kVersion = 161; // 2: entities' wanted loops (M216b);
                              // 3: emitter overrides (M214d);
                              // 4: jammers' fake blips (M215e); 5: intel handles (M215g);
                              // 6: weapons' lead physics;
                              // 7: unit cap costs, the army's cap exemption, build cap waits;
                              // 8: the scripts' consumption flag; 9: winged attack runs;
                              // 10: weapons' AutoInitiateAttackCommand;
                              // 11: NeedUnpack, orders' begun flag;
                              // 12: guards' fights and the GuardReturnRadius leash;
                              // 13: weapons' and aim controllers' YawOnlyOnTarget;
                              // 14: units' lifebars;
                              // 15: weapons' ground attacks (AttackGroundTries);
                              // 16: units' LayerChangeOffsetHeight;
                              // 17: hull facing (SlavedToBody, AttackAngle);
                              // 18: no engine veterancy XP;
                              // 19: platoons' unique names and DisbandOnIdle,
                              //     collision detectors' bone states;
                              // 20: aim spots (target points), BelowWaterTargetsOnly;
                              // 21: units' footprints (footprint classes);
                              // 22: launch rules (MuzzleVelocityRandom,
                              //     UseFiringSolutionInsteadOfAimBone, StraightDownOrdinance);
                              // 23: the occupation grid's occupants;
                              // 24: projectiles' flight (LeadTarget, zig-zag state,
                              //     the lost-target aim latch);
                              // 25: units' creation ticks (build templates' order);
                              // 26: Moho pathing (the switch, navigators' path state,
                              //     army path queues, path maps' dirty bits);
                              // 27: idle aircraft landing (AutoLandTime, the landing);
                              // 28: hovering aircraft's circling;
                              // 29: mobile units in the way (moved last tick, path owners);
                              // 30: formation orders' slots (formation layers);
                              // 31: jammers' fakes known fake (latched);
                              // 32: factory builds' counts (IncreaseBuildCountInQueue);
                              // 33: callbacks' Args as Lua data;
                              // 34: patrol legs' start;
                              // 35: reclaims' ticks before their first share;
                              // 36: silos' preset blocks (GiveNukeSiloAmmo(blocks, true));
                              // 37: builders' arm on target, and orders waiting for it;
                              // 38: builds' cleared sites, props being cleared and rebuilt wrecks;
                              // 39-42: unpublished PR snapshot formats;
                              // 43: combined batch format: player command ids, formation Move
                              //     flags, repairing assists, builder tracking and facing, aircraft
                              //     lift, velocity and spin, motion-scaled animators, prop fall and
                              //     bounds, raised platforms, alt footprints, ground stance,
                              //     pending factory assists and sacrifice waits;
                              // 44: the order given to build callbacks;
                              // 45: weapons' PrefersPrimaryWeaponTarget, StopOnPrimaryWeaponBusy;
                              // 46: entities' texture scrollers;
                              // 47: the heightfield's flattenings (FlattenMapRect);
                              // 48: units' Elevation, hover lean and wobble;
                              // 49: aircraft's blueprint Elevation, for RevertElevation;
                              // 50: FormAttack orders and their slots;
                              // 51: collision cells' link order (Moho's rect queries);
                              // 52: the economy's grants (Moho's ProcessArmyEconomy);
                              // 53: units' grants and ResourceConsumed (the request pipeline);
                              // 54: mobile builds' prepared tick;
                              // 55: experimental aircraft made on the ground;
                              // 56: aim controllers with no arc to their target
                              // 57: units' order a Warp aborted
                              // 58: armies' command sources and the cheats option
                              // 59: path navigators' last repath tick
                              // 60: no CommonArmy economy pool
                              // 61: attack orders' target points;
                              // 62: slaved bones' turn toward their master and max rate;
                              // 63: the silo a unit's Guard helps;
                              // 64: navigators' move ended in the last motion step;
                              // 65: every attack order engages in reach;
                              // 66: armies' resource banks; units' held storage;
                              // 67: projectiles' waiting impact and lifetime end tick;
                              // 68: entities' pending and last transforms; no units' tick position;
                              // 69: the deletion queue; units' kill cleanup due;
                              // 70: the entity walk's order, entities' parked state and last step;
                              //     no collision beam list
                              // 71: which of each army's fakes it sensed at its last recon tick
                              // 72: the beat count and a single step due; no resumed pause serial
                              // 73: no units' crash landing latch
                              // 74: projectiles an engine weapon fired
                              // 75: units' NaturalProducer
                              // 76: no team share option, share banks or resources' overflow
                              // 77: units' last banked production and reclaim for GetEconData
                              // 78: stats triggers' category blueprints
                              // 79: armies' reclaim totals and pending production
                              // 80: whole-tick requests' grants; economy events' ticks left
                              // 81: units' consumption requests' grants and spending
                              // 82: armies' stores and storage as floats
                              // 83: a navigator's spline gear (backing up, Moho's PPS_4-PPS_7)
                              // 84: a unit's MaxSteerForce; a navigator's Moho spline
                              // 85: Moho's entity ids: the registry's id pools
                              // 86: no units' damage shares
                              // 87: a unit's shore crossing (LayerTransitionDuration)
                              // 88: a weapon's NeedPrep
                              // 89: a unit's terrain type (CurrentTerrainType)
                              // 90: a weapon's and its aim controller's AimsStraightOnDisable
                              // 91: a weapon's ReTargetOnMiss: its misses, cooldown, given-up
                              //     targets and held target; a shot's listening weapon
                              // 92: a builder's last seen build fraction (OnBuildProgress)
                              // 93: a projectile's terrain bounces
                              // 94: a projectile's detonate heights set apart from its
                              //     blueprint's, and no burst arming
                              // 95: no entities a projectile was turned away from (it asks
                              //     again every tick)
                              // 96: units' lean into a dive (Moho's CalcRollHack)
                              // 97: aim controllers' reset pose in ticks; weapons' aim reset ticks
                              // 98: a unit's motion state and its fall's tumble, not the
                              //     invented crash's fields
                              // 99: the sim console's variables (NoDamage, AI_RunOpponentAI)
                              // 100: no projectile collision switch apart from its surface and
                              //      entity ones (SetCollision sets both)
                              // 101: brains' BuildStructure reservations
                              // 102: entity ids as keys with their generation; the id pools'
                              //      released serials, those still held, and generations
                              // 103: a patrol leg's task runs and whether it has set out
                              // 104: weapons' Turreted and aim bone; WeaponTerrainBlockageTest
                              // 105: entities' GetPosition tables
                              // 106: a hull's rock: its recoil impulse and tilt, roll damping
                              //      and stability (Unit:RecoilImpulse)
                              // 107: armies' showScore (SetArmyShowScore)
                              // 108: units' motion target (CUnitMotion's mTargetPosition) and
                              //      CalcMoveCommon result; a braking spline's PPS_1 nodes
                              // 109: units' pose locals (each bone's local transform and
                              //      model-space flag)
                              // 110: the sim random's spare FRandGaussian draw
                              // 111: guards' wait before the task they hand out, and
                              //      an engineer's walk up to the factory it guards
                              // 112: the place an engineer walking up to the factory it
                              //      guards reserved
                              // 113: projectiles lose their impacted flag (a shot its
                              //      OnImpact spares flies on)
                              // 114: captures counted in ticks, their mass rate, and a
                              //      unit's count of captors (Moho's CaptorCount)
                              // 115: projectiles' shooters as units, and the target each
                              //      weapon's unit was last listed a shooter of
                              // 116: weapons' and projectiles' IgnoresAlly
                              // 117: an AssistMove's phase (Moho's CUnitAssistMoveTask)
                              // 118: the attack order whose task runs (a unit's attacker
                              //      stops as it ends)
                              // 119: a mobile build's tries at a site units stand on, and
                              //      units' walks off one (step_aside)
                              // 120: a reclaim's wait for its Processing tick
                              // 121: a mobile build's range and turn, looked at once
                              // 122: factory-issued orders, a factory move's settled goal
                              // 123: path navigators' PathFinding and ProblemGettingToGoal
                              // 124: a transport's load till its first tick, and the units
                              //      of its pickup that have called it
                              // 125: a unit's deck and the units it may stand on
                              // 126: an aircraft's goal on the land layer, settled and reserved
                              // 127: an attack's back-off wait and its target's point at its
                              //      last goal; a navigator's goal of cells
                              // 129: where a build arm's reference bone stood in the last pose
                              // 130: fliers' inertia tensors; their angular momentum
                              //      with their mass, as SPhysBody's
                              // 131: an order's place in its queue (Moho's mIndex)
                              // 132: an animator's playhead in seconds, and its signal
                              // 133: an order's walk to its moved target, ended at its
                              //      next step
                              // 134: a guard's unit unfinished as the guard began;
                              //      a repair's inherited enhancement; a guard's silo help
                              // 135: the sim's order ids from a pool (CCommandDB);
                              //      orders' serials
                              // 136: a unit's velocity a tick; TurnRate, TurnFacingRate in degrees
                              // 137: a mobile build's Building state, kept as its site moves
                              // 138: the players' orders not yet deleted; no lost work's beat
                              // 139: weapons' IgnoreIfDisabled
                              // 140: units' per-unit painted-intel cache
                              // 141: animators' overwrite and disable-on-signal modes
                              // 142: aircraft's GroundCollisionOffset
                              // 144: path finders' goal edge fit; armies' pathcaps
                              // 145: which of an aim controller's turns came first, its dead
                              //      or gone target
                              // 147: aim controllers' muzzle facing in the last pose and whose
                              //      target they have; the direction weapons aim in
                              // 149: the units' orders list (stage B) and their staged threads
                              // 151: silos' build stage, segments and segment cost
                              // 152: rotators' and sliders' signals, in Moho's units; sliders'
                              //      acceleration and deceleration
                              // 154: navigators' Thinking or Steering, and a goal set again
                              //      while steering
                              // 156: no units' health quarter
                              // 157: reclaim's time in ticks, its take a tick and the armies'
                              //      reclaimed totals in floats
                              // 158: projectiles' velocity scale (Moho's mCurImpactValue)
                              // 160: a falling aircraft's body orientation, apart from its own
                              // 161: the orders' formations


// Past any game's ids (entities_ is indexed by id: a late game's runs to a
// few million, projectiles included).

// An entity's class, in the stream.
enum class EntityKind : u8 { Entity = 1, Unit, Projectile, Prop, Shield };

template <typename E> void enum8(StateWriter& w, E e) {
    w.u8v(static_cast<u8>(e));
}
template <typename E> E enum8(StateReader& r) {
    return static_cast<E>(r.u8v());
}

void save_spots(StateWriter& w, const std::map<EntityId, std::array<f32, 2>>& spots) {
    w.size(spots.size());
    for (const auto& [id, at] : spots) {
        w.id(id);
        w.f32v(at[0]);
        w.f32v(at[1]);
    }
}

std::map<EntityId, std::array<f32, 2>> load_spots(StateReader& r) {
    std::map<EntityId, std::array<f32, 2>> spots;
    const size_t n = r.size(16);
    for (size_t i = 0; i < n; ++i) {
        const EntityId id = r.id();
        const f32 x = r.f32v();
        spots[id] = {x, r.f32v()};
    }
    return spots;
}

void save_formation(StateWriter& w, const Formation& f) {
    w.str(f.script);
    w.b(f.facing.has_value());
    w.f32v(f.facing.value_or(0.0f));
    w.f32v(f.x);
    w.f32v(f.z);
    w.ids(f.units);
    w.i32v(f.max_size);
    save_spots(w, f.offsets);
    save_spots(w, f.places);
    w.size(f.taken.size());
    for (const Formation::Taken& t : f.taken) {
        w.f32v(t.x);
        w.f32v(t.z);
        w.i32v(t.size);
    }
    w.f32v(f.pace);
}

Formation load_formation(StateReader& r) {
    Formation f;
    f.script = r.str();
    const bool faces = r.b();
    const f32 facing = r.f32v();
    if (faces) {
        f.facing = facing;
    }
    f.x = r.f32v();
    f.z = r.f32v();
    f.units = r.ids();
    f.max_size = r.i32v();
    f.offsets = load_spots(r);
    f.places = load_spots(r);
    f.taken.resize(r.size(12));
    for (Formation::Taken& t : f.taken) {
        t.x = r.f32v();
        t.z = r.f32v();
        t.size = r.i32v();
    }
    f.pace = r.f32v();
    return f;
}

void save_ids(StateWriter& w, const std::vector<u32>& ids) {
    w.size(ids.size());
    for (u32 id : ids) w.u32v(id);
}
std::vector<u32> load_ids(StateReader& r) {
    std::vector<u32> ids(r.size(4));
    for (u32& id : ids) id = r.u32v();
    return ids;
}

void save_id_pool(StateWriter& w, const IdPool& pool) {
    w.u32v(pool.next);
    save_ids(w, std::vector<u32>(pool.released.begin(), pool.released.end()));
    w.size(pool.held.size());
    for (const std::vector<u32>& beat : pool.held) {
        save_ids(w, beat);
    }
}
bool load_id_pool(StateReader& r, IdPool& pool) {
    pool.next = r.u32v();
    const std::vector<u32> released = load_ids(r);
    pool.released = std::set<u32>(released.begin(), released.end());
    pool.held.resize(r.size(4));
    for (std::vector<u32>& beat : pool.held) {
        beat = load_ids(r);
    }
    return !pool.held.empty() && pool.held.size() <= IdPool::kHeldUpdates;
}

// A map keyed by id, in id order (an unordered one sorted first).
template <typename Map, typename Save> void save_by_id(StateWriter& w, const Map& map, Save save) {
    std::vector<EntityId> ids;
    ids.reserve(map.size());
    for (const auto& kv : map) ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    w.size(ids.size());
    for (const EntityId id : ids) {
        w.id(id);
        save(map.at(id));
    }
}

} // namespace

// --------------------------------------------------------- EntityRegistry

void StateIO::save(StateWriter& w, const EntityRegistry& reg) {
    w.tag("REGY");
    // entities_ in order_'s order, each with its class; live_, order_,
    // unit_order_, non_prop_order_, prop_order_, the grids and large_colliders_ follow from them.
    // projectile_pool_: transient chunked memory arena for pooled Projectiles (live state is in
    // entities_).
    // graveyard_ is empty between ticks, removed_slots_ is order_'s own.
    // static_prop_gen_, static_props_cache_, dynamic_prop_ids_, static_prop_tombstones_,
    // prop_checksum_buckets_, prop_checksum_rehashes_, active_recon_armies_:
    // transient WorldSnapshot prop cache, incremental prop checksum buckets, and army count
    // (reset and rebuilt on load).
    // next_seq_ and the slots' seqs only find a slot, so a load numbers the
    // entities afresh in order_'s order.
    std::vector<std::reference_wrapper<const Entity>> live;
    live.reserve(reg.live_count_);
    for (const auto& slot : reg.order_)
        if (slot.entity) live.emplace_back(*slot.entity);
    w.size(live.size());
    for (const Entity& e : live) {
        if (const auto* u = dynamic_cast<const Unit*>(&e)) {
            enum8(w, EntityKind::Unit);
            save(w, *u);
        } else if (const auto* p = dynamic_cast<const Projectile*>(&e)) {
            enum8(w, EntityKind::Projectile);
            save(w, *p);
        } else if (const auto* pr = dynamic_cast<const Prop*>(&e)) {
            enum8(w, EntityKind::Prop);
            save(w, *pr);
        } else if (const auto* s = dynamic_cast<const Shield*>(&e)) {
            enum8(w, EntityKind::Shield);
            save(w, *s);
        } else {
            enum8(w, EntityKind::Entity);
            save(w, e);
        }
    }
    w.size(reg.id_pools_.size());
    for (const auto& [bits, pool] : reg.id_pools_) {
        w.u32v(bits);
        save_id_pool(w, pool);
        save_ids(w, pool.generations);
    }
    w.ids(std::vector<EntityId>(reg.deletion_queue_.begin(), reg.deletion_queue_.end()));
    std::vector<EntityId> walk;
    for (const EntityId id : reg.walk_) {
        if (const Entity* e = reg.find(id); e && e->walk() == Entity::Walk::Stepping) {
            walk.push_back(id);
        }
    }
    w.ids(walk);
    std::vector<EntityId> orders;
    for (size_t i = 0; i < reg.orders_.size(); ++i) {
        if (reg.orders_unit(i)) {
            orders.push_back(reg.orders_[i]);
        }
    }
    w.ids(orders);
    // cells_: each entity's link order (its CellLink), and the count of
    // links made (seq_). The rest is rebuilt: width_, height_, shift_ and
    // last_index_ are the map's; units_, props_ and others_ follow from the
    // entities and their order; units_epoch_ is a transient cache-invalidation
    // epoch; gather_ only tells one gather's finds apart
    w.u64v(reg.cells_.link_count());
    // default_random_, sim_random_: the sim's generator (SimState's); tick_: its tick count;
    // faf_exe_: the host's, as SimState's;
    // walking_, orders_running_: no walk is under way between ticks; unregister_hook_: the
    // sim's; grid_initialized_, grid_width_, grid_height_, prop_grid_width_,
    // prop_grid_height_: the map's; line_colliders_: rebuilt from placed entities on load
}

void StateIO::load(StateReader& r, EntityRegistry& reg, SimState& sim) {
    r.tag("REGY");
    // What the boot made goes, unannounced: nothing of it was ever the
    // saved game's.
    reg.graveyard_.clear();
    reg.entities_.clear();
    reg.live_by_moho_.clear();
    reg.live_.clear();
    reg.live_count_ = 0;
    reg.order_.clear();
    reg.unit_order_.clear();
    reg.non_prop_order_.clear();
    reg.prop_order_.clear();
    reg.static_props_cache_.reset();
    reg.dynamic_prop_ids_.clear();
    reg.static_prop_tombstones_.clear();
    reg.prop_checksum_buckets_.clear();
    reg.bump_static_prop_gen();
    reg.next_seq_ = 1;
    reg.id_pools_.clear();
    reg.removed_slots_ = 0;
    reg.graveyard_.clear();
    reg.deletion_queue_.clear();
    reg.walk_.clear();
    reg.orders_.clear();
    reg.orders_running_ = nullptr;
    reg.large_colliders_.clear();
    for (auto& cell : reg.grid_cells_) cell.clear();
    for (auto& cell : reg.unit_cells_) cell.clear();
    for (auto& cell : reg.prop_cells_) {
        cell.clear();
    }
    reg.cells_.clear();
    if (reg.grid_initialized_) {
        const u32 lw = reg.line_colliders_.initialized()
                           ? reg.line_colliders_.grid_width() * LineColliderGrid::CELL_SIZE
                           : reg.grid_width_ * EntityRegistry::CELL_SIZE;
        const u32 lh = reg.line_colliders_.initialized()
                           ? reg.line_colliders_.grid_height() * LineColliderGrid::CELL_SIZE
                           : reg.grid_height_ * EntityRegistry::CELL_SIZE;
        reg.line_colliders_.init(lw, lh);
    } else {
        reg.line_colliders_.clear();
    }

    const size_t n = r.size(64);
    for (size_t i = 0; i < n && r.ok(); ++i) {
        EntityPtr e;
        switch (enum8<EntityKind>(r)) {
        case EntityKind::Unit: {
            auto u = std::make_unique<Unit>();
            load(r, *u, sim);
            e = EntityPtr(u.release(), EntityDeleter{nullptr});
            break;
        }
        case EntityKind::Projectile: {
            auto p = reg.create_projectile();
            load(r, *p);
            p->set_blueprint_info(sim.projectile_blueprint_info(p->blueprint_id()));
            e = std::move(p);
            break;
        }
        case EntityKind::Prop: {
            auto p = std::make_unique<Prop>();
            load(r, *p);
            if (auto* bones = sim.bone_cache())
                p->set_bone_data(bones->get(p->blueprint_id(), sim.lua_state()));
            read_prop_blueprint(sim.lua_state(), *p);
            e = EntityPtr(p.release(), EntityDeleter{nullptr});
            break;
        }
        case EntityKind::Shield: {
            auto s = std::make_unique<Shield>();
            load(r, *s);
            e = EntityPtr(s.release(), EntityDeleter{nullptr});
            break;
        }
        case EntityKind::Entity: {
            auto plain = std::make_unique<Entity>();
            load(r, *plain);
            e = EntityPtr(plain.release(), EntityDeleter{nullptr});
            break;
        }
        default: return r.fail("an entity of an unknown kind");
        }
        if (!r.ok()) return;
        const EntityId id = e->entity_id();
        if (!id || reg.entities_.contains(id) || reg.live_by_moho_.contains(id.moho())) {
            return r.fail("an entity id twice");
        }
        // As register_entity takes one, at its own id
        e->set_registry(&reg);
        e->set_grid_cell(-1, -1);
        e->set_prop_cell(-1);
        const u64 seq = reg.next_seq_++;
        e->set_registry_seq(seq);
        reg.order_.push_back({id, e.get(), seq});
        if (e->is_unit()) reg.unit_order_.push_back({id, e.get(), seq});
        if (e->is_prop()) {
            reg.prop_order_.push_back({id, e.get(), seq});
            reg.add_prop_checksum_entry(*e);
        } else {
            reg.non_prop_order_.push_back({id, e.get(), seq});
        }
        reg.live_.insert(e.get());
        Entity& placed = *e;
        reg.entities_.insert(id, std::move(e));
        reg.live_by_moho_[id.moho()] = id;
        ++reg.live_count_;
        // As notify_collision_shape_changed, but for the collision cells,
        // which link below, all in their saved order.
        if (placed.shape_reach() > EntityRegistry::COLLIDER_REACH) reg.large_colliders_.insert(id);
        if (reg.grid_initialized_) {
            i32 cx = 0, cz = 0;
            reg.world_to_cell(placed.position().x, placed.position().z, cx, cz);
            reg.grid_insert(placed, cx, cz);
            placed.set_grid_cell(cx, cz);
            if (placed.is_prop()) {
                reg.prop_cell_update(placed);
            } else {
                reg.line_colliders_.add_or_update(placed);
            }
        }
    }
    const size_t pools = r.size(8);
    for (size_t i = 0; i < pools && r.ok(); ++i) {
        EntityRegistry::EntityIdPool& pool = reg.id_pools_[r.u32v()];
        if (!load_id_pool(r, pool)) {
            return r.fail("an id pool's held serials");
        }
        pool.generations = load_ids(r);
    }
    const std::vector<EntityId> queued = r.ids();
    reg.deletion_queue_.assign(queued.begin(), queued.end());
    reg.walk_ = r.ids();
    reg.orders_ = r.ids();
    for (size_t i = 0; i < reg.orders_.size(); ++i) {
        Entity* e = reg.find(reg.orders_[i]);
        if (!e || !e->is_unit()) {
            return r.fail("the units' orders list");
        }
        static_cast<Unit*>(e)->set_orders_at(static_cast<u32>(i));
    }
    const u64 links = r.u64v();
    if (!r.ok()) return;
    std::vector<Entity*> linked;
    for (const auto& slot : reg.order_)
        if (slot.entity && slot.entity->cell_link().seq != 0) linked.push_back(slot.entity);
    reg.cells_.restore(std::move(linked), links);
}

// ------------------------------------------------------------ SimState

void StateIO::save(StateWriter& w, const SimState& sim) {
    w.tag("SIMS");
    // L_: the host's; seed_: the setup's (and the recording's)
    w.u64v(sim.sim_random_.state());
    w.u64v(sim.seed_);
    save(w, sim.entity_registry_);
    // bounded_props_: made again from the props, in id order, as Moho's load
    save(w, sim.thread_manager_);
    // blueprint_store_: the host's; projectile_info_: a cache; followed_, follow_destroy_epoch_:
    // the entity walk's own transient follow state (cleared on load)
    w.ids(sim.ferry_beacons_);
    // checksum_trace_header_: the host's; beat_checksum_, beat_checksum_beat_,
    // beat_checksum_valid_: a memo
    w.size(sim.source_armies_.size());
    for (const auto& [source, army] : sim.source_armies_) {
        w.u32v(source);
        w.i32v(army);
    }
    w.b(sim.command_sources_known_);
    w.size(sim.army_sources_.size());
    for (const auto& [army, sources] : sim.army_sources_) {
        w.i32v(army);
        w.size(sources.size());
        for (const u32 source : sources) w.u32v(source);
    }
    // current_command_source_: none between ticks
    w.b(sim.cheats_enabled_);
    w.i32v(sim.paused_by_);
    w.u32v(sim.pause_serial_);
    w.b(sim.single_step_);
    w.size(sim.pause_timeouts_.size());
    for (const auto& [client, left] : sim.pause_timeouts_) {
        w.u32v(client);
        w.i32v(left);
    }
    const std::vector<map::Flattening> none;
    const auto& flattenings = sim.terrain_ ? sim.terrain_->flattenings() : none;
    w.size(flattenings.size());
    for (const map::Flattening& f : flattenings) {
        w.i32v(f.x0);
        w.i32v(f.z0);
        w.i32v(f.x1);
        w.i32v(f.z1);
        w.f32v(f.elevation);
    }
    // pause_holds_, issuing_source_: the host's; terrain_: the map's; pathfinding_grid_ and
    // pathfinder_: the map's, with occupied_footprints_ marked
    save_by_id(w, sim.occupied_footprints_, [&](const SimState::Footprint& f) {
        w.f32v(f.x);
        w.f32v(f.z);
        w.f32v(f.size_x);
        w.f32v(f.size_z);
    });
    // occupancy_: made again from what stands on it; prepare_move_cache_: transient cache cleared
    // on load
    save_by_id(w, sim.ground_occupants_, [&](const GroundOccupant& g) {
        w.u8v(g.caps);
        w.size(g.rects.size());
        for (const OccupancyRect& r : g.rects) {
            w.i32v(r.x0);
            w.i32v(r.z0);
            w.i32v(r.x1);
            w.i32v(r.z1);
        }
    });
    // stored_to_destroy_: empty between ticks
    // The intel each entity has painted, where it painted it: the grids are
    // made again from it on a load (intel_grids_), as Moho's are.
    save_by_id(w, sim.painted_intel_, [&](const PaintedIntel& p) {
        w.i32v(p.army);
        for (const IntelHandle& h : p.handles) {
            w.u32v(h.radius);
            w.b(h.enabled);
            w.vec3(h.pos);
            w.u32v(h.last_tick);
        }
        w.vec3(p.last_pos);
        w.b(p.moved);
        w.u32v(p.pass);
    });
    w.u32v(sim.intel_pass_);
    // sound_manager_, beat_observer_, checksum_trace_, entity_trace_,
    // rng_trace_, rng_trace_from_, rng_trace_to_, rng_trace_draws_,
    // entity_trace_from_, entity_trace_to_, steer_log_, faf_exe_, run_opponent_ai_: the host's;
    // nav_personal_pos_max_distance_: no save holds FAF's exe global, which
    // its OnPostLoad sets again;
    // bone_cache_, anim_cache_: caches; debug_canvas_, debug_lines_: the scripts' debug
    // drawing, which no save holds (Moho's canvases aren't saved either)
    // sync_army_: whose stats each beat's Sync carries, a debug window's (Moho's mSyncArmy isn't
    // saved)
    // print_lines_: the beat's console lines, which its sync takes (Moho's mPrintField isn't saved)
    // xml_army_stats_requested_: SubmitXMLArmyStats's request, which the beat's sync takes
    // (Moho's mRequestXMLArmyStatsSubmit isn't saved)
    // debug_selection_: the local UI's selection, each peer's own (Moho's mSyncFilter.maskB
    // isn't saved)
    {
        std::vector<std::string> armor;
        armor.reserve(sim.armor_def_.table_.size());
        for (const auto& kv : sim.armor_def_.table_) armor.push_back(kv.first);
        std::sort(armor.begin(), armor.end());
        w.size(armor.size());
        for (const auto& type : armor) {
            w.str(type);
            const auto& row = sim.armor_def_.table_.at(type);
            std::vector<std::pair<std::string, f32>> sorted(row.begin(), row.end());
            std::sort(sorted.begin(), sorted.end());
            w.size(sorted.size());
            for (const auto& [damage, mult] : sorted) {
                w.str(damage);
                w.f32v(mult);
            }
        }
    }
    save(w, sim.effect_registry_);
    save(w, sim.economy_events_);
    w.size(sim.armies_.size());
    for (const auto& a : sim.armies_) save(w, *a, sim);
    w.u32v(sim.tick_count_);
    w.u32v(sim.beat_count_);
    // game_time_: tick_count_'s
    // post_loads_run_: the host's count of post-loads, not game state
    // stepping_events_: the economy events the entity walk steps, within it
    // save_request_: a save asked for this tick, taken before the next
    // ticking_elsewhere_: the host's, whose thread runs the tick

    save(w, sim.command_scheduler_);
    w.u32v(sim.command_delay_);
    // local_command_sink_, local_callback_sink_, human_input_active_: the
    // host's; recorded_replay_, recording_, playback_, resume_beat_,
    // loaded_from_save_: the host's too (a load adopts the saved game's
    // history: adopt_history)
    w.size(sim.temp_visions_.size());
    for (const auto& v : sim.temp_visions_) {
        w.u32v(v.army);
        w.f32v(v.x);
        w.f32v(v.z);
        w.f32v(v.radius);
        w.i32v(v.remaining_ticks);
        w.b(v.painted);
    }
    w.size(sim.entity_intel_.size());
    for (const auto& [id, intel] : sim.entity_intel_) {
        w.id(id);
        w.i32v(intel.army);
        w.size(intel.sources.size());
        for (const auto& [type, src] : intel.sources) {
            w.str(type);
            w.f32v(src.radius);
            w.b(src.enabled);
        }
    }
    save_id_pool(w, sim.sim_command_ids_);
    save_ids(w, std::vector<u32>(sim.sim_commands_.begin(), sim.sim_commands_.end()));
    save_ids(w, std::vector<u32>(sim.player_commands_.begin(), sim.player_commands_.end()));
    w.size(sim.formations_.size());
    for (const auto& [command, formation] : sim.formations_) {
        w.u32v(command);
        save_formation(w, formation);
    }
    w.u32v(sim.next_command_serial_);
    w.u32v(sim.player_commands_issued_);
    w.b(sim.game_ended_);
    w.b(sim.script_victory_);
    w.str(sim.victory_condition_);
    enum8(w, sim.victory_mode_);
    w.str(sim.share_condition_);
    enum8(w, sim.share_mode_);
    enum8(w, sim.fog_mode_);
    w.f32v(sim.no_rush_seconds_);
    w.f32v(sim.no_rush_radius_);
    w.b(sim.con_vars_.no_damage);
    w.b(sim.con_vars_.run_opponent_ai);
    w.b(sim.con_vars_.weapon_terrain_blockage_test);
    // camera_shake_events_, camera_follow_events_, death_events_,
    // intel_flush_events_, sound_requests_: the renderer's and the audio's,
    // emptied each tick
    w.size(sim.resource_deposits_.size());
    for (const ResourceDeposit& d : sim.resource_deposits_) {
        w.f32v(d.x);
        w.f32v(d.y);
        w.f32v(d.z);
        w.f32v(d.size);
        enum8(w, d.type);
    }
    // build_ghost_bp_, build_ghost_foot_x_, build_ghost_foot_z_: the UI's
    w.f32v(sim.playable_x0_);
    w.f32v(sim.playable_z0_);
    w.f32v(sim.playable_x1_);
    w.f32v(sim.playable_z1_);
    w.b(sim.has_playable_rect_);
    // placement_rules_: a cache; s_sim_generation_: the process's;
    // destroying_, target_world_epoch_, proj_world_epoch_, intel_world_epoch_,
    // order_work_epoch_, repair_epoch_, occupancy_epoch_, unit_step_world_epoch_,
    // terrain_epoch_, shield_entities_, shield_entities_dirty_, raised_platform_boxes_,
    // raised_platform_cells_,
    // raised_platform_grid_w_, raised_platform_grid_h_, raised_platform_cached_count_,
    // raised_platforms_grid_dirty_, units_by_army_dirty_, units_by_army_cache_,
    // force_serial_weapons_, force_serial_orders_, force_serial_projectiles_,
    // force_serial_recon_, force_serial_units_, path_speculator_, effect_detached_full_scan_,
    // pending_command_checks_, prev_rally_held_, command_gc_full_scan_:
    // transient caches/epochs/test-knobs.
    save_by_id(w, sim.prev_entity_vis_, [&](const auto& snaps) {
        for (const SimState::EntityVisSnapshot& s : snaps) {
            w.b(s.vision);
            w.b(s.radar);
            w.b(s.sonar);
            w.b(s.omni);
        }
    });
    save_by_id(w, sim.los_ever_, [&](u32 bits) { w.u32v(bits); });
    w.size(sim.jam_offsets_.size()); // an ordered map: its own order
    for (const auto& [key, offsets] : sim.jam_offsets_) {
        w.u64v(key);
        w.size(offsets.size());
        for (const Vector3& o : offsets) w.vec3(o);
        const auto known = sim.jam_known_.find(key);
        w.u64v(known == sim.jam_known_.end() ? 0 : known->second);
        const auto sensed = sim.jam_sensed_.find(key);
        w.u64v(sensed == sim.jam_sensed_.end() ? 0 : sensed->second);
    }
    save_by_id(w, sim.blip_cache_, [&](const auto& snaps) {
        for (const BlipSnapshot& s : snaps) {
            w.vec3(s.last_known_position);
            w.str(s.blueprint_id);
            w.i32v(s.entity_army);
            w.b(s.entity_dead);
        }
    });
    w.size(sim.blip_objects_.size());
    for (const EntityId id : sim.blip_objects_) {
        w.id(id);
    }
    const SimRandom& rng = sim.sim_random_;
    w.u8v(static_cast<u8>((sim.moho_pathing_ ? 1 : 0) | (rng.mt_ ? 2 : 0)));
    if (rng.mt_) {
        w.u32v(rng.mt_seed_);
        w.u64v(rng.mt_drawn_);
    }
    w.f32v(rng.gaussian_);
    w.b(rng.has_gaussian_);
    save_path_maps(w, sim);
}

void StateIO::load(StateReader& r, SimState& sim) {
    r.tag("SIMS");
    sim.sim_random_.state_ = r.u64v();
    sim.seed_ = r.u64v();
    sim.projectile_info_.clear(); // (the projectiles fill it again as they load)
    clear_projectile_physics_cache();
    sim.prepare_move_cache_.clear();
    load(r, sim.entity_registry_, sim);
    sim.follow_destroy_epoch_ = 0;
    sim.bounded_props_.clear();
    sim.entity_registry_.for_each([&](Entity& e) {
        if (!e.is_prop()) {
            return;
        }
        auto& prop = static_cast<Prop&>(e);
        if (prop.bounded_handle != -1) {
            prop.bounded_handle =
                sim.bounded_props_.insert(prop.bounded_priority, prop.bounded_tick, &prop);
        }
    });
    load(r, sim.thread_manager_);
    sim.ferry_beacons_ = r.ids();
    sim.beat_checksum_valid_ = false;
    sim.source_armies_.clear();
    const size_t sources = r.size(8);
    for (size_t i = 0; i < sources; ++i) {
        const u32 source = r.u32v();
        sim.source_armies_[source] = r.i32v();
    }
    sim.command_sources_known_ = r.b();
    sim.army_sources_.clear();
    const size_t source_armies = r.size(8);
    for (size_t i = 0; i < source_armies; ++i) {
        std::set<u32>& set = sim.army_sources_[r.i32v()];
        const size_t count = r.size(4);
        for (size_t j = 0; j < count; ++j) set.insert(r.u32v());
    }
    sim.cheats_enabled_ = r.b();
    sim.paused_by_ = r.i32v();
    sim.pause_serial_ = r.u32v();
    sim.single_step_ = r.b();
    sim.pause_timeouts_.clear();
    const size_t timeouts = r.size(8);
    for (size_t i = 0; i < timeouts; ++i) {
        const u32 client = r.u32v();
        sim.pause_timeouts_[client] = r.i32v();
    }
    std::vector<map::Flattening> flattenings(r.size(20));
    for (map::Flattening& f : flattenings) {
        f.x0 = r.i32v();
        f.z0 = r.i32v();
        f.x1 = r.i32v();
        f.z1 = r.i32v();
        f.elevation = r.f32v();
    }
    if (sim.terrain_) {
        sim.terrain_->set_flattenings(std::move(flattenings));
        // The boot's ground and the saved game's differ anywhere: the default
        // pathing's cells are all classed afresh, the structures marked on
        // them kept (and then swapped for the saved game's, below).
        if (sim.pathfinding_grid_) {
            const map::Heightmap& hm = sim.terrain_->heightmap();
            sim.pathfinding_grid_->refresh_terrain(hm, 0, 0, static_cast<i32>(hm.grid_width()),
                                                   static_cast<i32>(hm.grid_height()));
        }
    }
    // The boot's structures come off the pathfinding grid, the saved
    // game's go on.
    if (sim.pathfinding_grid_)
        for (const auto& [id, f] : sim.occupied_footprints_)
            sim.pathfinding_grid_->clear_obstacle(f.x, f.z, f.size_x, f.size_z);
    sim.occupied_footprints_.clear();
    const size_t footprints = r.size(24);
    for (size_t i = 0; i < footprints; ++i) {
        const EntityId id = r.id();
        SimState::Footprint f{};
        f.x = r.f32v();
        f.z = r.f32v();
        f.size_x = r.f32v();
        f.size_z = r.f32v();
        sim.occupied_footprints_.emplace(id, f);
        if (sim.pathfinding_grid_)
            sim.pathfinding_grid_->mark_obstacle(f.x, f.z, f.size_x, f.size_z);
    }
    // The occupation grid: the boot's claims go, the saved game's come.
    sim.occupancy_ = sim.terrain_
                         ? OccupancyGrid(sim.terrain_->map_width(), sim.terrain_->map_height())
                         : OccupancyGrid();
    sim.ground_occupants_.clear();
    const size_t occupants = r.size(13);
    for (size_t i = 0; i < occupants; ++i) {
        const EntityId id = r.id();
        GroundOccupant g;
        g.caps = r.u8v();
        g.rects.resize(r.size(16));
        for (OccupancyRect& c : g.rects) {
            c.x0 = r.i32v();
            c.z0 = r.i32v();
            c.x1 = r.i32v();
            c.z1 = r.i32v();
        }
        sim.occupy_ground(id, std::move(g));
    }
    // The places aircraft reserved to land on, and orders to walk to, from the
    // units.
    sim.entity_registry_.for_each_unit([&](Entity& e) {
        const auto& u = static_cast<Unit&>(e);
        for (const OccupancyRect& rr :
             {u.idle_landing().reserved, u.order_reservation().reserved}) {
            if (rr.x1 > rr.x0 && rr.z1 > rr.z0) {
                sim.occupancy_.reserve(rr, true);
            }
        }
        if (u.reserves_skirt()) {
            sim.occupancy_.reserve(u.skirt_cells(), true);
        }
    });
    // path_tables_ is derived (roadmap item 4c): made again over the loaded
    // grid, every cluster dirty. No search reads them yet; when one does,
    // each map's dirty bits and scan cursor are game state (see
    // docs/plans/2026-10-07-per-class-pathing-design.md, 4c-2).
    sim.reset_path_tables();
    // ai_personality_ is derived: /lua/aipersonality.lua's row, which the
    // restored Lua state holds, read again as a brain's is next asked for.
    sim.ai_personality_.reset();
    if (sim.pathfinding_grid_)
        sim.pathfinder_ = std::make_unique<map::Pathfinder>(*sim.pathfinding_grid_);
    sim.stored_to_destroy_.clear();
    sim.painted_intel_.clear();
    const size_t painted = r.size(8 + 4 + kIntelSources * 21 + 17);
    for (size_t i = 0; i < painted && r.ok(); ++i) {
        PaintedIntel& p = sim.painted_intel_[r.id()];
        p.army = r.i32v();
        for (IntelHandle& h : p.handles) {
            h.radius = r.u32v();
            h.enabled = r.b();
            h.pos = r.vec3();
            h.last_tick = r.u32v();
        }
        p.last_pos = r.vec3();
        p.moved = r.b();
        p.pass = r.u32v();
    }
    sim.intel_pass_ = r.u32v();
    sim.armor_def_.table_.clear();
    const size_t armor = r.size(8);
    for (size_t i = 0; i < armor && r.ok(); ++i) {
        auto& row = sim.armor_def_.table_[r.str()];
        const size_t damages = r.size(8);
        for (size_t k = 0; k < damages; ++k) {
            std::string damage = r.str();
            row[damage] = r.f32v();
        }
    }
    load(r, sim.effect_registry_);
    // unsettled_decals_: every decal restored, in the order it was made
    // (the settled ones drop out on the next look).
    sim.unsettled_decals_.clear();
    for (const auto& fx : sim.effect_registry_.all())
        if (fx && !fx->destroyed() && fx->decal()) sim.unsettled_decals_.push_back(fx->id());
    load(r, sim.economy_events_);
    if (r.size(64) != sim.armies_.size()) return r.fail("another count of armies");
    for (auto& a : sim.armies_) {
        load(r, *a, sim);
        // ArmyBrain transient epoch bindings & cached stat pointers (alliance_epoch_ptr_,
        // target_world_epoch_ptr_, proj_world_epoch_ptr_, intel_world_epoch_ptr_,
        // cached_stats_, cached_stats_valid_; SimState::alliance_epoch_;
        // InfluenceMap::structure_entries_, InfluenceMap::structures_dirty_).
        a->bind_alliance_epochs(&sim.alliance_epoch_, &sim.target_world_epoch_,
                                &sim.proj_world_epoch_, &sim.intel_world_epoch_);
        a->invalidate_cached_stats();
        if (InfluenceMap* infl = a->influence_map()) infl->invalidate_structure_entries();
    }
    sim.tick_count_ = r.u32v();
    sim.beat_count_ = r.u32v();
    sim.game_time_ = sim.tick_count_ * SimState::SECONDS_PER_TICK;
    load(r, sim.command_scheduler_);
    sim.command_delay_ = r.u32v();
    sim.temp_visions_.resize(r.size(21));
    for (auto& v : sim.temp_visions_) {
        v.army = r.u32v();
        v.x = r.f32v();
        v.z = r.f32v();
        v.radius = r.f32v();
        v.remaining_ticks = r.i32v();
        v.painted = r.b();
    }
    sim.entity_intel_.clear();
    const size_t intel = r.size(16);
    for (size_t i = 0; i < intel && r.ok(); ++i) {
        auto& e = sim.entity_intel_[r.id()];
        e.army = r.i32v();
        const size_t n = r.size(9);
        for (size_t k = 0; k < n; ++k) {
            auto& src = e.sources[r.str()];
            src.radius = r.f32v();
            src.enabled = r.b();
        }
        // Transient sync_intel() caches (dirty, cached_wanted, painted_hint) stay
        // default-initialized and are rebuilt lazily on the next sync_intel() pass.
    }
    if (!load_id_pool(r, sim.sim_command_ids_)) {
        return r.fail("the sim's order id pool");
    }
    const std::vector<u32> held = load_ids(r);
    sim.sim_commands_ = std::set<u32>(held.begin(), held.end());
    const std::vector<u32> players = load_ids(r);
    sim.player_commands_ = std::set<u32>(players.begin(), players.end());
    sim.pending_command_checks_.clear();
    sim.prev_rally_held_.clear();
    sim.command_gc_full_scan_ = true;
    sim.formations_.clear();
    const size_t formations = r.size(45);
    for (size_t i = 0; i < formations; ++i) {
        const u32 command = r.u32v();
        sim.formations_[command] = load_formation(r);
    }
    sim.next_command_serial_ = r.u32v();
    sim.player_commands_issued_ = r.u32v();
    sim.game_ended_ = r.b();
    sim.game_over_ = sim.game_ended_;
    sim.script_victory_ = r.b();
    sim.victory_condition_ = r.str();
    sim.victory_mode_ = enum8<VictoryMode>(r);
    sim.share_condition_ = r.str();
    sim.share_mode_ = enum8<ShareMode>(r);
    sim.fog_mode_ = enum8<FogMode>(r);
    sim.no_rush_seconds_ = r.f32v();
    sim.no_rush_radius_ = r.f32v();
    sim.con_vars_.no_damage = r.b();
    sim.con_vars_.run_opponent_ai = r.b();
    sim.con_vars_.weapon_terrain_blockage_test = r.b();
    sim.camera_shake_events_.clear();
    sim.camera_follow_events_.clear();
    sim.death_events_.clear();
    sim.intel_flush_events_.clear();
    sim.sound_requests_.clear();
    sim.resource_deposits_.resize(r.size(17));
    for (ResourceDeposit& d : sim.resource_deposits_) {
        d.x = r.f32v();
        d.y = r.f32v();
        d.z = r.f32v();
        d.size = r.f32v();
        d.type = enum8<ResourceDeposit::Type>(r);
    }
    sim.playable_x0_ = r.f32v();
    sim.playable_z0_ = r.f32v();
    sim.playable_x1_ = r.f32v();
    sim.playable_z1_ = r.f32v();
    sim.has_playable_rect_ = r.b();
    sim.placement_rules_.clear();
    sim.prev_entity_vis_.clear();
    const size_t vis = r.size(8 + 4 * SimState::MAX_VIS_ARMIES);
    for (size_t i = 0; i < vis && r.ok(); ++i) {
        auto& snaps = sim.prev_entity_vis_[r.id()];
        for (SimState::EntityVisSnapshot& s : snaps) {
            s.vision = r.b();
            s.radar = r.b();
            s.sonar = r.b();
            s.omni = r.b();
        }
    }
    sim.los_ever_.clear();
    const size_t los = r.size(12);
    for (size_t i = 0; i < los; ++i) {
        const EntityId id = r.id();
        sim.los_ever_[id] = r.u32v();
    }
    sim.jam_offsets_.clear();
    sim.jam_known_.clear();
    sim.jam_sensed_.clear();
    const size_t jammed = r.size(28);
    for (size_t i = 0; i < jammed && r.ok(); ++i) {
        const u64 key = r.u64v();
        auto& offsets = sim.jam_offsets_[key];
        offsets.resize(r.size(12));
        for (Vector3& o : offsets) o = r.vec3();
        if (const u64 known = r.u64v(); known != 0) sim.jam_known_[key] = known;
        if (const u64 sensed = r.u64v(); sensed != 0) {
            sim.jam_sensed_[key] = sensed;
        }
    }
    sim.blip_cache_.clear();
    const size_t blips = r.size(8 + 21 * SimState::MAX_VIS_ARMIES);
    for (size_t i = 0; i < blips && r.ok(); ++i) {
        auto& snaps = sim.blip_cache_[r.id()];
        for (BlipSnapshot& s : snaps) {
            s.last_known_position = r.vec3();
            s.blueprint_id = r.str();
            s.entity_army = r.i32v();
            s.entity_dead = r.b();
        }
    }
    sim.blip_objects_.clear();
    const size_t blip_objects = r.size(8);
    for (size_t i = 0; i < blip_objects; ++i) {
        sim.blip_objects_.insert(r.id());
    }
    // The grids, from what is painted (the fog of war, the armies and the
    // painted intel all loaded by now)
    sim.intel_grids_.reset();
    sim.build_intel_grids();
    const u8 switches = r.u8v();
    sim.moho_pathing_ = (switches & 1) != 0;
    SimRandom& rng = sim.sim_random_;
    rng.mt_ = (switches & 2) != 0;
    if (rng.mt_) {
        rng.mt_seed(r.u32v());
        rng.mt_drawn_ = r.u64v();
        rng.mt_engine_->discard(rng.mt_drawn_);
    }
    rng.gaussian_ = r.f32v();
    rng.has_gaussian_ = r.b();
    load_path_maps(r, sim);
    sim.path_speculator_.reset();
    sim.effect_detached_full_scan_ = true;
    sim.entity_registry_.set_active_recon_armies(static_cast<u32>(sim.armies_.size()));
}

// ------------------------------------------------------------- Snapshot

std::vector<u8> save_sim_state(const SimState& sim) {
    std::vector<u8> out;
    StateWriter w(out);
    w.raw(kMagic, sizeof kMagic);
    w.u32v(kVersion);
    StateIO::save(w, sim);
    w.tag("END.");
    return out;
}

std::string load_sim_state(SimState& sim, const std::vector<u8>& bytes) {
    StateReader r(bytes);
    char magic[sizeof kMagic] = {};
    r.raw(magic, sizeof magic);
    if (!r.ok() || std::memcmp(magic, kMagic, sizeof kMagic) != 0) return "not a sim snapshot";
    if (r.u32v() != kVersion) return "a sim snapshot of another version";
    StateIO::load(r, sim);
    r.tag("END.");
    if (r.ok() && !r.at_end()) r.fail("bytes after the snapshot");
    return r.ok() ? std::string() : r.error();
}

} // namespace osc::sim
