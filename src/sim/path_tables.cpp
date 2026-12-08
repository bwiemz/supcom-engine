#include "sim/path_tables.hpp"

#include "core/worker_pool.hpp"
#include "map/terrain.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace osc::sim {

namespace {

namespace oc = blueprints::occupancy;
constexpr u8 kLandSeabed = oc::kLand | oc::kSeabed;
constexpr u8 kWaterSubSeabed = oc::kWater | oc::kSub | oc::kSeabed;
constexpr f32 kNoWater = -10000.0f;

void warm_terrain_lut(const map::Terrain& terrain) {
    if (terrain.has_pow2_cell_lut()) {
        (void)terrain.cell_caps_lut();
    } else {
        (void)terrain.cell_caps_f32_lut();
    }
}

u8 eval_multi_cell_caps(const blueprints::Footprint& fp, const map::Terrain::CellCaps* pow2_lut,
                        const map::Terrain::CellCapsF32* f32_lut, f32 scale, f32 water,
                        bool track_slope, i32 mw, i32 mh, i32 x0, i32 z0) noexcept {
    const i32 sx = fp.size_x;
    const i32 sz = fp.size_z;
    const i32 x1 = x0 + sx;
    const i32 z1 = z0 + sz;
    if (x0 < 0 || z0 < 0 || x1 >= mw || z1 >= mh) return 0;

    if (pow2_lut) {
        // Fuse interior [x0..x1) x [z0..z1) blocking + height/slope scan, then check right/bottom
        // border cells [x == x1] and [z == z1] for blocking (exact match to map_caps()).
        u16 min_raw = std::numeric_limits<u16>::max();
        u16 max_raw = 0;
        u16 max_diff_raw = 0;
        for (i32 qz = z0; qz < z1; ++qz) {
            const size_t row = static_cast<size_t>(qz) * static_cast<size_t>(mw);
            for (i32 qx = x0; qx < x1; ++qx) {
                const map::Terrain::CellCaps& c = pow2_lut[row + static_cast<size_t>(qx)];
                if (c.blocking != 0) return 0;
                if (c.min_raw < min_raw) min_raw = c.min_raw;
                if (c.max_raw > max_raw) max_raw = c.max_raw;
                if (track_slope && c.max_diff_raw > max_diff_raw) max_diff_raw = c.max_diff_raw;
            }
            if (pow2_lut[row + static_cast<size_t>(x1)].blocking != 0) return 0;
        }
        const size_t bottom_row = static_cast<size_t>(z1) * static_cast<size_t>(mw);
        for (i32 x = x0; x <= x1; ++x) {
            if (pow2_lut[bottom_row + static_cast<size_t>(x)].blocking != 0) return 0;
        }
        const f32 lowest = static_cast<f32>(min_raw) * scale;
        const f32 highest = static_cast<f32>(max_raw) * scale;
        u8 caps = fp.caps;
        if (fp.min_water_depth > water - highest) caps &= static_cast<u8>(~kWaterSubSeabed);
        if (water - lowest > fp.max_water_depth) caps &= static_cast<u8>(~kLandSeabed);
        if (track_slope && (caps & kLandSeabed) != 0) {
            const f32 step = static_cast<f32>(max_diff_raw) * scale;
            if (step > fp.max_slope) caps &= static_cast<u8>(~kLandSeabed);
        }
        return caps;
    }

    f32 lowest = std::numeric_limits<f32>::infinity();
    f32 highest = -std::numeric_limits<f32>::infinity();
    f32 step = 0.0f;
    for (i32 qz = z0; qz < z1; ++qz) {
        const size_t row = static_cast<size_t>(qz) * static_cast<size_t>(mw);
        for (i32 qx = x0; qx < x1; ++qx) {
            const map::Terrain::CellCapsF32& c = f32_lut[row + static_cast<size_t>(qx)];
            if (c.blocking != 0) return 0;
            lowest = std::min(lowest, c.lowest);
            highest = std::max(highest, c.highest);
            if (track_slope) step = std::max(step, c.max_step);
        }
        if (f32_lut[row + static_cast<size_t>(x1)].blocking != 0) return 0;
    }
    const size_t bottom_row = static_cast<size_t>(z1) * static_cast<size_t>(mw);
    for (i32 x = x0; x <= x1; ++x) {
        if (f32_lut[bottom_row + static_cast<size_t>(x)].blocking != 0) return 0;
    }
    u8 caps = fp.caps;
    if (fp.min_water_depth > water - highest) caps &= static_cast<u8>(~kWaterSubSeabed);
    if (water - lowest > fp.max_water_depth) caps &= static_cast<u8>(~kLandSeabed);
    if (track_slope && (caps & kLandSeabed) != 0 && step > fp.max_slope) {
        caps &= static_cast<u8>(~kLandSeabed);
    }
    return caps;
}

} // namespace

void TerrainCapsCache::fill_rect(Entry& entry, const map::Terrain& terrain, i32 x0, i32 z0, i32 x1,
                                 i32 z1, WorkerPool* pool) {
    const i32 mw = static_cast<i32>(entry.width);
    const i32 mh = static_cast<i32>(entry.height);
    if (mw <= 0 || mh <= 0) return;
    const i32 cx0 = std::max(x0, 0);
    const i32 cz0 = std::max(z0, 0);
    const i32 cx1 = std::min(x1, mw);
    const i32 cz1 = std::min(z1, mh);
    if (cx0 >= cx1 || cz0 >= cz1) return;

    const map::Terrain::CellCaps* pow2_lut =
        terrain.has_pow2_cell_lut() ? terrain.cell_caps_lut().data() : nullptr;
    const map::Terrain::CellCapsF32* f32_lut =
        pow2_lut ? nullptr : terrain.cell_caps_f32_lut().data();
    const f32 scale = terrain.heightmap().scale();
    const f32 water = terrain.has_water() ? terrain.water_elevation() : kNoWater;
    const bool track_slope = (entry.fp.caps & kLandSeabed) != 0 && entry.fp.max_slope != 0.0f;
    const bool two_bit = entry.two_bit;
    const u8 full_caps = entry.key.caps;
    const u8 land_only = entry.land_only_caps;
    u64* const bits = entry.bits.data();

    const auto fill_rows = [&](i32 r0, i32 r1) {
        if (!two_bit) {
            for (i32 z = r0; z < r1; ++z) {
                const size_t row_base = static_cast<size_t>(z) * static_cast<size_t>(mw);
                i32 x = cx0;
                while (x < cx1) {
                    const size_t idx0 = row_base + static_cast<size_t>(x);
                    const size_t word = idx0 >> 6;
                    const u32 start_bit = static_cast<u32>(idx0 & 63u);
                    const i32 count = std::min(cx1 - x, static_cast<i32>(64u - start_bit));
                    u64 val = 0;
                    for (i32 k = 0; k < count; ++k) {
                        const u8 caps = eval_multi_cell_caps(entry.fp, pow2_lut, f32_lut, scale,
                                                             water, track_slope, mw, mh, x + k, z);
                        val |= static_cast<u64>(caps != 0) << (start_bit + static_cast<u32>(k));
                    }
                    if (count == 64) {
                        bits[word] = val;
                    } else {
                        const u64 mask = ((1ull << static_cast<u32>(count)) - 1ull) << start_bit;
                        bits[word] = (bits[word] & ~mask) | val;
                    }
                    x += count;
                }
            }
        } else {
            for (i32 z = r0; z < r1; ++z) {
                const size_t row_base = static_cast<size_t>(z) * static_cast<size_t>(mw);
                i32 x = cx0;
                while (x < cx1) {
                    const size_t idx0 = row_base + static_cast<size_t>(x);
                    const size_t bit_pos0 = idx0 << 1;
                    const size_t word = bit_pos0 >> 6;
                    const u32 start_bit = static_cast<u32>(bit_pos0 & 63u);
                    const i32 count = std::min(cx1 - x, static_cast<i32>((64u - start_bit) >> 1));
                    u64 val = 0;
                    for (i32 k = 0; k < count; ++k) {
                        const u8 caps = eval_multi_cell_caps(entry.fp, pow2_lut, f32_lut, scale,
                                                             water, track_slope, mw, mh, x + k, z);
                        const u64 code = caps == 0           ? 0ull
                                         : caps == full_caps ? 3ull
                                         : caps == land_only ? 1ull
                                                             : 2ull;
                        val |= code << (start_bit + (static_cast<u32>(k) << 1));
                    }
                    if (count == 32) {
                        bits[word] = val;
                    } else {
                        const u64 mask = ((1ull << (static_cast<u32>(count) << 1)) - 1ull)
                                         << start_bit;
                        bits[word] = (bits[word] & ~mask) | val;
                    }
                    x += count;
                }
            }
        }
    };

    // Full-width multi-row fills run in parallel across word-aligned row bands so bands write
    // disjoint u64 words with zero synchronization: 16 rows when mw % 64 == 0, 64 rows otherwise.
    const bool full_width = cx0 == 0 && cx1 == mw && cz0 == 0 && cz1 == mh;
    const size_t area = static_cast<size_t>(cx1 - cx0) * static_cast<size_t>(cz1 - cz0);
    if (full_width && pool && pool->workers() > 0 && area >= 65536 && mh >= 128) {
        const i32 band_rows = (mw & 63) == 0 ? 16 : 64;
        const size_t bands = static_cast<size_t>((mh + band_rows - 1) / band_rows);
        pool->parallel_for(bands, 1, [&](size_t lo, size_t hi) {
            const i32 r0 = static_cast<i32>(lo) * band_rows;
            const i32 r1 = std::min(mh, static_cast<i32>(hi) * band_rows);
            fill_rows(r0, r1);
        });
        return;
    }
    fill_rows(cz0, cz1);
}

void TerrainCapsCache::sync(const map::Terrain& terrain, WorkerPool* pool) {
    const u32 mw = terrain.map_width();
    const u32 mh = terrain.map_height();
    const u64 stamp = terrain.stamp();
    if (terrain_ == &terrain && terrain_stamp_ == stamp && width_ == mw && height_ == mh) {
        return;
    }
    if (entries_.empty()) {
        terrain_ = &terrain;
        terrain_stamp_ = stamp;
        flattenings_resets_ = terrain.flattenings_resets();
        flattenings_count_ = terrain.flattenings().size();
        width_ = mw;
        height_ = mh;
        return;
    }

    warm_terrain_lut(terrain);
    const auto& flats = terrain.flattenings();
    const bool incremental =
        terrain_ == &terrain && width_ == mw && height_ == mh &&
        terrain.flattenings_resets() == flattenings_resets_ && flats.size() >= flattenings_count_ &&
        terrain.unchanged_since(terrain_stamp_, -1000000, -1000000, -999999, -999999);

    if (incremental) {
        for (size_t i = flattenings_count_; i < flats.size(); ++i) {
            const map::Flattening& f = flats[i];
            for (const auto& e : entries_) {
                fill_rect(*e, terrain, f.x0 - static_cast<i32>(e->fp.size_x),
                          f.z0 - static_cast<i32>(e->fp.size_z), f.x1 + 1, f.z1 + 1, nullptr);
            }
        }
    } else {
        terrain_ = &terrain;
        width_ = mw;
        height_ = mh;
        const size_t cells = static_cast<size_t>(mw) * static_cast<size_t>(mh);
        for (const auto& e : entries_) {
            e->width = mw;
            e->height = mh;
            const size_t total_bits = e->two_bit ? (cells << 1) : cells;
            e->bits.assign((total_bits + 63) >> 6, 0ull);
            fill_rect(*e, terrain, 0, 0, static_cast<i32>(mw), static_cast<i32>(mh), pool);
        }
    }

    terrain_stamp_ = stamp;
    flattenings_resets_ = terrain.flattenings_resets();
    flattenings_count_ = flats.size();
}

void TerrainCapsCache::prewarm(const blueprints::Footprint& fp, const map::Terrain& terrain,
                               WorkerPool* pool) {
    if (!cacheable(fp)) return;
    sync(terrain, pool);
    const Key key = Key::from_footprint(fp);
    for (const auto& e : entries_) {
        if (e->key == key) return;
    }
    warm_terrain_lut(terrain);
    auto entry = std::make_unique<Entry>();
    entry->key = key;
    entry->fp = fp;
    entry->width = width_;
    entry->height = height_;
    entry->land_only_caps = static_cast<u8>(fp.caps & ~kWaterSubSeabed);
    entry->water_only_caps = static_cast<u8>(fp.caps & ~kLandSeabed);
    const bool distinct_land = entry->land_only_caps != 0 && entry->land_only_caps != fp.caps;
    const bool distinct_water = entry->water_only_caps != 0 && entry->water_only_caps != fp.caps;
    entry->two_bit = distinct_land || distinct_water;
    const size_t cells = static_cast<size_t>(width_) * static_cast<size_t>(height_);
    const size_t total_bits = entry->two_bit ? (cells << 1) : cells;
    entry->bits.assign((total_bits + 63) >> 6, 0ull);
    fill_rect(*entry, terrain, 0, 0, static_cast<i32>(width_), static_cast<i32>(height_), pool);
    entries_.push_back(std::move(entry));
}

const TerrainCapsCache::Entry*
TerrainCapsCache::find_entry(const blueprints::Footprint& fp,
                             const map::Terrain& terrain) const noexcept {
    if (terrain_ != &terrain || terrain.stamp() != terrain_stamp_ || !cacheable(fp)) {
        return nullptr;
    }
    const Key key = Key::from_footprint(fp);
    for (const auto& e : entries_) {
        if (e->key == key) return e.get();
    }
    return nullptr;
}

u8 TerrainCapsCache::lookup(const blueprints::Footprint& fp, const map::Terrain& terrain, i32 x0,
                            i32 z0) const noexcept {
    if (const Entry* e = find_entry(fp, terrain)) {
        return e->get(x0, z0);
    }
    return map_caps(fp, terrain, x0, z0);
}

FootprintOccupation::FootprintOccupation(const blueprints::Footprint& fp,
                                         const map::Terrain& terrain, const OccupancyGrid& grid)
    : fp_(fp), cell_(fp), terrain_(terrain), grid_(grid) {
    fp_.size_x = std::max<u8>(fp_.size_x, 1);
    fp_.size_z = std::max<u8>(fp_.size_z, 1);
    cell_.size_x = 1;
    cell_.size_z = 1;
}

void FootprintOccupation::prepare_parallel() const {
    if (terrain_.has_pow2_cell_lut()) {
        (void)terrain_.cell_caps_lut();
    } else {
        (void)terrain_.cell_caps_f32_lut();
    }
}

path::OccupationWindow FootprintOccupation::window(i32 x, i32 z) const {
    constexpr i32 kSpan = path::OccupationWindow::kSpan;
    const i32 size_x = fp_.size_x;
    const i32 size_z = fp_.size_z;
    // Row r, bit b: the class may stand with its corner on (x + b, z + r)
    // as far as row r's cells go. A closed cell closes every corner whose
    // footprint covers it, b from c - size_x + 1 to c.
    const auto row_count = static_cast<size_t>(size_z + kSpan - 1);
    constexpr size_t kStackRows = 32;
    std::array<u32, kStackRows> stack_rows;
    std::vector<u32> heap_rows;
    u32* rows = nullptr;
    if (row_count <= kStackRows) {
        std::fill_n(stack_rows.data(), row_count, (1U << kSpan) - 1);
        rows = stack_rows.data();
    } else {
        heap_rows.assign(row_count, (1U << kSpan) - 1);
        rows = heap_rows.data();
    }
    for (i32 r = 0; r < size_z + kSpan - 1; ++r) {
        for (i32 c = 0; c < size_x + kSpan - 1; ++c) {
            if (footprint_fits(cell_, terrain_, grid_, x + c, z + r) != 0) continue;
            const i32 lo = std::max(c - size_x + 1, 0);
            const i32 hi = std::min(c, kSpan - 1);
            if (lo <= hi) rows[static_cast<size_t>(r)] &= ~(((1U << (hi - lo + 1)) - 1) << lo);
        }
    }
    // Then down the rows its footprint covers.
    path::OccupationWindow w;
    for (i32 r = 0; r < kSpan; ++r) {
        u32 open = rows[static_cast<size_t>(r)];
        for (i32 dz = 1; dz < size_z; ++dz)
            open &= rows[static_cast<size_t>(r) + static_cast<size_t>(dz)];
        w.rows[static_cast<size_t>(r)] = static_cast<u16>(open);
    }
    return w;
}

PathTables::PathTables(const std::vector<blueprints::NamedFootprint>& classes,
                       const map::Terrain& terrain, const OccupancyGrid& grid)
    : terrain_(&terrain) {
    sources_.reserve(classes.size());
    maps_.reserve(classes.size());
    for (const blueprints::NamedFootprint& fp : classes) {
        sources_.push_back(std::make_unique<FootprintOccupation>(fp, terrain, grid));
        maps_.push_back(std::make_unique<path::ClusterMap>(
            *sources_.back(), cache_, terrain.map_width(), terrain.map_height(),
            std::max<i32>(fp.size_x, 1), std::max<i32>(fp.size_z, 1)));
    }
}

void PathTables::sync_caps(WorkerPool* pool) {
    if (terrain_) caps_cache_.sync(*terrain_, pool);
}

void PathTables::prewarm_caps(const blueprints::Footprint& fp, WorkerPool* pool) {
    if (terrain_) caps_cache_.prewarm(fp, *terrain_, pool);
}

void PathTables::prepare_parallel_terrain() const {
    if (terrain_) warm_terrain_lut(*terrain_);
}

void PathTables::dirty(const OccupancyRect& r) {
    for (const auto& m : maps_) m->dirty_rect(r);
}

void PathTables::update_background(i32 budget) {
    update_background(budget, &WorkerPool::instance());
}

void PathTables::update_background(i32 budget, WorkerPool* pool) {
    if (budget <= 0 || maps_.empty()) return;
    if (!pool || pool->workers() == 0) {
        for (const auto& m : maps_) m->background_work(budget, nullptr);
        return;
    }
    std::vector<path::ClusterMap*> active;
    active.reserve(maps_.size());
    for (const auto& m : maps_) {
        if (!m->done()) active.push_back(m.get());
    }
    if (active.empty()) return;
    path::ClusterMap::background_work_batch(active, budget, pool);
}

bool PathTables::done() const {
    return std::all_of(maps_.begin(), maps_.end(), [](const auto& m) { return m->done(); });
}

void PathTables::fingerprint(Fnv& f) const {
    f.mix(maps_.size());
    for (const auto& m : maps_) m->fingerprint(f);
}

} // namespace osc::sim
