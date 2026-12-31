// Moho's collision cells (EntityOccupationManager), which GetUnitsInRect and
// GetReclaimablesInRect gather from: what touches a rectangle's 4-unit cells
// by its collision box, in the cells' order.

#include <catch2/catch_test_macros.hpp>

#include "sim/collision_cells.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/pose.hpp"
#include "sim/prop.hpp"
#include "sim/unit.hpp"

#include <atomic>
#include <bit>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

using osc::f32;
using osc::sim::CollisionCells;
using osc::sim::CollisionShape;
using osc::sim::CollisionShapeType;
using osc::sim::Entity;
using osc::sim::EntityId;
using osc::sim::EntityRegistry;
using osc::sim::Prop;
using osc::sim::Quaternion;
using osc::sim::Unit;
using osc::sim::Vector3;

namespace {

CollisionShape box(f32 hx, f32 hz) {
    CollisionShape s;
    s.type = CollisionShapeType::BOX;
    s.sx = hx;
    s.sy = 0.5f;
    s.sz = hz;
    return s;
}

CollisionShape sphere(f32 r) {
    CollisionShape s;
    s.type = CollisionShapeType::SPHERE;
    s.sx = r;
    return s;
}

EntityId add_unit(EntityRegistry& reg, const Vector3& at, const CollisionShape& shape) {
    auto u = std::make_unique<Unit>();
    u->set_position(at);
    u->set_default_collision_shape(shape);
    return reg.register_entity(std::move(u));
}

EntityId add_prop(EntityRegistry& reg, const Vector3& at, const CollisionShape& shape) {
    auto p = std::make_unique<Prop>();
    p->set_position(at);
    p->set_default_collision_shape(shape);
    return reg.register_entity(std::move(p));
}

/// The ids a gather over the world rectangle finds, in its order.
std::vector<EntityId> gather(EntityRegistry& reg, f32 x0, f32 z0, f32 x1, f32 z1, bool props = true,
                             bool others = false) {
    std::vector<EntityId> ids;
    for (const Entity* e : reg.collision_cells().gather(CollisionCells::query_rect(x0, z0, x1, z1),
                                                        true, props, others)) {
        ids.push_back(e->entity_id());
    }
    return ids;
}

bool same(const CollisionCells::Rect& r, int x, int z, int w, int h) {
    return r.x == x && r.z == z && r.w == w && r.h == h;
}

} // namespace

TEST_CASE("a query covers whole cells, as Moho's func_Rect2fToInt16 rounds it",
          "[collision_cells]") {
    // Aligned: exactly cells 32..47 by 160..175.
    CHECK(same(CollisionCells::query_rect(128, 640, 192, 704), 32, 160, 16, 16));
    // Truncated to whole units, then the far side rounded up to a cell.
    CHECK(same(CollisionCells::query_rect(130.7f, 1, 131.2f, 1), 32, 0, 1, 1));
    CHECK(same(CollisionCells::query_rect(127.9f, 0, 128.1f, 0), 31, 0, 1, 1));
    // Off the map, or inside out: clamped to one cell at the corner.
    CHECK(same(CollisionCells::query_rect(-40, -40, -30, -30), 0, 0, 1, 1));
    CHECK(same(CollisionCells::query_rect(10, 10, 2, 2), 2, 2, 1, 1));
}

TEST_CASE("a box covers the cells its floored and ceiled corners reach (func_AABoxToRect)",
          "[collision_cells]") {
    CHECK(same(CollisionCells::box_rect(127.5f, 0, 128.5f, 1), 31, 0, 2, 1));
    CHECK(same(CollisionCells::box_rect(5, 5, 5, 5), 1, 1, 1, 1));
    // A far side on a cell's edge stops short of the next cell.
    CHECK(same(CollisionCells::box_rect(124, 0, 128, 1), 31, 0, 1, 1));
    // Off the map: clamped to the edge's cell.
    CHECK(same(CollisionCells::box_rect(-3, -3, 2, 2), 0, 0, 1, 1));
}

TEST_CASE("a gather takes what its box touches, not what stands in the rectangle",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    // Centred outside the rectangle (x 128 up), its box reaches into it.
    const EntityId reaching = add_unit(reg, {126, 0, 140}, box(3, 1));
    // Centred outside, its box short of it.
    add_unit(reg, {124, 0, 140}, box(0.5f, 0.5f));
    // Centred inside with no shape: in no cell.
    add_unit(reg, {150, 0, 140}, CollisionShape{});
    const EntityId inside = add_prop(reg, {150, 0, 150}, box(1, 1));
    CHECK(gather(reg, 128, 128, 192, 192) == std::vector<EntityId>{reaching, inside});
    // GetUnitsInRect's: units alone.
    CHECK(gather(reg, 128, 128, 192, 192, false) == std::vector<EntityId>{reaching});
}

TEST_CASE("a gather goes cell by cell along each row, units then props, the last linked first",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId prop = add_prop(reg, {10, 0, 10}, box(0.5f, 0.5f));
    const EntityId first = add_unit(reg, {10, 0, 10}, box(0.5f, 0.5f));
    const EntityId second = add_unit(reg, {10.5f, 0, 10.5f}, box(0.5f, 0.5f));
    // Cell (3, 2) comes before cell (2, 3): its row is earlier.
    const EntityId next_row = add_unit(reg, {10, 0, 14}, box(0.5f, 0.5f));
    const EntityId along = add_unit(reg, {14, 0, 10}, box(0.5f, 0.5f));
    CHECK(gather(reg, 8, 8, 16, 16) == std::vector<EntityId>{second, first, prop, along, next_row});
    // A box over several cells comes once, where it is first met.
    const EntityId wide = add_unit(reg, {12, 0, 10}, box(3, 0.5f));
    CHECK(gather(reg, 8, 8, 16, 16) ==
          std::vector<EntityId>{wide, second, first, prop, along, next_row});
}

TEST_CASE("the other entities come after a cell's props, and only when asked",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    auto shot = std::make_unique<Entity>();
    shot->set_position({10, 0, 10});
    shot->set_default_collision_shape(sphere(0.3f));
    const EntityId other = reg.register_entity(std::move(shot));
    const EntityId prop = add_prop(reg, {10.5f, 0, 10.5f}, box(0.5f, 0.5f));
    const EntityId unit = add_unit(reg, {11, 0, 11}, box(0.5f, 0.5f));
    const EntityId along = add_unit(reg, {14, 0, 10}, box(0.5f, 0.5f));
    CHECK(gather(reg, 8, 8, 16, 16, true, true) == std::vector<EntityId>{unit, prop, other, along});
    CHECK(gather(reg, 8, 8, 16, 16) == std::vector<EntityId>{unit, prop, along});
}

TEST_CASE("a move relinks as it is committed, and only if its cells changed", "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId a = add_unit(reg, {10, 0, 10}, box(0.5f, 0.5f));
    const EntityId b = add_unit(reg, {10, 0, 10}, box(0.5f, 0.5f));
    Entity& ea = *reg.find(a);
    Entity& eb = *reg.find(b);

    // Within its cells: no relink, so b stays first.
    ea.set_position({10.5f, 0, 10.2f});
    reg.advance_coords();
    CHECK(gather(reg, 8, 8, 12, 12) == std::vector<EntityId>{b, a});

    // Away: the cells see it only once they advance.
    ea.set_position({100, 0, 100});
    CHECK(gather(reg, 8, 8, 12, 12) == std::vector<EntityId>{b, a});
    CHECK(gather(reg, 96, 96, 104, 104).empty());
    reg.advance_coords();
    CHECK(gather(reg, 8, 8, 12, 12) == std::vector<EntityId>{b});
    CHECK(gather(reg, 96, 96, 104, 104) == std::vector<EntityId>{a});

    // Two moves in one tick relink as they are committed, in id order (Moho's coordinate
    // list), both into cell (25, 25): b is committed last, so it comes first.
    ea.set_position({40, 0, 40});
    eb.set_position({102, 0, 101.8f});
    ea.set_position({102, 0, 102});
    reg.advance_coords();
    CHECK(gather(reg, 96, 96, 104, 104) == std::vector<EntityId>{b, a});

    // Away and back within a tick: its cells never changed, so no relink.
    ea.set_position({300, 0, 300});
    ea.set_position({102, 0, 102});
    reg.advance_coords();
    CHECK(gather(reg, 96, 96, 104, 104) == std::vector<EntityId>{b, a});
}

TEST_CASE("turning a long box moves its cells", "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    // 12 long across x: cells 24 to 26 of row 25.
    const EntityId id = add_unit(reg, {102, 0, 102}, box(6, 0.5f));
    CHECK(gather(reg, 104, 100, 107, 103) == std::vector<EntityId>{id}); // cell (26, 25)
    CHECK(gather(reg, 100, 104, 103, 107).empty());                 // cell (25, 26)
    // A quarter turn about y: its length now runs along z, and its cells
    // follow once they advance.
    const f32 h = std::sqrt(0.5f);
    reg.find(id)->set_orientation(Quaternion{0, h, 0, h});
    CHECK(gather(reg, 104, 100, 107, 103) == std::vector<EntityId>{id});
    reg.advance_coords();
    CHECK(gather(reg, 104, 100, 107, 103).empty());
    CHECK(gather(reg, 100, 104, 103, 107) == std::vector<EntityId>{id});
}

TEST_CASE("a new shape relinks at once; none takes it out", "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId id = add_unit(reg, {100, 0, 100}, box(0.5f, 0.5f));
    CHECK(gather(reg, 116, 96, 120, 104).empty());
    reg.find(id)->set_collision_shape(sphere(20));
    CHECK(gather(reg, 116, 96, 120, 104) == std::vector<EntityId>{id});
    reg.find(id)->set_collision_shape(CollisionShape{});
    CHECK(gather(reg, 96, 96, 104, 104).empty());
    reg.find(id)->revert_collision_shape();
    CHECK(gather(reg, 96, 96, 104, 104) == std::vector<EntityId>{id});
}

TEST_CASE("a destroyed entity is found until it is freed", "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId id = add_unit(reg, {100, 0, 100}, box(0.5f, 0.5f));
    // Moved, then destroyed in the same tick: its move is dropped with it.
    reg.find(id)->set_position({200, 0, 200});
    reg.unregister_entity(id);
    CHECK(gather(reg, 96, 96, 104, 104) == std::vector<EntityId>{id});
    reg.collect_garbage();
    CHECK(gather(reg, 96, 96, 104, 104).empty());
    reg.advance_coords();
    CHECK(gather(reg, 196, 196, 204, 204).empty());
}

TEST_CASE("a box past the map's edge wraps into the next row, as Moho's index does",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512); // 128 cells across
    // Cell x 130 of row 10 is cell 2 of row 11.
    const EntityId id = add_unit(reg, {522, 0, 42}, box(0.5f, 0.5f));
    CHECK(gather(reg, 8, 44, 12, 48) == std::vector<EntityId>{id});
    // A gather itself stops at the edge.
    CHECK(gather(reg, 508, 40, 600, 44).empty());
}

TEST_CASE("a box wider than the map covers it once; wild numbers stay defined",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512); // 128 cells square
    // A broken orientation once scaled boxes past 10^8 units: Moho would
    // fill 65535 cells square, where the map has 128.
    const EntityId id = add_unit(reg, {100, 0, 100}, sphere(1e7f));
    CHECK(reg.find(id)->cell_link().w == 128);
    CHECK(reg.find(id)->cell_link().h == 128);
    CHECK(gather(reg, 500, 500, 504, 504) == std::vector<EntityId>{id});
    // NaN and infinities are clamped before converting to ints.
    CHECK(same(CollisionCells::query_rect(std::nanf(""), -INFINITY, INFINITY, 1e30f), 0, 0, 65535,
               65535));
    CHECK(same(CollisionCells::box_rect(std::nanf(""), 8, 9, INFINITY), 0, 2, 3, 65533));
}

TEST_CASE("a snapshot's links come back in their order, and go on from its count",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId a = add_unit(reg, {10, 0, 10}, box(0.5f, 0.5f));
    const EntityId b = add_prop(reg, {10, 0, 10}, box(0.5f, 0.5f));
    const EntityId c = add_unit(reg, {10, 0, 10}, box(0.5f, 0.5f));
    // a goes and comes back: relinked last, so first among the units.
    reg.find(a)->set_position({100, 0, 100});
    reg.advance_coords();
    reg.find(a)->set_position({10, 0, 10});
    reg.advance_coords();
    const auto before = gather(reg, 8, 8, 12, 12);
    CHECK(before == std::vector<EntityId>{a, c, b});
    const auto count = reg.collision_cells().link_count();

    // As a load does: cells emptied, each entity's seq kept.
    auto& cells = reg.collision_cells();
    cells.clear();
    cells.restore({reg.find(c), reg.find(a), reg.find(b)}, count);
    CHECK(gather(reg, 8, 8, 12, 12) == before);
    CHECK(cells.link_count() == count);
    const EntityId d = add_unit(reg, {10, 0, 10}, box(0.5f, 0.5f));
    CHECK(reg.find(d)->cell_link().seq == count + 1);
    CHECK(gather(reg, 8, 8, 12, 12) == std::vector<EntityId>{d, a, c, b});
}

TEST_CASE("pooled collision cells keep LIFO order across churn, recycling, and wrapped boxes",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    std::vector<EntityId> ids;
    ids.reserve(12);
    for (int i = 0; i < 12; ++i) {
        ids.push_back(
            add_unit(reg, {10.0f + 0.05f * static_cast<f32>(i), 0, 10.0f}, box(0.4f, 0.4f)));
    }
    // Remove every even unit and free them to populate the arena free list.
    for (int i = 0; i < 12; i += 2) reg.unregister_entity(ids[static_cast<size_t>(i)]);
    reg.collect_garbage();

    // Move remaining unit 3 out and back so it jumps to the head of the cell's LIFO list.
    reg.find(ids[3])->set_position({100, 0, 100});
    reg.advance_coords();
    reg.find(ids[3])->set_position({10, 0, 10});
    reg.advance_coords();

    // Spawn new units that recycle freed nodes.
    const EntityId recycled_a = add_unit(reg, {10.2f, 0, 10.2f}, box(0.4f, 0.4f));
    const EntityId recycled_b = add_unit(reg, {10.3f, 0, 10.3f}, box(0.4f, 0.4f));
    CHECK(gather(reg, 8, 8, 12, 12) == std::vector<EntityId>{recycled_b, recycled_a, ids[3],
                                                             ids[11], ids[9], ids[7], ids[5],
                                                             ids[1]});

    // A wide unit wrapping across the map edge into row 11, then removed, leaves neighbours intact.
    const EntityId neighbour = add_unit(reg, {10, 0, 46}, box(0.5f, 0.5f));
    const EntityId wrapped = add_unit(reg, {522, 0, 42}, box(6.0f, 0.5f));
    CHECK(gather(reg, 8, 44, 12, 48) == std::vector<EntityId>{wrapped, neighbour});
    reg.unregister_entity(wrapped);
    reg.collect_garbage();
    CHECK(gather(reg, 8, 44, 12, 48) == std::vector<EntityId>{neighbour});
}

TEST_CASE("for_each_in_rect and gather_into spill past inline dedup and allow re-entrant and "
          "concurrent reads",
          "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    // 28 units across cells [2..5] x [2..5], including wide boxes spanning multiple cells so
    // dedup spills past the 16-entry inline stack set into thread-local storage.
    for (int i = 0; i < 28; ++i) {
        const int col = i % 7;
        const int row = i / 7;
        const f32 x = 9.0f + static_cast<f32>(col) * 2.0f;
        const f32 z = 9.0f + static_cast<f32>(row) * 3.5f;
        const bool wide = (i % 3 == 0);
        add_unit(reg, {x, 0, z}, wide ? box(3.0f, 3.0f) : box(0.5f, 0.5f));
    }
    add_prop(reg, {12, 0, 12}, box(3.0f, 3.0f));

    const auto& cells = reg.collision_cells();
    const auto rect = CollisionCells::query_rect(8, 8, 24, 24);
    const auto expected_ptrs = cells.gather(rect, true, true, false);
    REQUIRE(expected_ptrs.size() == 29);

    // gather_into reuses caller buffer cleanly across calls.
    std::vector<Entity*> buf;
    cells.gather_into(rect, true, true, false, buf);
    CHECK(buf == expected_ptrs);
    cells.gather_into(rect, true, true, false, buf);
    CHECK(buf == expected_ptrs);

    // for_each_in_rect void visitor matches gather order.
    std::vector<Entity*> visited;
    CHECK_FALSE(
        cells.for_each_in_rect(rect, true, true, false, [&](Entity& e) { visited.push_back(&e); }));
    CHECK(visited == expected_ptrs);

    // Early-stop bool visitor stops at the 20th entity and returns true.
    std::vector<Entity*> partial;
    CHECK(cells.for_each_in_rect(rect, true, true, false, [&](Entity& e) {
        partial.push_back(&e);
        return partial.size() == 20;
    }));
    REQUIRE(partial.size() == 20);
    for (size_t i = 0; i < 20; ++i) CHECK(partial[i] == expected_ptrs[i]);

    // Re-entrant nested for_each_in_rect inside a visitor callback (both spilling > 16).
    std::vector<Entity*> outer;
    bool inner_ok = true;
    cells.for_each_in_rect(rect, true, true, false, [&](Entity& e) {
        outer.push_back(&e);
        if (outer.size() == 18) {
            std::vector<Entity*> inner;
            cells.for_each_in_rect(rect, true, true, false,
                                   [&](Entity& ie) { inner.push_back(&ie); });
            if (inner != expected_ptrs) inner_ok = false;
        }
    });
    CHECK(inner_ok);
    CHECK(outer == expected_ptrs);

    // Concurrent read-only queries across threads mutate neither CollisionCells nor Entity.
    std::atomic<bool> all_ok{true};
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            std::vector<Entity*> local;
            for (int iter = 0; iter < 100; ++iter) {
                cells.gather_into(rect, true, true, false, local);
                if (local != expected_ptrs) all_ok.store(false);
            }
        });
    }
    for (auto& th : threads) th.join();
    CHECK(all_ok.load());
}

TEST_CASE("UnitCellView occupancy bitmap and units_epoch track cell changes", "[collision_cells]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const auto& cells = reg.collision_cells();
    const auto count_bits = [&] {
        const auto v = cells.unit_cell_view();
        size_t n = 0;
        for (size_t w = 0; w < v.non_empty_word_count; ++w) {
            n += static_cast<size_t>(std::popcount(v.non_empty_bits[w]));
        }
        return n;
    };
    CHECK(count_bits() == 0);
    const osc::u64 ep0 = cells.units_epoch();

    const EntityId a = add_unit(reg, {10, 0, 10}, box(0.5f, 0.5f));
    const osc::u64 ep1 = cells.units_epoch();
    CHECK(ep1 > ep0);
    CHECK(count_bits() == 1);

    // Second unit in the same cell keeps occupancy bit count at 1 while bumping epoch.
    const EntityId b = add_unit(reg, {10.2f, 0, 10.2f}, box(0.5f, 0.5f));
    const osc::u64 ep2 = cells.units_epoch();
    CHECK(ep2 > ep1);
    CHECK(count_bits() == 1);

    // Moving unit `a` to a different cell sets the new bit while keeping the old bit (b still
    // there).
    reg.find(a)->set_position({102, 0, 102});
    reg.advance_coords();
    CHECK(cells.units_epoch() > ep2);
    CHECK(count_bits() == 2);

    // Removing both units clears all occupancy bits.
    reg.unregister_entity(a);
    reg.unregister_entity(b);
    reg.collect_garbage();
    CHECK(count_bits() == 0);
}

namespace {

struct Skirt {
    f32 size_x = 0;
    f32 size_z = 0;
    f32 offset_x = 0;
    f32 offset_z = 0;
};

Unit& add_skirted(EntityRegistry& reg, const Vector3& at, const CollisionShape& shape, f32 size,
                  const Skirt& skirt, const Quaternion& turn = {}) {
    auto u = std::make_unique<Unit>();
    u->set_position(at);
    u->set_orientation(turn);
    u->set_size_xz(size, size);
    u->set_skirt(skirt.size_x, skirt.size_z, skirt.offset_x, skirt.offset_z);
    u->set_default_collision_shape(shape);
    return static_cast<Unit&>(*reg.find(reg.register_entity(std::move(u))));
}

bool filed(const Entity& e, int x, int z, int w, int h) {
    const auto& l = e.cell_link();
    return l.x == x && l.z == z && l.w == w && l.h == h;
}

constexpr f32 kHalfRoot2 = 0.70710677f;
const Quaternion kQuarterTurn{0, kHalfRoot2, 0, kHalfRoot2};

/// Moho's AxisAlignedBoundsFromBox, corner by corner: Box3::ComputeVertices, then
/// ContAlignedBox3's centre and half-diagonal.
CollisionCells::Rect corner_rect(const Unit& u, f32 half_x, f32 half_z) {
    const CollisionShape& s = u.collision_shape();
    const Quaternion& q = u.orientation();
    const Vector3 c = osc::sim::mult_quad_vec(q, {s.cx, s.cy, s.cz});
    const f32 xx = q.x * 2.0f * q.x;
    const f32 yy = q.y * 2.0f * q.y;
    const f32 zz = q.z * 2.0f * q.z;
    const f32 wx = q.w * 2.0f * q.x;
    const f32 wy = q.w * 2.0f * q.y;
    const f32 wz = q.w * 2.0f * q.z;
    const f32 xy = q.y * 2.0f * q.x;
    const f32 xz = q.z * 2.0f * q.x;
    const f32 yz = q.z * 2.0f * q.y;
    const f32 centre[2] = {u.position().x + c.x, u.position().z + c.z};
    const f32 axes[2][3] = {{1.0f - (zz + yy), xy - wz, wy + xz},
                            {xz - wy, yz + wx, 1.0f - (yy + xx)}};
    const f32 extents[3] = {half_x, s.sy, half_z};
    f32 lo[2];
    f32 hi[2];
    for (int lane = 0; lane < 2; ++lane) {
        for (int corner = 0; corner < 8; ++corner) {
            f32 v = centre[lane];
            for (int axis = 0; axis < 3; ++axis) {
                const f32 along = extents[axis] * axes[lane][axis];
                v = ((corner >> axis) & 1) != 0 ? v + along : v - along;
            }
            lo[lane] = corner == 0 ? v : std::min(lo[lane], v);
            hi[lane] = corner == 0 ? v : std::max(hi[lane], v);
        }
        const f32 middle = 0.5f * (lo[lane] + hi[lane]);
        const f32 half = 0.5f * (hi[lane] - lo[lane]);
        lo[lane] = middle - half;
        hi[lane] = middle + half;
    }
    return CollisionCells::box_rect(lo[0], lo[1], hi[0], hi[1]);
}

} // namespace

TEST_CASE("A unit is found by a rect its skirt reaches and its box doesn't, turned or not",
          "[collision_cells][skirt]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    // Its box covers cell (25, 25). Half of |-2| + 8 is 5: x from 97 to 107, cells 24 to 26.
    const Vector3 centre{102, 0, 102};
    const CollisionShape square_box = box(2, 2);
    const Skirt plain_skirt{4, 4, 0, 0};
    const Skirt wide_skirt{8, 4, -2, 0};
    const Quaternion unturned{};
    const Unit& plain = add_skirted(reg, centre, square_box, 4, plain_skirt, unturned);
    const Unit& unit = add_skirted(reg, centre, square_box, 4, wide_skirt, unturned);
    CHECK(filed(plain, 25, 25, 1, 1));
    CHECK(filed(unit, 24, 25, 3, 1));
    CHECK(gather(reg, 104, 100, 108, 104) == std::vector<EntityId>{unit.entity_id()});
    CHECK(gather(reg, 96, 100, 100, 104) == std::vector<EntityId>{unit.entity_id()});
    CHECK(gather(reg, 100, 104, 104, 108).empty());

    // Its cached bounds stay its box's (UpdateAABox).
    Vector3 lo;
    Vector3 hi;
    REQUIRE(unit.cached_world_aabb(lo, hi));
    CHECK(lo.x == 100.0f);
    CHECK(hi.x == 104.0f);

    const Vector3 turned_at{202, 0, 202};
    const Unit& made_turned = add_skirted(reg, turned_at, square_box, 4, wide_skirt, kQuarterTurn);
    CHECK(filed(made_turned, 50, 49, 1, 3));
    reg.find(unit.entity_id())->set_orientation(kQuarterTurn);
    reg.advance_coords();
    CHECK(filed(unit, 25, 24, 1, 3));
    CHECK(gather(reg, 104, 100, 108, 104).empty());
    CHECK(gather(reg, 100, 104, 104, 108) == std::vector<EntityId>{unit.entity_id()});

    CHECK(filed(add_skirted(reg, {302, 0, 302}, box(2, 2), 12, {4, 4, 0, 0}), 74, 74, 3, 3));
}

TEST_CASE("A unit's box past its skirt is filed by the skirt once it moves or turns",
          "[collision_cells][skirt]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    // A box 12 wide round a blueprint 4 wide: x from 96 to 108, filed as if from 100 to 104.
    Unit& unit = add_skirted(reg, {102, 0, 102}, box(6, 2), 4, {4, 4, 0, 0});
    CHECK(filed(unit, 25, 25, 1, 1));
    CHECK(gather(reg, 104, 100, 108, 104).empty());
    unit.set_orientation(kQuarterTurn);
    reg.advance_coords();
    CHECK(filed(unit, 25, 25, 1, 1));
    CHECK(gather(reg, 100, 104, 104, 108).empty());

    unit.set_collision_shape(box(6, 2));
    CHECK(filed(unit, 25, 24, 1, 3));
    CHECK(gather(reg, 100, 104, 104, 108) == std::vector<EntityId>{unit.entity_id()});
    unit.set_position({102, 1, 102});
    reg.advance_coords();
    CHECK(filed(unit, 25, 25, 1, 1));
    CHECK(gather(reg, 100, 104, 104, 108).empty());
}

TEST_CASE("A sphere unit and a prop are filed by their shapes, whatever the skirt",
          "[collision_cells][skirt]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    Unit& ball = add_skirted(reg, {102, 0, 102}, sphere(1.5f), 4, {12, 12, -4, -4});
    CHECK(filed(ball, 25, 25, 1, 1));
    ball.set_orientation(kQuarterTurn);
    reg.advance_coords();
    CHECK(filed(ball, 25, 25, 1, 1));
    const EntityId prop = add_prop(reg, {202, 0, 202}, box(2, 2));
    CHECK(filed(*reg.find(prop), 50, 50, 1, 1));
    CHECK(
        filed(add_skirted(reg, {102, 0, 102}, box(1.5f, 1.5f), 4, {12, 12, -4, -4}), 23, 23, 5, 5));
    CHECK(filed(add_skirted(reg, {202, 0, 202}, box(2, 2), 4, {12, 12, -4, -4}), 48, 48, 5, 5));
}

TEST_CASE("A unit turned any way is filed where Moho's corners of its widened box reach",
          "[collision_cells][skirt]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    osc::u32 word = 7;
    const auto pick = [&word](f32 lo, f32 hi) {
        word = word * 1664525u + 1013904223u;
        return lo + (hi - lo) * static_cast<f32>((word >> 8) % 10000) / 10000.0f;
    };
    CollisionShape shape = box(1.25f, 0.75f);
    shape.sy = 1.5f;
    shape.cx = 0.5f;
    shape.cy = 1.5f;
    shape.cz = -0.25f;
    for (int i = 0; i < 2000; ++i) {
        // Heading by eighths of a turn on whole places too, where an edge lies on a cell's.
        const bool square = i % 2 == 0;
        const f32 heading = square ? static_cast<f32>(i % 16) * 0.7853982f : pick(-3.0f, 3.0f);
        const Quaternion turn =
            square ? osc::sim::euler_to_quat(heading, 0.0f, 0.0f)
                   : osc::sim::euler_to_quat(heading, pick(-1.0f, 1.0f), pick(-1.0f, 1.0f));
        const Vector3 at{square ? static_cast<f32>(20 + i % 90) : pick(20, 480), 0,
                         square ? static_cast<f32>(20 + i % 70) : pick(20, 480)};
        const Skirt skirt{8, 5, -2, -1};
        const Unit& u = add_skirted(reg, at, shape, 3, skirt, turn);
        const CollisionCells::Rect want = corner_rect(u, 5.0f, 3.0f);
        INFO("at " << at.x << ", " << at.z << " heading " << heading);
        REQUIRE(filed(u, want.x, want.z, want.w, want.h));
    }
}

TEST_CASE("A load files a unit as it was filed: by its skirt, or by the shape it was given",
          "[collision_cells][skirt]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    Unit& moved = add_skirted(reg, {102, 0, 102}, box(2, 2), 4, {8, 4, -2, 0});
    Unit& reshaped = add_skirted(reg, {102, 0, 102}, box(2, 2), 4, {8, 4, -2, 0});
    reshaped.revert_collision_shape();
    REQUIRE(filed(moved, 24, 25, 3, 1));
    REQUIRE(filed(reshaped, 25, 25, 1, 1));
    auto& cells = reg.collision_cells();
    const auto count = cells.link_count();
    cells.clear();
    cells.restore({&moved, &reshaped}, count);
    CHECK(filed(moved, 24, 25, 3, 1));
    CHECK(filed(reshaped, 25, 25, 1, 1));
}

TEST_CASE("A box no skirt widens is filed in the cells its corners reach",
          "[collision_cells][corners]") {
    EntityRegistry reg;
    reg.init_spatial_grid(512, 512);
    const EntityId prop = add_prop(reg, {66.7f, 0, 66.7f}, box(2.7f, 2.7f));
    const EntityId unit = add_unit(reg, {66.7f, 0, 66.7f}, box(2.7f, 2.7f));
    for (const EntityId id : {prop, unit}) {
        const auto& l = reg.find(id)->cell_link();
        CHECK(l.x == 16);
        CHECK(l.z == 16);
        CHECK(l.w == 2);
        CHECK(l.h == 2);
    }
    CHECK(gather(reg, 61, 61, 63, 63).empty());
    CHECK(gather(reg, 65, 65, 67, 67).size() == 2);
}
