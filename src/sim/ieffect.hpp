#pragma once

#include "core/interned_string.hpp"
#include "core/types.hpp"
#include "sim/decal.hpp"
#include "sim/entity.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace osc::sim {

class IEffectRegistry;

/// How many ticks an emitter with this Lifetime (ticks: its blueprint's, or
/// a LIFETIME param) emits before it ends, or -1 for one that emits on.
/// Moho's CEfxEmitter::ProcessLifetime counts the emitter's age from 0 and
/// ends it once age >= Lifetime, so a fraction rounds up (a muzzle flash's
/// 0.1 emits for one tick), 0 ends it before it emits, and only a negative
/// Lifetime (smoke, a projectile's trail) never ends. Repeattime has no part
/// in it: Moho samples the emission curves at the age modulo Repeattime.
inline f64 emitter_life_ticks(f64 lifetime) {
    return lifetime >= 0 ? std::ceil(lifetime) : -1.0;
}

/// Effect type determines creation semantics and future rendering behavior.
enum class EffectType : u8 {
    EMITTER_AT_ENTITY,     // CreateEmitterAtEntity
    EMITTER_AT_BONE,       // CreateEmitterAtBone
    ATTACHED_EMITTER,      // CreateAttachedEmitter / CreateEmitterOnEntity (follows entity)
    BEAM_EMITTER,          // CreateBeamEmitter (unattached beam visual)
    ATTACHED_BEAM,         // CreateAttachedBeam (fixed-length beam on entity)
    BEAM_ENTITY_TO_ENTITY, // AttachBeamEntityToEntity / CreateBeamEntityToEntity
    LIGHT_PARTICLE,        // CreateLightParticle
    DECAL,                 // CreateDecal
    SPLAT,                 // CreateSplat
    TRAIL_EMITTER,         // CreateTrail (a projectile's or unit's polytrail, follows it)
    LIGHT_PARTICLE_INTEL,  // CreateLightParticleIntel
};

/// Lightweight tracked VFX object. Returned by Create*Emitter/Beam/Decal globals.
/// Pooled inside IEffectRegistry's pointer-stable slabs; cold parameter/curve/light
/// fields live in a lazily allocated RareData side-struct.
class IEffect {
    friend struct StateIO; // snapshots (state_io.hpp)
    friend class IEffectRegistry;

public:
    /// An emitter's runtime parameters and curves as scripts set them
    /// (M214d): the renderer's emitter takes them over its blueprint's.
    /// `serial` changes with each, so it knows to take them afresh.
    struct EmitterCurveOp {
        u8 curve = 0;        ///< EEmitterCurve (sim/emitter_params.hpp)
        bool resize = false; ///< ResizeEmitterCurve(length a); else a one-key curve
        f32 a = 0, b = 0;    ///< SetEmitterCurveParam's height and size
    };

    struct RareData {
        std::unordered_map<std::string, f64> params;
        std::array<f32, 26> emitter_params{}; ///< by EEmitterParam, where set
        std::vector<EmitterCurveOp> curve_ops;
        std::string glow_texture;
        std::string ramp_texture;
    };

    u32 id() const { return id_; }
    void set_id(u32 i) { id_ = i; }

    EffectType type() const { return type_; }
    void set_type(EffectType t);

    const std::string& blueprint_path() const { return blueprint_path_.str(); }
    InternedString interned_blueprint_path() const { return blueprint_path_; }
    void set_blueprint_path(std::string_view p) { blueprint_path_ = InternedString(p); }
    void set_blueprint_path(InternedString p) { blueprint_path_ = p; }

    EntityId entity_id() const { return entity_id_; }
    void set_entity_id(EntityId id);

    EntityId target_entity_id() const { return target_entity_id_; }
    void set_target_entity_id(EntityId id) { target_entity_id_ = id; }

    i32 bone_index() const { return bone_index_; }
    void set_bone_index(i32 b) { bone_index_ = b; }

    i32 target_bone_index() const { return target_bone_index_; }
    void set_target_bone_index(i32 b) { target_bone_index_ = b; }

    i32 army() const { return army_; }
    void set_army(i32 a) { army_ = a; }

    f32 scale() const { return scale_; }
    void set_scale(f32 s) { scale_ = s; }

    f32 offset_x() const { return offset_x_; }
    f32 offset_y() const { return offset_y_; }
    f32 offset_z() const { return offset_z_; }
    void set_offset(f32 x, f32 y, f32 z) {
        offset_x_ = x;
        offset_y_ = y;
        offset_z_ = z;
    }

    bool destroyed() const { return destroyed_; }
    void mark_destroyed();

    /// The registry reference that keeps its Lua handle alive while it
    /// lives (LUA_NOREF, -2, before a script first sees it).
    int lua_table_ref() const { return lua_table_ref_; }
    void set_lua_table_ref(int r) { lua_table_ref_ = r; }

    /// Runtime parameter overrides (SetEmitterParam).
    void set_param(const std::string& name, f64 value);
    f64 get_param(const std::string& name) const {
        if (!rare_) return 0.0;
        auto it = rare_->params.find(name);
        return it != rare_->params.end() ? it->second : 0.0;
    }

    void set_emitter_param(u8 param, f32 value) {
        if (param >= 26) return;
        ensure_rare().emitter_params[param] = value;
        emitter_params_set_ |= 1u << param;
        ++overrides_serial_;
    }
    /// SetEmitterCurveParam replaces what came before on its curve; a resize
    /// replaces the resize before it (resizing twice is resizing once).
    void add_curve_op(const EmitterCurveOp& op) {
        auto& ops = ensure_rare().curve_ops;
        if (!op.resize)
            std::erase_if(ops, [&](const EmitterCurveOp& o) { return o.curve == op.curve; });
        else
            std::erase_if(ops,
                          [&](const EmitterCurveOp& o) { return o.curve == op.curve && o.resize; });
        ops.push_back(op);
        ++overrides_serial_;
    }
    u32 emitter_params_set() const { return emitter_params_set_; }
    f32 emitter_param(u8 param) const {
        return (rare_ && param < rare_->emitter_params.size()) ? rare_->emitter_params[param] : 0;
    }
    const std::vector<EmitterCurveOp>& curve_ops() const {
        static const std::vector<EmitterCurveOp> kEmpty;
        return rare_ ? rare_->curve_ops : kEmpty;
    }
    u32 overrides_serial() const { return overrides_serial_; }

    /// When an emitter stops of itself (game seconds; negative: it emits
    /// on): its blueprint's Lifetime after it was made, or a script's
    /// LIFETIME param. Its effect then ends, as Moho's emitter does; the
    /// renderer lets the particles already out fade.
    f64 ends_at() const { return ends_at_; }
    void set_ends_at(f64 t);
    /// The tick it was made on, which an emitter's lifetime counts from.
    u32 created_tick() const { return created_tick_; }
    void set_created_tick(u32 tick) { created_tick_ = tick; }
    /// Whether it runs a particle emitter blueprint, whose Lifetime ends it.
    /// (A beam made through an emitter creator runs until its entity goes.)
    bool has_emitter_blueprint() const { return has_emitter_blueprint_; }
    void set_has_emitter_blueprint(bool v) { has_emitter_blueprint_ = v; }
    /// End this emitter once it has emitted for `lifetime` ticks (see
    /// emitter_life_ticks); a negative lifetime emits on. The end is a whole
    /// tick, times `seconds_per_tick` as game time is, so it falls exactly
    /// on that tick.
    void end_after(f64 lifetime, f64 seconds_per_tick);

    /// Birth time for lifetime tracking (game seconds).
    f64 birth_time() const { return birth_time_; }
    /// get_param("LIFETIME"), kept at hand: expire_timed asks it of every
    /// timed effect each tick.
    f64 lifetime() const { return lifetime_; }
    /// A beam's THICKNESS and LENGTH params (0 when unset), which every
    /// world capture reads: kept aside, not looked up by name each time.
    f64 thickness() const { return thickness_; }
    f64 length() const { return length_; }
    void set_birth_time(f64 t);

    /// Exact expiration check matching Moho / original expire_timed().
    bool is_expired(f64 game_time) const {
        if (ends_at_ >= 0.0 && game_time >= ends_at_) return true;
        if (birth_time_ >= 0.0 && lifetime_ > 0.0 && (game_time - birth_time_) >= lifetime_)
            return true;
        return false;
    }

    /// Conservative lower-bound expiry timestamp for the min-heap so IEEE-754
    /// rounding of `game_time - birth_time_ >= lifetime_` never pops a tick late.
    std::optional<f64> earliest_expiry_key() const {
        constexpr f64 kInf = std::numeric_limits<f64>::infinity();
        f64 key = kInf;
        if (ends_at_ >= 0.0) key = ends_at_;
        if (birth_time_ >= 0.0 && lifetime_ > 0.0) {
            const f64 sum = birth_time_ + lifetime_;
            const f64 conservative = sum - (std::abs(sum) * 1e-12 + 1e-12);
            if (conservative < key) key = conservative;
        }
        return std::isfinite(key) ? std::optional<f64>(key) : std::nullopt;
    }

    /// Where an At-emitter was made (CreateEmitterAtEntity/AtBone: its
    /// entity's bone as it was then; M214c). It stays there: only attached
    /// emitters follow their bone.
    bool has_frame() const { return has_frame_; }
    const Vector3& frame_position() const { return frame_position_; }
    const Quaternion& frame_rotation() const { return frame_rotation_; }
    void set_frame(const Vector3& position, const Quaternion& rotation) {
        has_frame_ = true;
        frame_position_ = position;
        frame_rotation_ = rotation;
    }

    /// A decal's or splat's record (M212c; null for other effects), shared
    /// with the snapshots: it never changes once made.
    const std::shared_ptr<const DecalSpec>& decal() const { return decal_; }
    inline void set_decal(std::shared_ptr<const DecalSpec> spec);
    /// The armies that see it (a bit per army; CDecalBuffer's flags): only
    /// ever set.
    u32 seen_by() const { return seen_by_; }
    inline void set_seen_by(u32 armies);

    /// Light particle specific fields.
    f32 light_size() const { return light_size_; }
    void set_light_size(f32 s) { light_size_ = s; }
    f32 light_duration() const { return light_duration_; }
    void set_light_duration(f32 d) { light_duration_ = d; }
    const std::string& glow_texture() const {
        static const std::string kEmpty;
        return rare_ ? rare_->glow_texture : kEmpty;
    }
    void set_glow_texture(const std::string& t) {
        if (!t.empty() || rare_) ensure_rare().glow_texture = t;
    }
    const std::string& ramp_texture() const {
        static const std::string kEmpty;
        return rare_ ? rare_->ramp_texture : kEmpty;
    }
    void set_ramp_texture(const std::string& t) {
        if (!t.empty() || rare_) ensure_rare().ramp_texture = t;
    }

private:
    static constexpr u32 kNoIndex = std::numeric_limits<u32>::max();

    RareData& ensure_rare() {
        if (!rare_) rare_ = std::make_unique<RareData>();
        return *rare_;
    }

    bool wants_attached_tracking() const {
        if (destroyed_ || !entity_id_) return false;
        return type_ == EffectType::ATTACHED_EMITTER || type_ == EffectType::TRAIL_EMITTER ||
               type_ == EffectType::ATTACHED_BEAM;
    }

    void reset_for_reuse() {
        id_ = 0;
        type_ = EffectType::EMITTER_AT_ENTITY;
        blueprint_path_ = InternedString{};
        entity_id_ = EntityId{};
        target_entity_id_ = EntityId{};
        bone_index_ = -1;
        target_bone_index_ = -1;
        army_ = 0;
        scale_ = 1.0f;
        offset_x_ = 0;
        offset_y_ = 0;
        offset_z_ = 0;
        destroyed_ = false;
        lua_table_ref_ = -2;
        emitter_params_set_ = 0;
        overrides_serial_ = 0;
        birth_time_ = -1.0;
        lifetime_ = 0.0;
        thickness_ = 0.0;
        length_ = 0.0;
        ends_at_ = -1.0;
        created_tick_ = 0;
        has_emitter_blueprint_ = false;
        has_frame_ = false;
        frame_position_ = {};
        frame_rotation_ = {};
        decal_.reset();
        seen_by_ = 0;
        light_size_ = 0;
        light_duration_ = 0;
        rare_.reset();
        owner_ = nullptr;
        active_idx_ = kNoIndex;
        attached_entity_ = EntityId{};
        attached_idx_ = kNoIndex;
        in_decals_ = false;
        queued_for_gc_ = false;
    }

    u32 id_ = 0;
    EffectType type_ = EffectType::EMITTER_AT_ENTITY;
    bool destroyed_ = false;
    bool has_emitter_blueprint_ = false;
    bool has_frame_ = false;
    bool in_decals_ = false;     ///< transient: true when stored in owner_->decal_effects_
    bool queued_for_gc_ = false; ///< transient: already queued in owner_->pending_gc_
    InternedString blueprint_path_;
    EntityId entity_id_{};        // parent entity
    EntityId target_entity_id_{}; // for beam entity-to-entity
    i32 bone_index_ = -1;
    i32 target_bone_index_ = -1;
    i32 army_ = 0;
    f32 scale_ = 1.0f;
    f32 offset_x_ = 0, offset_y_ = 0, offset_z_ = 0;
    int lua_table_ref_ = -2; // LUA_NOREF
    u32 emitter_params_set_ = 0;
    u32 overrides_serial_ = 0;
    u32 created_tick_ = 0;
    u32 seen_by_ = 0;
    f32 light_size_ = 0;
    f32 light_duration_ = 0;

    f64 birth_time_ = -1.0; // -1 = no auto-expiry
    f64 lifetime_ = 0.0;    // params_' LIFETIME (0 when unset)
    f64 thickness_ = 0.0;   // params_' THICKNESS (0 when unset)
    f64 length_ = 0.0;      // params_' LENGTH (0 when unset)
    f64 ends_at_ = -1.0;    // an emitter's end (see ends_at)

    Vector3 frame_position_;
    Quaternion frame_rotation_;
    std::shared_ptr<const DecalSpec> decal_;
    std::unique_ptr<RareData> rare_; ///< cold params/curves/light textures (lazily allocated)

    IEffectRegistry* owner_ = nullptr; ///< transient back-pointer to owning registry
    u32 active_idx_ = kNoIndex;        ///< transient index in non_decal_effects_ or decal_effects_
    EntityId attached_entity_{};       ///< transient key in owner_->attached_by_entity_
    u32 attached_idx_ = kNoIndex;      ///< transient index in owner_->attached_by_entity_[entity]
};

/// Registry that owns all IEffect instances in pointer-stable slabs.
/// Scripts refer to effects by id (never by pointer): gc() frees destroyed
/// effects while trash bags may still Destroy() their handles. Slots are only
/// recycled strictly AFTER gc()'s release callback has unref'd the Lua handle.
class IEffectRegistry {
    friend struct StateIO; // snapshots (state_io.hpp)
    friend class IEffect;

public:
    static constexpr size_t kChunkSize = 256;

    struct CachedEffectBlueprint {
        InternedString interned_path;
        u8 valid_mask = 0; ///< bit 0: Emitter, bit 1: Beam, bit 2: TrailEmitter
        bool emitter_checked = false;
        bool beam_checked = false;
        bool trail_checked = false;
        bool lifetime_checked = false;
        std::optional<f64> emitter_lifetime;
    };

    /// Transparent string_view hash/equality for zero-allocation blueprint lookups.
    struct SvHash {
        using is_transparent = void;
        size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
    };
    struct SvEqual {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
    };

    IEffectRegistry() = default;
    ~IEffectRegistry() = default;
    IEffectRegistry(const IEffectRegistry&) = delete;
    IEffectRegistry& operator=(const IEffectRegistry&) = delete;
    IEffectRegistry(IEffectRegistry&&) = delete;
    IEffectRegistry& operator=(IEffectRegistry&&) = delete;

    /// Monotonic delta event recorded whenever a decal/splat is added, mutated,
    /// or destroyed so Capture::effects runs in O(dynamic + decal_deltas).
    struct DecalChange {
        u64 seq = 0;
        u32 id = 0;
        bool removed = false;
    };

    /// Create a new IEffect with auto-incremented ID from the pointer-stable pool.
    IEffect* create() {
        IEffect* ptr = acquire_slot();
        ptr->set_id(next_id_++);
        ptr->owner_ = this;
        ptr->in_decals_ = false;
        ptr->active_idx_ = static_cast<u32>(non_decal_effects_.size());
        non_decal_effects_.push_back(ptr);
        id_map_.insert(ptr->id(), ptr);
        ++all_version_;
        return ptr;
    }

    /// The live (not destroyed) effect with this id, or nullptr.
    IEffect* find(u32 id) const {
        IEffect* fx = id_map_.find(id);
        return (fx && !fx->destroyed()) ? fx : nullptr;
    }

    /// Mark timed effects whose lifetime has expired as destroyed: decals,
    /// splats and lights by their LIFETIME, and emitters that have stopped
    /// emitting. Uses a min-heap keyed by conservative earliest expiry so
    /// long-lived decals and untimed effects cost O(0) per tick.
    void expire_timed(f64 game_time) {
        if (timed_heap_.empty()) return;
        std::vector<TimedEntry> requeue;
        while (!timed_heap_.empty() && timed_heap_.front().expire_at <= game_time) {
            std::pop_heap(timed_heap_.begin(), timed_heap_.end(), TimedCompare{});
            const TimedEntry entry = timed_heap_.back();
            timed_heap_.pop_back();
            IEffect* fx = find(entry.id);
            if (!fx) continue; // already destroyed or reclaimed
            if (fx->is_expired(game_time)) {
                fx->mark_destroyed();
            } else if (const auto next = fx->earliest_expiry_key();
                       next.has_value() && *next <= game_time) {
                // Conservative lower bound popped slightly before exact IEEE-754 expiry.
                requeue.push_back(
                    {std::nextafter(game_time, std::numeric_limits<f64>::infinity()), entry.id});
            }
        }
        for (const TimedEntry& e : requeue) {
            timed_heap_.push_back(e);
            std::push_heap(timed_heap_.begin(), timed_heap_.end(), TimedCompare{});
        }
    }

    /// Destroy the effects attached to any entity in `destroyed_ids` in
    /// O(destroyed_ids) via the per-entity attachment index.
    void destroy_detached(std::span<const EntityId> destroyed_ids) {
        if (attached_by_entity_.empty()) {
            newly_attached_entities_.clear();
            return;
        }
        for (const EntityId id : destroyed_ids) {
            auto it = attached_by_entity_.find(id);
            if (it == attached_by_entity_.end()) continue;
            std::vector<IEffect*> list = std::move(it->second);
            attached_by_entity_.erase(it);
            for (IEffect* fx : list) {
                if (!fx) continue;
                fx->attached_entity_ = EntityId{};
                fx->attached_idx_ = IEffect::kNoIndex;
                fx->mark_destroyed();
            }
        }
        newly_attached_entities_.clear();
    }

    /// Destroy effects attached to entities in `destroyed_ids` or newly attached this beat
    /// whenever `gone(id)` returns true, in O(destroyed + newly_attached).
    template <typename Gone>
    void destroy_detached(std::span<const EntityId> destroyed_ids, Gone gone) {
        if (attached_by_entity_.empty()) {
            newly_attached_entities_.clear();
            return;
        }
        const auto check_id = [&](EntityId id) {
            auto it = attached_by_entity_.find(id);
            if (it == attached_by_entity_.end() || !gone(id)) return;
            std::vector<IEffect*> list = std::move(it->second);
            attached_by_entity_.erase(it);
            for (IEffect* fx : list) {
                if (!fx) continue;
                fx->attached_entity_ = EntityId{};
                fx->attached_idx_ = IEffect::kNoIndex;
                fx->mark_destroyed();
            }
        };
        for (const EntityId id : destroyed_ids) check_id(id);
        for (const EntityId id : newly_attached_entities_) check_id(id);
        newly_attached_entities_.clear();
    }

    /// Destroy the effects that follow an entity which is gone: its attached
    /// emitters, trails and beams go with it, as in Moho. Evaluates `gone`
    /// once per unique attached entity via `attached_by_entity_`.
    template <typename Gone>
        requires(!std::convertible_to<Gone, std::span<const EntityId>>)
    void destroy_detached(Gone gone) {
        newly_attached_entities_.clear();
        if (attached_by_entity_.empty()) return;
        for (auto it = attached_by_entity_.begin(); it != attached_by_entity_.end();) {
            if (gone(it->first)) {
                std::vector<IEffect*> list = std::move(it->second);
                it = attached_by_entity_.erase(it);
                for (IEffect* fx : list) {
                    if (!fx) continue;
                    fx->attached_entity_ = EntityId{};
                    fx->attached_idx_ = IEffect::kNoIndex;
                    fx->mark_destroyed();
                }
            } else {
                ++it;
            }
        }
    }

    /// Free destroyed effects; `release(fx)` runs for each in deterministic
    /// ascending creation-id order strictly BEFORE the slot is recycled.
    /// Non-decal effects are swap-and-popped in O(1) without shifting decals.
    template <typename Release> void gc(Release release) {
        if (pending_gc_.empty()) return;
        if (pending_gc_.size() > 1) {
            std::sort(pending_gc_.begin(), pending_gc_.end(),
                      [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); });
        }
        size_t min_decal_idx = decal_effects_.size();
        for (IEffect* fx : pending_gc_) {
            if (!fx) continue;
            release(*fx);
            id_map_.erase(fx->id());
            remove_from_attached_watchlist(fx);
            if (fx->in_decals_) {
                if (fx->active_idx_ < decal_effects_.size()) {
                    decal_effects_[fx->active_idx_] = nullptr;
                    if (fx->active_idx_ < min_decal_idx) min_decal_idx = fx->active_idx_;
                }
            } else if (fx->active_idx_ < non_decal_effects_.size()) {
                const u32 idx = fx->active_idx_;
                IEffect* last = non_decal_effects_.back();
                non_decal_effects_[idx] = last;
                if (last) last->active_idx_ = idx;
                non_decal_effects_.pop_back();
            }
            fx->reset_for_reuse();
            free_slots_.push_back(fx);
        }
        pending_gc_.clear();

        if (min_decal_idx < decal_effects_.size()) {
            size_t write = min_decal_idx;
            for (size_t read = min_decal_idx; read < decal_effects_.size(); ++read) {
                if (IEffect* live = decal_effects_[read]) {
                    decal_effects_[write] = live;
                    live->active_idx_ = static_cast<u32>(write);
                    ++write;
                }
            }
            decal_effects_.resize(write);
        }
        ++all_version_;
    }
    void gc() {
        gc([](IEffect&) {});
    }

    /// Live + pending-gc non-decal effects (unordered; O(1) swap-and-pop in gc()).
    const std::vector<IEffect*>& non_decal_effects() const { return non_decal_effects_; }
    /// Live + pending-gc decal/splat effects in strictly ascending creation-id order.
    const std::vector<IEffect*>& decal_effects() const { return decal_effects_; }

    /// Monotonic epoch bumped on StateIO::load (forces full decal snapshot resync).
    u64 decal_reload_epoch() const { return decal_reload_epoch_; }
    /// Monotonic sequence number of the latest decal add/mutate/remove event.
    u64 decal_change_seq() const { return decal_change_seq_; }
    /// True when every decal change strictly after `since_seq` is still retained in the log.
    bool has_decal_changes_since(u64 since_seq) const {
        return since_seq <= decal_change_seq_ &&
               (since_seq == decal_change_seq_ || since_seq + 1 >= decal_log_min_seq_);
    }
    /// Contiguous slice of decal changes strictly after `since_seq` (requires
    /// has_decal_changes_since).
    std::span<const DecalChange> decal_changes_since(u64 since_seq) const {
        if (since_seq >= decal_change_seq_ || decal_changes_.empty()) return {};
        const size_t offset = static_cast<size_t>((since_seq + 1) - decal_log_min_seq_);
        if (offset >= decal_changes_.size()) return {};
        return std::span<const DecalChange>(decal_changes_.data() + offset,
                                            decal_changes_.size() - offset);
    }

    /// All effects (non-decals + decals) merged in strictly ascending creation-id
    /// order for wire-identical StateIO serialization and cold inspection.
    std::vector<IEffect*> all_sorted_by_id() const {
        std::vector<IEffect*> sorted_non_decals = non_decal_effects_;
        if (!std::is_sorted(sorted_non_decals.begin(), sorted_non_decals.end(),
                            [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); })) {
            std::sort(sorted_non_decals.begin(), sorted_non_decals.end(),
                      [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); });
        }
        std::vector<IEffect*> out;
        out.reserve(sorted_non_decals.size() + decal_effects_.size());
        std::merge(sorted_non_decals.begin(), sorted_non_decals.end(), decal_effects_.begin(),
                   decal_effects_.end(), std::back_inserter(out),
                   [](const IEffect* a, const IEffect* b) { return a->id() < b->id(); });
        return out;
    }

    /// Lazily materialized sorted view of all effects (not used on hot sim/capture paths).
    const std::vector<IEffect*>& all() const {
        if (all_cache_version_ != all_version_) {
            all_cache_ = all_sorted_by_id();
            all_cache_version_ = all_version_;
        }
        return all_cache_;
    }
    size_t count() const { return non_decal_effects_.size() + decal_effects_.size(); }

    /// An emitter blueprint's Lifetime (ticks; none for a path that isn't
    /// an emitter blueprint), from `compute` the first time it is asked.
    template <typename Compute>
    std::optional<f64> blueprint_lifetime(std::string_view path, Compute compute) {
        auto it = lifetime_by_blueprint_.find(path);
        if (it == lifetime_by_blueprint_.end())
            it = lifetime_by_blueprint_.emplace(std::string(path), compute()).first;
        return it->second;
    }

    /// Look up or insert a cached effect blueprint entry keyed by raw script path
    /// (zero heap allocation on cache hit). Invalidated automatically if `store_tag`
    /// or `store_count` changes.
    CachedEffectBlueprint& effect_blueprint_cache_entry(std::string_view raw_path,
                                                        const void* store_tag, size_t store_count) {
        if (bp_cache_store_tag_ != store_tag || bp_cache_store_count_ != store_count) {
            effect_bp_cache_.clear();
            ts_bp_cache_.fill({});
            bp_cache_store_tag_ = store_tag;
            bp_cache_store_count_ = store_count;
        }
        auto it = effect_bp_cache_.find(raw_path);
        if (it != effect_bp_cache_.end()) return it->second;
        auto [inserted, _] =
            effect_bp_cache_.emplace(std::string(raw_path), CachedEffectBlueprint{});
        inserted->second.interned_path = InternedString(raw_path);
        return inserted->second;
    }

    /// L3: O(1) TString*-keyed direct-mapped front cache over effect_bp_cache_,
    /// guarded by gc_epoch + store tag/count (zero string hash on hit).
    CachedEffectBlueprint& effect_blueprint_cache_entry_ts(const void* ts_ptr,
                                                           std::string_view raw_path, u64 gc_epoch,
                                                           const void* store_tag,
                                                           size_t store_count) {
        if (bp_cache_store_tag_ != store_tag || bp_cache_store_count_ != store_count) {
            effect_bp_cache_.clear();
            ts_bp_cache_.fill({});
            bp_cache_store_tag_ = store_tag;
            bp_cache_store_count_ = store_count;
        }
        if (ts_ptr) {
            if (ts_bp_cache_epoch_ != gc_epoch) {
                ts_bp_cache_.fill({});
                ts_bp_cache_epoch_ = gc_epoch;
            }
            const size_t idx = ts_slot(ts_ptr);
            auto& slot = ts_bp_cache_[idx];
            if (slot.ts == ts_ptr && slot.entry != nullptr) {
                return *slot.entry;
            }
            CachedEffectBlueprint& entry =
                effect_blueprint_cache_entry(raw_path, store_tag, store_count);
            slot = {ts_ptr, &entry};
            return entry;
        }
        return effect_blueprint_cache_entry(raw_path, store_tag, store_count);
    }

    /// L3: O(1) TString*-keyed intern cache for decal/splat textures & types,
    /// eliminating global InternedString mutex locks across 947k CreateSplatOnBone calls.
    InternedString intern_string_ts(const void* ts_ptr, std::string_view sv, u64 gc_epoch) {
        if (sv.empty()) return {};
        if (ts_ptr) {
            if (ts_decal_str_epoch_ != gc_epoch) {
                ts_decal_str_cache_.fill({});
                ts_decal_str_epoch_ = gc_epoch;
            }
            auto& slot = ts_decal_str_cache_[ts_slot(ts_ptr)];
            if (slot.ts == ts_ptr) return slot.str;
            InternedString interned(sv);
            slot = {ts_ptr, interned};
            return interned;
        }
        return InternedString(sv);
    }

    /// L3: 256-entry aliasing shared_ptr slab for DecalSpec (zero per-splat malloc;
    /// slab outlives SimState safely while referenced by any WorldSnapshot).
    std::shared_ptr<const DecalSpec> alloc_decal_spec(const DecalSpec& spec) {
        if (!current_decal_slab_ ||
            current_decal_slab_->used >= current_decal_slab_->specs.size()) {
            current_decal_slab_ = std::make_shared<DecalSlab>();
        }
        DecalSpec& slot = current_decal_slab_->specs[current_decal_slab_->used++];
        slot = spec;
        return std::shared_ptr<const DecalSpec>(current_decal_slab_, &slot);
    }

private:
    struct DecalSlab {
        std::array<DecalSpec, 256> specs;
        u32 used = 0;
    };

    struct TsBpSlot {
        const void* ts = nullptr;
        CachedEffectBlueprint* entry = nullptr;
    };

    struct TsStrSlot {
        const void* ts = nullptr;
        InternedString str;
    };

    static size_t ts_slot(const void* ts) noexcept {
        const auto h = reinterpret_cast<std::uintptr_t>(ts);
        return ((h >> 4u) ^ (h >> 10u)) & 63u;
    }

    struct Chunk {
        std::array<IEffect, kChunkSize> slots;
    };

    struct TimedEntry {
        f64 expire_at = 0.0;
        u32 id = 0;
    };

    struct TimedCompare {
        bool operator()(const TimedEntry& a, const TimedEntry& b) const noexcept {
            return a.expire_at > b.expire_at; // min-heap
        }
    };

    /// Flat open-addressed u32 -> IEffect* table using backward-shift deletion
    /// (zero per-node allocations, zero tombstones, zero sentinel pointers).
    class FlatIdMap {
    public:
        struct Slot {
            u32 id = 0;
            IEffect* ptr = nullptr;
        };

        void clear() {
            slots_.clear();
            size_ = 0;
        }

        void reserve(size_t count) {
            size_t cap = 16;
            while (cap * 7 < count * 10) cap <<= 1u;
            if (cap > slots_.size()) rehash(cap);
        }

        IEffect* find(u32 id) const {
            if (slots_.empty()) return nullptr;
            const size_t mask = slots_.size() - 1;
            size_t idx = hash(id) & mask;
            for (;;) {
                const Slot& s = slots_[idx];
                if (s.ptr == nullptr) return nullptr;
                if (s.id == id) return s.ptr;
                idx = (idx + 1) & mask;
            }
        }

        void insert(u32 id, IEffect* ptr) {
            if (slots_.empty() || (size_ + 1) * 10 >= slots_.size() * 7) {
                rehash(slots_.empty() ? 64 : slots_.size() * 2);
            }
            const size_t mask = slots_.size() - 1;
            size_t idx = hash(id) & mask;
            for (;;) {
                Slot& s = slots_[idx];
                if (s.ptr == nullptr) {
                    s.id = id;
                    s.ptr = ptr;
                    ++size_;
                    return;
                }
                if (s.id == id) {
                    s.ptr = ptr;
                    return;
                }
                idx = (idx + 1) & mask;
            }
        }

        void erase(u32 id) {
            if (slots_.empty()) return;
            const size_t mask = slots_.size() - 1;
            size_t idx = hash(id) & mask;
            for (;;) {
                if (slots_[idx].ptr == nullptr) return;
                if (slots_[idx].id == id) break;
                idx = (idx + 1) & mask;
            }
            // Backward-shift deletion preserves probe chains without tombstones.
            size_t hole = idx;
            size_t cur = (idx + 1) & mask;
            while (slots_[cur].ptr != nullptr) {
                const size_t home = hash(slots_[cur].id) & mask;
                const size_t dist_cur = (cur - home) & mask;
                const size_t dist_hole = (hole - home) & mask;
                if (dist_hole < dist_cur) {
                    slots_[hole] = slots_[cur];
                    hole = cur;
                }
                cur = (cur + 1) & mask;
            }
            slots_[hole] = {};
            --size_;
        }

    private:
        static size_t hash(u32 x) noexcept {
            x ^= x >> 16u;
            x *= 0x7feb352du;
            x ^= x >> 15u;
            x *= 0x846ca68bu;
            x ^= x >> 16u;
            return static_cast<size_t>(x);
        }

        void rehash(size_t new_cap) {
            std::vector<Slot> old = std::move(slots_);
            slots_.assign(new_cap, Slot{});
            size_ = 0;
            for (const Slot& s : old) {
                if (s.ptr != nullptr) insert(s.id, s.ptr);
            }
        }

        std::vector<Slot> slots_;
        size_t size_ = 0;
    };

    IEffect* acquire_slot() {
        if (!free_slots_.empty()) {
            IEffect* ptr = free_slots_.back();
            free_slots_.pop_back();
            return ptr;
        }
        auto chunk = std::make_unique<Chunk>();
        Chunk* raw = chunk.get();
        chunks_.push_back(std::move(chunk));
        // Push slots [1..kChunkSize-1] in reverse so slot 0 returns first and
        // subsequent allocations walk forward sequentially through the slab.
        free_slots_.reserve(free_slots_.size() + kChunkSize - 1);
        for (size_t i = kChunkSize; i-- > 1;) {
            free_slots_.push_back(&raw->slots[i]);
        }
        return &raw->slots[0];
    }

    void clear_for_load() {
        non_decal_effects_.clear();
        decal_effects_.clear();
        all_cache_.clear();
        ++all_version_;
        all_cache_version_ = 0;
        decal_changes_.clear();
        decal_log_min_seq_ = decal_change_seq_ + 1;
        ++decal_reload_epoch_;
        attached_by_entity_.clear();
        newly_attached_entities_.clear();
        timed_heap_.clear();
        pending_gc_.clear();
        id_map_.clear();
        free_slots_.clear();
        chunks_.clear();
        lifetime_by_blueprint_.clear();
        effect_bp_cache_.clear();
        ts_bp_cache_.fill({});
        ts_bp_cache_epoch_ = 0;
        ts_decal_str_cache_.fill({});
        ts_decal_str_epoch_ = 0;
        current_decal_slab_.reset();
        bp_cache_store_tag_ = nullptr;
        bp_cache_store_count_ = 0;
    }

    IEffect* alloc_slot_for_load() {
        IEffect* fx = acquire_slot();
        fx->reset_for_reuse();
        return fx;
    }

    void insert_into_decals_ordered(IEffect* fx) {
        if (decal_effects_.empty() || decal_effects_.back()->id() < fx->id()) {
            fx->active_idx_ = static_cast<u32>(decal_effects_.size());
            decal_effects_.push_back(fx);
        } else {
            auto pos = std::lower_bound(decal_effects_.begin(), decal_effects_.end(), fx->id(),
                                        [](const IEffect* e, u32 id) { return e->id() < id; });
            const size_t idx = static_cast<size_t>(pos - decal_effects_.begin());
            decal_effects_.insert(pos, fx);
            for (size_t i = idx; i < decal_effects_.size(); ++i) {
                decal_effects_[i]->active_idx_ = static_cast<u32>(i);
            }
        }
        fx->in_decals_ = true;
    }

    void record_decal_change(u32 id, bool removed) {
        const u64 seq = ++decal_change_seq_;
        decal_changes_.push_back({seq, id, removed});
        if (decal_changes_.size() >= 8192) {
            decal_changes_.erase(decal_changes_.begin(), decal_changes_.begin() + 4096);
            decal_log_min_seq_ = decal_changes_.front().seq;
        }
    }

    void on_set_decal(IEffect* fx, bool had_decal, bool has_decal) {
        if (has_decal && !had_decal) {
            // Move from non_decal_effects_ (O(1) swap-and-pop) to ordered decal_effects_.
            if (!fx->in_decals_ && fx->active_idx_ < non_decal_effects_.size()) {
                const u32 idx = fx->active_idx_;
                IEffect* last = non_decal_effects_.back();
                non_decal_effects_[idx] = last;
                if (last) last->active_idx_ = idx;
                non_decal_effects_.pop_back();
            }
            insert_into_decals_ordered(fx);
            if (!fx->destroyed()) record_decal_change(fx->id(), false);
        } else if (has_decal && had_decal) {
            if (!fx->destroyed()) record_decal_change(fx->id(), false);
        } else if (!has_decal && had_decal) {
            if (fx->in_decals_ && fx->active_idx_ < decal_effects_.size()) {
                const size_t idx = fx->active_idx_;
                decal_effects_.erase(decal_effects_.begin() + static_cast<std::ptrdiff_t>(idx));
                for (size_t i = idx; i < decal_effects_.size(); ++i) {
                    decal_effects_[i]->active_idx_ = static_cast<u32>(i);
                }
            }
            fx->in_decals_ = false;
            fx->active_idx_ = static_cast<u32>(non_decal_effects_.size());
            non_decal_effects_.push_back(fx);
            record_decal_change(fx->id(), true);
        }
    }

    void on_set_seen_by(IEffect* fx) {
        if (fx->in_decals_ && !fx->destroyed()) {
            record_decal_change(fx->id(), false);
        }
    }

    void register_loaded(IEffect* fx) {
        fx->owner_ = this;
        if (fx->decal()) {
            insert_into_decals_ordered(fx);
        } else {
            fx->in_decals_ = false;
            fx->active_idx_ = static_cast<u32>(non_decal_effects_.size());
            non_decal_effects_.push_back(fx);
        }
        id_map_.insert(fx->id(), fx);
        ++all_version_;
        if (fx->destroyed()) {
            fx->queued_for_gc_ = true;
            pending_gc_.push_back(fx);
        } else {
            sync_attached(fx);
            enqueue_timed(fx);
        }
    }

    void note_destroyed(IEffect* fx) {
        if (fx->in_decals_) {
            record_decal_change(fx->id(), true);
        }
        remove_from_attached_watchlist(fx);
        if (!fx->queued_for_gc_) {
            fx->queued_for_gc_ = true;
            pending_gc_.push_back(fx);
        }
    }

    void sync_attached(IEffect* fx) {
        const EntityId target = fx->wants_attached_tracking() ? fx->entity_id() : EntityId{};
        if (fx->attached_entity_ == target) return;
        remove_from_attached_watchlist(fx);
        if (target) {
            auto& vec = attached_by_entity_[target];
            if (vec.empty()) newly_attached_entities_.push_back(target);
            fx->attached_entity_ = target;
            fx->attached_idx_ = static_cast<u32>(vec.size());
            vec.push_back(fx);
        }
    }

    void remove_from_attached_watchlist(IEffect* fx) {
        if (!fx->attached_entity_) return;
        auto it = attached_by_entity_.find(fx->attached_entity_);
        if (it != attached_by_entity_.end()) {
            auto& vec = it->second;
            const u32 idx = fx->attached_idx_;
            if (idx < vec.size()) {
                IEffect* last = vec.back();
                vec[idx] = last;
                if (last) last->attached_idx_ = idx;
                vec.pop_back();
            }
            if (vec.empty()) attached_by_entity_.erase(it);
        }
        fx->attached_entity_ = EntityId{};
        fx->attached_idx_ = IEffect::kNoIndex;
    }

    void enqueue_timed(IEffect* fx) {
        if (fx->destroyed()) return;
        if (const auto key = fx->earliest_expiry_key(); key.has_value()) {
            timed_heap_.push_back({*key, fx->id()});
            std::push_heap(timed_heap_.begin(), timed_heap_.end(), TimedCompare{});
        }
    }

    std::vector<std::unique_ptr<Chunk>> chunks_; ///< pointer-stable slab storage (transient pool)
    std::vector<IEffect*> free_slots_;           ///< recycled slab slots (transient pool)
    std::vector<IEffect*> non_decal_effects_;    ///< live + pending-gc non-decals (swap-and-pop)
    std::vector<IEffect*> decal_effects_;        ///< live + pending-gc decals in ascending id order
    mutable std::vector<IEffect*> all_cache_;    ///< lazy sorted view for cold all() callers
    u64 all_version_ = 1;                        ///< transient cache version for all_cache_
    mutable u64 all_cache_version_ = 0;          ///< transient cache version for all_cache_
    std::vector<DecalChange> decal_changes_;     ///< transient decal delta log for Capture::effects
    u64 decal_change_seq_ = 0;                   ///< transient latest sequence in decal_changes_
    u64 decal_log_min_seq_ = 1;  ///< transient oldest retained sequence in decal_changes_
    u64 decal_reload_epoch_ = 1; ///< transient epoch bumped on StateIO::load
    FlatIdMap id_map_;                           ///< lookup only; never iterated
    std::unordered_map<EntityId, std::vector<IEffect*>>
        attached_by_entity_; ///< transient per-entity index for destroy_detached
    std::vector<EntityId> newly_attached_entities_; ///< transient entities newly attached this beat
    std::vector<TimedEntry> timed_heap_;         ///< transient min-heap for expire_timed
    std::vector<IEffect*> pending_gc_;           ///< transient queue of destroyed effects
    std::unordered_map<std::string, std::optional<f64>, SvHash, SvEqual>
        lifetime_by_blueprint_; ///< lookup cache only
    std::unordered_map<std::string, CachedEffectBlueprint, SvHash, SvEqual>
        effect_bp_cache_;                      ///< transient lookup cache for Create*Emitter/Trail
    std::array<TsBpSlot, 64> ts_bp_cache_{};   ///< transient TString* L1 effect bp cache
    u64 ts_bp_cache_epoch_ = 0;                ///< transient gc_epoch guard for ts_bp_cache_
    std::array<TsStrSlot, 64> ts_decal_str_cache_{}; ///< transient TString* L1 decal string cache
    u64 ts_decal_str_epoch_ = 0; ///< transient gc_epoch guard for ts_decal_str_cache_
    std::shared_ptr<DecalSlab> current_decal_slab_; ///< transient 256-entry aliasing DecalSpec slab
    const void* bp_cache_store_tag_ = nullptr; ///< transient cache guard
    size_t bp_cache_store_count_ = 0;          ///< transient cache guard
    u32 next_id_ = 1;
};

inline void IEffect::set_type(EffectType t) {
    type_ = t;
    if (owner_) owner_->sync_attached(this);
}

inline void IEffect::set_entity_id(EntityId id) {
    entity_id_ = id;
    if (owner_) owner_->sync_attached(this);
}

inline void IEffect::mark_destroyed() {
    if (!destroyed_) {
        destroyed_ = true;
        if (owner_) owner_->note_destroyed(this);
    }
}

inline void IEffect::set_param(const std::string& name, f64 value) {
    ensure_rare().params[name] = value;
    if (name == "LIFETIME") {
        lifetime_ = value;
        if (owner_) owner_->enqueue_timed(this);
    }
    if (name == "THICKNESS") thickness_ = value;
    if (name == "LENGTH") length_ = value;
}

inline void IEffect::set_ends_at(f64 t) {
    ends_at_ = t;
    if (owner_) owner_->enqueue_timed(this);
}

inline void IEffect::end_after(f64 lifetime, f64 seconds_per_tick) {
    const f64 ticks = emitter_life_ticks(lifetime);
    set_ends_at(ticks >= 0 ? (static_cast<f64>(created_tick_) + ticks) * seconds_per_tick : -1.0);
}

inline void IEffect::set_decal(std::shared_ptr<const DecalSpec> spec) {
    const bool had_decal = decal_ != nullptr;
    const bool has_decal = spec != nullptr;
    decal_ = std::move(spec);
    if (owner_) owner_->on_set_decal(this, had_decal, has_decal);
}

inline void IEffect::set_seen_by(u32 armies) {
    if (seen_by_ == armies) return;
    seen_by_ = armies;
    if (owner_) owner_->on_set_seen_by(this);
}

inline void IEffect::set_birth_time(f64 t) {
    birth_time_ = t;
    if (owner_) owner_->enqueue_timed(this);
}

} // namespace osc::sim
