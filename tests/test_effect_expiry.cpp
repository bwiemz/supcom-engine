// Timed effects (decals, splats, beams given a duration) expire after their
// LIFETIME, counted from their birth; the rest last until destroyed.

#include <catch2/catch_test_macros.hpp>

#include "sim/ieffect.hpp"
#include "sim/state_io.hpp"

#include <array>
#include <cmath>
#include <span>
#include <vector>

using osc::sim::IEffectRegistry;

TEST_CASE("Timed effects expire after their LIFETIME", "[effects]") {
    IEffectRegistry reg;
    auto* timed = reg.create();
    timed->set_param("LIFETIME", 2.0);
    timed->set_birth_time(10.0);
    auto* forever = reg.create(); // no birth time: no auto-expiry
    forever->set_param("LIFETIME", 1.0);
    auto* untimed = reg.create(); // born, but no LIFETIME
    untimed->set_birth_time(10.0);
    auto* other_case = reg.create(); // param names are exact
    other_case->set_param("Lifetime", 1.0);
    other_case->set_birth_time(10.0);
    auto* retimed = reg.create(); // the last LIFETIME set counts
    retimed->set_param("LIFETIME", 1.0);
    retimed->set_param("LIFETIME", 5.0);
    retimed->set_birth_time(10.0);

    CHECK(timed->lifetime() == timed->get_param("LIFETIME"));
    CHECK(untimed->lifetime() == 0.0);

    reg.expire_timed(11.9);
    CHECK_FALSE(timed->destroyed());
    reg.expire_timed(12.0);
    CHECK(timed->destroyed());
    CHECK_FALSE(forever->destroyed());
    CHECK_FALSE(untimed->destroyed());
    CHECK_FALSE(other_case->destroyed());
    CHECK_FALSE(retimed->destroyed());
    reg.expire_timed(15.0);
    CHECK(retimed->destroyed());
    reg.gc();
    CHECK(reg.count() == 3);
}

TEST_CASE("Emitters end when their emission does", "[effects]") {
    IEffectRegistry reg;
    auto* once = reg.create();
    once->set_ends_at(12.0);
    auto* looping = reg.create();        // no end: emits on
    auto* lifetime_param = reg.create(); // an emitter's end, not a decal's LIFETIME
    lifetime_param->set_param("LIFETIME", 1.0);
    lifetime_param->set_ends_at(20.0);

    reg.expire_timed(11.9);
    CHECK_FALSE(once->destroyed());
    reg.expire_timed(12.0);
    CHECK(once->destroyed());
    CHECK_FALSE(looping->destroyed());
    CHECK_FALSE(lifetime_param->destroyed());
    reg.expire_timed(1000.0);
    CHECK_FALSE(looping->destroyed());
    CHECK(lifetime_param->destroyed());
}

TEST_CASE("Effects that follow an entity go with it; placed ones stay", "[effects]") {
    using osc::sim::EffectType;
    IEffectRegistry reg;
    using osc::sim::EntityId;
    const auto make = [&](EffectType type, EntityId entity) {
        auto* fx = reg.create();
        fx->set_type(type);
        fx->set_entity_id(entity);
        return fx;
    };
    const EntityId gone = EntityId::of(7, 1);
    auto* on_entity = make(EffectType::ATTACHED_EMITTER, gone);
    auto* trail = make(EffectType::TRAIL_EMITTER, gone);
    auto* beam = make(EffectType::ATTACHED_BEAM, gone);
    auto* at_entity = make(EffectType::EMITTER_AT_ENTITY, gone);
    auto* at_bone = make(EffectType::EMITTER_AT_BONE, gone);
    auto* other = make(EffectType::ATTACHED_EMITTER, EntityId::of(8, 1));
    auto* unowned = make(EffectType::ATTACHED_EMITTER, EntityId());

    reg.destroy_detached([&](EntityId id) { return id == gone || !id; });
    CHECK(on_entity->destroyed());
    CHECK(trail->destroyed());
    CHECK(beam->destroyed());
    CHECK_FALSE(at_entity->destroyed());
    CHECK_FALSE(at_bone->destroyed());
    CHECK_FALSE(other->destroyed());
    CHECK_FALSE(unowned->destroyed());
}

TEST_CASE("An emitter blueprint's Lifetime is read once", "[effects]") {
    IEffectRegistry reg;
    int computed = 0;
    const auto compute = [&] {
        ++computed;
        return 20.0;
    };
    CHECK(reg.blueprint_lifetime("/a.bp", compute) == 20.0);
    CHECK(reg.blueprint_lifetime("/a.bp", compute) == 20.0);
    CHECK(computed == 1);
    CHECK(reg.blueprint_lifetime("/b.bp", [] { return -1.0; }) == -1.0);
    CHECK(computed == 1);
}

TEST_CASE("An emitter emits for its Lifetime in whole ticks, as Moho counts", "[effects]") {
    using osc::sim::emitter_life_ticks;
    CHECK(emitter_life_ticks(20.0) == 20.0);
    CHECK(emitter_life_ticks(0.1) == 1.0); // a muzzle flash: one tick
    CHECK(emitter_life_ticks(1.5) == 2.0);
    CHECK(emitter_life_ticks(0.0) == 0.0);   // ends before it emits
    CHECK(emitter_life_ticks(-1.0) == -1.0); // emits on
    CHECK(emitter_life_ticks(std::nan("")) == -1.0);

    // It ends on the tick it runs out, exactly: game time is the tick count
    // times the tick length, and so is the end.
    constexpr double kTick = 0.1;
    IEffectRegistry reg;
    auto* fx = reg.create();
    fx->set_created_tick(7);
    fx->end_after(20.0, kTick);
    CHECK(fx->ends_at() == 27u * kTick);
    reg.expire_timed(26u * kTick);
    CHECK_FALSE(fx->destroyed());
    reg.expire_timed(27u * kTick);
    CHECK(fx->destroyed());

    auto* forever = reg.create();
    forever->set_created_tick(7);
    forever->end_after(-1.0, kTick);
    CHECK(forever->ends_at() < 0);
    auto* at_once = reg.create();
    at_once->set_created_tick(7);
    at_once->end_after(0.0, kTick);
    reg.expire_timed(7u * kTick);
    CHECK(at_once->destroyed());
    CHECK_FALSE(forever->destroyed());
}

TEST_CASE("Pooled IEffectRegistry preserves pointer stability, ordered GC release, and FlatIdMap",
          "[effects]") {
    using osc::sim::IEffect;
    IEffectRegistry reg;

    // Allocate across > 2 chunks (kChunkSize = 256) and verify pointers remain stable.
    std::vector<IEffect*> created;
    std::vector<osc::u32> ids;
    created.reserve(700);
    ids.reserve(700);
    for (int i = 0; i < 700; ++i) {
        IEffect* fx = reg.create();
        fx->set_lua_table_ref(1000 + i);
        created.push_back(fx);
        ids.push_back(fx->id());
    }
    REQUIRE(reg.count() == 700);
    for (size_t i = 0; i < created.size(); ++i) {
        CHECK(reg.find(ids[i]) == created[i]);
    }

    // Destroy in reverse/interleaved order; gc() must still invoke release() in
    // strictly ascending creation-id order BEFORE recycling slots.
    std::vector<osc::u32> destroyed_ids;
    for (int i = 699; i >= 0; i -= 3) {
        created[static_cast<size_t>(i)]->mark_destroyed();
        destroyed_ids.push_back(ids[static_cast<size_t>(i)]);
        CHECK(reg.find(ids[static_cast<size_t>(i)]) == nullptr);
    }
    std::vector<osc::u32> released_ids;
    reg.gc([&](IEffect& fx) {
        CHECK(fx.destroyed());
        CHECK(fx.lua_table_ref() == 1000 + static_cast<int>(fx.id() - 1));
        released_ids.push_back(fx.id());
    });
    REQUIRE(released_ids.size() == destroyed_ids.size());
    for (size_t i = 1; i < released_ids.size(); ++i) {
        CHECK(released_ids[i - 1] < released_ids[i]);
    }

    // Remaining live effects stay in creation order and every FlatIdMap entry stays valid.
    const auto& remaining = reg.all();
    REQUIRE(remaining.size() == 700 - destroyed_ids.size());
    for (size_t i = 0; i < remaining.size(); ++i) {
        CHECK_FALSE(remaining[i]->destroyed());
        CHECK(reg.find(remaining[i]->id()) == remaining[i]);
        if (i > 0) CHECK(remaining[i - 1]->id() < remaining[i]->id());
    }
    for (osc::u32 dead_id : destroyed_ids) {
        CHECK(reg.find(dead_id) == nullptr);
    }

    // Subsequent allocations reuse freed slots cleanly without stale fields.
    for (int i = 0; i < 400; ++i) {
        IEffect* fx = reg.create();
        CHECK_FALSE(fx->destroyed());
        CHECK(fx->lua_table_ref() == -2);
        CHECK(fx->lifetime() == 0.0);
        CHECK(reg.find(fx->id()) == fx);
    }
}

TEST_CASE("IEffect RareData, attached watchlist transitions, timed heap boundaries, and BP cache",
          "[effects]") {
    using osc::sim::EffectType;
    using osc::sim::EntityId;
    IEffectRegistry reg;

    // 1. RareData lazy allocation & field accessors.
    auto* fx = reg.create();
    CHECK(fx->glow_texture().empty());
    CHECK(fx->ramp_texture().empty());
    CHECK(fx->curve_ops().empty());
    fx->set_param("THICKNESS", 2.5);
    fx->set_param("LENGTH", 14.0);
    fx->set_param("CUSTOM", 9.0);
    fx->set_emitter_param(3, 4.25f);
    fx->add_curve_op({1, false, 1.0f, 2.0f});
    fx->set_glow_texture("/tex/glow.dds");
    fx->set_ramp_texture("/tex/ramp.dds");
    CHECK(fx->thickness() == 2.5);
    CHECK(fx->length() == 14.0);
    CHECK(fx->get_param("CUSTOM") == 9.0);
    CHECK(fx->emitter_param(3) == 4.25f);
    CHECK(fx->curve_ops().size() == 1);
    CHECK(fx->glow_texture() == "/tex/glow.dds");
    CHECK(fx->ramp_texture() == "/tex/ramp.dds");

    // 2. Attached watchlist updates when type or entity_id changes dynamically.
    const EntityId e1 = EntityId::of(11, 1);
    const EntityId e2 = EntityId::of(12, 1);
    auto* morph = reg.create();
    morph->set_type(EffectType::EMITTER_AT_ENTITY);
    morph->set_entity_id(e1);
    // Not attached yet -> must survive destroy_detached for e1.
    reg.destroy_detached([&](EntityId id) { return id == e1; });
    CHECK_FALSE(morph->destroyed());
    // Promote to ATTACHED_EMITTER -> now tracked in watchlist.
    morph->set_type(EffectType::ATTACHED_EMITTER);
    morph->set_entity_id(e2);
    reg.destroy_detached([&](EntityId id) { return id == e1; });
    CHECK_FALSE(morph->destroyed());
    reg.destroy_detached([&](EntityId id) { return id == e2; });
    CHECK(morph->destroyed());

    // 3. IEEE-754 boundary in timed_heap_: 0.3 - 0.1 is 0.19999999999999998 < 0.2,
    //    so it must NOT expire at 0.3 and MUST expire at 0.4.
    auto* edge = reg.create();
    edge->set_birth_time(0.1);
    edge->set_param("LIFETIME", 0.2);
    reg.expire_timed(0.3);
    CHECK_FALSE(edge->destroyed());
    reg.expire_timed(0.4);
    CHECK(edge->destroyed());

    // Cancelling ends_at back to -1.0 must still honor remaining LIFETIME.
    auto* fallback = reg.create();
    fallback->set_birth_time(10.0);
    fallback->set_param("LIFETIME", 5.0);
    fallback->set_ends_at(11.0);
    fallback->set_ends_at(-1.0);
    reg.expire_timed(11.0);
    CHECK_FALSE(fallback->destroyed());
    reg.expire_timed(15.0);
    CHECK(fallback->destroyed());

    // 4. Transparent string_view effect blueprint cache invalidates on store tag/count change.
    int tag_a = 0;
    int tag_b = 0;
    auto& e_a = reg.effect_blueprint_cache_entry("/effects/fire.bp", &tag_a, 10);
    e_a.emitter_checked = true;
    e_a.valid_mask = 1;
    auto& e_a2 = reg.effect_blueprint_cache_entry("/effects/fire.bp", &tag_a, 10);
    CHECK(e_a2.emitter_checked);
    CHECK(e_a2.valid_mask == 1);
    auto& e_b = reg.effect_blueprint_cache_entry("/effects/fire.bp", &tag_b, 10);
    CHECK_FALSE(e_b.emitter_checked);
    e_b.emitter_checked = true;
    auto& e_c = reg.effect_blueprint_cache_entry("/effects/fire.bp", &tag_b, 11);
    CHECK_FALSE(e_c.emitter_checked);
}

TEST_CASE("DecalString, aliasing DecalSlab pool, and TString* effect caches stay valid past "
          "registry lifetime",
          "[effects]") {
    using osc::sim::DecalSpec;
    using osc::sim::DecalString;

    std::vector<std::shared_ptr<const DecalSpec>> held;
    held.reserve(600);

    {
        IEffectRegistry reg;
        for (int i = 0; i < 600; ++i) {
            DecalSpec spec;
            spec.type = DecalString(i % 2 == 0 ? "Albedo" : "Normals");
            spec.texture1 = DecalString("/textures/decals/scorch.dds");
            spec.texture2 = DecalString("");
            spec.size_x = static_cast<osc::f32>(i + 1);
            spec.position = {static_cast<osc::f32>(i), 0.0f, static_cast<osc::f32>(i * 2)};
            held.push_back(reg.alloc_decal_spec(spec));
        }

        // Exercise TString* intern & blueprint micro-caches and gc_epoch invalidation.
        int fake_ts1 = 1;
        int fake_ts2 = 2;
        const auto s1 = reg.intern_string_ts(&fake_ts1, "/fx/muzzle.bp", 1);
        const auto s2 = reg.intern_string_ts(&fake_ts1, "/fx/muzzle.bp", 1);
        CHECK(s1 == s2);
        CHECK(s1.str() == "/fx/muzzle.bp");
        // After gc_epoch advances, the same pointer address can belong to a new string.
        const auto s3 = reg.intern_string_ts(&fake_ts1, "/fx/other.bp", 2);
        CHECK(s3.str() == "/fx/other.bp");

        int store_tag = 0;
        auto& bp1 =
            reg.effect_blueprint_cache_entry_ts(&fake_ts2, "/fx/beam.bp", 2, &store_tag, 10);
        bp1.beam_checked = true;
        bp1.valid_mask = 2;
        auto& bp2 =
            reg.effect_blueprint_cache_entry_ts(&fake_ts2, "/fx/beam.bp", 2, &store_tag, 10);
        CHECK(bp2.beam_checked);
        CHECK(bp2.valid_mask == 2);
    }

    // Registry is destroyed; aliasing shared_ptrs keep every DecalSlab alive cleanly.
    REQUIRE(held.size() == 600);
    for (int i = 0; i < 600; ++i) {
        const auto& s = *held[static_cast<size_t>(i)];
        CHECK(s.type == (i % 2 == 0 ? "Albedo" : "Normals"));
        CHECK(s.texture1 == "/textures/decals/scorch.dds");
        CHECK(s.size_x == static_cast<osc::f32>(i + 1));
        CHECK(s.position.z == static_cast<osc::f32>(i * 2));
    }
}

TEST_CASE("Wave 7 R7e+W7-S6a: non_decal swap-pop, id-sorted GC, attached_by_entity span, delta "
          "log, and StateIO roundtrip",
          "[effects][wave7]") {
    using osc::sim::DecalSpec;
    using osc::sim::DecalString;
    using osc::sim::EffectType;
    using osc::sim::EntityId;
    using osc::sim::IEffect;
    using osc::sim::StateIO;
    using osc::sim::StateReader;
    using osc::sim::StateWriter;

    IEffectRegistry reg;
    const EntityId e1 = EntityId::of(10, 1);
    const EntityId e2 = EntityId::of(20, 1);
    const EntityId e3 = EntityId::of(30, 1);

    // Interleave decals and non-decal effects.
    std::vector<IEffect*> emitters;
    std::vector<IEffect*> decals;
    for (int i = 0; i < 12; ++i) {
        IEffect* fx = reg.create();
        if (i % 3 == 0) {
            DecalSpec spec;
            spec.type = DecalString("Albedo");
            spec.texture1 = DecalString("/tex/scorch.dds");
            fx->set_type(EffectType::DECAL);
            fx->set_decal(reg.alloc_decal_spec(spec));
            decals.push_back(fx);
        } else {
            fx->set_type(EffectType::ATTACHED_EMITTER);
            fx->set_entity_id(i % 2 == 0 ? e1 : e2);
            emitters.push_back(fx);
        }
    }
    REQUIRE(reg.decal_effects().size() == 4);
    REQUIRE(reg.non_decal_effects().size() == 8);
    CHECK(reg.count() == 12);

    // 1. O(destroyed) span destroy_detached destroys only e1's attached effects.
    const std::array<EntityId, 2> destroyed_entities = {e1, e3};
    reg.destroy_detached(std::span<const EntityId>(destroyed_entities));
    for (IEffect* fx : emitters) {
        if (fx->entity_id() == e1) CHECK(fx->destroyed());
        else CHECK_FALSE(fx->destroyed());
    }

    // 2. gc() invokes release() in strictly ascending creation-id order, swap-pops non_decals,
    //    and leaves decal_effects_ untouched in ascending id order.
    std::vector<osc::u32> released;
    reg.gc([&](IEffect& fx) { released.push_back(fx.id()); });
    REQUIRE(released.size() == 4);
    for (size_t i = 1; i < released.size(); ++i) CHECK(released[i - 1] < released[i]);
    CHECK(reg.non_decal_effects().size() == 4);
    CHECK(reg.decal_effects().size() == 4);
    for (size_t i = 1; i < reg.decal_effects().size(); ++i) {
        CHECK(reg.decal_effects()[i - 1]->id() < reg.decal_effects()[i]->id());
    }

    // 3. Decal delta log captures seen_by mutation and destroy.
    const osc::u64 seq0 = reg.decal_change_seq();
    decals[1]->set_seen_by(0b11u);
    decals[2]->mark_destroyed();
    REQUIRE(reg.has_decal_changes_since(seq0));
    const auto changes = reg.decal_changes_since(seq0);
    REQUIRE(changes.size() == 2);
    CHECK(changes[0].id == decals[1]->id());
    CHECK_FALSE(changes[0].removed);
    CHECK(changes[1].id == decals[2]->id());
    CHECK(changes[1].removed);

    // 4. all_sorted_by_id() & StateIO roundtrip preserve exact ascending order + bump reload epoch.
    const std::vector<IEffect*> before_sorted = reg.all_sorted_by_id();
    REQUIRE(before_sorted.size() == reg.count());
    for (size_t i = 1; i < before_sorted.size(); ++i) {
        CHECK(before_sorted[i - 1]->id() < before_sorted[i]->id());
    }

    std::vector<osc::u8> bytes;
    {
        StateWriter w(bytes);
        StateIO::save(w, reg);
    }
    IEffectRegistry loaded;
    const osc::u64 epoch_before = loaded.decal_reload_epoch();
    {
        StateReader r(bytes);
        StateIO::load(r, loaded);
        REQUIRE(r.ok());
    }
    CHECK(loaded.decal_reload_epoch() > epoch_before);
    const std::vector<IEffect*> after_sorted = loaded.all_sorted_by_id();
    REQUIRE(after_sorted.size() == before_sorted.size());
    for (size_t i = 0; i < after_sorted.size(); ++i) {
        CHECK(after_sorted[i]->id() == before_sorted[i]->id());
        CHECK(after_sorted[i]->type() == before_sorted[i]->type());
        CHECK(after_sorted[i]->destroyed() == before_sorted[i]->destroyed());
        CHECK((after_sorted[i]->decal() != nullptr) == (before_sorted[i]->decal() != nullptr));
    }
}
