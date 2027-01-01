#include "sim/weapon.hpp"
#include "sim/flight_math.hpp"
#include "sim/projectile_script.hpp"
#include "core/dmath.hpp"
#include "core/test_status.hpp"
#include "map/terrain.hpp"
#include "sim/air_combat.hpp"
#include "sim/bone_data.hpp"
#include "sim/collision.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::sim {

namespace {

constexpr f32 kGravity = Projectile::GRAVITY;
constexpr f32 kPi = 3.14159265358979f;

struct LiveWeaponRegistry {
    std::mutex mutex;
    std::unordered_set<const void*> ptrs;
};

LiveWeaponRegistry& live_weapons() {
    static LiveWeaponRegistry reg;
    return reg;
}

void register_live_weapon(const void* p) {
    auto& reg = live_weapons();
    const std::lock_guard<std::mutex> lock(reg.mutex);
    reg.ptrs.insert(p);
}

void unregister_live_weapon(const void* p) {
    auto& reg = live_weapons();
    const std::lock_guard<std::mutex> lock(reg.mutex);
    reg.ptrs.erase(p);
}

// Moho's PredictInterceptPointConstantSpeed. Retail takes the lead term as
// |v| d sin(pi/2 - cos), not |v| d cos; kept as retail has it.
Vector3 intercept_at_speed(const Vector3& at, const Vector3& v, f32 speed, const Vector3& muzzle) {
    const f32 v_len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (v_len < 0.001f) {
        return at;
    }
    const Vector3 d{muzzle.x - at.x, muzzle.y - at.y, muzzle.z - at.z};
    const f32 dist = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (dist * dist < 0.0001f) {
        return at;
    }
    const f32 cos_angle =
        (v.x / v_len) * (d.x / dist) + (v.y / v_len) * (d.y / dist) + (v.z / v_len) * (d.z / dist);
    const f32 speed_delta = v_len * v_len - speed * speed;
    if (speed_delta * speed_delta < 0.0001f) {
        return at;
    }
    const f32 a = kPi * 0.5f - cos_angle;
    const f32 a2 = a * a;
    const f32 term = ((a2 * 0.00761f - 0.16605f) * a2 + 1.0f) * a * dist * v_len;
    const f32 disc = term * term - speed_delta * dist * dist;
    if (disc < 0.0f) {
        return at;
    }
    const f32 time = (term - std::sqrt(disc)) / speed_delta;
    return {at.x + v.x * time, at.y + v.y * time, at.z + v.z * time};
}

// Moho's PredictInterceptPointFromForwardVelocity.
Vector3 intercept_across(const Vector3& at, const Vector3& v, f32 across, const Vector3& muzzle) {
    if (across <= 0.001f) {
        return at;
    }
    const f32 inv = 1.0f / across;
    const auto time_to = [&](f32 x, f32 z) {
        return std::sqrt((muzzle.x - x) * (muzzle.x - x) + (muzzle.z - z) * (muzzle.z - z)) * inv;
    };
    f32 time = time_to(at.x, at.z);
    for (int i = 0; i < 10; ++i) {
        const f32 previous = time;
        time = time_to(at.x + v.x * time, at.z + v.z * time);
        if (std::fabs(time - previous) <= 0.1f) {
            break;
        }
    }
    return {at.x + v.x * time, at.y + v.y * time, at.z + v.z * time};
}

i32 find_muzzle_bone(const Unit& owner, const std::string& name) {
    if (name.empty() || !owner.bone_data()) {
        return -1;
    }
    return owner.bone_data()->find_bone(name);
}

Vector3 owner_facing(const Unit& owner) {
    return quat_rotate(owner.pending_orientation(), Vector3{0.0f, 0.0f, 1.0f});
}

/// A sim's ticks count from 1.
bool has_stepped(const Entity& e) {
    const EntityRegistry* registry = e.registry();
    return registry && e.stepped_tick() != 0 && e.stepped_tick() == registry->tick();
}

/// Moho's GetVelocity, a tick's.
Vector3 velocity_now(const Entity& e) {
    if (e.is_unit()) {
        const auto& unit = static_cast<const Unit&>(e);
        return has_stepped(e) ? unit.step_velocity() : unit.tick_velocity();
    }
    const Vector3& p = e.position();
    const Vector3& was = e.last_position();
    return {p.x - was.x, p.y - was.y, p.z - was.z};
}

Vector3 after_step(const Unit& owner, const Vector3& muzzle) {
    if (!owner.is_mobile()) {
        return muzzle;
    }
    const Vector3 v = velocity_now(owner);
    return {muzzle.x + v.x, muzzle.y + v.y, muzzle.z + v.z};
}

f32 flat_distance(const Vector3& a, const Vector3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z));
}

bool is_gone(const Entity& target) {
    return target.destroyed() || (target.is_unit() && static_cast<const Unit&>(target).is_dying());
}

bool has_omni_detection(const Unit& owner, const Entity& target, const SimState* sim) {
    if (!sim || owner.army() < 0) return false;
    if (target.is_unit()) {
        return sim->has_omni_intel(static_cast<const Unit&>(target),
                                   static_cast<u32>(owner.army()));
    }
    return sim->recon_flags(target.entity_id(), static_cast<u32>(owner.army())).omni;
}

bool is_weapon_targetable(const Unit& owner, const Entity& target, const SimState* sim) {
    if (!target.is_unit()) return true;
    const auto* target_unit = static_cast<const Unit*>(&target);
    if (target_unit->is_cloaked() && !has_omni_detection(owner, target, sim)) {
        return false;
    }
    return true;
}

/// Whether `owner`'s army knows `target` (SimState::weapons_know): a unit
/// it senses, or a structure it has seen, and in its No Rush zone while
/// that runs (Moho's UpdateBlipsInRange). A projectile is a weapon's to see.
bool known_to_army(const Unit& owner, const Entity& target, const SimState* sim) {
    if (!sim || !target.is_unit() || owner.army() < 0) return true;
    return sim->weapons_know(static_cast<const Unit&>(target), static_cast<u32>(owner.army())) &&
           !sim->outside_no_rush(owner.army(), target.position());
}

bool is_underwater(UnitLayer layer) {
    return layer == UnitLayer::Sub || layer == UnitLayer::Seabed;
}

/// The water's surface, as Moho's target points compare to it: -10000 on a
/// map without water (or with no terrain).
f32 water_surface(const SimState* sim) {
    const map::Terrain* terrain = sim ? sim->terrain() : nullptr;
    return terrain && terrain->has_water() ? terrain->water_elevation() : -10000.0f;
}

/// The categories a non-unit target answers to (a projectile's; units use `category_bits()`).
const std::unordered_set<std::string>& target_categories(const Entity& target) {
    static const std::unordered_set<std::string> kNone;
    if (target.is_projectile()) return static_cast<const Projectile&>(target).categories();
    return kNone;
}

bool ground_meets(const map::Heightmap& ground, const Vector3& from, const Vector3& to) {
    const f32 dx = to.x - from.x;
    const f32 dy = to.y - from.y;
    const f32 dz = to.z - from.z;
    const auto hit = ground.intersect(map::segment(from.x, from.y, from.z, to.x, to.y, to.z));
    return hit && std::sqrt((dz * dz + dy * dy) + dx * dx) >= hit->distance;
}

/// Moho's AI_TestForTerrainBlockage.
bool ground_hides(const Unit& owner, const Vector3& target, Weapon::Arc arc,
                  const map::Heightmap& ground) {
    if (owner.on_air_layer()) {
        return false;
    }
    Vector3 top = owner.position();
    top.y += owner.size_z() * 2.0f;
    Vector3 at = target;
    at.y += 0.25f;
    if (arc == Weapon::Arc::None) {
        return ground_meets(ground, top, at);
    }
    const Vector3 quarter{(at.x - top.x) * 0.25f, (at.y - top.y) * 0.25f, (at.z - top.z) * 0.25f};
    const f32 quarter_distance =
        std::sqrt(quarter.z * quarter.z + quarter.y * quarter.y + quarter.x * quarter.x);
    const f32 scale = arc == Weapon::Arc::Low ? 0.5f : 2.0f;
    Vector3 from = top;
    for (const f32 rise : {0.707f, 0.293f, -0.293f, -0.707f}) {
        const Vector3 to{from.x + quarter.x, rise * quarter_distance * scale + (from.y + quarter.y),
                         from.z + quarter.z};
        if (ground_meets(ground, from, to)) {
            return true;
        }
        from = to;
    }
    return false;
}

/// The units shooting at `proj` (Moho's GetNumShooters), its list first pruned of those dead or
/// gone (Moho's ProcessEntitiesShootingAtMe, on its tick).
size_t shooter_count(Projectile& proj, const EntityRegistry& registry) {
    auto& shooters = proj.shooters;
    shooters.erase(std::remove_if(shooters.begin(), shooters.end(),
                                  [&](EntityId id) {
                                      const Entity* e = registry.find(id);
                                      return !e || e->destroyed() ||
                                             (e->is_unit() &&
                                              static_cast<const Unit*>(e)->is_dying());
                                  }),
                   shooters.end());
    return shooters.size();
}

/// Read-only count of live shooters for parallel speculation; sets `had_dead` when pruning would
/// remove any entry so serial commit can perform the exact `proj.shooters` mutation.
size_t shooter_count_ro(const Projectile& proj, const EntityRegistry& registry, bool& had_dead) {
    size_t live = 0;
    for (EntityId id : proj.shooters) {
        const Entity* e = registry.find(id);
        if (!e || e->destroyed() || (e->is_unit() && static_cast<const Unit*>(e)->is_dying())) {
            had_dead = true;
        } else {
            ++live;
        }
    }
    return live;
}

/// Its unit's head order is an attack under way, which gave its attacker a target (Moho's
/// desired target).
bool attack_ordered(const Unit& owner) {
    const auto& queue = owner.command_queue();
    return !queue.empty() && queue.front().attack_task() && queue.front().engaged;
}

const Weapon* primary_weapon(const Unit& owner) {
    for (const auto& w : owner.weapons()) {
        if (w->weapon_index == 0) {
            return w.get();
        }
    }
    return nullptr;
}

/// The unit an attack order at the head of the queue has handed its attacker (Moho's desired
/// target), or 0.
EntityId attack_order_target(const Unit& owner) {
    const auto& queue = owner.command_queue();
    if (queue.empty() || !queue.front().attack_task()) {
        return {};
    }
    const UnitCommand& order = queue.front();
    if (!order.engaged) {
        return {};
    }
    const SimState* sim = order.blip ? owner.sim_state() : nullptr;
    if (!sim) {
        return order.target_id;
    }
    const ReconBlip* blip = sim->find_blip(order.blip);
    const Unit* unit = blip ? sim->blip_unit(*blip) : nullptr;
    return unit ? unit->entity_id() : EntityId();
}

EntityId attack_order_blip(const Unit& owner) {
    return attack_order_target(owner) ? owner.command_queue().front().blip : EntityId();
}

Vector3 attack_order_offset(const Unit& owner) {
    const SimState* sim = owner.sim_state();
    const ReconBlip* blip = sim ? sim->find_blip(attack_order_blip(owner)) : nullptr;
    return blip ? blip->jam_offset : Vector3{};
}

// ReTargetOnMiss (Moho's CAcquireTargetTask): the misses in a row before its first weapon passes
// over the attack order's target, and the ticks it does; before a weapon gives its own target up,
// and the target changes it stays given up for.
constexpr i32 kRetargetCooldownMisses = 5;
constexpr i32 kRetargetCooldownTicks = 30;
constexpr i32 kRetargetBlacklistMisses = 10;
constexpr i32 kRetargetBlacklistChanges = 10;

/// A unit that unpacks to fire looks for nothing while a move takes it somewhere, or while it
/// boards a transport (Moho's CAcquireTargetTask: the Moving, TransportLoading and
/// WaitingForTransport states).
bool unpack_search_paused(const Unit& owner) {
    const auto& queue = owner.command_queue();
    const CommandType head = queue.empty() ? CommandType::Stop : queue.front().type;
    return owner.need_unpack() &&
           (head == CommandType::Move || head == CommandType::AssistMove ||
            head == CommandType::TransportLoad || head == CommandType::TransportReverseLoad ||
            head == CommandType::WaitForFerry);
}

bool same_bits(f32 a, f32 b) {
    u32 x = 0;
    u32 y = 0;
    std::memcpy(&x, &a, sizeof(x));
    std::memcpy(&y, &b, sizeof(y));
    return x == y;
}

/// Moho's PositionUnchanged (a memcmp): its committed position is its last, to the bit.
bool stood_still(const Entity& e) {
    const Vector3& p = e.position();
    const Vector3& last = e.last_position();
    return same_bits(p.x, last.x) && same_bits(p.y, last.y) && same_bits(p.z, last.z);
}

/// Whether this thread is currently committing a speculative weapon batch; any Lua script or
/// command routing during commit bumps `*mutation_epoch`, forcing remaining units to fall back
/// to exact serial target acquisition.
thread_local const Weapon::SpeculativePlan* g_speculative_plan = nullptr;

/// Not in the air (Moho's LAYER_Air); only units have a layer.
bool off_air(const Entity& e) {
    return !e.is_unit() || static_cast<const Unit&>(e).layer_enum() != UnitLayer::Air;
}

} // namespace

void Weapon::set_speculative_plan(const SpeculativePlan* plan) {
    g_speculative_plan = plan;
}

void Weapon::note_world_mutated() {
    if (g_speculative_plan && g_speculative_plan->legacy_mutation_epoch) {
        ++(*g_speculative_plan->legacy_mutation_epoch);
    }
}

namespace {

u64 mix_u64(u64 h, u64 v) {
    h ^= v;
    h *= 0x100000001b3ull;
    return h;
}

} // namespace

u64 Weapon::query_digest() const {
    u64 h = 0xcbf29ce484222325ull;
    h = mix_u64(h, std::bit_cast<u32>(max_range));
    h = mix_u64(h, std::bit_cast<u32>(min_range));
    h = mix_u64(h, std::bit_cast<u32>(max_height_diff));
    h = mix_u64(h, std::bit_cast<u32>(tracking_radius));
    h = mix_u64(h, std::bit_cast<u32>(heading_arc_center));
    h = mix_u64(h, std::bit_cast<u32>(heading_arc_range));
    h = mix_u64(h, std::bit_cast<u32>(muzzle_velocity));
    h = mix_u64(h, std::bit_cast<u32>(muzzle_velocity_reduce_distance));
    const u64 flags =
        static_cast<u64>(fire_target_layer_caps) | (static_cast<u64>(enabled) << 8) |
        (static_cast<u64>(ignore_if_disabled) << 9) |
        (static_cast<u64>(always_recheck_target) << 10) | (static_cast<u64>(manual_fire) << 11) |
        (static_cast<u64>(targets_projectiles) << 12) |
        (static_cast<u64>(above_water_targets_only) << 13) |
        (static_cast<u64>(below_water_targets_only) << 14) | (static_cast<u64>(turreted) << 15) |
        (static_cast<u64>(slaved_to_body) << 16) | (static_cast<u64>(lead_target) << 17) |
        (static_cast<u64>(need_compute_bomb_drop) << 18) |
        (static_cast<u64>(above_water_fire_only) << 19) |
        (static_cast<u64>(static_cast<u8>(ballistic_arc)) << 20) |
        (static_cast<u64>(static_cast<u32>(aim_bone)) << 32);
    h = mix_u64(h, flags);
    h = mix_u64(h, blacklist.size());
    for (const auto& [id, ttl] : blacklist) {
        h = mix_u64(h, id.key());
        h = mix_u64(h, static_cast<u64>(static_cast<u32>(ttl)));
    }
    h = mix_u64(h, target_priorities_version_);
    h = mix_u64(h, target_priorities.size());
    h = mix_u64(h, target_blip.key());
    return h;
}

i32 Weapon::resolve_muzzle_bone(const Unit& owner) const {
    const BoneData* bd = owner.bone_data();
    if (cached_muzzle_bone_idx_ != -2 && cached_muzzle_bd_ == bd) {
        return cached_muzzle_bone_idx_;
    }
    cached_muzzle_bd_ = bd;
    cached_muzzle_bone_idx_ = find_muzzle_bone(owner, muzzle_bone_name);
    return cached_muzzle_bone_idx_;
}

bool impact_missed(const Weapon::TargetMark& target, const Entity* hit, const char* kind,
                   bool projectile) {
    const std::string_view k = kind ? kind : "";
    // CAiTarget::ImpactDidHitEntity. An entity target with no entity (`held`) is struck by
    // anything not attached to something.
    bool struck = true;
    if (target.entity || target.held) {
        struck =
            hit && (hit->entity_id() == target.entity || hit->parent_entity_id() == target.entity);
    } else if (target.ground) {
        struck = !hit && (k == "Terrain" || k == "Water" || k == "Air" || k == "Underwater");
    }
    if (struck) return false;
    // Moho's id class 0x4 (a shield): irrelevant, as is a shot's meeting another shot.
    if (hit && hit->is_shield()) return false;
    return !(projectile && (k == "Projectile" || k == "ProjectileUnderwater"));
}

u32 Weapon::fire_period() const {
    if (rate_of_fire < 0) {
        return 10;
    }
    // Moho's CFireWeaponTask::Execute: x87 fistp, a half to even, 0x80000000 for what no i32 holds
    const f32 ticks = 10.0f / rate_of_fire;
    if (!(ticks >= 0.0f && ticks < 2147483648.0f)) {
        return 0x80000000u;
    }
    return std::max(static_cast<u32>(std::nearbyint(ticks)), 1u);
}

const ReconBlip* Weapon::held_blip(const EntityRegistry& registry) const {
    const SimState* sim = target_blip ? SimState::from_registry(&registry) : nullptr;
    return sim ? sim->find_blip(target_blip) : nullptr;
}

Vector3 Weapon::target_offset(const EntityRegistry& registry) const {
    const ReconBlip* blip = held_blip(registry);
    return blip ? blip->jam_offset : Vector3{};
}

bool Weapon::blip_unit_in_sim(const EntityRegistry& registry) const {
    const Entity* unit = target_entity_id ? registry.find(target_entity_id) : nullptr;
    return !target_blip || (unit && !unit->destroyed());
}

bool Weapon::aims_at_blip_place(const EntityRegistry& registry) const {
    const ReconBlip* blip = held_blip(registry);
    return blip && (blip->fake || !target_entity_id);
}

std::optional<Vector3> Weapon::target_point(const EntityRegistry& registry) const {
    if (const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
        target && !target->destroyed()) {
        const Vector3 off = target_offset(registry);
        const Vector3& at = target->position();
        return Vector3{at.x + off.x, at.y + off.y, at.z + off.z};
    }
    if (const ReconBlip* blip = held_blip(registry)) {
        return blip->position;
    }
    if (target_entity_id) {
        return std::nullopt;
    }
    if (has_ground_target) return ground_target;
    return std::nullopt;
}

bool Weapon::can_fire(const Unit& owner, const EntityRegistry& registry,
                      const SimState* sim) const {
    if (const SpeculativePlan* plan = g_speculative_plan;
        plan && plan->world_epoch && *plan->world_epoch == plan->snapshot_world_epoch &&
        owner.owner_weapon_epoch() == plan->snapshot_owner_epoch &&
        owner.owner_pose_epoch() == plan->snapshot_pose_epoch && target_entity_id &&
        !counted_projectile && !targets_projectiles) {
        for (size_t i = 0; i < plan->count; ++i) {
            const SpeculativeTarget& entry = plan->entries[i];
            if (entry.weapon == this && entry.has_can_fire &&
                entry.can_fire_target == target_entity_id && entry.query_digest == query_digest()) {
                return entry.can_fire_result;
            }
        }
    }
    if (!enabled || !has_target() || owner.busy() || owner.is_stunned()) return false;
    if (!blip_unit_in_sim(registry)) {
        return false;
    }
    // Moho's CanFire: an aircraft (Air.CanFly, which every RULEUMT_Air unit
    // has) fires only on the Air layer, landed or not; a unit that unpacks to
    // fire only while Immobile (retail's WeaponUnpackingState sets it).
    if (owner.can_fly() && !owner.is_air_unit()) return false;
    if (owner.need_unpack() && !owner.immobile()) return false;
    if (counted_projectile && owner.silo_ammo(nuke_weapon) <= 0) return false;
    // AboveWaterFireOnly: by where its muzzle is against the water's surface,
    // not by its unit's layer (Moho's UnitWeapon fire check), so a walker
    // standing on the seabed fires while its guns are above the water.
    if (above_water_fire_only) {
        Vector3 muzzle = owner.pending_position();
        if (const i32 bone = resolve_muzzle_bone(owner); bone >= 0)
            muzzle = owner.bone_world_position(bone);
        if (muzzle.y <= water_surface(sim)) return false;
    }
    // A script callback earlier this tick may have destroyed the target.
    const std::optional<Vector3> at = target_point(registry);
    if (!at) return false;
    // Moho's fire task fires only with an Available solution (TargetIsTooClose), and
    // only once the fire control is on target.
    const f32 dx = at->x - owner.position().x;
    const f32 dz = at->z - owner.position().z;
    if (solution_status(owner, *at, dx * dx + dz * dz) != Solution::Available) {
        return false;
    }
    if (const AimManipulator* aim = fire_control(owner);
        aim && !(aim->enabled() && aim->on_target()))
        return false;
    if (!winged_speed_ok(owner)) return false;
    if (need_compute_bomb_drop && !bomb_ready(owner, *at, registry)) return false;
    return true;
}

bool Weapon::winged_speed_ok(const Unit& owner) const {
    if (!auto_initiate_attack_command || !owner.air_combat_rules().winged) return true;
    const Vector3& v = owner.velocity();
    const f32 speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return speed >= owner.max_airspeed() * owner.speed_mult() * 0.25f;
}

bool Weapon::bomb_ready(const Unit& owner, const Vector3& at,
                        const EntityRegistry& registry) const {
    const AirCombatRules& air = owner.air_combat_rules();
    if (!air.winged) return true; // Moho computes no drop for a hovering flier
    if (!owner.has_unit_state(UnitState::MakingAttackRun)) return false;
    Vector3 aim = at;
    const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
    if (target && target->is_unit()) {
        const auto& unit = static_cast<const Unit&>(*target);
        if (air.predict_ahead_for_bomb_drop > 0.0f && unit.is_mobile()) {
            aim = predict_ahead(unit, air.predict_ahead_for_bomb_drop);
        } else {
            aim = unit.target_point(current_aim_spot());
        }
        const Vector3 off = target_offset(registry);
        aim = {aim.x + off.x, aim.y + off.y, aim.z + off.z};
    }
    const std::optional<Vector3> release =
        calc_bomb_drop(owner.velocity(), owner.position(), aim, kGravity);
    return release && bomb_release_ok(owner.position(), forward_moho(owner.orientation()), *release,
                                      aim, bomb_drop_threshold);
}

bool Weapon::call_script(lua_State* L, const char* method, const char* arg) const {
    if (!L || lua_table_ref < 0) return true;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref);
    const int self = lua_gettop(L);
    lua_pushstring(L, method);
    lua_gettable(L, self);
    bool result = true;
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        if (arg) lua_pushstring(L, arg);
        if (lua_pcall(L, arg ? 2 : 1, 1, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                "Weapon " + label.str() + " " + method + " error: " + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
            result = false;
        } else {
            result = lua_toboolean(L, -1) != 0;
        }
    }
    lua_settop(L, top);
    return result;
}

void Weapon::update(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim) {
    EntityId cached_target_id = target_entity_id;
    const Entity* cached_target = cached_target_id ? registry.find(cached_target_id) : nullptr;
    fire_step(owner, registry, L, sim, cached_target, cached_target_id);
    if (owner.destroyed() || owner.is_dying()) {
        return;
    }
    acquire_step(owner, registry, L, sim, cached_target, cached_target_id);
}

void Weapon::fire_step(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim,
                       const Entity*& cached_target, EntityId& cached_target_id) {
    if (fire_clock > 0) {
        --fire_clock;
    }
    // as Moho's CFireWeaponTask::Execute checks
    if (!enabled || manual_fire || owner.fire_state() == 1) {
        return;
    }
    if (target_entity_id) {
        if (target_entity_id != cached_target_id) {
            cached_target_id = target_entity_id;
            cached_target = registry.find(cached_target_id);
        }
        const Entity* target = cached_target;
        // CFireWeaponTask fires only at a target CAiTarget::HasTarget takes.
        if (!target || target->destroyed() || !can_attack(*target, sim) ||
            !target_alive(*target, sim)) {
            return;
        }
    }
    const u64 destroy_before = registry.destroy_epoch();
    if (L && fires_through_script()) {
        // Moho's CFireWeaponTask::Execute never asks CanWeaponFire
        if (fire_clock == 0 && !ground_fire_barred() && can_fire(owner, registry, sim)) {
            call_script(L, "OnFire");
            fire_clock = fire_period();
            ++shots_at_target;
        }
        if (registry.destroy_epoch() != destroy_before || target_entity_id != cached_target_id) {
            cached_target_id = EntityId{};
            cached_target = nullptr;
        }
        return;
    }
    fire_direct(owner, registry, L, sim);
    if (registry.destroy_epoch() != destroy_before || target_entity_id != cached_target_id) {
        cached_target_id = EntityId{};
        cached_target = nullptr;
    }
}

void Weapon::keep_target_blip(Unit& owner, const EntityRegistry& registry, const SimState* sim) {
    const TargetMark mark = target_mark();
    if (mark == blip_lane_mark) {
        return;
    }
    blip_lane_mark = mark;
    const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
    const Weapon* names = nullptr;
    for (const auto& weapon : owner.weapons()) {
        const bool attacks =
            !weapon->dummy &&
            (target ? weapon->can_attack(*target, sim)
                    : has_ground_target &&
                          weapon->can_attack_ground(ground_target, sim ? sim->terrain() : nullptr));
        if (attacks) {
            names = weapon.get();
            break;
        }
    }
    if (!names) {
        names = primary_weapon(owner);
    }
    if (names != this) {
        return;
    }
    EntityId blip = target_blip;
    if (!blip && target && target->is_unit() && sim && owner.army() >= 0) {
        const ReconBlip* held =
            sim->blip_of(static_cast<const Unit&>(*target), static_cast<u32>(owner.army()));
        blip = held ? held->id : EntityId();
    }
    owner.set_target_blip_id(blip);
}

void Weapon::acquire_step(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim,
                          const Entity*& cached_target, EntityId& cached_target_id) {
    // What changed its target since its last step (its fire step, an order) changes the lists.
    sync_shooter(owner, registry);
    keep_target_blip(owner, registry, sim);
    // Moho's CAcquireTargetTask forgets the targets ReTargetOnMiss gave up on a tick its unit
    // moved, ahead of its weapon's own checks
    if (!blacklist.empty() && owner.moved_last_tick() && !unpack_search_paused(owner)) {
        blacklist.clear();
    }
    // Moho's CAiAttackerImpl::CreateWeapon gives every weapon but a ManualFire one an acquire
    // task, which waits while its weapon is disabled; its controllers aim on
    if (manual_fire) {
        return;
    }
    if (!enabled) {
        pass_look();
        update_aim(owner, registry);
        return;
    }
    // A target that is gone keeps its slot until the weapon next looks: Moho's weak pointer, an
    // entity target holding no entity. Nothing set it, so its script hears nothing of it.
    if (target_blip && sim && !sim->find_blip(target_blip)) {
        target_entity_id = EntityId();
        target_blip = EntityId();
        target_held = true;
        blip_lane_mark = target_mark();
        cached_target_id = EntityId{};
        cached_target = nullptr;
    } else if (target_entity_id) {
        if (target_entity_id != cached_target_id) {
            cached_target_id = target_entity_id;
            cached_target = registry.find(cached_target_id);
        }
        if (!cached_target || cached_target->destroyed()) {
            target_entity_id = EntityId();
            target_held = !target_blip;
            blip_lane_mark = target_mark();
            cached_target_id = EntityId{};
            cached_target = nullptr;
        }
    }
    const TargetMark previous = target_mark();
    update_targeting(owner, registry, sim);
    sync_shooter(owner, registry);
    keep_target_blip(owner, registry, sim);
    // A change to a new target ages them (Moho's UnitWeapon::SetTarget)
    if (!blacklist.empty() && !(target_mark() == previous) && (has_target() || target_held)) {
        age_blacklist(registry);
    }
    const u64 destroy_before = registry.destroy_epoch();
    if (L && fires_through_script()) {
        report_target_change(owner, L, previous);
        if (owner.destroyed() || owner.is_dying()) {
            return;
        }
    }
    if (registry.destroy_epoch() != destroy_before || target_entity_id != cached_target_id) {
        cached_target_id = target_entity_id;
        cached_target = cached_target_id ? registry.find(cached_target_id) : nullptr;
    }
    if (aim_spot_target != target_key()) {
        pick_aim_spot(registry, sim);
    }
    update_aim_impl(owner, cached_target);
}

void Weapon::fire_at_order(Unit& owner, EntityRegistry& registry, lua_State* L,
                           const SimState* sim) {
    if (!enabled || fire_on_death || !manual_fire || max_range <= 0) {
        return;
    }
    if (!overcharge) {
        if (const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
            target_blip && (!target || target->destroyed()) && held_blip(registry)) {
            target_entity_id = EntityId();
        }
        if (const std::optional<Vector3> at = target_point(registry)) {
            last_order_point = at;
        } else if (target_entity_id || target_blip) {
            target_entity_id = EntityId();
            target_blip = EntityId();
            target_held = true;
        }
        update_aim(owner, registry);
        return;
    }
    const TargetMark previous = target_mark();
    take_order_target(owner, registry);
    if (aim_spot_target != target_key()) {
        pick_aim_spot(registry, sim);
    }
    update_aim(owner, registry);
    if (L && fires_through_script()) {
        if (report_target_change(owner, L, previous)) {
            fire_scripted(owner, registry, L, sim);
        }
        return;
    }
    fire_direct(owner, registry, L, sim);
}

void Weapon::fire_launch(Unit& owner, EntityId target_id, EntityId blip,
                         const std::optional<Vector3>& ground, EntityRegistry& registry,
                         lua_State* L, const SimState* sim) {
    const TargetMark previous = target_mark();
    if (ground) {
        set_target_ground(*ground);
    } else {
        const Entity* target = target_id ? registry.find(target_id) : nullptr;
        const bool gone = !target || target->destroyed();
        set_target_entity(gone ? EntityId() : target_id, blip);
        target_held = gone && !blip;
    }
    last_order_point = target_point(registry);
    if (!(target_mark() == previous)) {
        pick_aim_spot(registry, sim);
    }
    script_target_changed(owner, registry, L, previous, sim);
    if (owner.destroyed() || owner.is_dying() || owner.is_stunned()) {
        return;
    }
    if (L && fires_through_script()) {
        call_script(L, "OnFire");
    } else if ((counted_projectile && owner.silo_ammo(nuke_weapon) <= 0) ||
               !try_fire(owner, registry, L, sim)) {
        return;
    }
    ++shots_at_target;
}

void Weapon::fire_direct(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim) {
    if (!has_target() || !blip_unit_in_sim(registry) || fire_clock > 0 || ground_fire_barred()) {
        return;
    }
    const std::optional<Vector3> at = target_point(registry);
    if (!at || !in_firing_range(owner, *at) || !in_heading_arc(owner, *at)) {
        return;
    }
    if (counted_projectile && owner.silo_ammo(nuke_weapon) <= 0) {
        return;
    }
    if (const AimManipulator* aim = fire_control(owner);
        aim && !(aim->enabled() && aim->on_target())) {
        return;
    }
    if (try_fire(owner, registry, L, sim)) {
        fire_clock = fire_period();
        ++shots_at_target;
    }
}

void Weapon::take_order_target(const Unit& owner, const EntityRegistry& registry) {
    const UnitCommand* order = owner.launch_order_for(*this);
    if (!order) {
        set_target_entity(EntityId());
        return;
    }
    if (!order->target_id) {
        set_target_ground(order->target_pos);
    } else {
        // A unit it was sent at that is gone: nothing (the order ends).
        const Entity* target = registry.find(order->target_id);
        set_target_entity(target && !target->destroyed() ? order->target_id : EntityId());
    }
    if (const std::optional<Vector3> at = target_point(registry)) last_order_point = at;
}

void Weapon::pick_aim_spot(EntityRegistry& registry, const SimState* sim) {
    aim_spot_target = target_key();
    aim_spot = -1;
    const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
    if (!target || !target->is_unit()) return;
    const auto& unit = static_cast<const Unit&>(*target);
    if (above_water_targets_only || below_water_targets_only) {
        unit.pick_target_point_by_water(&registry.sim_random(), water_surface(sim),
                                        above_water_targets_only, aim_spot);
        return;
    }
    aim_spot = unit.pick_target_point(registry.sim_random());
}

void Weapon::drop_target(lua_State* L) {
    const bool had = has_target() || target_held;
    set_target_entity(EntityId());
    if (had && fires_through_script()) call_script(L, "OnLostTarget");
}

void Weapon::sync_shooter(const Unit& owner, EntityRegistry& registry) {
    if (shooter_of == target_entity_id) return;
    // Only projectiles' lists are read (TrackToTarget's DesiredShooterCap), and a dead one's is
    // left alone.
    const auto listed = [&](EntityId id) -> Projectile* {
        Entity* e = id ? registry.find(id) : nullptr;
        return e && e->is_projectile() && !e->destroyed() ? static_cast<Projectile*>(e) : nullptr;
    };
    bool changed = false;
    if (Projectile* was = listed(shooter_of)) {
        was->remove_shooter(owner.entity_id());
        changed = true;
    }
    shooter_of = target_entity_id;
    if (Projectile* now = listed(shooter_of)) {
        now->add_shooter(owner.entity_id());
        changed = true;
    }
    if (changed) registry.bump_proj_shooter_epoch();
}

void Weapon::note_impact(Unit& owner, bool missed, EntityRegistry& registry, const SimState* sim) {
    if (!retarget_on_miss || manual_fire) return;
    if (!missed) {
        retarget_cooldown = 0;
        retarget_misses = 0;
        return;
    }
    // Moho's HandleRetargetProbeOnListenerTick asks of the attacker's desired target first, for
    // its first weapon
    if (weapon_index == 0) {
        const EntityId ordered = attack_order_target(owner);
        const Entity* desired = ordered ? registry.find(ordered) : nullptr;
        if (desired && !desired->destroyed() && owner.is_mobile() && stood_still(owner) &&
            off_air(*desired) && stood_still(*desired)) {
            if (++retarget_misses > kRetargetCooldownMisses) {
                retarget_cooldown = kRetargetCooldownTicks;
                return;
            }
            pick_aim_spot(registry, sim);
            return;
        }
    }
    const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
    if (!target || target->destroyed() || !stood_still(owner) || !off_air(*target) ||
        !stood_still(*target)) {
        return;
    }
    if (++retarget_misses <= kRetargetBlacklistMisses) {
        pick_aim_spot(registry, sim);
        return;
    }
    // AddWeaponBlacklistEntry, then SetTarget with an entity target holding no entity: a change
    // to a target, so the given-up ones age (this one too) and no script hears of it.
    const auto entry = std::find_if(blacklist.begin(), blacklist.end(),
                                    [&](const auto& e) { return e.first == target_entity_id; });
    if (entry != blacklist.end()) {
        entry->second = kRetargetBlacklistChanges;
    } else {
        blacklist.emplace_back(target_entity_id, kRetargetBlacklistChanges);
    }
    set_target_entity(EntityId());
    target_held = true;
    age_blacklist(registry);
}

void Weapon::age_blacklist(const EntityRegistry& registry) {
    for (auto it = blacklist.begin(); it != blacklist.end();) {
        --it->second;
        const Entity* e = registry.find(it->first);
        const bool gone = !e || e->destroyed();
        const bool moved = !gone && (e->position().x != e->last_position().x ||
                                     e->position().y != e->last_position().y ||
                                     e->position().z != e->last_position().z);
        it = gone || moved || it->second <= 0 ? blacklist.erase(it) : it + 1;
    }
}

bool Weapon::blacklisted(EntityId id) const {
    return std::any_of(blacklist.begin(), blacklist.end(),
                       [id](const auto& e) { return e.first == id; });
}

void Weapon::script_target_changed(Unit& owner, EntityRegistry& registry, lua_State* L,
                                   const TargetMark& previous, const SimState* sim) {
    if (target_mark() == previous) {
        return;
    }
    sync_shooter(owner, registry);
    keep_target_blip(owner, registry, sim);
    if (!blacklist.empty() && (has_target() || target_held)) {
        age_blacklist(registry);
    }
    if (L && fires_through_script()) {
        report_target_change(owner, L, previous, false);
    }
}

bool Weapon::report_target_change(const Unit& owner, lua_State* L, const TargetMark& previous,
                                  bool halt_manual) {
    const auto still_firing = [&] {
        return !owner.destroyed() && !owner.is_dying() && fires_through_script();
    };
    if (target_mark() == previous) {
        return true;
    }
    // Moho's UnitWeapon::SetTarget tells its script of a target only after none, and of none
    // only after a target: of one target after another, a held one among them, it hears nothing.
    const bool had = previous.entity || previous.ground || previous.held || previous.blip;
    const bool has = has_target() || target_held;
    if (had && !has) {
        // Moho's OnHaltFire: a manual weapon whose order went must not fire on.
        if (manual_fire && halt_manual) {
            call_script(L, "OnHaltFire");
            if (!still_firing()) {
                return false;
            }
        }
        call_script(L, "OnLostTarget");
        if (!still_firing()) {
            return false;
        }
    } else if (!had && has) {
        call_script(L, "OnGotTarget");
        if (!still_firing()) {
            return false;
        }
    }
    return true;
}

void Weapon::fire_scripted(Unit& owner, EntityRegistry& registry, lua_State* L,
                           const SimState* sim) {
    if (fire_clock > 0 || ground_fire_barred() || !can_fire(owner, registry, sim)) {
        return;
    }
    if (!call_script(L, "CanWeaponFire") || owner.destroyed() || owner.is_dying() ||
        !fires_through_script()) {
        return;
    }
    call_script(L, "OnFire");
    fire_clock = fire_period();
    ++shots_at_target;
}

bool Weapon::can_pick(const Unit& owner, const Entity& target, const SimState* sim,
                      bool ordered) const {
    // A weapon shoots units, or, with TargetType RULEWTT_Projectile, the
    // other side's projectiles (M206b).
    if (is_gone(target) || target.entity_id() == owner.entity_id()) {
        return false;
    }
    if (targets_projectiles ? !target.is_projectile() : !target.is_unit()) return false;
    if (target.army() < 0) {
        return false;
    }
    if (!ordered) {
        if (sim ? !sim->is_enemy(owner.army(), target.army()) : target.army() == owner.army()) {
            return false;
        }
        if (target.is_unit() && !is_weapon_targetable(owner, target, sim)) {
            return false;
        }
    }
    return can_attack(target, sim);
}

bool Weapon::can_attack(const Entity& target, const SimState* sim, SimRandom* rng) const {
    // Moho's UnitWeapon::CanAttackTarget (faf-re UnitWeapon.cpp 0x006D5720) asks this first:
    // a weapon switched off counts for nothing only if its blueprint says so.
    if (ignore_if_disabled && !enabled) return false;
    if (target.is_unit()) {
        const auto& unit = static_cast<const Unit&>(target);
        if (fire_target_layer_caps != 0xFF && !(unit.layer_bit() & fire_target_layer_caps))
            return false;
        // A unit on the seabed only where a target point of it is on the
        // weapon's side of the surface: a tall walker in the shallows is in
        // reach of guns above the water (Moho's CanAttackTarget). Other
        // layers are the layer caps' alone.
        if (unit.layer_enum() == UnitLayer::Seabed &&
            (above_water_targets_only || below_water_targets_only)) {
            i32 unused = -1;
            if (!unit.pick_target_point_by_water(rng, water_surface(sim), above_water_targets_only,
                                                 unused))
                return false;
        }
    } else if (target.is_projectile()) {
        // A projectile in flight is on the Air layer, or Water below the
        // surface.
        const auto& proj = static_cast<const Projectile&>(target);
        if (fire_target_layer_caps != 0xFF &&
            !(layer_to_bit(proj.layer()) & fire_target_layer_caps))
            return false;
        if (above_water_targets_only && proj.in_water) return false;
    } else {
        return false;
    }
    // A unit's categories as ids (a bit test a name); a projectile's as its names.
    if (target.is_unit()) {
        const CategoryBits& bits = static_cast<const Unit&>(target).category_bits();
        return (restrict_only_allow.empty() || restrict_only_allow.matches(bits)) &&
               !restrict_disallow.matches(bits);
    }
    const auto& categories = target_categories(target);
    return (restrict_only_allow.empty() || restrict_only_allow.matches(categories)) &&
           !restrict_disallow.matches(categories);
}

bool Weapon::can_target(const Unit& owner, const Entity& target, const SimState* sim, bool ordered,
                        const Vector3& offset) const {
    if (!can_pick(owner, target, sim, ordered)) {
        return false;
    }
    const Vector3 at{target.position().x + offset.x, target.position().y + offset.y,
                     target.position().z + offset.z};
    const f32 dx = at.x - owner.position().x;
    const f32 dz = at.z - owner.position().z;
    const f32 dist2 = dx * dx + dz * dz;
    const f32 reach = max_range * std::max(1.0f, tracking_radius);
    if (dist2 > reach * reach || dist2 < min_range * min_range) {
        return false;
    }
    // Only targets within the arc about the unit's facing; a mobile unit's
    // slaved weapon may hold one outside it, which its hull turns to (Moho's
    // FindBestEnemy keeps NoSolution candidates for it).
    if (!(slaved_to_body && owner.is_mobile()) && !in_heading_arc(owner, at)) {
        return false;
    }
    if (max_height_diff > 0 && std::fabs(at.y - owner.position().y) > max_height_diff) {
        return false;
    }
    return true;
}

bool Weapon::can_attack_target_of(const Unit& owner, const Weapon& holder,
                                  const EntityRegistry& registry, const SimState* sim) const {
    if (holder.target_entity_id) {
        const Entity* target = registry.find(holder.target_entity_id);
        return target && can_pick(owner, *target, sim);
    }
    return holder.has_ground_target &&
           can_attack_ground(holder.ground_target, sim ? sim->terrain() : nullptr);
}

Weapon::Solution Weapon::solution_status(const Unit& owner, const Vector3& at, f32 dist2) const {
    if (dist2 > max_range * max_range) {
        return Solution::OutsideMaxRange;
    }
    if (dist2 <= min_range * min_range) {
        return Solution::InsideMinRange;
    }
    if (max_height_diff > 0 && std::fabs(at.y - owner.position().y) > max_height_diff) {
        return Solution::OutsideMaxRange;
    }
    if (heading_arc_range < 180.0f) {
        const Vector3 from = aim_bone >= 0 ? owner.bone_world_position(aim_bone) : owner.position();
        const Vector3 forward = quat_rotate(owner.orientation(), Vector3{0.0f, 0.0f, 1.0f});
        constexpr f32 kDegToRad = 3.14159265358979f / 180.0f;
        f32 off = osc::dmath::atan2(at.x - from.x, at.z - from.z) -
                  osc::dmath::atan2(forward.x, forward.z) - heading_arc_center * kDegToRad;
        while (off > 3.14159265f) {
            off -= 6.28318531f;
        }
        while (off < -3.14159265f) {
            off += 6.28318531f;
        }
        if (std::fabs(off) > heading_arc_range * kDegToRad) {
            return Solution::NoSolution;
        }
    }
    return Solution::Available;
}

bool Weapon::may_target(const Unit& owner, const Unit& enemy, const SimState* sim) {
    if (enemy.is_dying()) return false;
    if (sim ? !sim->is_enemy(owner.army(), enemy.army()) : enemy.army() == owner.army()) {
        return false;
    }
    return known_to_army(owner, enemy, sim);
}

bool Weapon::passes_enemy_filters(const Unit& owner, const Unit& enemy, const SimState* sim,
                                  const EntityRegistry& registry, bool ignore_blacklist) const {
    if (enemy.do_not_target() || !may_target(owner, enemy, sim)) return false;
    if (!ignore_blacklist && !blacklist.empty() && blacklisted(enemy.entity_id())) return false;
    if (!is_weapon_targetable(owner, enemy, sim) || !can_attack(enemy, sim)) return false;
    return !owner.passes_over(enemy, sim, registry);
}

EntityId EnemyPick::key() const {
    if (blip) {
        return blip->id;
    }
    return unit ? unit->entity_id() : EntityId();
}

Entity* Weapon::find_best_enemy(const Unit& owner, const std::vector<Entity*>& candidates,
                                f32 range, bool use_3d, const SimState* sim,
                                const EntityRegistry& registry, bool may_target_checked) const {
    return find_best_enemy_impl(owner, candidates, {}, range, use_3d, sim, registry,
                                may_target_checked, /*filters_checked=*/false, target_key())
        .unit;
}

Entity* Weapon::find_best_enemy_filtered(const Unit& owner, const std::vector<Entity*>& candidates,
                                         f32 range, bool use_3d, const SimState* sim,
                                         const EntityRegistry& registry) const {
    return find_best_enemy_impl(owner, candidates, {}, range, use_3d, sim, registry,
                                /*may_target_checked=*/true, /*filters_checked=*/true, target_key())
        .unit;
}

EnemyPick Weapon::find_best_enemy_or_blip(const Unit& owner, const std::vector<Entity*>& candidates,
                                          const std::vector<const ReconBlip*>& blips, f32 range,
                                          bool use_3d, const SimState* sim,
                                          const EntityRegistry& registry) const {
    return find_best_enemy_impl(owner, candidates, blips, range, use_3d, sim, registry,
                                /*may_target_checked=*/true, /*filters_checked=*/true,
                                target_key());
}

bool Weapon::can_attack_blip(const ReconBlip& blip, const Unit& source) const {
    if (ignore_if_disabled && !enabled) {
        return false;
    }
    LayerField layer;
    layer.set(static_cast<UnitLayer>(blip.layer));
    if (fire_target_layer_caps != 0xFF && !(layer.bit() & fire_target_layer_caps)) {
        return false;
    }
    const CategoryBits& bits = source.category_bits();
    return (restrict_only_allow.empty() || restrict_only_allow.matches(bits)) &&
           !restrict_disallow.matches(bits);
}

EnemyPick Weapon::find_best_enemy_impl(const Unit& owner, const std::vector<Entity*>& candidates,
                                       const std::vector<const ReconBlip*>& blips, f32 range,
                                       bool use_3d, const SimState* sim,
                                       const EntityRegistry& registry, bool may_target_checked,
                                       bool filters_checked, EntityId current_key) const {
    if (owner.army() < 0) {
        return {};
    }
    static const CategoryName kBenign{"BENIGN"};
    const auto army = static_cast<u32>(owner.army());
    const Vector3 at = owner.position();
    const Vector3 forward = aim_bone >= 0 ? owner.bone_world_forward(aim_bone)
                                          : quat_rotate(owner.orientation(), Vector3{0, 0, 1});
    constexpr u32 kNoCategory = 9999;
    EnemyPick best;
    EntityId best_key;
    f32 best_distance = std::numeric_limits<f32>::infinity();
    Solution best_solution = Solution::OutsideMaxRange;
    u32 best_category = kNoCategory;
    const map::Heightmap* blockage =
        sim && sim->terrain() && sim->con_vars().weapon_terrain_blockage_test
            ? &sim->terrain()->heightmap()
            : nullptr;
    const auto weigh = [&](const EnemyPick& candidate, EntityId key, const Vector3& pos, f32 dist2,
                           f32 dx, f32 dz, const CategoryBits& categories, bool seen) {
        const Solution status = solution_status(owner, pos, dist2);
        if ((status == Solution::InsideMinRange || status == Solution::NoSolution) &&
            !(owner.is_mobile() && (auto_initiate_attack_command || slaved_to_body))) {
            return;
        }
        if (owner.need_unpack() && status != Solution::Available) {
            return;
        }
        f32 used = dist2;
        if (use_3d) {
            Vector3 to{dx, at.y - pos.y, dz};
            const f32 length = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
            to = length > 0.0f ? Vector3{to.x / length, to.y / length, to.z / length} : Vector3{};
            used = to.y * forward.y + to.z * forward.z + to.x * forward.x;
        }
        if (status != Solution::Available && !auto_initiate_attack_command) {
            used = use_3d ? used + 4.0f : used * 4.0f;
        }
        u32 closest_seen = kNoCategory;
        // The priorities' pick, on copies until the terrain has had its say.
        EntityId pick = best_key;
        f32 pick_distance = best_distance;
        Solution pick_solution = best_solution;
        u32 pick_category = best_category;
        bool taken = false;
        for (u32 i = 0; i < target_priorities.size(); ++i) {
            if (i > pick_category || (status > pick_solution && pick)) {
                break;
            }
            if (!target_priorities[i].matches(categories)) {
                continue;
            }
            if (seen) {
                closest_seen = i;
            }
            bool take = false;
            if (pick_category > closest_seen) {
                take = true;
            } else if (current_key) {
                take = !(current_key == pick || (!(pick_distance > used) && current_key != key));
            } else {
                take = pick_distance > used;
            }
            if (take) {
                pick_distance = used;
                pick = key;
                pick_solution = status;
                pick_category = closest_seen;
                taken = true;
            }
        }
        if (!taken || (blockage && ground_hides(owner, pos, ballistic_arc, *blockage))) {
            return;
        }
        best = candidate;
        best_key = pick;
        best_distance = pick_distance;
        best_solution = pick_solution;
        best_category = pick_category;
    };
    // Every test before the priorities below is a filter, with no effect on the others: the
    // cheap ones go first (the army's knowledge is two lookups, after the allies are left out),
    // and the terrain's line of fire (Moho's AI_TestForTerrainBlockage, up to four ray casts)
    // last, asked only of a candidate the priorities would take. One they wouldn't take changes
    // nothing whether or not the ground hides it, so the pick is the same.
    size_t next_unit = 0;
    size_t next_blip = 0;
    while (next_unit < candidates.size() || next_blip < blips.size()) {
        Entity* e = next_unit < candidates.size() ? candidates[next_unit] : nullptr;
        const bool unit_first =
            next_unit < candidates.size() &&
            (next_blip >= blips.size() || !e || !(blips[next_blip]->source < e->entity_id()));
        if (!unit_first) {
            const ReconBlip& blip = *blips[next_blip++];
            const Unit* source = sim ? sim->blip_unit(blip) : nullptr;
            if (!source || blip.destroyed) {
                continue;
            }
            const Vector3& pos = blip.position;
            const f32 dx = at.x - pos.x;
            const f32 dz = at.z - pos.z;
            const f32 dist2 = dx * dx + dz * dz;
            if (dist2 > range * range || !sim->is_enemy(owner.army(), blip.army) ||
                source->has_category(kBenign) || blacklisted(blip.id) ||
                !can_attack_blip(blip, *source)) {
                continue;
            }
            if (blip.layer != static_cast<u8>(UnitLayer::Air) && sim->has_playable_rect() &&
                (pos.x < sim->playable_x0() || pos.x > sim->playable_x1() ||
                 pos.z < sim->playable_z0() || pos.z > sim->playable_z1())) {
                continue;
            }
            const bool seen =
                army < ReconBlip::kArmies && (blip.flags[army] & SimState::kReconLOSEver) != 0;
            weigh({nullptr, &blip}, blip.id, pos, dist2, dx, dz, source->category_bits(), seen);
            continue;
        }
        ++next_unit;
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        const auto& enemy = static_cast<const Unit&>(*e);
        const Vector3& pos = enemy.position();
        const f32 dx = at.x - pos.x;
        const f32 dz = at.z - pos.z;
        const f32 dist2 = dx * dx + dz * dz;
        if (dist2 > range * range) {
            continue;
        }
        if (!filters_checked) {
            if (!may_target_checked && !may_target(owner, enemy, sim)) {
                continue;
            }
            if (owner.passes_over(enemy, sim, registry) || blacklisted(enemy.entity_id()) ||
                enemy.do_not_target() || !is_weapon_targetable(owner, enemy, sim) ||
                !can_attack(enemy, sim)) {
                continue;
            }
        }
        const bool seen = !sim || sim->los_ever(enemy, army);
        weigh({e, nullptr}, e->entity_id(), pos, dist2, dx, dz, enemy.category_bits(), seen);
    }
    return best;
}

void Weapon::update_targeting(Unit& owner, EntityRegistry& registry, const SimState* sim) {
    if (unpack_search_paused(owner)) {
        pass_look();
        return;
    }
    const auto& queue = owner.command_queue();
    // Moho's CAcquireTargetTask checks these before the attacker's desired target.
    if (const Weapon* primary = primary_weapon(owner);
        primary && primary != this && primary->has_target()) {
        if (stop_on_primary_weapon_busy &&
            primary->can_attack_target_of(owner, *primary, registry, sim)) {
            set_target_entity(EntityId());
            pass_look();
            return;
        }
        if (prefers_primary_weapon_target && can_attack_target_of(owner, *primary, registry, sim)) {
            const std::optional<Vector3> at = primary->target_point(registry);
            if (at && in_firing_range(owner, *at) && in_heading_arc(owner, *at) &&
                (max_height_diff <= 0 ||
                 std::fabs(at->y - owner.position().y) <= max_height_diff)) {
                if (primary->target_entity_id) {
                    set_target_entity(primary->target_entity_id, primary->target_blip);
                } else {
                    set_target_ground(primary->ground_target);
                    ground_from_order = true;
                }
                pass_look();
                return;
            }
        }
    }
    const bool flier = owner.layer_enum() == UnitLayer::Air;
    // While ReTargetOnMiss passes over the attack order's target, the attacker's desired target is
    // left alone (Moho's mTargetCooldown, AAS_6); it counts down a tick at a time.
    const bool passing_over = retarget_cooldown != 0;
    if (retarget_cooldown > 0) --retarget_cooldown;
    // A ground attack order, once its unit is in reach (Moho's attack task
    // has set the attacker's desired target): each weapon that can hit the
    // ground there takes the point within its own range, or at any range on
    // an aircraft (CAcquireTargetTask), and keeps it while the order lasts.
    const UnitCommand* order = queue.empty() ? nullptr : &queue.front();
    const map::Terrain* terrain = sim ? sim->terrain() : nullptr;
    const bool ground_order = order && order->type == CommandType::Attack && !order->target_id &&
                              order->engaged && attacks_on_order() &&
                              can_attack_ground(order->target_pos, terrain);
    if (!passing_over && ground_order && (flier || in_firing_range(owner, order->target_pos))) {
        set_target_ground(order->target_pos);
        ground_from_order = true;
        target_check_clock = 0;
        return;
    }
    if (ground_from_order && !ground_order) {
        set_target_entity(EntityId());
    }
    // An aircraft's weapons take its ordered target once the attack engages,
    // then at any range and bearing: Moho's CAcquireTargetTask gives a flier
    // the attacker's desired target without asking for a solution, so it is
    // kept through the runs' loops.
    const EntityId ordered = attack_order_target(owner);
    const EntityId ordered_blip = attack_order_blip(owner);

    // An attack order's target comes first, for every weapon that can hit
    // it, whatever the priorities say.
    if (ordered && !passing_over) {
        const Entity* target = registry.find(ordered);
        if (target && (flier ? can_pick(owner, *target, sim, true)
                             : can_target(owner, *target, sim, true, attack_order_offset(owner)))) {
            if (ordered != target_entity_id || ordered_blip != target_blip) {
                set_target_entity(ordered, ordered_blip);
            }
            target_check_clock = 0;
            return;
        }
    }

    // CAcquireTargetTask, its unit Attacking, looks again next tick: a unit that unpacks to fire
    // takes its ordered target only, and so does a weapon that may not start its own attack.
    if (owner.attacking() && (owner.need_unpack() || (auto_initiate_attack_command &&
                                                      !owner.auto_initiate_allowed(registry)))) {
        target_check_clock = 0;
        return;
    }

    // Otherwise look for targets every TargetCheckInterval: when there is
    // none, or, with AlwaysRecheckTarget, again.
    if (target_check_clock > 0) {
        --target_check_clock;
        return;
    }
    target_check_clock = target_check_period > 0 ? target_check_period - 1 : 0;
    if (targets_projectiles) {
        acquire_projectile(owner, registry, sim);
        return;
    }
    const EntityId had = target_entity_id;
    const EntityId had_blip = target_blip;
    if (target_entity_id) {
        const Entity& target = *registry.find(target_entity_id);
        if (!can_target(owner, target, sim, false, target_offset(registry)) ||
            (always_recheck_target && !known_to_army(owner, target, sim))) {
            target_entity_id = EntityId();
            target_blip = EntityId();
        } else if (!always_recheck_target) {
            return;
        }
    } else if (has_ground_target && !always_recheck_target &&
               can_attack_ground(ground_target, terrain)) {
        const f32 dx = ground_target.x - owner.position().x;
        const f32 dz = ground_target.z - owner.position().z;
        if (solution_status(owner, ground_target, dx * dx + dz * dz) == Solution::Available) {
            return;
        }
    }
    // Moho's CAcquireTargetTask, under hold fire, drops a target it doesn't keep and looks for no
    // other (the Steam exe's 0x5DFCD9, after its keep check). The order's target and the primary
    // weapon's above it still reach the weapon, which doesn't fire (fire_step).
    if (owner.fire_state() == 1) {
        set_target_entity(EntityId());
        return;
    }

    if (sim) owner.look_about(sim->tick_count(), std::max(1u, target_check_period));
    const f32 reach = max_range * std::max(1.0f, tracking_radius);
    EntityId best_id{};
    const i32 owner_army = owner.army();
    const bool can_query = owner_army >= 0 && !(ignore_if_disabled && !enabled) &&
                           (!sim || static_cast<size_t>(owner_army) < sim->army_count());
    if (can_query) {
        bool used_speculative = false;
        if (const SpeculativePlan* plan = g_speculative_plan;
            plan && plan->world_epoch && *plan->world_epoch == plan->snapshot_world_epoch &&
            owner.owner_weapon_epoch() == plan->snapshot_owner_epoch) {
            for (size_t i = 0; i < plan->count; ++i) {
                const SpeculativeTarget& entry = plan->entries[i];
                if (entry.weapon == this && entry.has_target_scan && !entry.is_projectile_scan &&
                    (!entry.needs_pose_epoch ||
                     owner.owner_pose_epoch() == plan->snapshot_pose_epoch) &&
                    entry.assumed_current_target == target_key() &&
                    entry.query_digest == query_digest()) {
                    best_id = entry.best_id;
                    used_speculative = true;
                    break;
                }
            }
        }
        if (!used_speculative) {
            const u32 enemy_mask =
                sim ? sim->enemy_army_mask(owner_army)
                    : (static_cast<u32>(owner_army) < EntityRegistry::kTargetArmySlots
                           ? ~(u32{1} << static_cast<u32>(owner_army))
                           : ~u32{0});
            // Hoist all pure per-candidate filters ahead of the sort: only units that can actually
            // be targeted are kept and sorted, yielding the exact same pick.
            const auto keep = [&](const Entity& e) {
                return passes_enemy_filters(owner, static_cast<const Unit&>(e), sim, registry);
            };
            thread_local std::vector<Entity*> candidates;
            registry.units_in_radius_for_armies_into(owner.position().x, owner.position().z, reach,
                                                     enemy_mask, /*include_overflow=*/true,
                                                     candidates, keep);
            thread_local std::vector<const ReconBlip*> jammed;
            jammed.clear();
            if (sim) {
                owner.jamming_blips_about(*sim, registry, jammed);
            }
            best_id = find_best_enemy_impl(owner, candidates, jammed, reach,
                                           turreted || slaved_to_body, sim, registry,
                                           /*may_target_checked=*/true,
                                           /*filters_checked=*/true, target_key())
                          .key();
        }
    }
    if (!best_id) {
        // Moho's acquire task, finding no enemy, takes the attacker's desired target if the weapon
        // can attack it, at any range, and otherwise clears even the one ReTargetOnMiss gave up.
        const Entity* desired = ordered ? registry.find(ordered) : nullptr;
        const bool desired_alive =
            desired &&
            (ordered_blip ? !sim || sim->find_blip(ordered_blip)
                          : !(desired->is_unit() && static_cast<const Unit*>(desired)->is_dying()));
        if (desired_alive && attacks_on_order() && can_attack(*desired, sim)) {
            if (had == ordered && had_blip == ordered_blip) {
                target_entity_id = ordered;
                target_blip = ordered_blip;
            } else {
                set_target_entity(ordered, ordered_blip);
            }
        } else if (ground_order) {
            set_target_ground(order->target_pos);
            ground_from_order = true;
        } else {
            set_target_entity(EntityId());
        }
        return;
    }
    // Moho's CAiTarget::UpdateTarget picks a target point on what it found before SetTarget,
    // which keeps the target it had or picks the aim's anew.
    const ReconBlip* best_blip = sim ? sim->find_blip(best_id) : nullptr;
    const Unit* found =
        best_blip ? sim->blip_unit(*best_blip) : static_cast<const Unit*>(registry.find(best_id));
    if (found) {
        (void)found->pick_target_point(registry.sim_random());
    }
    // An idle aircraft's weapon with AutoInitiateAttackCommand makes the enemy it found its unit's
    // attack order, whether or not it had it already: Moho's CAcquireTargetTask::Execute (Steam
    // 0x5DF7E0) issues the order after each such search while CheckAutoInitiate passes. So a
    // weapon that kept its pick through a move attacks it once the move ends.
    if (auto_initiate_attack_command && owner.is_mobile() && owner.auto_initiate_allowed(registry))
        owner.request_auto_attack(best_id);
    const EntityId unit_id = best_blip ? (found ? found->entity_id() : EntityId()) : best_id;
    const EntityId blip_id = best_blip ? best_id : EntityId();
    if (unit_id == target_entity_id && blip_id == target_blip) {
        return;
    }
    target_entity_id = unit_id;
    target_blip = blip_id;
    retarget_misses = 0;
    target_held = false;
    has_ground_target = false;
}

size_t Weapon::speculate_unit_targets(const Unit& owner, const EntityRegistry& registry,
                                      const SimState* sim, SpeculativeTarget* out, size_t max_out) {
    if (max_out == 0 || owner.fire_state() == 1) {
        return 0;
    }
    const i32 owner_army = owner.army();
    const bool valid_army =
        owner_army >= 0 && (!sim || static_cast<size_t>(owner_army) < sim->army_count());
    const bool search_paused = unpack_search_paused(owner);
    const Weapon* primary = primary_weapon(owner);
    bool primary_holds_valid = false;
    if (primary && primary->has_target()) {
        if (primary->target_entity_id) {
            const Entity* pt = registry.find(primary->target_entity_id);
            primary_holds_valid = pt && !pt->destroyed() && primary->can_target(owner, *pt, sim);
        } else {
            primary_holds_valid = true;
        }
    }
    const auto& queue = owner.command_queue();
    const UnitCommand* order = queue.empty() ? nullptr : &queue.front();
    const map::Terrain* terrain = sim ? sim->terrain() : nullptr;
    const bool flier = owner.layer_enum() == UnitLayer::Air;
    const EntityId ordered = attack_order_target(owner);
    const Vector3 ordered_offset = attack_order_offset(owner);
    const bool owner_attacking = owner.attacking();
    const bool owner_unpack = owner.need_unpack();
    const bool owner_moved = owner.moved_last_tick();
    const u32 enemy_mask =
        valid_army ? (sim ? sim->enemy_army_mask(owner_army)
                          : (static_cast<u32>(owner_army) < EntityRegistry::kTargetArmySlots
                                 ? ~(u32{1} << static_cast<u32>(owner_army))
                                 : ~u32{0}))
                   : 0u;

    thread_local std::vector<Entity*> candidates;
    size_t written = 0;
    for (const auto& wp : owner.weapons()) {
        if (written >= max_out) break;
        const Weapon& w = *wp;
        if (!w.enabled || w.manual_fire) {
            continue;
        }
        SpeculativeTarget rec{};
        rec.weapon = &w;
        rec.assumed_current_target = w.target_entity_id;
        rec.query_digest = w.query_digest();
        bool any_work = false;

        // 1. Precompute read-only can_fire for unit-targeting weapons ready to fire this tick.
        if (w.target_entity_id && !w.counted_projectile && !w.targets_projectiles &&
            w.fire_clock <= 1) {
            rec.has_can_fire = true;
            rec.can_fire_target = w.target_entity_id;
            rec.can_fire_result = w.can_fire(owner, registry, sim);
            any_work = true;
        }

        // 2. Precompute target scan (both unit targets and projectile-intercept weapons).
        if (w.target_check_clock == 0 && !search_paused && valid_army) {
            if (w.targets_projectiles) {
                bool keep_existing = false;
                if (w.target_entity_id && !w.always_recheck_target) {
                    if (const Entity* target = registry.find(w.target_entity_id);
                        target && !target->destroyed() && w.can_attack(*target, sim)) {
                        const Vector3& at = target->position();
                        const f32 dx = at.x - owner.position().x;
                        const f32 dz = at.z - owner.position().z;
                        if (w.solution_status(owner, at, dx * dx + dz * dz) ==
                            Solution::Available) {
                            keep_existing = true;
                        }
                    }
                }
                if (!keep_existing) {
                    bool had_dead_shooters = false;
                    const Projectile* best =
                        w.track_to_target(owner, registry, sim, &had_dead_shooters);
                    if (!had_dead_shooters) {
                        rec.has_target_scan = true;
                        rec.is_projectile_scan = true;
                        rec.best_id = best ? best->entity_id() : EntityId{};
                        any_work = true;
                    }
                }
            } else {
                bool skip_unit_scan = false;
                if (primary && primary != &w && primary_holds_valid) {
                    if (w.stop_on_primary_weapon_busy &&
                        primary->can_attack_target_of(owner, *primary, registry, sim)) {
                        skip_unit_scan = true;
                    } else if (w.prefers_primary_weapon_target &&
                               w.can_attack_target_of(owner, *primary, registry, sim)) {
                        const std::optional<Vector3> at = primary->target_point(registry);
                        if (at && w.in_firing_range(owner, *at) && w.in_heading_arc(owner, *at) &&
                            (w.max_height_diff <= 0 ||
                             std::fabs(at->y - owner.position().y) <= w.max_height_diff)) {
                            skip_unit_scan = true;
                        }
                    }
                }
                const bool passing_over = w.retarget_cooldown != 0;
                const bool ground_order = order && order->type == CommandType::Attack &&
                                          !order->target_id && order->engaged &&
                                          w.attacks_on_order() &&
                                          w.can_attack_ground(order->target_pos, terrain);
                if (!skip_unit_scan && !passing_over && ground_order &&
                    (flier || w.in_firing_range(owner, order->target_pos))) {
                    skip_unit_scan = true;
                }
                if (!skip_unit_scan && ordered && !passing_over) {
                    const Entity* target = registry.find(ordered);
                    if (target &&
                        (flier ? w.can_pick(owner, *target, sim, true)
                               : w.can_target(owner, *target, sim, true, ordered_offset))) {
                        skip_unit_scan = true;
                    }
                }
                if (!skip_unit_scan && owner_attacking &&
                    (owner_unpack ||
                     (w.auto_initiate_attack_command && !owner.auto_initiate_allowed(registry)))) {
                    skip_unit_scan = true;
                }
                EntityId assumed_current = w.target_entity_id;
                EntityId assumed_blip = w.held_blip(registry) ? w.target_blip : EntityId();
                if (!skip_unit_scan) {
                    if (assumed_current) {
                        const Entity* target = registry.find(assumed_current);
                        if (!target || target->destroyed()) {
                            assumed_current = EntityId();
                        } else if (!w.can_target(owner, *target, sim, false,
                                                 w.target_offset(registry)) ||
                                   (w.always_recheck_target &&
                                    !known_to_army(owner, *target, sim))) {
                            assumed_current = EntityId();
                            assumed_blip = EntityId();
                        } else if (!w.always_recheck_target) {
                            skip_unit_scan = true;
                        }
                    } else if (w.has_ground_target && !w.always_recheck_target &&
                               w.can_attack_ground(w.ground_target, terrain)) {
                        const f32 dx = w.ground_target.x - owner.position().x;
                        const f32 dz = w.ground_target.z - owner.position().z;
                        if (w.solution_status(owner, w.ground_target, dx * dx + dz * dz) ==
                            Solution::Available) {
                            skip_unit_scan = true;
                        }
                    }
                }
                if (!skip_unit_scan) {
                    const f32 reach = w.max_range * std::max(1.0f, w.tracking_radius);
                    const bool ignore_blacklist = w.blacklist.empty() || owner_moved;
                    const auto keep = [&](const Entity& e) {
                        return w.passes_enemy_filters(owner, static_cast<const Unit&>(e), sim,
                                                      registry, ignore_blacklist);
                    };
                    registry.units_in_radius_for_armies_into(
                        owner.position().x, owner.position().z, reach, enemy_mask,
                        /*include_overflow=*/true, candidates, keep);
                    thread_local std::vector<const ReconBlip*> jammed;
                    jammed.clear();
                    if (sim) {
                        owner.jamming_blips_about(*sim, registry, jammed);
                    }
                    const EntityId current_key = assumed_blip ? assumed_blip : assumed_current;
                    rec.assumed_current_target = current_key;
                    rec.best_id = w.find_best_enemy_impl(owner, candidates, jammed, reach,
                                                         w.turreted || w.slaved_to_body, sim,
                                                         registry, /*may_target_checked=*/true,
                                                         /*filters_checked=*/true, current_key)
                                      .key();
                    rec.has_target_scan = true;
                    rec.is_projectile_scan = false;
                    rec.needs_pose_epoch = w.heading_arc_range < 180.0f;
                    any_work = true;
                }
            }
        }

        if (any_work) {
            out[written++] = rec;
        }
    }
    return written;
}

void Weapon::acquire_projectile(const Unit& owner, EntityRegistry& registry, const SimState* sim) {
    // Without AlwaysRecheckTarget it keeps a target it can hit now (TargetIsTooClose Available,
    // CanAttackTarget), ahead of TrackToTarget's checks: an anti-nuke keeps its nuke, empty.
    if (target_entity_id && !always_recheck_target) {
        if (const Entity* target = registry.find(target_entity_id);
            target && !target->destroyed() && can_attack(*target, sim)) {
            const Vector3& at = target->position();
            const f32 dx = at.x - owner.position().x;
            const f32 dz = at.z - owner.position().z;
            if (solution_status(owner, at, dx * dx + dz * dz) == Solution::Available) return;
        }
    }
    // CAcquireTargetTask's hold fire: after its keep check, before TrackToTarget.
    if (owner.fire_state() == 1) {
        set_target_entity(EntityId());
        return;
    }
    if (const SpeculativePlan* plan = g_speculative_plan;
        plan && plan->world_epoch && *plan->world_epoch == plan->snapshot_world_epoch &&
        plan->proj_epoch && *plan->proj_epoch == plan->snapshot_proj_epoch &&
        registry.proj_shooter_epoch() == plan->snapshot_proj_shooter_epoch &&
        owner.owner_weapon_epoch() == plan->snapshot_owner_epoch) {
        for (size_t i = 0; i < plan->count; ++i) {
            const SpeculativeTarget& entry = plan->entries[i];
            if (entry.weapon == this && entry.has_target_scan && entry.is_projectile_scan &&
                entry.query_digest == query_digest()) {
                if (entry.best_id) {
                    set_target_entity(entry.best_id);
                    return;
                }
                if (!attack_ordered(owner)) set_target_entity(EntityId());
                return;
            }
        }
    }
    if (const Projectile* best = track_to_target(owner, registry, sim)) {
        set_target_entity(best->entity_id());
        return;
    }
    if (!attack_ordered(owner)) set_target_entity(EntityId());
}

Projectile* Weapon::track_to_target(const Unit& owner, const EntityRegistry& registry,
                                    const SimState* sim, bool* had_dead_shooters) const {
    // CheckSilo: a silo weapon looks for nothing with no missile ready.
    if (counted_projectile && owner.silo_ammo(nuke_weapon) <= 0) return nullptr;
    if (owner.is_stunned() || owner.busy()) return nullptr;
    const Vector3 at = owner.position();
    const f32 search = std::max(max_range, tracking_radius * max_range);
    // One at or under the water's surface wants a weapon that hits the Water layer, one above
    // it the Air layer.
    const f32 water = water_surface(sim);
    const bool hits_under = (fire_target_layer_caps & layer_to_bit("Water")) != 0;
    const bool hits_over = (fire_target_layer_caps & layer_to_bit("Air")) != 0;
    Projectile* best = nullptr;
    f32 best_dist2 = std::numeric_limits<f32>::infinity();
    thread_local std::vector<Projectile*> projs;
    registry.projectiles_in_radius_into(at.x, at.z, search, projs);
    // In id order: of two as near, the first is kept.
    for (Projectile* e : projs) {
        if (!e || e->destroyed() || e->army() < 0 ||
            (sim ? !sim->is_enemy(owner.army(), e->army()) : e->army() == owner.army())) {
            continue;
        }
        Projectile& proj = *e;
        const Vector3& pos = proj.position();
        if ((!hits_under && water >= pos.y) || (!hits_over && pos.y > water) ||
            !can_attack(proj, sim)) {
            continue;
        }
        const f32 dx = at.x - pos.x;
        const f32 dz = at.z - pos.z;
        const f32 dist2 = dx * dx + dz * dz;
        const size_t current_shooters = had_dead_shooters
                                            ? shooter_count_ro(proj, registry, *had_dead_shooters)
                                            : shooter_count(proj, registry);
        if (solution_status(owner, pos, dist2) != Solution::Available ||
            current_shooters >= proj.desired_shooter_cap()) {
            continue;
        }
        if (best_dist2 > dist2) {
            best = &proj;
            best_dist2 = dist2;
        }
    }
    return best;
}

bool Weapon::in_firing_range(const Unit& owner, const Entity& target) const {
    return in_firing_range(owner, target.position());
}

bool Weapon::in_heading_arc(const Unit& owner, const Vector3& at) const {
    if (heading_arc_range >= 180.0f) return true;
    const Vector3 forward = quat_rotate(owner.orientation(), Vector3{0.0f, 0.0f, 1.0f});
    constexpr f32 kDegToRad = 3.14159265358979f / 180.0f;
    f32 off = osc::dmath::atan2(at.x - owner.position().x, at.z - owner.position().z) -
              osc::dmath::atan2(forward.x, forward.z) - heading_arc_center * kDegToRad;
    while (off > 3.14159265f) off -= 6.28318531f;
    while (off < -3.14159265f) off += 6.28318531f;
    return std::fabs(off) <= heading_arc_range * kDegToRad;
}

bool Weapon::can_attack_ground(const Vector3& at, const map::Terrain* terrain) const {
    if (cannot_attack_ground) return false;
    u8 layer = layer_to_bit("Land");
    if (terrain) {
        // Moho's water elevation on a map without water is -10000.
        const f32 ground = terrain->get_terrain_height(at.x, at.z);
        const f32 water = terrain->has_water() ? terrain->water_elevation() : -10000.0f;
        if (ground > water) layer = layer_to_bit("Land");
        else if (water > ground) layer = layer_to_bit("Water");
        else return false;
    }
    return (fire_target_layer_caps & layer) != 0;
}

bool can_attack_target(const Unit& unit, const Unit& target, bool range_check) {
    const UnitLayer at = target.layer_enum();
    if (unit.is_mobile()) {
        if (unit.auto_surface_mode()) {
            static const CategoryName kOverlayAA{"OVERLAYANTIAIR"};
            static const CategoryName kOverlayDF{"OVERLAYDIRECTFIRE"};
            if (at == UnitLayer::Air && unit.has_category(kOverlayAA)) {
                return true;
            }
            if (at == UnitLayer::Land && unit.has_category(kOverlayDF)) {
                return true;
            }
        }
        const MotionType motion = unit.motion_type_enum();
        const bool amphibious = motion == MotionType::Amphibious;
        if (unit.layer_enum() == UnitLayer::Land && is_underwater(at)) {
            static const CategoryName kOverlayAN{"OVERLAYANTINAVY"};
            if ((amphibious || motion == MotionType::AmphibiousFloating) &&
                unit.has_category(kOverlayAN)) {
                return true;
            }
        } else if (unit.layer_enum() == UnitLayer::Seabed && at == UnitLayer::Land && amphibious) {
            static const CategoryName kOverlayDF{"OVERLAYDIRECTFIRE"};
            if (unit.has_category(kOverlayDF)) {
                return true;
            }
        }
    }
    const f32 dx = target.position().x - unit.position().x;
    const f32 dz = target.position().z - unit.position().z;
    const f32 dist = std::sqrt(dx * dx + dz * dz);
    const u8 layer = target.layer_bit();
    for (const auto& w : unit.weapons()) {
        if (w->fire_on_death || w->dummy || (w->fire_target_layer_caps & layer) == 0) {
            continue;
        }
        if ((!w->restrict_only_allow.empty() &&
             !w->restrict_only_allow.matches(target.category_bits())) ||
            w->restrict_disallow.matches(target.category_bits())) {
            continue;
        }
        if (unit.is_mobile() || !range_check || (w->min_range <= dist && dist <= w->max_range)) {
            return true;
        }
    }
    return false;
}

bool Weapon::in_firing_range(const Unit& owner, const Vector3& at) const {
    const f32 dx = at.x - owner.position().x;
    const f32 dz = at.z - owner.position().z;
    const f32 dist2 = dx * dx + dz * dz;
    return dist2 <= max_range * max_range && dist2 >= min_range * min_range;
}

const AimManipulator* Weapon::fire_control(const Unit& owner) const {
    if (!owner.has_aim_manipulator()) return nullptr;
    owner.run_waiting_manipulators();
    const u32 ver = owner.manipulator_version();
    if (cached_fc_manip_ver_ == ver && cached_fc_label_ == fire_control_label) {
        if (!cached_fire_control_ || !cached_fire_control_->is_destroyed()) {
            return cached_fire_control_;
        }
    }
    const AimManipulator* first = nullptr;
    const AimManipulator* found = nullptr;
    for (const auto& m : owner.manipulators()) {
        if (m->kind() != Manipulator::Kind::Aim || m->is_destroyed()) continue;
        const auto* aim = static_cast<const AimManipulator*>(m.get());
        if (aim->weapon_index() != weapon_index) continue;
        if (!fire_control_label.empty() && aim->label() == fire_control_label) {
            found = aim;
            break;
        }
        if (!first) first = aim;
    }
    if (!found) found = first;
    cached_fire_control_ = found;
    cached_fc_manip_ver_ = ver;
    cached_fc_label_ = fire_control_label;
    return found;
}

bool Weapon::target_alive(const Entity& target, const SimState* sim) const {
    if (target_blip) {
        return !sim || sim->find_blip(target_blip);
    }
    return !is_gone(target);
}

void Weapon::update_aim(Unit& owner, EntityRegistry& registry) {
    if (!owner.has_aim_manipulator()) return;
    update_aim_impl(owner, target_entity_id ? registry.find(target_entity_id) : nullptr);
}

void Weapon::update_aim_impl(Unit& owner, const Entity* target) {
    if (!owner.has_aim_manipulator()) return;

    const EntityRegistry* registry = owner.registry();
    const bool aiming = (target && target_alive(*target, nullptr)) || has_ground_target ||
                        (!target_entity_id && registry && held_blip(*registry));
    const bool lost = !aiming && (target_entity_id || target_blip || target_held);

    // Refresh versioned inline aim manipulator cache on manipulator list changes.
    const u32 mver = owner.manipulator_version();
    if (cached_aims_manip_ver_ != mver) {
        cached_aims_manip_ver_ = mver;
        cached_aim_count_ = 0;
        cached_aim_overflow_ = false;
        for (const auto& m : owner.manipulators()) {
            if (m->kind() != Manipulator::Kind::Aim || m->is_destroyed()) continue;
            auto* aim = static_cast<AimManipulator*>(m.get());
            if (aim->weapon_index() != weapon_index) continue;
            if (cached_aim_count_ < cached_aims_.size()) {
                cached_aims_[cached_aim_count_++] = aim;
            } else {
                cached_aim_overflow_ = true;
                break;
            }
        }
    }

    const auto each_aim = [&](auto&& visit) {
        if (!cached_aim_overflow_) {
            for (u8 i = 0; i < cached_aim_count_; ++i) {
                if (!cached_aims_[i]->is_destroyed()) {
                    visit(*cached_aims_[i]);
                }
            }
            return;
        }
        for (const auto& m : owner.manipulators()) {
            if (m->kind() == Manipulator::Kind::Aim && !m->is_destroyed()) {
                auto& aim = static_cast<AimManipulator&>(*m);
                if (aim.weapon_index() == weapon_index) {
                    visit(aim);
                }
            }
        }
    };
    if (cached_aim_count_ == 0) return;

    constexpr f32 kDegToRad = 3.14159265358979f / 180.0f;
    each_aim([&](AimManipulator& aim) {
        if (lost) {
            aim.set_target_gone();
            return;
        }
        if (!aiming) {
            aim.clear_target();
            return;
        }
        aim.set_weapon_target(firing_tolerance * kDegToRad);
        aim.note_pose();
    });
}

void Weapon::aim(AimManipulator& controller, const Unit& owner) {
    aiming_at = kNoDirection;
    if (!controller.takes_direction()) {
        return;
    }
    const EntityRegistry* registry = owner.registry();
    const Entity* target =
        target_entity_id && registry ? registry->find(target_entity_id) : nullptr;
    if (target_entity_id && (!target || !target_alive(*target, nullptr))) {
        controller.set_target_gone();
        return;
    }
    aiming_at = aim_direction(owner, target, controller.aim_from(), controller.aim_forward());
    controller.set_direction(aiming_at);
}

bool Weapon::try_fire(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim) {
    auto* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
    const bool ordered = target_entity_id == attack_order_target(owner);
    if (target_entity_id &&
        (!target || target->destroyed() || !target_alive(*target, sim) ||
         (!ordered && !is_weapon_targetable(owner, *target, sim)) ||
         (fire_target_layer_caps != 0xFF && target->is_unit() &&
          !(static_cast<Unit*>(target)->layer_bit() & fire_target_layer_caps)))) {
        target_entity_id = EntityId();
        target_blip = EntityId();
        return false;
    }
    const std::optional<Vector3> place = target ? std::nullopt : blip_place_point(registry);
    if (!target && !has_ground_target && !place) {
        return false;
    }
    const Vector3 at =
        target ? *target_point(registry) : (has_ground_target ? ground_target : *place);

    // A bomb only at its release point (bomb_ready); a winged auto-attacker
    // only under way.
    if (!winged_speed_ok(owner)) return false;
    if (need_compute_bomb_drop && !bomb_ready(owner, at, registry)) return false;

    // Resolve muzzle bone position for projectile spawn
    // From the muzzle as the turret is posed now.
    Vector3 spawn_pos = owner.pending_position();
    std::optional<Quaternion> muzzle;
    if (const i32 bone = resolve_muzzle_bone(owner); bone >= 0) {
        const BonePose mp = owner.bone_world_transform(bone);
        spawn_pos = mp.position;
        muzzle = mp.rotation;
    }

    const std::string& layer = owner.layer();
    Projectile* fired =
        launch(owner, spawn_pos, target, registry, L, layer == "Sub" || layer == "Seabed", muzzle);
    if (!fired) {
        return false;
    }
    fired->engine_damage = true;
    // With no script to take it, the engine spends the missile.
    if (counted_projectile) owner.remove_silo_ammo(nuke_weapon, 1);
    spdlog::debug("Weapon '{}' fired projectile #{} at entity #{}", label, fired->entity_id(),
                  target_entity_id);
    return true;
}

f32 Weapon::muzzle_speed_at(f32 distance, SimRandom* rng) const {
    f32 speed = muzzle_velocity;
    if (rng && muzzle_velocity_random != 0.0f) speed += rng->gaussian() * muzzle_velocity_random;
    if (muzzle_velocity_reduce_distance > distance)
        speed *= std::sqrt(distance / muzzle_velocity_reduce_distance);
    return speed;
}

std::optional<f32> Weapon::firing_pitch(f32 dist, f32 rise, f32 speed) const {
    const f32 drop = ((dist * dist) * kGravity) / ((speed * speed) * 2.0f);
    const f32 disc = (dist * dist) - ((rise + drop) * drop) * 4.0f;
    if (!(dist > 0.0f) || !(disc >= 0.0f)) {
        return std::nullopt;
    }
    const f32 root = std::sqrt(disc);
    const f32 rises = ballistic_arc == Arc::High ? root + dist : dist - root;
    return osc::dmath::atan2(rises / (drop * 2.0f), 1.0f);
}

Vector3 Weapon::point_on(const Entity& target) const {
    const Vector3 at = target.is_unit()
                           ? static_cast<const Unit&>(target).target_point(current_aim_spot())
                           : collision_centre(target);
    const EntityRegistry* registry = target.registry();
    if (!registry || target.entity_id() != target_entity_id) {
        return at;
    }
    const Vector3 off = target_offset(*registry);
    return {at.x + off.x, at.y + off.y, at.z + off.z};
}

std::optional<Vector3> Weapon::blip_place_point(const EntityRegistry& registry) const {
    const ReconBlip* blip = target_entity_id ? nullptr : held_blip(registry);
    const SimState* sim = blip ? SimState::from_registry(&registry) : nullptr;
    if (!sim) {
        return std::nullopt;
    }
    return sim->blip_target_point(*blip, current_aim_spot());
}

Vector3 Weapon::target_velocity(const Entity& target) const {
    const SimState* sim = target_blip ? target.sim_state() : nullptr;
    if (const ReconBlip* blip = sim ? sim->find_blip(target_blip) : nullptr) {
        const Vector3& p = blip->position;
        const Vector3& was = blip->last_position;
        return {p.x - was.x, p.y - was.y, p.z - was.z};
    }
    return velocity_now(target);
}

Weapon::Lead Weapon::lead(const Entity& target, const Vector3& from,
                          const Vector3& muzzle_forward) const {
    Vector3 at = point_on(target);
    const Vector3 v = target_velocity(target);
    // Moho adds this even to a target that has made its step; FAF's exe doesn't (Aim.hook)
    const EntityRegistry* registry = target.registry();
    if (!registry || !registry->faf_exe() || !has_stepped(target)) {
        at = {at.x + v.x, at.y + v.y, at.z + v.z};
    }
    const f32 speed = muzzle_speed_at(flat_distance(from, at), nullptr);
    if (!lead_target) {
        return {at, speed};
    }
    const Vector3 per_second{v.x * 10.0f, v.y * 10.0f, v.z * 10.0f};
    if (projectile_physics && projectile_physics->track_target) {
        return {intercept_at_speed(at, per_second, projectile_physics->max_speed, from), speed};
    }
    if (lobs()) {
        const f32 level =
            std::sqrt(muzzle_forward.x * muzzle_forward.x + muzzle_forward.z * muzzle_forward.z);
        return {intercept_across(at, per_second, level * speed, from), speed};
    }
    return {intercept_at_speed(at, per_second, speed, from), speed};
}

Vector3 Weapon::aim_point(const Entity& target, const Unit& owner, const Vector3& muzzle,
                          const Vector3& muzzle_forward) const {
    return lead(target, after_step(owner, muzzle), muzzle_forward).at;
}

Vector3 Weapon::way(const Vector3& from, const Vector3& to, f32 speed) const {
    const Vector3 d{to.x - from.x, to.y - from.y, to.z - from.z};
    if (!lobs()) {
        return normalized_moho(d);
    }
    const f32 flat = flat_distance(to, from);
    const std::optional<f32> pitch = firing_pitch(flat, d.y, speed);
    if (!pitch) {
        return kNoDirection;
    }
    const f32 scale = osc::dmath::cos(*pitch) / flat;
    return {d.x * scale, osc::dmath::sin(*pitch), d.z * scale};
}

Vector3 Weapon::aim_direction(const Unit& owner, const Entity* target, const Vector3& muzzle,
                              const Vector3& muzzle_forward) const {
    const Vector3 from = after_step(owner, muzzle);
    if (target) {
        const Lead aimed = lead(*target, from, muzzle_forward);
        return way(from, aimed.at, aimed.speed);
    }
    if (const EntityRegistry* registry = owner.registry(); registry && !has_ground_target) {
        if (const std::optional<Vector3> at = blip_place_point(*registry)) {
            return way(from, *at, muzzle_speed_at(flat_distance(from, *at), nullptr));
        }
    }
    if (!has_ground_target) {
        return kNoDirection;
    }
    return way(from, ground_target, muzzle_speed_at(flat_distance(from, ground_target), nullptr));
}

Projectile* Weapon::launch(Unit& owner, const Vector3& spawn_pos, const Entity* target,
                           EntityRegistry& registry, lua_State* L, bool in_water,
                           std::optional<Quaternion> muzzle) {
    std::optional<Vector3> muzzle_dir;
    if (muzzle) {
        muzzle_dir = quat_rotate(*muzzle, Vector3{0.0f, 0.0f, 1.0f});
    }
    // Where the shot goes: the target (where it will be, for a weapon that
    // leads), its ground target, where a manual weapon's last order sent it,
    // or along the owner's facing to its reach with none.
    Vector3 aim;
    const std::optional<Vector3> place = target ? std::nullopt : blip_place_point(registry);
    if (target) {
        aim = aim_point(*target, owner, spawn_pos, muzzle_dir.value_or(owner_facing(owner)));
    } else if (has_ground_target) {
        aim = ground_target;
    } else if (place) {
        aim = *place;
    } else if (manual_fire && last_order_point) {
        aim = *last_order_point;
    } else {
        const Vector3 forward = owner_facing(owner);
        const f32 len = std::sqrt(forward.x * forward.x + forward.z * forward.z);
        const f32 reach = max_range > 0 ? max_range : 10.0f;
        aim = len > 0.001f ? Vector3{spawn_pos.x + forward.x / len * reach, spawn_pos.y,
                                     spawn_pos.z + forward.z / len * reach}
                           : Vector3{spawn_pos.x, spawn_pos.y, spawn_pos.z + reach};
    }
    const Vector3 unscattered = aim; // a bomb's (RealisticOrdinance, below)
    f32 dx = aim.x - spawn_pos.x;
    f32 dz = aim.z - spawn_pos.z;
    const f32 dy = aim.y - spawn_pos.y;
    f32 dist = std::sqrt(dx * dx + dz * dz);
    if (dist < 0.001f) dist = 0.001f;

    // A silo weapon's missile leaves along its muzzle (a nuke rises from its
    // silo) and steers itself onto its target: its blueprint's acceleration
    // and turn rate and its script fly it.
    Vector3 vel;
    Vector3 facing{};
    if (counted_projectile) {
        facing = muzzle_dir.value_or(Vector3{0.0f, 1.0f, 0.0f});
        const f32 len = std::sqrt(facing.x * facing.x + facing.y * facing.y + facing.z * facing.z);
        facing = len > 0.001f ? Vector3{facing.x / len, facing.y / len, facing.z / len}
                              : Vector3{0.0f, 1.0f, 0.0f};
        vel = {facing.x * muzzle_velocity, facing.y * muzzle_velocity, facing.z * muzzle_velocity};
    } else if (need_compute_bomb_drop) {
        vel = {dx / dist * muzzle_velocity, 0.0f, dz / dist * muzzle_velocity};
    }
    // Which way it leaves (Moho's CreateProjectile): as its muzzle bone is turned,
    // roll and all, as the aim controller has posed it -- a turret still turning,
    // or one within its FiringTolerance, misses by as much -- unless its weapon
    // fires along its solution (UseFiringSolutionInsteadOfAimBone) or it drops
    // straight down (StraightDownOrdinance); with no muzzle bone, at its target.
    // FiringRandomness r then turns that facing by a pitch and a heading, drawn in
    // that order, each N(0, r) degrees.
    Quaternion launch;
    if (counted_projectile) {
        const f32 across = std::sqrt(facing.x * facing.x + facing.z * facing.z);
        launch = muzzle ? *muzzle
                        : euler_to_quat(osc::dmath::atan2(facing.x, facing.z),
                                        osc::dmath::atan2(-facing.y, across), 0.0f);
    } else {
        Vector3 dir = owner_facing(owner);
        bool along_muzzle = false;
        const Vector3 m = muzzle_dir.value_or(Vector3{});
        const f32 ml = std::sqrt(m.x * m.x + m.y * m.y + m.z * m.z);
        if (projectile_physics && projectile_physics->straight_down) {
            dir = {0.0f, -1.0f, 0.0f};
        } else if (use_firing_solution && has_direction(aiming_at)) {
            dir = normalized_moho(aiming_at);
        } else if (ml > 0.001f) {
            along_muzzle = true;
        } else {
            Vector3 to = vel;
            if (!need_compute_bomb_drop) {
                to = way(spawn_pos, aim, muzzle_speed_at(dist, nullptr));
                if (!has_direction(to)) {
                    to = {dx, dy, dz};
                }
            }
            const f32 length = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
            if (length > 0.0f) {
                dir = {to.x / length, to.y / length, to.z / length};
            }
        }
        launch = along_muzzle ? *muzzle : coords_orient_moho(dir);
    }
    if (firing_randomness > 0.0f) {
        constexpr f32 kDegToRad = kPi / 180.0f;
        const f32 pitch_jitter = registry.sim_random().gaussian() * firing_randomness * kDegToRad;
        const f32 heading_jitter = registry.sim_random().gaussian() * firing_randomness * kDegToRad;
        launch = quat_multiply_moho(launch, euler_to_quat(heading_jitter, pitch_jitter, 0.0f));
        if (counted_projectile) {
            facing = forward_moho(launch);
            vel = {facing.x * muzzle_velocity, facing.y * muzzle_velocity,
                   facing.z * muzzle_velocity};
        }
    }

    // Create projectile
    auto proj = registry.create_projectile();
    proj->set_position(spawn_pos);
    proj->set_army(owner.army());
    proj->velocity = vel;
    proj->target_entity_id = (need_compute_bomb_drop || !target || aims_at_blip_place(registry))
                                 ? EntityId()
                                 : target->entity_id();
    // It homes on the point its weapon aimed at (Moho copies the target in).
    proj->target_point = proj->target_entity_id ? current_aim_spot() : -1;
    proj->target_position = aim;
    // Sent somewhere: at a target, a ground target or a manual order's
    // point. Fired along its facing with none, it has no target (Moho's
    // weapon target is None then), which a homing shot can't fly with.
    proj->has_target_position =
        target != nullptr || has_ground_target || place || (manual_fire && last_order_point);
    proj->launcher_id = owner.entity_id();
    // Moho's PROJ_Create takes the weapon's IgnoresAlly (Steam's exe 0x006DD26C)
    proj->ignores_ally = ignores_ally;
    // ReTargetOnMiss: its weapon hears where it lands, if the weapon has a target unit (Moho's
    // UnitWeapon::CreateProjectile, TransmitProjectileImpactEvent)
    if (retarget_on_miss && !manual_fire && target_entity_id) {
        proj->impact_listener_weapon = weapon_index;
        proj->impact_listener_target = target_entity_id;
    }
    proj->damage_amount = damage;
    proj->damage_radius = damage_radius;
    proj->damage_type = damage_type;

    // Set projectile blueprint for rendering
    if (!projectile_bp_id.empty()) {
        proj->set_blueprint_id(projectile_bp_id.str());
    }

    const Projectile::BlueprintPhysics physics =
        proj->apply_blueprint_physics(L, &registry.sim_random());
    // Moho takes it from how far the target is now, not where it is led to, and draws
    // MuzzleVelocityRandom after the projectile's own draws.
    const Vector3 now = target ? point_on(*target) : aim;
    const Vector3 off{spawn_pos.x - now.x, spawn_pos.y - now.y, spawn_pos.z - now.z};
    const f32 away = std::sqrt((off.z * off.z + off.y * off.y) + off.x * off.x);
    const f32 speed =
        muzzle_velocity != 0.0f ? muzzle_speed_at(away, &registry.sim_random()) : 0.0f;
    if (!counted_projectile && !need_compute_bomb_drop) {
        const Vector3 ahead = forward_moho(launch);
        const f32 initial =
            physics.has_physics || muzzle_velocity == 0.0f ? physics.initial_speed : 1.0f;
        vel = {ahead.x * initial, ahead.y * initial, ahead.z * initial};
        if (muzzle_velocity != 0.0f) {
            wm3_normalize(vel);
            vel = {vel.x * speed, vel.y * speed, vel.z * speed};
        }
        proj->velocity = vel;
    }
    proj->set_lifetime(physics.lifetime, registry.tick());
    if (physics.realistic_ordinance) {
        // A bomb (RealisticOrdinance) leaves with its launcher's speed,
        // aimed flat from the launcher at its target -- or where a moving
        // one will be, by the launcher's PredictAheadForBombDrop -- as
        // Moho's Projectile does; firing randomness doesn't move it.
        Vector3 at = unscattered;
        const f32 ahead = owner.air_combat_rules().predict_ahead_for_bomb_drop;
        if (ahead > 0.0f && target && target->is_unit() &&
            static_cast<const Unit*>(target)->is_mobile()) {
            const Vector3 off = target_offset(registry);
            at = predict_ahead(*target, ahead);
            at = {at.x + off.x, at.y + off.y, at.z + off.z};
        }
        const Vector3& v = owner.velocity();
        const f32 speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        const f32 ax = at.x - owner.position().x;
        const f32 az = at.z - owner.position().z;
        const f32 len = std::sqrt(ax * ax + az * az);
        vel = len > 0.001f ? Vector3{ax / len * speed, 0.0f, az / len * speed}
                           : Vector3{v.x, 0.0f, v.z};
        vel.x += physics.launch_jitter.x;
        vel.z += physics.launch_jitter.z;
        proj->velocity = vel;
        proj->target_position = at;
    }
    // The weapon's own lifetime for its shots wins (an anti-torpedo's
    // blueprint says half a second, its weapon four).
    if (projectile_lifetime_multiplier > 0 && muzzle_velocity > 0) {
        proj->set_lifetime(projectile_lifetime_multiplier * max_range / muzzle_velocity,
                           registry.tick());
    } else if (projectile_lifetime > 0) {
        proj->set_lifetime(projectile_lifetime, registry.tick());
    }
    proj->set_orientation(launch);
    proj->arm_lost_target_aim(registry);

    if (physics.use_gravity.value_or(true)) {
        proj->ballistic_accel = -kGravity;
    }
    proj->in_water = in_water;
    EntityId proj_id = registry.register_entity(std::move(proj));
    auto* proj_ptr = static_cast<Projectile*>(registry.find(proj_id));
    // The launch order it fired for is done.
    if (manual_fire) {
        if (UnitCommand* order = owner.launch_order_for(*this)) order->launched = true;
    }
    if (proj_ptr) create_projectile_object(L, *proj_ptr, in_water, false);
    return proj_ptr;
}

LiveWeaponTrack::LiveWeaponTrack() {
    register_live_weapon(this);
}

LiveWeaponTrack::LiveWeaponTrack(const LiveWeaponTrack&) {
    register_live_weapon(this);
}

LiveWeaponTrack::LiveWeaponTrack(LiveWeaponTrack&&) noexcept {
    register_live_weapon(this);
}

LiveWeaponTrack::~LiveWeaponTrack() {
    unregister_live_weapon(this);
}

bool Weapon::is_live_instance(const void* ptr) {
    if (!ptr) return false;
    auto& reg = live_weapons();
    const std::lock_guard<std::mutex> lock(reg.mutex);
    return reg.ptrs.count(ptr) > 0;
}

} // namespace osc::sim
