#include "sim/prepare_move.hpp"
#include "sim/unit.hpp"
#include "core/dmath.hpp"
#include "core/test_status.hpp"
#include "blueprints/blueprint_store.hpp"
#include "sim/air_combat.hpp"
#include "sim/attach_transform.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/bone_data.hpp"
#include "sim/build_site_props.hpp"
#include "sim/collision.hpp"
#include "sim/sim_random.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/lua_sim.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/prop.hpp"
#include "sim/script_class.hpp"
#include "sim/script_warning.hpp"
#include "sim/terrain_types.hpp"
#include "sim/sim_state.hpp"
#include "sim/steering.hpp"
#include "sim/thread_manager.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::sim {

const std::string& LayerField::str() const {
    static const std::array<std::string, 8> kNames = {
        "Land", "Water", "Seabed", "Sub", "Air", "Orbit", "None", "",
    };
    if (kind_ == UnitLayer::Custom) {
        return custom_ ? *custom_ : kNames[static_cast<size_t>(UnitLayer::Empty)];
    }
    return kNames[static_cast<size_t>(kind_)];
}

void LayerField::set(UnitLayer k) {
    kind_ = k;
    custom_.reset();
    switch (k) {
    case UnitLayer::Land: bit_ = 0x01; break;
    case UnitLayer::Water: bit_ = 0x02; break;
    case UnitLayer::Seabed: bit_ = 0x04; break;
    case UnitLayer::Sub: bit_ = 0x08; break;
    case UnitLayer::Air: bit_ = 0x10; break;
    default: bit_ = 0x00; break;
    }
}

void LayerField::set(std::string_view s) {
    if (s == "Land") set(UnitLayer::Land);
    else if (s == "Water") set(UnitLayer::Water);
    else if (s == "Seabed") set(UnitLayer::Seabed);
    else if (s == "Sub") set(UnitLayer::Sub);
    else if (s == "Air") set(UnitLayer::Air);
    else if (s == "Orbit") set(UnitLayer::Orbit);
    else if (s == "None") set(UnitLayer::None);
    else if (s.empty()) set(UnitLayer::Empty);
    else {
        kind_ = UnitLayer::Custom;
        bit_ = 0x00;
        if (!custom_) custom_ = std::make_unique<std::string>(s);
        else custom_->assign(s);
    }
}

const std::string& MotionTypeField::str() const {
    static const std::array<std::string, 11> kNames = {
        "",
        "RULEUMT_None",
        "RULEUMT_Land",
        "RULEUMT_Air",
        "RULEUMT_Water",
        "RULEUMT_Biped",
        "RULEUMT_SurfacingSub",
        "RULEUMT_Amphibious",
        "RULEUMT_Hover",
        "RULEUMT_AmphibiousFloating",
        "RULEUMT_Special",
    };
    if (kind_ == MotionType::Custom) {
        return custom_ ? *custom_ : kNames[static_cast<size_t>(MotionType::Empty)];
    }
    return kNames[static_cast<size_t>(kind_)];
}

void MotionTypeField::set(MotionType k) {
    kind_ = k;
    custom_.reset();
}

void MotionTypeField::set(std::string_view s) {
    if (s.empty()) set(MotionType::Empty);
    else if (s == "RULEUMT_None") set(MotionType::None);
    else if (s == "RULEUMT_Land") set(MotionType::Land);
    else if (s == "RULEUMT_Air") set(MotionType::Air);
    else if (s == "RULEUMT_Water") set(MotionType::Water);
    else if (s == "RULEUMT_Biped") set(MotionType::Biped);
    else if (s == "RULEUMT_SurfacingSub") set(MotionType::SurfacingSub);
    else if (s == "RULEUMT_Amphibious") set(MotionType::Amphibious);
    else if (s == "RULEUMT_Hover") set(MotionType::Hover);
    else if (s == "RULEUMT_AmphibiousFloating") set(MotionType::AmphibiousFloating);
    else if (s == "RULEUMT_Special") set(MotionType::Special);
    else {
        kind_ = MotionType::Custom;
        if (!custom_) custom_ = std::make_unique<std::string>(s);
        else custom_->assign(s);
    }
}

Unit::TransportCold::TransportCold() = default;
Unit::TransportCold::~TransportCold() = default;

Unit::TransportCold& Unit::ensure_transport_cold() {
    if (!transport_cold_) transport_cold_ = std::make_unique<TransportCold>();
    return *transport_cold_;
}

Unit::VertEvent Unit::parse_vert_event(std::string_view s) noexcept {
    if (s == "Bottom") return VertEvent::Bottom;
    if (s == "Hover") return VertEvent::Hover;
    if (s == "Up") return VertEvent::Up;
    if (s == "Down") return VertEvent::Down;
    return VertEvent::Top;
}

const std::string& Unit::vert_event_name(VertEvent e) noexcept {
    static const std::array<std::string, 5> kNames = {"Top", "Bottom", "Hover", "Up", "Down"};
    const auto idx = static_cast<size_t>(e);
    return idx < kNames.size() ? kNames[idx] : kNames[0];
}

const std::string& Unit::vert_event() const {
    return vert_event_name(vert_event_);
}

void Unit::add_weapon(std::unique_ptr<Weapon> w) {
    if (w && w->manual_fire) has_manual_fire_weapon_ = true;
    weapons_.push_back(std::move(w));
    if (weapons_.size() == 1 && registry()) {
        registry()->note_unit_armed(*this);
    }
    ++owner_weapon_epoch_;
}

bool reclaim_target_valid(const Entity& target) {
    static const CategoryName kReclaimable{"RECLAIMABLE"};
    if (!target.reclaimable()) {
        return false;
    }
    if (target.is_unit()) {
        const auto& unit = static_cast<const Unit&>(target);
        return unit.is_being_built() || (unit.has_category(kReclaimable) && !unit.on_air_layer());
    }
    return target.is_prop() && static_cast<const Prop&>(target).reclaimable_category;
}

Weapon* Unit::get_weapon(i32 index) {
    if (index < 0 || index >= static_cast<i32>(weapons_.size()))
        return nullptr;
    return weapons_[index].get();
}

bool Unit::issue_stops_move(CommandType issued) const {
    const auto real = [](const UnitCommand& c) { return !c.from_patrol && !c.from_guard; };
    const auto head = std::find_if(command_queue_.begin(), command_queue_.end(), real);
    if (head == command_queue_.end() || !head->begun) {
        return false;
    }
    const auto after = std::find_if(std::next(head), command_queue_.end(), real);
    const bool instant =
        instant_order(issued) || (after != command_queue_.end() && instant_order(after->type));
    for (auto task = command_queue_.begin(); task != std::next(head); ++task) {
        switch (task->type) {
        case CommandType::Attack:
        case CommandType::Overcharge:
        case CommandType::Ferry: return true;
        case CommandType::Guard:
        case CommandType::Patrol:
        case CommandType::AggressiveMove:
            if (moved_last_tick()) {
                return true;
            }
            break;
        case CommandType::Move:
            if (task->formed || instant) {
                return true;
            }
            break;
        case CommandType::Nuke:
        case CommandType::Tactical: break;
        default:
            if (instant && navigator_.busy()) {
                return true;
            }
            break;
        }
    }
    return false;
}

void Unit::push_command(const UnitCommand& cmd, bool clear_existing) {
    if (clear_existing) {
        const bool stop = issue_stops_move(cmd.type);
        command_queue_.clear();
        if (stop) {
            abort_move();
        }
    }
    // Moho's queue puts a patrol point added to a running patrol before the
    // loop's oldest point: the loop goes on through it in the order given
    const auto first = std::find_if(command_queue_.begin(), command_queue_.end(),
                                    [](const UnitCommand& c) { return !c.from_patrol; });
    if (cmd.type == CommandType::Patrol && command_queue_.end() - first > 1 &&
        first->type == CommandType::Patrol) {
        const auto oldest = std::min_element(
            first, command_queue_.end(),
            [](const UnitCommand& a, const UnitCommand& b) { return a.serial < b.serial; });
        if (oldest != first) {
            command_queue_.insert(oldest, cmd);
            update_speed_through();
            return;
        }
    }
    command_queue_.push_back(cmd);
    // IAiCommandDispatchImpl::OnEvent(UCQS_CommandInserted)
    update_speed_through();
}

void Unit::insert_command(UnitCommand cmd) {
    const auto at =
        std::find_if(command_queue_.begin(), command_queue_.end(),
                     [&](const UnitCommand& c) { return c.command_id == cmd.insert_before; });
    if (at == command_queue_.end()) {
        return;
    }
    if (at == command_queue_.begin() && at->begun) {
        on_command_removed(at->command_id, at->type, true);
        std::swap(cmd.command_id, at->command_id);
        std::swap(cmd.serial, at->serial);
        std::swap(cmd.count, at->count);
        std::swap(cmd.max_count, at->max_count);
        if (at->work_order == 0) {
            at->work_order = cmd.command_id;
        }
        on_command_added(*at, true);
        command_queue_.insert(std::next(command_queue_.begin()), std::move(cmd));
    } else {
        command_queue_.insert(at, std::move(cmd));
    }
    update_speed_through();
}

void Unit::clear_commands(const char*) {
    command_queue_.clear();
    abort_move();
}

void Unit::note_queue_head_impl() {
    const auto head = command_queue_.empty()
                          ? std::nullopt
                          : std::optional{std::pair{command_queue_.front().command_id,
                                                    command_queue_.front().type}};
    const auto noted = std::exchange(noted_head_, head);
    if (!noted || noted == head) {
        return;
    }
    switch (noted->second) {
    case CommandType::BuildFactory:
    case CommandType::Reclaim:
    case CommandType::Repair:
    case CommandType::Capture:
    case CommandType::TransportLoad:
    case CommandType::TransportReverseLoad:
    case CommandType::TransportUnload:
    case CommandType::WaitForFerry:
    case CommandType::Upgrade:
    case CommandType::Dock: break;
    default: return;
    }
    const bool queued =
        std::any_of(command_queue_.begin(), command_queue_.end(), [&](const UnitCommand& c) {
            return c.command_id == noted->first && c.type == noted->second;
        });
    if (!queued) {
        request_ui_refresh();
    }
}

void Unit::clear_commands(SimContext& ctx, std::optional<CommandType> issued) {
    const bool unmade = mobile_build_unmade();
    const bool factory_build = building_factory_order();
    const bool upgrade = upgrading();
    if (!issued || issue_stops_move(*issued)) {
        clear_commands();
    } else {
        command_queue_.clear();
    }
    if (factory_build) {
        cancel_factory_build(ctx.registry, ctx.L);
    }
    if (upgrade) {
        cancel_upgrade(ctx.registry, ctx.L);
    }
    if (!destroyed() && is_enhancing()) {
        cancel_enhance(ctx.L);
    }
    if (!destroyed() && build_target_id_ && build_released_with_order_) {
        release_build(ctx.L, ctx.registry);
    }
    end_gone_orders(ctx);
    if (unmade && !order_step_ended()) {
        call_lua_method(ctx.L, "OnFailedToBuild");
    }
}

namespace {

bool queued_build(const UnitCommand& c) {
    if (c.type == CommandType::BuildFactory || c.type == CommandType::Upgrade) {
        return !c.from_guard;
    }
    return c.type == CommandType::BuildMobile && !c.blueprint_id.empty();
}

bool upgrades_to(lua_State* L, const std::string& from, const std::string& to) {
    const int top = lua_gettop(L);
    std::string next;
    if (blueprints::push_blueprint(L, from)) {
        lua_pushstring(L, "General");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "UpgradesTo");
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) {
                next = lua_tostring(L, -1);
            }
        }
    }
    lua_settop(L, top);
    return next.size() == to.size() &&
           std::equal(next.begin(), next.end(), to.begin(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) ==
                      std::tolower(static_cast<unsigned char>(b));
           });
}

/// The units an order still makes: a factory build's count, else one.
int units_of(const UnitCommand& c) {
    return c.type == CommandType::BuildFactory ? std::max(c.count, 1) : 1;
}

} // namespace

std::vector<BuildQueueEntry> Unit::factory_queue() const {
    // Moho's RebuildFactoryQueueDisplaySnapshot: a run of one blueprint's
    // orders is one entry, their counts summed.
    std::vector<BuildQueueEntry> groups;
    for (const auto& c : command_queue_) {
        if (!queued_build(c)) continue;
        if (!groups.empty() && groups.back().blueprint_id == c.blueprint_id) {
            groups.back().count += units_of(c);
        } else {
            groups.push_back({c.blueprint_id, units_of(c), {}});
        }
        if (!c.from_guard) {
            groups.back().orders.push_back({c.command_id, units_of(c)});
        }
    }
    return groups;
}

void Unit::decrease_build_count(int index, int count, EntityRegistry& registry, lua_State* L) {
    if (index < 1 || count < 1) return;
    // Where the group's orders sit in the command queue, as factory_queue()
    // groups them.
    std::vector<size_t> group;
    int g = 0;
    const std::string* run = nullptr;
    for (size_t i = 0; i < command_queue_.size(); ++i) {
        const auto& c = command_queue_[i];
        if (!queued_build(c)) continue;
        if (!run || *run != c.blueprint_id) {
            if (++g > index) break;
            run = &c.blueprint_id;
        }
        if (g == index) group.push_back(i);
    }
    // Newest first, so earlier positions stay valid; a factory build's
    // count goes down first, the order with it at none.
    const bool factory_build = building_factory_order();
    const bool upgrade = upgrading();
    bool cancel = false;
    bool upgrade_gone = false;
    for (auto it = group.rbegin(); it != group.rend() && count > 0; ++it) {
        UnitCommand& c = command_queue_[*it];
        // A structure a builder is at stays its work, as Stop leaves it
        if (*it == 0 && c.type == CommandType::BuildMobile && build_target_id_) {
            break;
        }
        const int take = std::min(count, units_of(c));
        count -= take;
        if (c.type == CommandType::BuildFactory && c.count > take) {
            c.count -= take; // (its high-water mark stays: Moho's DecreaseCount)
            continue;
        }
        if (*it == 0 && (factory_build || upgrade)) cancel = true;
        upgrade_gone = upgrade_gone || c.type == CommandType::Upgrade;
        command_queue_.erase(command_queue_.begin() + static_cast<std::ptrdiff_t>(*it));
    }
    if (cancel && factory_build) {
        cancel_factory_build(registry, L);
    }
    if (cancel && upgrade) {
        cancel_upgrade(registry, L);
    }
    if (upgrade_gone && !destroyed()) {
        prune_upgrade_chain(L);
    }
}

void Unit::prune_upgrade_chain(lua_State* L) {
    std::vector<std::string> stages{blueprint_id()};
    for (auto it = command_queue_.begin(); it != command_queue_.end();) {
        bool keep = true;
        if (it->type == CommandType::Upgrade && !it->from_guard) {
            keep = upgrades_to(L, stages.back(), it->blueprint_id);
            if (keep) {
                stages.push_back(it->blueprint_id);
            }
        } else if (queued_build(*it)) {
            keep = std::any_of(stages.begin(), stages.end(), [&](const std::string& bp) {
                return blueprint_can_build(L, bp, it->blueprint_id);
            });
        }
        it = keep ? std::next(it) : command_queue_.erase(it);
    }
}

void Unit::remove_command(u32 id, SimContext& ctx) {
    EntityRegistry& registry = ctx.registry;
    lua_State* L = ctx.L;
    const auto it =
        std::find_if(command_queue_.begin(), command_queue_.end(),
                     [&](const UnitCommand& c) { return c.command_id == id && !c.from_guard; });
    if (it == command_queue_.end()) {
        if (structure_cold_) {
            auto& ro = structure_cold_->rally_orders;
            ro.erase(std::remove_if(ro.begin(), ro.end(),
                                    [&](const UnitCommand& c) { return c.command_id == id; }),
                     ro.end());
        }
        return;
    }
    const bool heads = std::all_of(command_queue_.begin(), it, [&](const UnitCommand& c) {
        return c.from_guard && c.command_id == id;
    });
    if (!heads) {
        command_queue_.erase(it);
        return;
    }
    const bool unmade = mobile_build_unmade();
    const bool factory_build = building_factory_order();
    const bool upgrade = upgrading();
    while (command_queue_.front().from_guard) {
        command_queue_.pop_front();
    }
    const bool enhancing = command_queue_.front().type == CommandType::Enhance && is_enhancing();
    command_queue_.pop_front();
    abort_move();
    if (factory_build) {
        cancel_factory_build(registry, L);
    }
    if (upgrade) {
        cancel_upgrade(registry, L);
    }
    if (enhancing && !destroyed()) {
        cancel_enhance(L);
    }
    end_gone_orders(ctx);
    if (unmade && !order_step_ended()) {
        call_lua_method(L, "OnFailedToBuild");
    }
}

std::optional<size_t> Unit::group_factory_build(int index) const {
    std::optional<size_t> last;
    int g = 0;
    const std::string* run = nullptr;
    for (size_t i = 0; i < command_queue_.size(); ++i) {
        const auto& c = command_queue_[i];
        if (!queued_build(c)) {
            continue;
        }
        if (!run || *run != c.blueprint_id) {
            if (++g > index) {
                break;
            }
            run = &c.blueprint_id;
        }
        if (g == index && c.type == CommandType::BuildFactory) {
            last = i;
        }
    }
    return last;
}

void Unit::increase_build_count(int index, int count) {
    const auto last = group_factory_build(index);
    if (!last || count < 1) {
        return;
    }
    // CUnitCommand::IncreaseCount: its high-water mark with it
    UnitCommand& order = command_queue_[*last];
    order.count = std::max(order.count, 1) + count;
    order.max_count = std::max(order.max_count, order.count);
}

namespace {

void destroy_unfinished(EntityRegistry& registry, lua_State* L, EntityId target_id) {
    // Through its own Destroy (OnDestroy and the rest of its script lifecycle).
    auto* target = registry.find(target_id);
    if (!target || target->destroyed()) return;
    if (target->is_unit()) static_cast<Unit*>(target)->call_lua_method(L, "Destroy");
    target = registry.find(target_id);
    if (target && !target->destroyed()) { // no script object (or no Destroy)
        registry.destroy(*target);
    }
}

// A target that's gone goes as nil (faf-re CScriptObject::OnStopBuild).
void tell_stop_build(const Unit& builder, lua_State* L, int target_ref, const char* order,
                     bool task_ends = true) {
    if (!L || builder.dead() || builder.lua_table_ref() < 0) {
        return;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, builder.lua_table_ref());
    const int self = lua_gettop(L);
    if (task_ends && order && std::string_view(order) == "Repair") {
        // ~CUnitRepairTask
        lua_pushstring(L, "ClearWork");
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("ClearWork error: {}", lua_tostring(L, -1));
            }
        }
        lua_settop(L, self);
    }
    lua_pushstring(L, "OnStopBuild");
    lua_gettable(L, self);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        if (target_ref >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, target_ref);
        } else {
            lua_pushnil(L);
        }
        if (order) {
            lua_pushstring(L, order);
        }
        if (lua_pcall(L, order ? 3 : 2, 0, 0) != 0) {
            spdlog::warn("OnStopBuild error: {}", lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);
}

void tell_build_failed(const Unit& builder, lua_State* L, int frame_ref, const char* order) {
    if (builder.destroyed() || builder.dead() || builder.lua_table_ref() < 0) {
        return;
    }
    const int top = lua_gettop(L);
    if (frame_ref >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, frame_ref);
    } else {
        lua_pushnil(L);
    }
    const int frame_tbl = lua_gettop(L);
    if (lua_istable(L, frame_tbl)) {
        lua_pushstring(L, "OnFailedToBeBuilt");
        lua_gettable(L, frame_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, frame_tbl);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("OnFailedToBeBuilt error: {}", lua_tostring(L, -1));
            }
        }
        lua_settop(L, frame_tbl);
    }
    lua_settop(L, top);
    if (!builder.destroyed()) {
        tell_stop_build(builder, L, frame_ref, order);
    }
}

int lua_ref_of(const EntityRegistry& registry, EntityId id) {
    const Entity* e = registry.find(id);
    return e && !e->destroyed() ? e->lua_table_ref() : -1;
}

} // namespace

void Unit::cancel_factory_build(EntityRegistry& registry, lua_State* L) {
    const EntityId target_id = build_target_id_;
    if (!target_id) {
        return;
    }
    const int frame_ref = lua_ref_of(registry, target_id);
    finish_build(registry, L, false);
    tell_build_failed(*this, L, frame_ref, "FactoryBuild");
}

void Unit::cancel_upgrade(EntityRegistry& registry, lua_State* L) {
    const EntityId frame_id = build_target_id_;
    if (!frame_id) {
        return;
    }
    const int frame_ref = lua_ref_of(registry, frame_id);
    destroy_unfinished(registry, L, frame_id);
    finish_build(registry, L, false);
    tell_build_failed(*this, L, frame_ref, "Upgrade");
}

OccupancyRect Unit::skirt_cells() const {
    const f32 x0 =
        static_cast<f32>(std::lrint(position().x - footprint_size_x() * 0.5f)) + skirt_offset_x();
    const f32 z0 =
        static_cast<f32>(std::lrint(position().z - footprint_size_z() * 0.5f)) + skirt_offset_z();
    return {static_cast<i32>(std::floor(x0)), static_cast<i32>(std::floor(z0)),
            static_cast<i32>(std::ceil(x0 + skirt_size_x())),
            static_cast<i32>(std::ceil(z0 + skirt_size_z()))};
}

f32 Unit::skirt_reach() const {
    const f32 fx = std::max(std::fabs(footprint_size_x()), std::fabs(skirt_size_x()));
    const f32 fz = std::max(std::fabs(footprint_size_z()), std::fabs(skirt_size_z()));
    const f32 rx = fx * 0.5f + std::fabs(skirt_offset_x()) + std::fabs(skirt_size_x()) + 2.0f;
    const f32 rz = fz * 0.5f + std::fabs(skirt_offset_z()) + std::fabs(skirt_size_z()) + 2.0f;
    return std::max(rx, rz);
}

void Unit::on_command_added(const UnitCommand& cmd, bool front_changed) {
    ++owner_weapon_epoch_;
    if (front_changed) note_unit_step_and_blocker_changed();
    if (destroyed()) return;
    const EntityRegistry* reg = registry();
    if (!reg) return;
    reg->note_command_added(*this, cmd.command_id, cmd.type);
    if (cmd.type == CommandType::Guard) {
        reg->note_guard_order(*this, cmd.target_id);
    }
    if (front_changed) {
        static const CategoryName kFavorsWater{"FAVORSWATER"};
        if (has_category(kFavorsWater)) {
            for (const UnitCommand& c : command_queue_) {
                if (c.command_id != cmd.command_id) {
                    reg->bump_command_version(c.command_id);
                }
            }
        }
    }
}

void Unit::on_command_removed(u32 cmd_id, CommandType type, bool front_changed) {
    ++owner_weapon_epoch_;
    if (front_changed) {
        note_unit_step_and_blocker_changed();
        wake_orders();
        drop_unstarted_reclaim(type);
    }
    if (destroyed()) return;
    const EntityRegistry* reg = registry();
    if (!reg) return;
    reg->note_command_removed(*this, cmd_id, type);
    if (front_changed) {
        static const CategoryName kFavorsWater{"FAVORSWATER"};
        if (has_category(kFavorsWater)) {
            for (const UnitCommand& c : command_queue_) {
                reg->bump_command_version(c.command_id);
            }
        }
    }
}

void Unit::drop_unstarted_reclaim(CommandType ended) {
    if (ended == CommandType::Reclaim && !is_reclaiming()) {
        focus_entity_id_ = EntityId();
        set_unit_state(UnitState::Reclaiming, false);
    }
}

void Unit::on_commands_clearing() {
    ++owner_weapon_epoch_;
    note_unit_step_and_blocker_changed();
    wake_orders();
    drop_unstarted_reclaim(command_queue_.front().type);
    if (destroyed()) return;
    const EntityRegistry* reg = registry();
    if (!reg) return;
    for (const UnitCommand& c : command_queue_) {
        reg->note_command_removed(*this, c.command_id, c.type);
    }
}

void Unit::on_category_added(u32 cat_id) {
    ++owner_weapon_epoch_;
    note_target_world_changed();
    const EntityRegistry* reg = registry();
    if (!reg) return;
    static const CategoryName kStaging{"AIRSTAGINGPLATFORM"};
    static const CategoryName kFactory{"FACTORY"};
    static const CategoryName kCqueMov{"CQUEMOV"};
    static const CategoryName kFavorsWater{"FAVORSWATER"};
    static const CategoryName kTransportation{"TRANSPORTATION"};
    static const CategoryName kMobile{"MOBILE"};
    static const CategoryName kLand{"LAND"};
    if (cat_id == kStaging.id) {
        reg->note_staging_platform(*this);
    } else if (cat_id == kFactory.id) {
        reg->note_skirt_reach(skirt_reach());
        reg->note_rally_unit_changed(*this);
    } else if (cat_id == kCqueMov.id) {
        reg->note_rally_unit_changed(*this);
    } else if (cat_id == kFavorsWater.id) {
        if (!destroyed() && !command_queue_.empty()) {
            for (const UnitCommand& c : command_queue_) {
                reg->bump_command_version(c.command_id);
            }
        }
    } else if (cat_id == kTransportation.id || cat_id == kMobile.id || cat_id == kLand.id) {
        if (!destroyed() && !command_queue_.empty()) {
            reg->invalidate_command_holders();
        }
    }
}

void Unit::note_command_edited() {
    note_unit_step_and_blocker_changed();
    if (const EntityRegistry* reg = registry()) {
        reg->note_favors_water_changed();
    }
}

void Unit::note_skirt_changed() {
    const EntityRegistry* reg = registry();
    if (!reg) return;
    if (reserves_skirt() || skirt_size_x_ != 0 || skirt_size_z_ != 0) {
        reg->note_skirt_reach(skirt_reach());
    }
}

void Unit::note_raised_platforms_changed() {
    if (const EntityRegistry* reg = registry()) {
        reg->note_raised_platform_changed(*this);
    }
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->mark_raised_platforms_grid_dirty();
    }
}

void Unit::note_target_world_changed() {
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->bump_target_world_epoch();
        if (s->path_speculator_active()) {
            s->note_path_blocker_entity(*this);
        }
    }
}

void Unit::note_proj_world_changed() {
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->note_proj_collider_changed(*this);
    }
}

void Unit::note_intel_world_changed() {
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->bump_intel_world_epoch();
    }
}

void Unit::note_order_work_changed() {
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->bump_order_work_epoch();
    }
}

void Unit::note_unit_step_and_blocker_changed() {
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->bump_unit_step_world_epoch();
        if (s->path_speculator_active()) {
            s->note_path_blocker_entity(*this);
        }
    }
}

void Unit::on_economy_allocated() {
    if (const EntityRegistry* reg = registry()) {
        reg->note_unit_has_economy(*this);
    }
}

void Unit::on_cap_cost_changed() {
    if (const EntityRegistry* reg = registry()) {
        reg->note_army_unit_cost_dirty(army());
    }
}

void Unit::on_layer_changed() {
    ++owner_weapon_epoch_;
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->bump_target_world_epoch();
        s->note_proj_collider_changed(*this);
        s->bump_intel_world_epoch();
        s->bump_unit_step_world_epoch();
        if (has_raised_platforms()) {
            s->bump_platform_world_epoch();
        }
        if (s->path_speculator_active()) {
            s->note_path_blocker_entity(*this);
        }
    }
}

void Unit::normalize_pending_orientation() {
    const Quaternion& q = pending_orientation();
    const auto q_eq = [](const Quaternion& a, const Quaternion& b) {
        return std::bit_cast<u32>(a.x) == std::bit_cast<u32>(b.x) &&
               std::bit_cast<u32>(a.y) == std::bit_cast<u32>(b.y) &&
               std::bit_cast<u32>(a.z) == std::bit_cast<u32>(b.z) &&
               std::bit_cast<u32>(a.w) == std::bit_cast<u32>(b.w);
    };
    if (ori_norm_fixed() && q_eq(orientation(), q)) {
        return;
    }
    const Quaternion n = quat_normalized_moho(q);
    if (q_eq(n, q)) {
        if (!q_eq(orientation(), n)) {
            set_orientation(n);
        }
        set_ori_norm_fixed(true);
        return;
    }
    set_orientation(n);
}

void Unit::note_motion_type_changed() {
    if (const EntityRegistry* reg = registry()) {
        reg->note_raised_platform_changed(*this);
        reg->note_rally_unit_changed(*this);
    }
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->mark_raised_platforms_grid_dirty();
    }
}

void Unit::note_rally_unit_changed() {
    if (const EntityRegistry* reg = registry()) {
        reg->note_rally_unit_changed(*this);
    }
}

void Unit::note_jammer_changed() {
    if (const EntityRegistry* reg = registry()) {
        reg->note_jammer_unit_changed(*this);
    }
}

void Unit::set_capture_target_id(EntityId id) {
    const EntityId old_id = std::exchange(capture_target_id_, id);
    if (old_id != id) {
        note_target_world_changed();
        if (const EntityRegistry* reg = registry()) {
            reg->note_capture_target_changed(*this, old_id, id);
        }
    }
}

// --- Adjacency helpers ---

namespace {

struct SkirtRect { f32 x0, z0, x1, z1; };

// RUnitBlueprint::GetSkirtRect: its footprint's corner rounded to a cell, halves to even.
SkirtRect get_skirt_rect(const Unit& u) {
    const f32 fx = u.footprint_size_x();
    const f32 fz = u.footprint_size_z();
    const f32 cx = static_cast<f32>(static_cast<i16>(std::lrint(u.position().x - fx * 0.5f)));
    const f32 cz = static_cast<f32>(static_cast<i16>(std::lrint(u.position().z - fz * 0.5f)));
    SkirtRect r{};
    if (u.skirt_size_x() == 0) {
        r.x0 = cx;
        r.x1 = cx + fx;
    } else {
        r.x0 = u.skirt_offset_x() + cx;
        r.x1 = r.x0 + u.skirt_size_x();
    }
    if (u.skirt_size_z() == 0) {
        r.z0 = cz;
        r.z1 = cz + fz;
    } else {
        r.z0 = u.skirt_offset_z() + cz;
        r.z1 = r.z0 + u.skirt_size_z();
    }
    return r;
}

// Unit::OverlapsWith.
bool skirts_adjacent(const SkirtRect& a, const SkirtRect& b) {
    const auto near = [](f32 d) { return d >= 0.0f && d < 1.0f; };
    if (near(std::fabs(a.x0 - b.x1)) || near(std::fabs(a.x1 - b.x0))) {
        return (a.z0 >= b.z0 && b.z1 >= a.z1) || (b.z0 >= a.z0 && a.z1 >= b.z1);
    }
    if (!near(std::fabs(a.z0 - b.z1)) && !near(std::fabs(a.z1 - b.z0))) {
        return false;
    }
    return (a.x0 >= b.x0 && b.x1 >= a.x1) || (b.x0 >= a.x0 && a.x1 >= b.x1);
}

/// Call OnAdjacentTo(self_tbl, other_tbl, trigger_tbl) on self_tbl.
/// Returns false if self entity was destroyed by the callback.
bool call_on_adjacent_to(lua_State* L, int self_ref, int other_ref, int trigger_ref,
                         EntityId self_id, EntityRegistry& registry) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, self_ref);
    int tbl = lua_gettop(L);
    lua_pushstring(L, "OnAdjacentTo");
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        lua_rawgeti(L, LUA_REGISTRYINDEX, other_ref);
        lua_rawgeti(L, LUA_REGISTRYINDEX, trigger_ref);
        if (lua_pcall(L, 3, 0, 0) != 0) {
            spdlog::warn("OnAdjacentTo error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    lua_pop(L, 1); // tbl
    auto* e = registry.find(self_id);
    return e && !e->destroyed();
}

} // anonymous namespace

std::vector<EntityId> Unit::overlapping_structures(SimState& sim) const {
    const SkirtRect my_skirt = get_skirt_rect(*this);
    std::vector<EntityId> out;
    for (Entity* e : units_meeting_sphere(sim, position(), 20.0f)) {
        const auto* cu = static_cast<const Unit*>(e);
        if (cu->destroyed() || cu->is_dying() || cu->is_mobile() || cu->army() != army() ||
            cu == this || cu->layer() != layer() ||
            !skirts_adjacent(my_skirt, get_skirt_rect(*cu))) {
            continue;
        }
        out.push_back(e->entity_id());
    }
    // An EntitySet, by id.
    std::sort(out.begin(), out.end());
    return out;
}

void Unit::fire_adjacency_callbacks(SimState& sim, lua_State* L) {
    if (is_mobile() || lua_table_ref() < 0) {
        return;
    }
    EntityRegistry& registry = sim.entity_registry();
    const EntityId my_id = entity_id();
    for (const EntityId cid : overlapping_structures(sim)) {
        auto* ce = registry.find(cid);
        if (!ce || ce->destroyed() || ce->lua_table_ref() < 0) {
            continue;
        }
        auto* cu = static_cast<Unit*>(ce);
        add_adjacent(cid);
        cu->add_adjacent(my_id);
        if (!call_on_adjacent_to(L, lua_table_ref(), cu->lua_table_ref(), lua_table_ref(), my_id,
                                 registry)) {
            return;
        }
        ce = registry.find(cid);
        if (!ce || ce->destroyed()) {
            continue;
        }
        call_on_adjacent_to(L, ce->lua_table_ref(), lua_table_ref(), lua_table_ref(), cid,
                            registry);
        const Entity* me = registry.find(my_id);
        if (!me || me->destroyed()) {
            return;
        }
    }
}

void Unit::begin_dying() {
    if (dying_) return;
    run_waiting_manipulators();
    dying_ = true;
    needs_kill_cleanup_ = true;
    ++owner_weapon_epoch_;
    if (SimState* s = sim_state(); s && !s->destroying()) {
        s->bump_target_world_epoch();
        s->bump_proj_world_epoch();
        s->bump_intel_world_epoch();
        s->bump_unit_step_world_epoch();
        if (has_raised_platforms()) {
            s->bump_platform_world_epoch();
        }
        if (s->path_speculator_active()) {
            s->note_path_blocker_entity(*this);
        }
    }
    if (const EntityRegistry* reg = registry()) {
        reg->note_unit_began_dying(*this);
        if (!destroyed() && !command_queue_.empty()) {
            static const CategoryName kFavorsWater{"FAVORSWATER"};
            if (has_category(kFavorsWater)) {
                for (const UnitCommand& c : command_queue_) {
                    reg->bump_command_version(c.command_id);
                }
            }
        }
    }
    set_do_not_target(true);
    if (economy_) {
        economy_->consumption_mass = 0;
        economy_->consumption_energy = 0;
        economy_->consumption_active = false;
        economy_->production_mass = 0;
        economy_->production_energy = 0;
        economy_->production_active = false;
        economy_->reclaim_mass = 0;
        economy_->reclaim_energy = 0;
        economy_->capture_mass = 0;
        economy_->capture_energy = 0;
    }
    if (SimState* s = sim_state(); s && !s->destroying() && !is_mobile()) {
        s->look_for_rebuilders(*this);
    }
    // Its missile under way, and a repair on a staging platform (M206r),
    // stop asking for resources.
    abandon_silo_build();
    if (economy_) {
        economy_->dock_repair_mass = 0;
        economy_->dock_repair_energy = 0;
    }
    dock_repair_asked_ = false;
    refuel_started_ = false;
}

void Unit::kill_cleanup(lua_State* L) {
    needs_kill_cleanup_ = false;
    release_weapon_scripts(L);
    weapons_.clear();
    has_manual_fire_weapon_ = false;
    auto_attack_target_ = EntityId();
    clear_commands();
    navigator_.abort_move();
}

void Unit::stop_air() {
    navigator_.abort_move();
    navigator_.set_air_hold(air_stop_point());
    navigator_.set_speed_through_goal(false);
}

void Unit::wake_orders() {
    if (EntityRegistry* reg = registry()) {
        reg->wake_orders(*this);
    } else {
        orders_staged_ = false;
    }
}

void Unit::abort_move() {
    aborted_command_ = !command_queue_.empty() && command_queue_.front().begun
                           ? command_queue_.front().command_id
                           : 0;
    if (navigator_.busy()) {
        wake_orders();
    }
    if (is_air_unit()) {
        stop_air();
        return;
    }
    navigator_.set_speed_through_goal(false);
    navigator_.abort_move(true);
    if (SimState* sim = navigator_.sim_state()) {
        steer_no_waypoints(*sim, *this);
    }
}

Vector3 Unit::air_stop_point() const {
    return predict_ahead(*this, 1.0f);
}

void Unit::update_speed_through() {
    const auto busy = [](CommandType type) {
        return type == CommandType::Move || type == CommandType::Attack ||
               type == CommandType::Patrol || type == CommandType::Guard;
    };
    if (is_being_built() || dying_ || destroyed()) {
        return;
    }
    if (has_unit_state(UnitState::Refueling)) {
        navigator_.set_speed_through_goal(false);
        return;
    }
    bool through = has_unit_state(UnitState::ForceSpeedThrough) ||
                   has_unit_state(UnitState::CannotFindPlaceToLand);
    if (!through && !command_queue_.empty()) {
        static const CategoryName kExperimental{"EXPERIMENTAL"};
        if (guarding() && can_fly() && !has_unit_state(UnitState::Ferrying) &&
            !has_category(kExperimental)) {
            through = true;
        } else {
            const auto order = [](const UnitCommand& c) { return !c.from_patrol && !c.from_guard; };
            const auto current = std::find_if(command_queue_.begin(), command_queue_.end(), order);
            const auto next = current == command_queue_.end()
                                  ? current
                                  : std::find_if(std::next(current), command_queue_.end(), order);
            const EntityRegistry* reg = registry();
            const bool led = formation_lead_ && formation_lead_ != entity_id() && reg &&
                             reg->find(formation_lead_);
            through = next != command_queue_.end() && busy(current->type) && busy(next->type) &&
                      !has_unit_state(UnitState::AssistMoving) && !led;
        }
    }
    navigator_.set_speed_through_goal(through);
}

bool Unit::nav_update(f32 speed_cap) {
    nav_requested_ = true;
    if (air_flight_) air_flight_->course = {};
    nav_speed_ = speed_cap > 0 ? std::min(effective_speed(), speed_cap) : effective_speed();
    if (!is_air_unit() && nav_speed_ <= 0 && navigator_.is_moving() && !navigator_.moho_active()) {
        return false;
    }
    return navigator_.busy();
}

bool Unit::nav_step(f64 dt, const map::Terrain* terrain) {
    navigator_.set_ended(false);
    const bool requested = std::exchange(nav_requested_, false);
    // CUnitMotion::CalcMoveCommon takes its steering's node each tick (CUnitMotion.cpp:2686).
    if ((!navigator_.busy() || !requested) && navigator_.has_motion_node() && !is_air_unit()) {
        navigator_.update(*this, nav_speed(), dt, terrain);
        return true;
    }
    if (!requested || !navigator_.busy()) {
        return false;
    }
    if (is_air_unit()) {
        navigator_.update_air(*this, dt, terrain);
        navigator_.set_ended(!navigator_.busy());
        if (navigator_.ended()) {
            wake_orders();
        }
        return true;
    }
    navigator_.update(*this, nav_speed_, dt, terrain);
    navigator_.set_ended(!navigator_.busy());
    if (navigator_.ended()) {
        wake_orders();
    }

    // A sub under the surface, or on its way, keeps its depth as it moves
    // (the ground navigator put it on the surface; see tick_dive).
    if (terrain && (sub_elevation_ != 0.0f || vert_motion_ != VertMotion::None)) {
        auto p = pending_position();
        p.y = terrain->water_elevation() + sub_elevation_;
        set_position(p);
    }
    return true;
}

void Unit::set_course(const AirCourse& course) {
    if (course.kind == AirCourse::Kind::None) {
        if (air_flight_) air_flight_->course = {};
    } else {
        ensure_air_flight().course = course;
    }
    nav_requested_ = false;
}

bool Unit::step_course(f64 dt, SimContext& ctx) {
    // The step that clears the state works the flag out before its arrival test, which the prepass
    // made with the old flag
    const bool clears_no_place = has_unit_state(UnitState::CannotFindPlaceToLand);
    if (const StepPrepass* pre = active_step_prepass();
        pre && pre->unit == this && pre->air_step &&
        pre->air_step->kind != AirStepPrepass::Kind::None && !clears_no_place && ctx.sim &&
        pre->terrain_epoch && *pre->terrain_epoch == pre->snapshot_terrain_epoch) {
        if (apply_air_step_prepass(*this, *ctx.sim, *pre->air_step)) {
            if (air_flight_) air_flight_->course = {};
            nav_requested_ = false;
            return true;
        }
    }
    if (!air_flight_ || air_flight_->course.kind == AirCourse::Kind::None) {
        return nav_step(dt, ctx.terrain);
    }
    const AirCourse course = std::exchange(air_flight_->course, {});
    navigator_.set_ended(false);
    if (transport_id_ || !ctx.sim) {
        return false;
    }
    const f32 fdt = static_cast<f32>(dt);
    switch (course.kind) {
    case AirCourse::Kind::Run:
        if (!course.target_id) {
            fly_attack_run(*this, course.at, *ctx.sim, ctx.terrain, fdt);
        } else if (const Entity* target = ctx.registry.find(course.target_id);
                   target && !target->destroyed()) {
            fly_attack_run(*this, *target, *ctx.sim, ctx.terrain, fdt);
        } else {
            return false;
        }
        break;
    case AirCourse::Kind::Circle:
        fly_circling(*this, course.around, *ctx.sim, ctx.terrain, fdt);
        break;
    case AirCourse::Kind::Winged:
        fly_winged_to(*this, course.at, *ctx.sim, ctx.terrain, fdt);
        break;
    case AirCourse::Kind::Hold:
        note_air_flight(0.0f, false, false);
        hold_altitude(dt, ctx.terrain, course.altitude);
        break;
    case AirCourse::Kind::HoverLow: hover_low(dt, ctx); break;
    case AirCourse::Kind::Settle: settle_step(course.at, course.heading, dt, ctx.terrain); break;
    case AirCourse::Kind::Dock: dock_step(course, dt, ctx); break;
    case AirCourse::Kind::None: break;
    }
    return true;
}

void Unit::tick_weapons(SimContext& ctx) {
    if (destroyed() || !in_registry() || dying_) {
        return;
    }
    if (is_being_built() || transport_id_) {
        for (auto& weapon : weapons_) {
            if (!weapon->manual_fire) {
                weapon->pass_look();
            }
        }
        return;
    }
    auto& registry = ctx.registry;
    for (auto& weapon : weapons_) {
        if (destroyed() || dying_) {
            break;
        }
        weapon->update(*this, registry, ctx.L, ctx.sim);
        // Moho's CAcquireTargetTask issues its pick's attack order in its own step, so the
        // weapons after it find the order queued.
        if (const EntityId target_id = std::exchange(auto_attack_target_, EntityId()); target_id) {
            issue_auto_attack(*weapon, target_id, ctx);
        }
    }
}

void Unit::issue_auto_attack(Weapon& weapon, EntityId target_id, SimContext& ctx) {
    const Entity* target = ctx.registry.find(target_id);
    if (!ctx.sim || !target || target->destroyed() || destroyed() || dying_) {
        return;
    }
    UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_id = target_id;
    attack.target_pos = target->position();
    // The order clears the queue (IssueCommandToSelectedUnits' clear), and with it an attack
    // whose target is dead: that task's end stops the attacker at once (stop_attacker). The
    // weapon's own next look stays as its search set it: its task's return value sets its pending
    // frames after the stop's refresh did.
    const u32 next_look = weapon.target_check_clock;
    ctx.sim->route_command({entity_id()}, attack, true);
    weapon.target_check_clock = next_look;
}

void Unit::stop_attacker(lua_State* L) {
    // CAiAttackerImpl::Stop (Steam 0x5DC1C0) is SetDesiredTarget (0x5DE080) with no target: each
    // weapon's UnitWeapon::SetTarget with none, then each weapon's acquire task rescheduled
    // (RefreshAcquireTargetTaskScheduling, 0x5DFFF0): two frames on for AutoInitiateAttackCommand
    // (the blueprint's byte at +0x4C), else ceil(TargetCheckInterval x 10).
    for (size_t i = 0; i < weapons_.size(); ++i) {
        // A script may kill the unit, and with it its weapons.
        if (destroyed() || dying_) {
            return;
        }
        weapons_[i]->drop_target(L);
    }
    if (destroyed() || dying_) {
        return;
    }
    for (auto& weapon : weapons_) {
        weapon->look_again_in(weapon->auto_initiate_attack_command ? 2
                                                                   : weapon->target_check_period);
    }
}

bool Unit::end_gone_attack(lua_State* L) {
    if (!attack_task_) {
        return true;
    }
    const UnitCommand* head = command_queue_.empty() ? nullptr : &command_queue_.front();
    if (head && head->begun && head->attack_task() && head->command_id == attack_task_order_) {
        return true;
    }
    attack_task_ = false;
    attack_task_order_ = 0;
    if (std::exchange(overcharge_armed_, false)) {
        if (Weapon* oc = overcharge_weapon()) {
            oc->call_script(L, "OnDisableWeapon");
            if (order_step_ended()) {
                return false;
            }
        }
    }
    stop_attacker(L);
    return !order_step_ended();
}

void Unit::end_gone_fire_at() {
    if (!fire_at_order_) {
        return;
    }
    const UnitCommand* head = command_queue_.empty() ? nullptr : &command_queue_.front();
    if (head && head->begun && head->command_id == *fire_at_order_ &&
        (head->type == CommandType::Nuke || head->type == CommandType::Tactical)) {
        return;
    }
    fire_at_order_.reset();
    set_busy(false);
}

bool Unit::end_gone_loading(SimContext& ctx) {
    if (pickup_phase_ == PickupPhase::None && beam_up_ticks_ <= 0 && !holds_call_states()) {
        return true;
    }
    const UnitCommand* head = command_queue_.empty() ? nullptr : &command_queue_.front();
    const bool loading_head = head && head->type == CommandType::TransportLoad;
    const bool reverse = head && head->type == CommandType::TransportReverseLoad;
    // An AssistMove's transport picks up under it (its CUnitLoadUnits), and
    // a land unit it took boards under it.
    const bool assist = head && head->type == CommandType::AssistMove;
    const bool ferrying = head && head->type == CommandType::Ferry;
    if (pickup_phase_ != PickupPhase::None &&
        !(loading_head && load_transport(*head) == entity_id()) &&
        !(reverse && head->target_id != entity_id()) &&
        !(assist && head->assist_phase == AssistPhase::Loading) &&
        !(ferrying && ferry_phase_ == FerryPhase::Loading)) {
        finish_pickup(false, ctx.L);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    if (beam_up_ticks_ > 0 && !(head && head->started && runs_call(*head))) {
        abandon_beam_up(ctx.terrain, ctx.L);
        if (order_step_ended()) {
            return false;
        }
    }
    if (!(head && head->begun && runs_call(*head))) {
        end_call_states();
    }
    return true;
}

bool Unit::end_gone_tasks(SimContext& ctx) {
    static constexpr u64 kGoneTaskStateMask =
        (u64{1} << static_cast<u8>(UnitState::AssistingCommander)) |
        (u64{1} << static_cast<u8>(UnitState::Ferrying)) |
        (u64{1} << static_cast<u8>(UnitState::WaitForFerry)) |
        (u64{1} << static_cast<u8>(UnitState::AssistMoving)) |
        (u64{1} << static_cast<u8>(UnitState::LandingOnPlatform)) |
        (u64{1} << static_cast<u8>(UnitState::Refueling)) |
        (u64{1} << static_cast<u8>(UnitState::Repairing));
    if (!attack_task_ && !fire_at_order_ && !teleporting_ && !overcharge_armed_ &&
        (unit_state_bits_ & kGoneTaskStateMask) == 0 && sacrifice_order_ == 0 &&
        !has_script_task() && retrieve_phase_ == RetrievePhase::None &&
        (!air_flight_ || air_flight_->landing.phase == LandPhase::None) && !factory_assist_build_ &&
        (!structure_cold_ || structure_cold_->assist_pending_bp.empty()) &&
        !(build_target_id_ && build_released_with_order_) && !awaits_rebuild() &&
        !is_reclaiming() && !is_repairing() && !repair_inherits_work() && !is_capturing() &&
        !silo_assist_id_) {
        return true;
    }
    end_gone_fire_at();
    // An attack order taken away (cleared, replaced, removed): its task's end.
    if (!end_gone_attack(ctx.L)) {
        return false;
    }
    // A teleport whose order was taken away unfinished.
    if (teleporting_) {
        settle_interrupted_orders(ctx.L);
        if (order_step_ended()) {
            return false;
        }
    }
    // A ferry, or a unit waiting for one, whose order is gone from the head
    // of its queue stops being one.
    const UnitCommand* head = command_queue_.empty() ? nullptr : &command_queue_.front();
    if (has_unit_state(UnitState::Ferrying) && !(head && head->type == CommandType::Ferry)) {
        // A load made but not yet started (end_gone_loading ends one under way)
        if (ferry_phase_ == FerryPhase::Loading && has_unit_state(UnitState::TransportLoading)) {
            finish_pickup(false, ctx.L);
            if (order_step_ended()) {
                return false;
            }
        }
        set_unit_state(UnitState::Ferrying, false);
        ferry_phase_ = FerryPhase::Load;
        ferry_index_ = 0;
        ferry_leg_set_ = false;
        ferry_for_ = EntityId();
    }
    if (has_unit_state(UnitState::WaitForFerry) &&
        !(head && head->type == CommandType::WaitForFerry)) {
        set_unit_state(UnitState::WaitForFerry, false);
        set_focus_entity_id(EntityId());
    }
    // A transport's AssistMove gone from the head of its queue, or another
    // in its place not yet begun, ends its task.
    if (has_unit_state(UnitState::AssistMoving) &&
        !(head && head->type == CommandType::AssistMove &&
          head->assist_phase != AssistPhase::Start)) {
        end_assist_move(ctx);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    // A Script order's task whose order is gone -- cleared, replaced --
    // ends (M206w): its OnDestroy runs.
    if (sacrifice_order_ != 0 &&
        !(head && head->type == CommandType::Sacrifice && head->command_id == sacrifice_order_)) {
        sacrifice_order_ = 0;
        destroy_through_script(ctx.registry, ctx.L);
        return false;
    }
    if (has_script_task() &&
        !(head && head->type == CommandType::Script && head->task_serial == script_task_serial())) {
        end_script_task(ctx.L);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    // A carrier's retrieve, or a landing on one (M206s), whose order is
    // gone.
    if (retrieve_phase_ != RetrievePhase::None &&
        !(head && head->type == CommandType::TransportLoad && head->target_id == entity_id()) &&
        !(head && head->type == CommandType::TransportReverseLoad &&
          head->target_id != entity_id())) {
        end_retrieve(false, ctx);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    if (air_flight_ && air_flight_->landing.phase != LandPhase::None &&
        !(head && (head->type == CommandType::TransportLoad || head->type == CommandType::Dock) &&
          head->target_id == air_flight_->landing.carrier) &&
        !(head && head->type == CommandType::TransportReverseLoad &&
          head->assigned_id == air_flight_->landing.carrier)) {
        abandon_landing(ctx.registry);
    }
    if (has_unit_state(UnitState::LandingOnPlatform) &&
        !(head && head->type == CommandType::TransportReverseLoad &&
          head->target_id == entity_id())) {
        set_unit_state(UnitState::TransportLoading, false);
        set_unit_state(UnitState::LandingOnPlatform, false);
        navigator_.set_speed_through_goal(false);
    }
    // A refuel (M206r) whose order is gone.
    if (has_unit_state(UnitState::Refueling) &&
        !(head && (head->type == CommandType::Dock || head->type == CommandType::TransportLoad))) {
        set_unit_state(UnitState::Refueling, false);
        navigator_.set_speed_through_goal(false);
    }
    // A factory whose guard order went while it built for the guarded
    // factory drops that unit (M206h).
    if ((factory_assist_build_ ||
         (structure_cold_ && !structure_cold_->assist_pending_bp.empty())) &&
        !(head && head->type == CommandType::Guard)) {
        end_guard_build(ctx.registry, ctx.L);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    // A mobile build, or a repair's or guard's help, whose order is gone
    // (replaced or stopped): the builder lets it go and stops paying; the
    // unfinished unit stays (Moho's build task ends with its command). It
    // had built on from afar, and the next build order had gone on with
    // the old one.
    if (build_target_id_ && build_released_with_order_ &&
        !(head && head->command_id == build_command_id_)) {
        release_build(ctx.L, ctx.registry);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    if (awaits_rebuild() && !(head && head->command_id == build_command_id_)) {
        drop_rebuild();
    }
    if (is_reclaiming() &&
        !(head && (head->type == CommandType::Reclaim || head->type == CommandType::Guard ||
                   head->type == CommandType::Patrol || head->type == CommandType::AggressiveMove ||
                   (head->type == CommandType::BuildMobile && head->clearing_prop_id)))) {
        stop_reclaiming(ctx.L, &ctx.registry);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    // So does a repair and a capture: stopped or replaced, the unit had
    // gone on Repairing or Capturing, never idle, its consumption paid
    // each tick for no work.
    // Moho's dispatch ends a repair task as its order leaves the queue: the work is the head
    // Repair's only once that has reached its target.
    const auto repair_heads = [&] {
        return head && head->type == CommandType::Repair && head->reached;
    };
    if (is_repairing() && !repair_heads()) {
        stop_repairing(ctx.L, ctx.registry);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    if (repair_inherits_work() && !(head && head->type == CommandType::Repair)) {
        clear_inherited_work(ctx.L);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front();
    }
    if (has_unit_state(UnitState::Repairing) && !(head && head->type == CommandType::Repair)) {
        set_unit_state(UnitState::Repairing, false);
    }
    if (is_capturing() && !(head && head->type == CommandType::Capture)) {
        stop_capturing(ctx.L, ctx.registry);
        if (order_step_ended()) {
            return false;
        }
        head = command_queue_.empty() ? nullptr : &command_queue_.front(); // scripts ran
    }
    if (silo_assist_id_ && !repair_heads()) {
        end_silo_assist(ctx.L, ctx.registry);
        if (order_step_ended()) {
            return false;
        }
    }
    if (has_unit_state(UnitState::AssistingCommander) && !pod_assist_order()) {
        static const CategoryName kStaging{"PODSTAGINGPLATFORM"};
        const Entity* creator = ctx.registry.find(creator_id());
        end_pod_assist(creator && creator->is_unit() &&
                               static_cast<const Unit*>(creator)->has_category(kStaging)
                           ? creator_id()
                           : EntityId(),
                       ctx);
        if (order_step_ended()) {
            return false;
        }
    }
    return true;
}

void Unit::end_moved_work(const UnitCommand& cmd, lua_State* L, EntityRegistry& registry) {
    const EntityId target = cmd.target_id;
    switch (cmd.type) {
    case CommandType::BuildMobile:
        if (build_target_id_ && build_command_id_ == cmd.command_id) {
            stop_assisting(L, &registry);
        }
        return;
    case CommandType::Repair:
        if (build_target_id_ && build_command_id_ == cmd.command_id) {
            stop_assisting(L, &registry, false);
        }
        if (repair_target_id_) {
            stop_repairing(L, registry, false);
        }
        if (silo_assist_id_) {
            end_silo_assist(L, registry);
        }
        return;
    case CommandType::Reclaim:
        if (reclaim_target_id_) {
            stop_reclaiming(L, &registry, true);
        }
        focus_entity_id_ = registry.find(target) ? target : EntityId();
        break;
    case CommandType::Capture:
        if (capture_target_id_) {
            stop_capturing(L, registry);
        }
        break;
    default: return;
    }
    if (!destroyed() && target && registry.find(target)) {
        notify_focus_assigned(L);
    }
}

void Unit::end_gone_orders(SimContext& ctx) {
    if (destroyed() || !in_registry()) {
        return;
    }
    if (dying_) {
        end_script_task(ctx.L);
        return;
    }
    if (end_gone_loading(ctx) && !transport_id_ && end_gone_tasks(ctx) &&
        (command_queue_.empty() || !command_queue_.front().begun)) {
        aim_builder_arms(nullptr, ctx.L);
    }
}

void Unit::tick_commands(f64 dt, SimContext& ctx) {
    nav_requested_ = false;
    if (air_flight_) air_flight_->course = {};
    if (dying_) {
        if (!destroyed()) {
            end_script_task(ctx.L);
        }
        return;
    }
    destroyed_before_orders_ = destroyed();
    struct OrdersEnd {
        bool& destroyed_before;
        ~OrdersEnd() { destroyed_before = false; }
    } orders_end{destroyed_before_orders_};
    // Single-branch idle fast path: structures and idle combat units with empty queues and no
    // active order/transport/builder/manual-fire state exit in O(1).
    static constexpr u64 kIdleGoneStateMask =
        (u64{1} << static_cast<u8>(UnitState::AssistingCommander)) |
        (u64{1} << static_cast<u8>(UnitState::Ferrying)) |
        (u64{1} << static_cast<u8>(UnitState::WaitForFerry)) |
        (u64{1} << static_cast<u8>(UnitState::AssistMoving)) |
        (u64{1} << static_cast<u8>(UnitState::LandingOnPlatform)) |
        (u64{1} << static_cast<u8>(UnitState::Refueling)) |
        (u64{1} << static_cast<u8>(UnitState::TransportLoading)) |
        (u64{1} << static_cast<u8>(UnitState::WaitingForTransport)) |
        (u64{1} << static_cast<u8>(UnitState::Repairing));
    if (command_queue_.empty() && pickup_phase_ == PickupPhase::None && beam_up_ticks_ == 0 &&
        (is_air_unit() || !navigator_.busy()) &&
        (!transport_cold_ ||
         (!transport_cold_->transport_slots && transport_cold_->storage_reserved.empty())) &&
        !transport_id_ && !(can_fly() && lifts_off_) && !has_builder_arm() &&
        (!structure_cold_ || (!structure_cold_->order_reservation.held &&
                              structure_cold_->assist_pending_bp.empty())) &&
        (!air_flight_ || (!air_flight_->air_combat.flying && air_flight_->air_combat.state == 0 &&
                          air_flight_->landing.phase == LandPhase::None)) &&
        !attack_task_ && !fire_at_order_ && !teleporting_ && !overcharge_armed_ &&
        (unit_state_bits_ & kIdleGoneStateMask) == 0 && sacrifice_order_ == 0 &&
        !has_script_task() && retrieve_phase_ == RetrievePhase::None && !factory_assist_build_ &&
        !build_target_id_ && !awaits_rebuild() && !repair_target_id_ && !repair_inherits_work() &&
        !reclaim_target_id_ && !capture_target_id_ && !stepping_aside_ && !silo_assist_id_ &&
        !has_manual_fire_weapon_) {
        arm_awaited_ = false;
        silo_assist_renewed_ = false;
        return;
    }
    auto& registry = ctx.registry;

    if (!end_gone_loading(ctx)) {
        return;
    }

    if (transport_cold_ && transport_cold_->transport_slots &&
        !transport_cold_->transport_slots->slots().empty()) {
        release_stale_slots(registry);
    }
    if (transport_cold_ && !transport_cold_->storage_reserved.empty()) {
        std::erase_if(transport_cold_->storage_reserved, [&](EntityId id) {
            const Entity* e = registry.find(id);
            const auto* u =
                e && !e->destroyed() && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
            return !u || u->is_dying() || !u->lands_on(entity_id());
        });
    }

    if (transport_id_ && !has_unit_state(UnitState::AssistingCommander)) {
        Entity* platform = registry.find(transport_id_);
        if (platform && !platform->destroyed() && platform->is_unit() &&
            static_cast<Unit*>(platform)->is_staging_platform() &&
            !static_cast<Unit*>(platform)->is_dying()) {
            tick_docked(ctx, *static_cast<Unit*>(platform));
        }
        tick_carried_wait(registry);
        return;
    }

    // A landed aircraft given an order goes back to the air before it
    // carries the order out (Moho's motion target set, layer Air); so does an
    // experimental one made on the ground, with no order.
    const bool docks =
        !command_queue_.empty() && command_queue_.front().type == CommandType::AssistCommander &&
        command_queue_.front().begun && command_queue_.front().pod_phase != PodPhase::Preparing;
    if (can_fly() && !is_being_built() && (!command_queue_.empty() || lifts_off_) &&
        !parent_entity_id() && !transport_id_ && !docks && vert_event_ != VertEvent::Hover &&
        (layer_.kind() == UnitLayer::Land || layer_.kind() == UnitLayer::Water)) {
        take_off(ctx);
        if (order_step_ended()) {
            return;
        }
    }

    // Its work goes at what its consumption request was granted last tick
    // (Moho's ResourceConsumed)
    f32 econ_eff = static_cast<f32>(economy_ro().resource_consumed);
    // (A unit of no army has no economy to ask: it works in full.)
    if (!ctx.sim || !ctx.sim->get_army(army())) econ_eff = 1.0f;

    // Assisting a silo is renewed each tick (see Guard); one that isn't ends
    // below.
    silo_assist_renewed_ = false;

    if (!end_gone_tasks(ctx)) {
        return;
    }

    if (!is_being_built()) {
        if (!tick_orders(dt, ctx, econ_eff)) {
            return;
        }
        keep_stepping_aside();
        for (auto& weapon : weapons_) {
            if (!weapon->manual_fire) continue;
            if (order_step_ended() || dying_) {
                return;
            }
            weapon->fire_at_order(*this, registry, ctx.L, ctx.sim);
        }
        if (order_step_ended()) {
            return;
        }
    }
    if (build_target_id_ || repair_target_id_) {
        tend_unfinished(ctx);
    }
    if (silo_assist_id_ && !silo_assist_renewed_) {
        end_silo_assist(ctx.L, registry);
    }
}

void Unit::set_motion_step(const Vector3& step) {
    motion_step_ = step;
    if ((std::bit_cast<u32>(step.x) | std::bit_cast<u32>(step.y) | std::bit_cast<u32>(step.z)) !=
        0u) {
        mark_coord_dirty();
    }
}

bool Unit::needs_coord_advance() const {
    if (Entity::needs_coord_advance()) return true;
    const u32 bits = std::bit_cast<u32>(motion_step_.x) | std::bit_cast<u32>(motion_step_.y) |
                     std::bit_cast<u32>(motion_step_.z) | std::bit_cast<u32>(tick_velocity_.x) |
                     std::bit_cast<u32>(tick_velocity_.y) | std::bit_cast<u32>(tick_velocity_.z) |
                     std::bit_cast<u32>(velocity_.x) | std::bit_cast<u32>(velocity_.y) |
                     std::bit_cast<u32>(velocity_.z);
    return bits != 0u;
}

void Unit::advance_coords() {
    run_waiting_manipulators();
    Entity::advance_coords();
    // Moho's Unit::GetVelocity: off the air layer, a unit with a motor gives its motor's velocity.
    const Vector3& p = position();
    const Vector3& was = last_position();
    const Vector3 moved = is_mobile() && layer_.kind() != UnitLayer::Air
                              ? motion_step_
                              : Vector3{p.x - was.x, p.y - was.y, p.z - was.z};
    motion_step_ = {};
    tick_velocity_ = moved;
    const auto per_second = static_cast<f32>(1.0 / SimState::SECONDS_PER_TICK);
    velocity_ = {moved.x * per_second, moved.y * per_second, moved.z * per_second};
}

void Unit::update(f64 dt, SimContext& ctx, bool known_stationary) {
    take_step(dt, ctx, known_stationary);
    if (in_registry()) {
        if (economy_.quiet()) {
            // As manage_resources left it, but for what else the unit's producing hangs on.
            holds_storage_ = economy_.quiet_active() && !is_being_built_ && !dying_;
        } else if (economy_) {
            manage_resources(ctx.sim ? ctx.sim->get_army(army()) : nullptr);
        } else {
            holds_storage_ = false;
        }
        if (command_queue_.empty() && ctx.sim && is_pod()) {
            ctx.sim->issue_pod_assist(*this);
        }
        validate_rally_orders(ctx);
    }
}

void Unit::manage_resources(ArmyBrain* army) {
    if (!economy_) {
        holds_storage_ = false;
        return;
    }
    constexpr f64 dt = SimState::SECONDS_PER_TICK;
    economy_->ask_consumption(dt);
    EconRequest& request = economy_->consumption_request;
    const f32 rate = request.limiting_rate();
    const bool asking = economy_->asking();
    economy_->resource_consumed = asking ? rate : 0.0;
    if (asking) {
        economy_->spend(
            request.withdraw({request.requested.mass * rate, request.requested.energy * rate}), dt);
    }
    holds_storage_ = producing();
    if (army) {
        const EconValue storage{static_cast<f32>(economy_->storage_mass),
                                static_cast<f32>(economy_->storage_energy)};
        hold_storage(*army, holds_storage_ ? storage : EconValue{});
    }
    economy_->produced_mass = 0;
    economy_->produced_energy = 0;
    if (holds_storage_ && army) {
        const f32 share = economy_->natural_producer ? 1.0f : rate;
        economy_->produced_mass = economy_->production_mass * share;
        economy_->produced_energy = economy_->production_energy * share;
        army->bank_pending({static_cast<f32>(economy_->production_mass) * share * 0.1f,
                            static_cast<f32>(economy_->production_energy) * share * 0.1f});
    }
    economy_.note_step();
}

void Unit::hold_storage(ArmyBrain& army, EconValue amount) {
    if (amount.mass == held_storage_.mass && amount.energy == held_storage_.energy) {
        return;
    }
    army.change_storage(held_storage_.mass, held_storage_.energy, -1);
    held_storage_ = amount;
    army.change_storage(amount.mass, amount.energy, 1);
}

void Unit::set_consumption_active(bool on, ArmyBrain* army) {
    if (!economy_ && !on) return;
    auto& ec = economy();
    ec.consumption_active = on;
    ec.write_consumption_cost(on);
    const EconValue& held = ec.consumption_request.granted;
    if (!on && army && (held.mass > 0.0f || held.energy > 0.0f)) {
        army->bank(held);
    }
}

void Unit::set_maintenance_cost(EconValue per_tick) {
    if (has_economy() || per_tick.mass != 0.0f || per_tick.energy != 0.0f) {
        economy().maintenance_cost = per_tick;
    }
}

void Unit::award_reclaim(ArmyBrain* army, f32 taken, f32 rate) {
    if (!army || !economy_) {
        return;
    }
    const f32 share = taken / rate;
    const f32 energy = economy_->reclaim_energy * share;
    const f32 mass = economy_->reclaim_mass * share;
    constexpr f64 dt = SimState::SECONDS_PER_TICK;
    economy_->reclaimed_mass = mass / dt;
    economy_->reclaimed_energy = energy / dt;
    army->bank_reclaim({mass, energy});
}

namespace {

thread_local const Unit::StepPrepass* g_step_prepass = nullptr;
thread_local std::vector<Unit*>* g_deferred_manip_sink = nullptr;

inline bool unit_same_f32(f32 a, f32 b) noexcept {
    return std::bit_cast<u32>(a) == std::bit_cast<u32>(b);
}
inline bool unit_same_vec3(const Vector3& a, const Vector3& b) noexcept {
    return unit_same_f32(a.x, b.x) && unit_same_f32(a.y, b.y) && unit_same_f32(a.z, b.z);
}
inline bool unit_same_quat(const Quaternion& a, const Quaternion& b) noexcept {
    return unit_same_f32(a.x, b.x) && unit_same_f32(a.y, b.y) && unit_same_f32(a.z, b.z) &&
           unit_same_f32(a.w, b.w);
}

} // namespace

void Unit::set_step_prepass(const StepPrepass* prepass) noexcept {
    g_step_prepass = prepass;
}

const Unit::StepPrepass* Unit::active_step_prepass() noexcept {
    return g_step_prepass;
}

void Unit::set_deferred_manip_sink(std::vector<Unit*>* sink) noexcept {
    g_deferred_manip_sink = sink;
}

bool Unit::can_defer_pure_manipulators() const noexcept {
    // Non-deferrable manipulator kinds (BoneEntity, Storage, CollisionDetector, BuilderArm)
    // are pre-cached in rebuild_manipulator_flags(). Thrust and Slaver manipulators are purely
    // per-unit and run both tick() and update_pose() in parallel via
    // run_deferred_pure_manipulators. Attached children that depend on a manipulator-driven bone
    // flush this unit on demand.
    if (manipulators_.empty() || dying_ || destroyed() || parent_entity_id() || transport_id() ||
        has_builder_arm_ || has_collision_detector_ || has_external_manip_) {
        return false;
    }
    for (const auto& m : manipulators_) {
        if (m->is_destroyed() || m->has_waiting_thread()) return false;
        // The deferred batch runs no script.
        if (m->kind() == Manipulator::Kind::Aim) {
            const auto& aim = static_cast<const AimManipulator&>(*m);
            const Weapon* weapon = get_weapon(aim.weapon_index());
            if (weapon && weapon->fires_through_script() &&
                (aim.tracking_untold() || ((aim.enabled() || aim.aims_straight_on_disable()) &&
                                           aim.may_change_tracking()))) {
                return false;
            }
        }
    }
    return true;
}

void Unit::run_deferred_pure_manipulators(f32 dt) {
    if (!manipulators_deferred_) return;
    manipulators_deferred_ = false;
    set_arms_noted_here(false);
    if (destroyed() || manipulators_.empty()) return;

    in_manipulator_tick_ = true;
    for (size_t i = 0; i < manipulators_.size(); ++i) {
        Manipulator* m = manipulators_[i].get();
        const bool aims_straight =
            m->kind() == Manipulator::Kind::Aim &&
            static_cast<const AimManipulator*>(m)->aims_straight_on_disable();
        if (m->is_destroyed() || !(m->enabled() || aims_straight)) continue;
        m->tick(dt);
    }
    in_manipulator_tick_ = false;
    if (pose_state_.load(std::memory_order_acquire) == kPosePendingNextTick) {
        pose_state_.store(kPoseDirty, std::memory_order_release);
    }
    if (!can_defer_pose_ || aims_in_pose()) {
        update_pose();
    }
}

void Unit::run_waiting_manipulators() const {
    const_cast<Unit*>(this)->run_deferred_pure_manipulators(
        static_cast<f32>(SimState::SECONDS_PER_TICK));
}

void Unit::note_arms() {
    if (!has_aim_manipulator_ || manipulators_deferred_ || destroyed()) return;
    for (const auto& m : manipulators_) {
        if (m->kind() == Manipulator::Kind::Aim && !m->is_destroyed()) {
            static_cast<AimManipulator&>(*m).note_ahead();
        }
    }
    set_arms_noted_here(true);
}

bool Unit::aims_in_pose() const {
    return has_aim_manipulator_ &&
           std::any_of(manipulators_.begin(), manipulators_.end(), [](const auto& m) {
               return m->kind() == Manipulator::Kind::Aim &&
                      static_cast<const AimManipulator&>(*m).turns_in_pose();
           });
}

bool Unit::is_stationary_step_fast_path() const noexcept {
    if (can_fly() || is_air_unit() || is_hover() || is_being_built_ || immobile_ || dying_ ||
        destroyed() || is_crashing() || parent_entity_id() || transport_id() || stun_ticks_ != 0 ||
        beam_up_ticks_ != 0 || motion_state_ != MotionState::None || surface_collision_ ||
        pushed_ || fuel_ratio_ >= 0.0f || vert_motion_ != VertMotion::None ||
        sub_elevation_ != 0.0f || navigator_.busy() || navigator_.has_motion_node() ||
        nav_requested_ || slaved_turning_ || turned_in_place_ ||
        motion_horz_ != MotionHorz::Stopped || motion_turn_ != MotionTurn::Straight ||
        motion_turn_next_ != MotionTurn::Straight || ground_speed_ != 0.0f) {
        return false;
    }
    if (motion_fx_ && (motion_fx_->layer_transition_ticks != 0.0f ||
                       motion_fx_->dive_lean.x * motion_fx_->dive_lean.x +
                               motion_fx_->dive_lean.z * motion_fx_->dive_lean.z >
                           0.000001f)) {
        return false;
    }
    if (air_flight_ && (air_flight_->course.kind != AirCourse::Kind::None ||
                        air_flight_->landing.phase != LandPhase::None)) {
        return false;
    }
    if (structure_cold_ && (!structure_cold_->raised_platform_candidates.empty() ||
                            structure_cold_->raised_platform_id)) {
        return false;
    }
    if (attack_facing_.x != 0.0f || attack_facing_.y != 0.0f || attack_facing_.z != 0.0f ||
        motion_velocity_.x != 0.0f || motion_velocity_.y != 0.0f || motion_velocity_.z != 0.0f ||
        tick_velocity_.x != 0.0f || tick_velocity_.y != 0.0f || tick_velocity_.z != 0.0f ||
        velocity_.x != 0.0f || velocity_.y != 0.0f || velocity_.z != 0.0f) {
        return false;
    }
    for (const auto& w : weapons_) {
        if (w->slaved_to_body && w->has_target()) return false;
    }
    return !is_mobile() || on_valid_layer();
}

void Unit::compute_step_terrain_prepass(const map::Terrain* terrain, bool moho_pathing,
                                        StepPrepass& out) const {
    if (!terrain || dying_ || attached()) return;
    const Vector3& pos = position();
    const Quaternion& ori = orientation();
    const Vector3& ppos = pending_position();
    const Quaternion& pori = pending_orientation();
    out.snapshot_pos = pos;
    out.snapshot_ori = ori;
    out.snapshot_pending_pos = ppos;
    out.snapshot_pending_ori = pori;
    out.snapshot_motion_vel = motion_velocity_;
    out.snapshot_vel = velocity_;
    out.snapshot_spatial_flags = static_cast<u8>(
        (surface_collision_ ? 1u : 0u) | (pushed_ ? 2u : 0u) | (dying_ ? 4u : 0u) |
        (is_being_built_ ? 8u : 0u) | ((static_cast<u8>(layer_.kind()) & 0x0Fu) << 4));
    out.snapshot_foot_x = footprint().size_x;
    out.snapshot_foot_z = footprint().size_z;
    out.snapshot_snaps_to_ground = snaps_to_ground();

    const Vector3& tv = tick_velocity_;
    if (!is_air_unit() && !immobile_ && !is_stunned() &&
        tv.x * tv.x + tv.y * tv.y + tv.z * tv.z > 0.000001f) {
        out.has_layer_terrain = true;
        out.layer_terrain_height = terrain->get_terrain_height(pos.x, pos.z);
        if (!can_fly()) {
            const auto cell = [](f32 v) {
                return static_cast<f32>(static_cast<i16>(static_cast<i32>(std::lrint(v))));
            };
            out.terrain_type_value = terrain->terrain_type(
                cell(pos.x - out.snapshot_foot_x * 0.5f), cell(pos.z - out.snapshot_foot_z * 0.5f));
        }
    }

    // Stationary/surface-collision ground stance probe (4-corner terrain height + normal + tilt).
    if (!is_air_unit() && !can_fly() && !is_hover() && snaps_to_ground() && !immobile_ &&
        !is_stunned() && surface_collision_ && !navigator_.busy()) {
        out.has_ground_stance = true;
        out.ground_stance_normalize = !moho_pathing;
        out.ground_stance_platform = active_raised_platform_id();
        out.ground_stance_result =
            ground_stance(terrain, ppos.x, ppos.z, pori, out.ground_stance_normalize);
    }

    // W7-S2 Phase B: Pure read-only kinematics prepass for coast_moho (applied strictly serially).
    if (moho_pathing && has_motion() && !is_air_unit() && !can_fly() && !is_hover() &&
        !parent_entity_id() && !immobile_ && !is_stunned() && !navigator_.busy() &&
        !turned_in_place_) {
        const Vector3& v0 = motion_velocity_;
        if (v0.x * v0.x + v0.y * v0.y + v0.z * v0.z >= 0.000001f) {
            const Vector3 v = braked(v0);
            Vector3 p = ppos;
            p.x += v.x;
            p.z += v.z;
            const Vector3 mpos{p.x, p.y + v.y, p.z};
            const f32 heading = quat_yaw(pori);
            const f32 gspeed =
                (v.x * osc::dmath::sin(heading) + v.z * osc::dmath::cos(heading)) * 10.0f;
            const GroundStance stance = ground_stance(terrain, p.x, p.z, pori, false);
            p.y = stance.y;
            out.has_coast_moho = true;
            out.coast_accel_mult = accel_mult_;
            out.coast_platform = active_raised_platform_id();
            out.coast_next_vel = v;
            out.coast_next_pos = p;
            out.coast_next_ori = stance.orientation;
            out.coast_next_motion_pos = mpos;
            out.coast_next_ground_speed = gspeed;
        }
    }

    // Flying aircraft look_ahead_for_max_terrain probe for track_lift_ground (skip when W9-P5
    // full air step prepass already computed the entire flight step).
    if (is_air_unit() && (!out.air_step || out.air_step->kind == AirStepPrepass::Kind::None)) {
        const f32 look_speed = max_airspeed_ * speed_mult_ * 5.0f;
        const f32 look =
            terrain->look_ahead_for_max_terrain(ppos.x, ppos.z, fly_in_water_, look_speed);
        out.has_air_lift = true;
        out.air_fly_in_water = fly_in_water_;
        out.air_look_speed = look_speed;
        out.air_look_height = look;
        const f32 lift_factor = air_combat_rules().lift_factor;
        if (std::max(look - ppos.y, 0.0f) > lift_factor && look_speed > 1.0f) {
            out.has_air_near = true;
            out.air_near_height = terrain->look_ahead_for_max_terrain(ppos.x, ppos.z, fly_in_water_,
                                                                      look_speed * 0.5f);
        }
    }
}

void Unit::note_formation_lead(const SimState* sim) {
    formation_lead_ = EntityId();
    const auto order =
        std::find_if(command_queue_.begin(), command_queue_.end(),
                     [](const UnitCommand& c) { return !c.from_patrol && !c.from_guard; });
    if (sim && order != command_queue_.end() &&
        (order->formed || (order->type == CommandType::Attack && order->form_attack))) {
        formation_lead_ = sim->formation_leader(*this, *order);
    }
}

void Unit::take_step(f64 dt, SimContext& ctx, bool known_stationary) {
    note_formation_lead(ctx.sim);
    if (!known_stationary) {
        if (parent_entity_id() && !attached() && !is_being_built()) {
            lose_holder(ctx.terrain, ctx.L);
            if (!in_registry()) {
                return;
            }
        }
        if (attached()) {
            take_attached_step(dt, ctx);
            return;
        }
        if (dying_) {
            take_dead_step(dt, ctx);
            return;
        }
    }
    // Moho's Unit::MotionTick: SiloTick, the stun countdown, then CUnitMotion::MotionTick.
    const bool silo_ran = tick_silo(ctx);
    if (!in_registry()) {
        return;
    }
    if (dying_) {
        take_dead_step(dt, ctx);
        return;
    }
    if (!known_stationary && stun_ticks_ > 0) {
        --stun_ticks_;
    }
    if (is_crashing() && !is_being_built()) {
        take_falling_step(dt, ctx);
        return;
    }
    // W7-S1 + W9 stationary fast path: idle unattached finished structures and idle ground/naval
    // mobile units on a valid layer with zero velocity/steering/slaved weapons skip the full
    // motion/hover/collision pipeline while preserving exact Moho state and callbacks.
    const bool stationary = (known_stationary && !silo_ran) || is_stationary_step_fast_path();
    if (stationary) {
        drove_ = false;
        common_move_ = (ctx.sim && ctx.sim->moho_pathing()) ? CommonMove::Stood : CommonMove::None;
        target_speed_ = 0;
        motion_accel_ = {};
        ground_speed_ = 0;
        navigator_.set_ended(false);
        motion_pos_ = pending_position();
        motion_step_ = {};
        if (is_mobile() && ctx.sim && ctx.sim->moho_pathing()) {
            normalize_pending_orientation();
        }
        if (ctx.sim) {
            ctx.sim->step_economy_events(*this);
            if (!in_registry()) {
                return;
            }
        }
        tick_manipulators(static_cast<f32>(dt), ctx.L);
        if (in_registry()) {
            tick_upkeep(dt, ctx);
        }
        return;
    }
    drove_ = false;
    common_move_ = CommonMove::None;
    const Vector3 from = pending_position();
    const u32 snaps = snap_serial();
    const f32 crossing = motion_fx_ ? motion_fx_->layer_transition_ticks : 0.0f;
    const bool meets = surface_collision_;
    find_raised_platform();
    const bool goes_on = motion_tick(dt, ctx);
    if (!in_registry()) {
        return;
    }
    const bool crossed = crossing != 0.0f || in_layer_transition();
    if (structure_cold_ && keeps_raised_platform(meets, crossed, from)) {
        structure_cold_->raised_platform_id = structure_cold_->last_raised_platform_id;
    }
    if (goes_on && ctx.sim) {
        tick_hover(ctx.terrain, ctx.sim->tick_count(), ctx.sim->random(), ctx.sim->moho_pathing(),
                   meets);
    }
    if (crossed) {
        set_motion_step(motion_fx_ ? motion_fx_->layer_transition_step
                                   : Vector3{}); // its velocity, kept while it crosses
    } else if (ctx.sim && ctx.sim->moho_pathing() && !can_fly() &&
               (!drove_ || navigator_.drove_moho())) {
        if (snap_serial() == snaps) {
            set_motion_step(motion_velocity_);
        }
    } else if (!can_fly() && (immobile_ || is_stunned())) {
        set_motion_step(motion_velocity_);
    } else if (!can_fly() && snap_serial() == snaps) {
        const Vector3& to = pending_position();
        set_motion_step({to.x - from.x, to.y - from.y, to.z - from.z});
    }
    // Moho raises the motion events at the end of CalcMove*, before UpdateManipulators.
    if (goes_on && !is_being_built()) {
        update_motion_horz(ctx.L, crossed, from);
        update_motion_turn(ctx.L);
        if (!in_registry()) {
            return;
        }
    }
    if (ctx.sim) {
        ctx.sim->step_economy_events(*this);
        if (!in_registry()) {
            return;
        }
    }
    // Moho's Unit::MotionTick builds the pose on the transform its motion wrote.
    tick_manipulators(static_cast<f32>(dt), ctx.L);
    if (goes_on && in_registry()) {
        tick_upkeep(dt, ctx);
    }
}

void Unit::take_dead_step(f64 dt, SimContext& ctx) {
    // Moho's Unit::MotionTick runs on for a dead unit.
    if (stun_ticks_ > 0) {
        --stun_ticks_;
    }
    if (ctx.sim) {
        step_dead_motion(ctx.terrain, ctx.sim->random(), ctx.L, ctx.sim);
    }
    if (ctx.sim && in_registry()) {
        ctx.sim->step_economy_events(*this);
    }
    if (in_registry()) {
        tick_manipulators(static_cast<f32>(dt), ctx.L);
    }
    if (ctx.sim && ctx.sim->moho_pathing() && !can_fly()) {
        set_motion_step(motion_velocity_);
    }
    if (in_registry()) {
        tick_upkeep(dt, ctx);
    }
}

void Unit::take_falling_step(f64 dt, SimContext& ctx) {
    drove_ = false;
    common_move_ = CommonMove::None;
    target_speed_ = 0;
    ground_speed_ = 0;
    navigator_.set_ended(false);
    if (!tick_fuel(dt, ctx, nullptr)) {
        return;
    }
    fall(ctx.terrain, ctx.L, ctx.sim);
    if (!in_registry()) {
        return;
    }
    set_motion_step(motion_velocity_); // its velocity once it is down
    if (ctx.sim) {
        ctx.sim->step_economy_events(*this);
        if (!in_registry()) {
            return;
        }
    }
    tick_manipulators(static_cast<f32>(dt), ctx.L);
    if (in_registry()) {
        tick_upkeep(dt, ctx);
    }
}

bool Unit::attached() const {
    if (transport_id_) {
        return true;
    }
    return parent_entity_id() && registry() && registry()->find(parent_entity_id());
}

void Unit::take_attached_step(f64 dt, SimContext& ctx) {
    // Moho's Unit::MotionTick on CUnitMotion's Attached state: no move of its own.
    if (!dying_) {
        tick_silo(ctx);
        if (!in_registry()) {
            return;
        }
        if (stun_ticks_ > 0) {
            --stun_ticks_;
        }
    }
    motion_velocity_ = {};
    motion_accel_ = {};
    motion_pos_ = position();
    if (!dying_) {
        if (transport_id_) {
            stay_aboard(dt, ctx);
        } else if (!tick_fuel(dt, ctx, nullptr)) {
            return;
        }
        if (!in_registry() || !take_holder_layer(ctx)) {
            return;
        }
    }
    ground_speed_ = 0;
    rest_air_body();
    if (ctx.sim) {
        ctx.sim->step_economy_events(*this);
        if (!in_registry()) {
            return;
        }
    }
    tick_manipulators(static_cast<f32>(dt), ctx.L);
    if (in_registry()) {
        tick_upkeep(dt, ctx);
    }
}

void Unit::stay_aboard(f64 dt, SimContext& ctx) {
    Entity* carrier = ctx.registry.find(transport_id_);
    if (!carrier || !carrier->is_unit()) {
        lose_holder(ctx.terrain, ctx.L);
        return;
    }
    auto& transport = static_cast<Unit&>(*carrier);
    if (!transport.is_staging_platform()) {
        return;
    }
    if (transport.is_dying()) {
        transport.detach_cargo({entity_id()}, ctx.registry, ctx.L, ctx.terrain);
    } else {
        tick_fuel(dt, ctx, &transport);
    }
}

void Unit::tend_unfinished(SimContext& ctx) {
    if (!ctx.sim) {
        return;
    }
    const bool build_waits = !command_queue_.empty() &&
                             command_queue_.front().type == CommandType::BuildMobile &&
                             command_queue_.front().task_wait > 0;
    for (const EntityId id : {build_waits ? EntityId() : build_target_id_, repair_target_id_}) {
        Entity* e = id ? ctx.registry.find(id) : nullptr;
        if (e && !e->destroyed() && e->is_unit() && static_cast<Unit*>(e)->is_being_built()) {
            static_cast<Unit*>(e)->set_creation_tick(ctx.sim->tick_count());
        }
    }
}

void Unit::decay(lua_State* L) {
    const BuildEconomy cost = blueprint_build_economy(L, unit_id());
    const f32 span = std::max(
        {static_cast<f32>(cost.energy), static_cast<f32>(cost.mass), static_cast<f32>(cost.time)});
    if (span <= 0.0f) {
        return;
    }
    materialize(-0.1f / span);
    if (health() <= 0.0f) {
        call_lua_method(L, "OnDecayed");
    }
}

void Unit::materialize(f32 step) {
    if (step == 0.0f) {
        return;
    }
    if (is_being_built()) {
        const f32 progressed = std::clamp(fraction_complete() + step, 0.0f, 1.0f);
        if (step > 0.0f) {
            const f32 health_ratio = max_health() > 0.0f ? health() / max_health() : 0.0f;
            set_fraction_complete(std::max(health_ratio, progressed));
        } else {
            set_fraction_complete(progressed);
        }
    }
    adjust_health(max_health() * step);
}

void Unit::stand_off_layer(const EntityRegistry& registry) {
    // CalcMoveCommon weighs its slaved weapon's target before it looks at the layer.
    (void)hover_node_aim(registry);
    if (navigator_.busy()) {
        attack_facing_ = {};
    }
    turned_in_place_ = false;
    common_move_ = CommonMove::Stood;
}

bool Unit::motion_tick(f64 dt, SimContext& ctx) {
    auto* L = ctx.L;

    // Moho's CUnitMotion::MotionTick: ProcessFuelLevels, the layer from the committed transform,
    // then CalcMove*.
    if (!tick_fuel(dt, ctx, nullptr) || !update_ground_under(ctx.terrain, L)) {
        return false;
    }
    // Crossing the shore, the tick is the blend's alone: Moho's CalcMoveCommon runs it before
    // anything else and returns, so the unit takes no step, coasts no way, and doesn't drown.
    if (in_layer_transition()) {
        transition_between_layers();
        return true;
    }
    // Moho's CUnitMotion::CalcMoveCommon: a unit on a layer its motion type can't be on loses 1%
    // of its health a tick, moving or not, unless being built, carried, falling or flying.
    const bool off_layer = has_motion() && !can_fly() && !is_being_built() && !is_crashing() &&
                           !parent_entity_id() && !on_valid_layer();
    if (off_layer) {
        set_health(health() - max_health() * 0.0099999998f);
        if (health() <= 0.0f && ctx.sim) {
            ctx.sim->kill_unit(*this, "");
            return false;
        }
    }
    // Moho's MotionTick: a stunned or immobile unit's motion only brakes (CalcMoveCommon), and
    // doesn't MoveTo.
    if (immobile_ || is_stunned()) {
        if (off_layer) {
            stand_off_layer(ctx.registry);
        } else if (!can_fly()) {
            face_weapons_work(ctx.registry, true);
            const bool moved = brake_in_place(ctx.sim && ctx.sim->moho_pathing());
            common_move_ = moved ? CommonMove::Moved : CommonMove::Stood;
        }
        return true;
    }
    bool flown = false;
    if (off_layer) {
        navigator_.set_ended(false);
        nav_requested_ = false;
        stand_off_layer(ctx.registry);
        // CalcMoveLand snaps it on a surface collision, moved or not.
        if (surface_collision_ && ctx.terrain && !is_hover() &&
            (layer_ == "Land" || layer_ == "Seabed")) {
            stand_on_ground(ctx.terrain, pending_position(), pending_orientation(), false);
        }
    } else {
        if (air_flight_) {
            air_flight_->horz_far = false;
            air_flight_->horz_combat = false;
            air_flight_->flew = false;
            air_flight_->comes_down = false;
            air_flight_->comes_down_final = false;
        }
        flown = step_course(dt, ctx);
        if (!in_registry()) {
            return false;
        }
        // Stopped, its hull turns to its weapons' work (Moho's CalcMoveCommon).
        face_weapons_work(ctx.registry, false);
    }
    const bool moho = ctx.sim && ctx.sim->moho_pathing();
    if (turned_in_place_ && ctx.terrain && snaps_to_ground() && !is_hover() && !moho) {
        stand_on_ground(ctx.terrain, pending_position(), pending_orientation());
    }
    bool moved = drove_;
    if (!drove_ && !off_layer && !is_air_unit()) {
        const Vector3 was = pending_position();
        const Quaternion facing = pending_orientation();
        if (moho) {
            moved = coast_moho(ctx.terrain);
        } else {
            moved = coast(dt, ctx.terrain) || turned_in_place_;
        }
        // With Moho's pathing, a unit stopping is braked by its motion
        // (CUnitMotion::Stop, then CalcMoveCommon), which puts a step onto
        // ground it won't fit back, as the drive does: it stops there, and
        // is pushed back toward where it was.
        const Vector3& now = pending_position();
        if (moho && (now.x != was.x || now.z != was.z) &&
            ctx.sim->unit_wont_fit_at(*this, now.x, now.z) &&
            !ctx.sim->unit_wont_fit_at(*this, was.x, was.z)) {
            Vector3 back{was.x - now.x, 0, was.z - now.z};
            set_position(was);
            set_orientation(facing);
            ground_speed_ = 0;
            motion_velocity_ = {};
            motion_accel_ = {};
            motion_pos_ = was;
            const f32 len = std::sqrt(back.x * back.x + back.z * back.z);
            if (!pushed_ && len > 0) {
                const f32 scale = nav_speed() * 0.010000001f / len;
                add_impulse({back.x * scale, 0, back.z * scale}, false);
            }
        }
    }
    if (moho && !off_layer && !can_fly() && !is_air_unit()) {
        common_move_ = moved ? CommonMove::Moved : CommonMove::Stood;
    }
    if (!on_water_path()) {
        surface_collision_ = false; // CalcMoveWater leaves it set
    }
    // A sub dives or surfaces, moving or not (M206o).
    tick_dive(ctx.terrain, L, moved, !moho);
    if (!in_registry()) {
        return false;
    }
    // Moho's motion task ends a ground unit's tick in MoveTo, which normalizes its
    // orientation, standing or not (CUnitMotion::MoveTo, 0x006B92E0).
    // (A hover's comes after its hover tick, which tilts it.)
    if (moho && is_mobile() && !can_fly() && !immobile() && !parent_entity_id() && !is_crashing() &&
        !is_hover()) {
        normalize_pending_orientation();
    }

    // A hovering aircraft circles its work (item 6).
    flown = tick_work_circling(dt, ctx, flown) || flown;

    // An idle aircraft comes down (item 6).
    flown = tick_idle_landing(dt, ctx, flown) || flown;
    if (!in_registry()) {
        return false;
    }
    if (!flown) {
        fly_unflown_tick(dt, ctx);
    }

    if (air_flight_ && air_flight_->flew && !raise_air_vert_event(L)) {
        return false;
    }
    // CUnitMotion::MoveTo commits a flier's every CalcMoveAir, flown or landed, normalizing its
    // orientation.
    if (can_fly() && !is_being_built() && motion_state_ == MotionState::None) {
        normalize_pending_orientation();
    }
    return true;
}

bool Unit::tick_silo_impl(SimContext& ctx) {
    if (is_being_built() || !(auto_mode_ || (silo_ && (silo_->silo_build.stage != SiloStage::Idle ||
                                                       !silo_->silo_orders.empty())))) {
        return false;
    }
    update_silo(ctx.L, ctx.sim && ctx.sim->get_army(army()));
    return true;
}

bool Unit::take_grant(EconRequest& request, const SimContext& ctx) {
    if (!ctx.sim || !ctx.sim->get_army(army())) {
        return true;
    }
    const std::optional<EconValue> taken = request.take();
    if (taken) {
        economy().spend(*taken, SimState::SECONDS_PER_TICK);
    }
    return taken.has_value();
}

void Unit::tick_upkeep(f64 dt, SimContext& ctx) {
    if (!is_being_built()) {
        if (regen_rate() > 0 && health() < max_health()) {
            adjust_health(regen_rate() * static_cast<f32>(dt));
        }
    } else if (ctx.L && ctx.sim &&
               static_cast<i64>(ctx.sim->tick_count()) - static_cast<i64>(creation_tick_) > 1) {
        decay(ctx.L);
    }
}

bool Unit::auto_initiate_allowed(const EntityRegistry& registry) const {
    // CheckAutoInitiate (Steam 0x5DF710): no order, or only an Attack or a FormAttack (one
    // CommandType here) at a unit that is gone, its destruction queued, or dead -- the entity's
    // byte at +0x99, set as a unit is killed (this engine's dying).
    if (command_queue_.empty()) return true;
    if (command_queue_.size() != 1) return false;
    const UnitCommand& only = command_queue_.front();
    if (only.type != CommandType::Attack || !only.target_id) {
        return false;
    }
    const Entity* target = registry.find(only.target_id);
    return !target || target->destroyed() ||
           (target->is_unit() && static_cast<const Unit*>(target)->is_dying());
}

Unit::BuildStart Unit::start_build(const UnitCommand& cmd, EntityRegistry& registry, lua_State* L) {
    bool build_at_self = (cmd.type == CommandType::BuildFactory ||
                          cmd.type == CommandType::Upgrade);
    f32 bx = build_at_self ? position().x : cmd.target_pos.x;
    f32 bz = build_at_self ? position().z : cmd.target_pos.z;
    const Unit* frame = cmd.type == CommandType::BuildMobile
                            ? find_build_site_frame(registry, cmd.blueprint_id, cmd.target_pos)
                            : nullptr;
    if (frame) {
        push_entity_key(L, frame->entity_id());
        lua_rawgeti(L, LUA_REGISTRYINDEX, frame->lua_table_ref());
    } else {
        // Call __osc_create_building_unit from Lua registry
        lua_pushstring(L, "__osc_create_building_unit");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_isfunction(L, -1)) {
            spdlog::warn("start_build: __osc_create_building_unit not registered");
            lua_pop(L, 1);
            return BuildStart::Failed;
        }

        lua_pushstring(L, cmd.blueprint_id.c_str());
        lua_pushnumber(L, army() + 1); // 1-based for Lua
        lua_pushnumber(L, bx);
        // Built in place, at the builder's height; elsewhere, nil: where the
        // structure stands there (__osc_create_building_unit works it out)
        if (build_at_self) {
            lua_pushnumber(L, position().y);
        } else {
            lua_pushnil(L);
        }
        lua_pushnumber(L, bz);
        // Held to the unit cap, but for an upgrade (Moho makes those uncapped).
        lua_pushboolean(L, cmd.type != CommandType::Upgrade);
        push_entity_key(L, entity_id());
        const bool facing = cmd.type == CommandType::BuildMobile && cmd.has_facing;
        if (facing) {
            lua_pushnumber(L, cmd.facing);
        }

        if (lua_pcall(L, facing ? 8 : 7, 2, 0) != 0) {
            spdlog::warn("start_build pcall failed: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
            return BuildStart::Failed;
        }

        // Returns: entity_id, lua_table (nil, "cap" at the unit cap)
        if (lua_isnil(L, -2)) {
            const bool at_cap = lua_type(L, -1) == LUA_TSTRING;
            lua_pop(L, 2);
            return at_cap ? BuildStart::AtCap : BuildStart::Failed;
        }
    }

    build_target_id_ = to_entity_key(L, -2);
    build_command_id_ = cmd.command_id;
    build_released_with_order_ = cmd.type == CommandType::BuildMobile;
    build_repairs_ = false;
    int target_tbl = lua_gettop(L); // target Lua table

    // Read BuildTime, BuildCostMass, BuildCostEnergy from target's blueprint
    auto* target = registry.find(build_target_id_);
    if (!target) {
        lua_pop(L, 2);
        build_target_id_ = EntityId();
        build_command_id_ = 0;
        return BuildStart::Failed;
    }
    if (cmd.type == CommandType::Upgrade && target->is_unit()) {
        static_cast<Unit*>(target)->set_unit_state("BeingUpgraded", true);
    }

    auto& sc = ensure_structure_cold();
    // Use the created unit's canonical blueprint id, including for AI orders.
    if (blueprints::push_blueprint(L, target->blueprint_id())) {
        lua_pushstring(L, "Economy");
        lua_gettable(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "BuildTime");
            lua_gettable(L, -2);
            if (lua_isnumber(L, -1)) sc.build_time = lua_tonumber(L, -1);
            lua_pop(L, 1);

            lua_pushstring(L, "BuildCostMass");
            lua_gettable(L, -2);
            if (lua_isnumber(L, -1)) sc.build_cost_mass = lua_tonumber(L, -1);
            lua_pop(L, 1);

            lua_pushstring(L, "BuildCostEnergy");
            lua_gettable(L, -2);
            if (lua_isnumber(L, -1)) sc.build_cost_energy = lua_tonumber(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 2); // Economy, the blueprint
    }

    spdlog::debug("start_build: entity #{} building {} (target #{}), "
                  "BuildTime={:.0f} BuildRate={:.1f} CostMass={:.0f} CostEnergy={:.0f}",
                  entity_id(), cmd.blueprint_id, build_target_id_, sc.build_time, build_rate_,
                  sc.build_cost_mass, sc.build_cost_energy);

    // Set economy drain on builder
    if (sc.build_time > 0 && build_rate_ > 0) {
        auto& ec = economy();
        ec.consumption_mass = sc.build_cost_mass * static_cast<f64>(build_rate_) / sc.build_time;
        ec.consumption_energy =
            sc.build_cost_energy * static_cast<f64>(build_rate_) / sc.build_time;
        ec.consumption_active = true;
    }

    // UnitBeingBuilt / UnitBuildOrder on the builder are the scripts' own
    // fields (StructureUnit/ConstructionUnit.OnStartBuild set them), not the
    // engine's: clearing them when the build ended broke factory rolloff,
    // which still reads UnitBeingBuilt afterwards.

    // builder:OnStartBuild(target, order_type)'s order, from `cmd` while it
    // is sure to be there: the scripts called from here on can change the
    // queue it is in
    const bool upgrade = cmd.type == CommandType::Upgrade;
    const char* order_str = "FactoryBuild";
    if (cmd.type == CommandType::BuildMobile) order_str = "MobileBuild";
    else if (upgrade) order_str = "Upgrade";
    sc.build_order = order_str;

    // The new unit is the builder's focus (CBuildTaskHelper::SetFocus): its
    // script hears OnAssignedFocusEntity just before OnStartBuild. An upgrade
    // hears it twice, as CUnitUpgradeTask::TaskTick sets the focus itself
    // before its build helper sets it again.
    if (upgrade) {
        notify_focus_assigned(L);
    }
    notify_focus_assigned(L);

    // Call builder:OnStartBuild(target, order_type)
    if (lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        int builder_tbl = lua_gettop(L);
        lua_pushstring(L, "OnStartBuild");
        lua_gettable(L, builder_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, builder_tbl); // self
            lua_pushvalue(L, target_tbl);  // target
            lua_pushstring(L, order_str);
            if (lua_pcall(L, 3, 0, 0) != 0) {
                spdlog::warn("OnStartBuild error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // builder_tbl
    }

    lua_pop(L, 2); // pop entity_id + target_tbl from create_building_unit
    work_progress_ = frame ? frame->fraction_complete() : 0.0f;
    build_progress_seen_ = 0.0f;
    return BuildStart::Started;
}

bool Unit::build_target_good(const EntityRegistry& registry) const {
    const Entity* target = registry.find(build_target_id_);
    return target && !target->destroyed() && target->is_unit() &&
           (build_repairs_ || !static_cast<const Unit*>(target)->is_dying());
}

bool Unit::progress_build(f64 dt, EntityRegistry& registry, lua_State* L,
                          map::PathfindingGrid* grid, f32 efficiency, bool* built) {
    if (built) *built = false;
    if (!build_target_good(registry)) {
        fail_build(registry, L);
        return false;
    }
    auto* target = registry.find(build_target_id_);

    const f64 bt = build_time();
    // A helper with no build rate does none of the work, so it leaves the
    // completion to a builder that does, and holds as a paused one would.
    const bool idle_helper = build_rate_ <= 0 && build_repairs_ && bt > 0;

    // Guard: if an assister already pushed fraction to 1.0 this tick
    if (target->fraction_complete() >= 1.0f) {
        if (idle_helper && target->is_unit() && static_cast<Unit*>(target)->is_being_built()) {
            return true;
        }
        if (built) *built = true;
        finish_build(registry, L, true, grid);
        return false;
    }
    if (paused_ || idle_helper) {
        // FA-Binary-Patches, CBuildTaskHelper::UpdateWorkProgress
        if (!paused_ || registry.faf_exe()) {
            work_progress_ = target->fraction_complete();
        }
        if (paused_) {
            seen_while_paused(L, target->fraction_complete());
            return true;
        }
        // A helper with no build rate isn't paused: Moho's UpdateWorkProgress runs on with
        // nothing consumed, and so still looks at the build
        report_build_progress(L, registry, target->entity_id());
        return !order_step_ended();
    }

    if (bt <= 0 || build_rate_ <= 0) {
        fail_build(registry, L);
        return false;
    }

    // In the order of Moho's ComputeBuildProgressDelta: the last bit can move the finishing tick
    const f32 time_to_build = static_cast<f32>(bt) / build_rate_;
    static_cast<Unit*>(target)->materialize(1.0f / time_to_build * efficiency *
                                            static_cast<f32>(dt));
    work_progress_ = target->fraction_complete();
    const EntityId target_id = target->entity_id();
    report_build_progress(L, registry, target_id);
    if (order_step_ended()) {
        return false;
    }
    target = registry.find(target_id);
    if (!target || target->destroyed()) {
        return true;
    }

    if (work_progress_ >= 1.0f) {
        if (built) *built = true;
        finish_build(registry, L, true, grid);
        return false; // command done
    }
    return true; // still building
}

void Unit::finish_build(EntityRegistry& registry, lua_State* L, bool success,
                        map::PathfindingGrid* grid) {
    const u32 command = build_command_id_;
    const bool repairs = build_repairs_;
    const f32 progress = work_progress_;
    // Retire the task before any script can clear or replace the builder's
    // orders. Keep its target and callback name locally for completion.
    const auto [target_id, order] = retire_build();
    const bool mobile = order == "MobileBuild";
    if (mobile) {
        mobile_build_ended_ = true;
        work_progress_ = progress;
    }

    if (success && target_id) {
        if (auto* sim = get_sim(L); sim && order == "Upgrade") {
            sim->drop_ground_claim(entity_id());
        }
        auto* target = registry.find(target_id);
        Unit* completed_here = nullptr;
        // Completed once: another builder (or a repairer) may have finished
        // it already this tick.
        if (target && target->is_unit() && static_cast<Unit*>(target)->is_being_built()) {
            auto* target_unit = static_cast<Unit*>(target);
            completed_here = target_unit;
            target_unit->set_is_being_built(false);
            target_unit->set_unit_state("BeingUpgraded", false);
            target_unit->set_fraction_complete(1.0f);

            spdlog::debug("finish_build: entity #{} completed building target #{}", entity_id(),
                          target_id);

            // Fire adjacency callbacks before OnStopBeingBuilt (matching pre-placed units
            // in sim_bindings.cpp and Moho's completion order) so upgrading structures that
            // destroy their predecessor inside OnStopBeingBuilt already have AdjacentUnits
            // initialized when drop_adjacency runs OnNotAdjacentTo.
            if (auto* sim = get_sim(L)) {
                target_unit->fire_adjacency_callbacks(*sim, L);
            }
            target = registry.find(target_id);
            target_unit = (target && !target->destroyed() && target->is_unit())
                              ? static_cast<Unit*>(target)
                              : nullptr;

            // target:OnStopBeingBuilt(its creator, layer), as Moho's Unit::Materialize
            if (target_unit && target_unit->lua_table_ref() >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, target_unit->lua_table_ref());
                int target_tbl = lua_gettop(L);
                lua_pushstring(L, "OnStopBeingBuilt");
                lua_gettable(L, target_tbl);
                if (lua_isfunction(L, -1)) {
                    lua_pushvalue(L, target_tbl); // self
                    const int creator = lua_ref_of(registry, target_unit->creator_id());
                    if (creator >= 0) {
                        lua_rawgeti(L, LUA_REGISTRYINDEX, creator);
                    } else {
                        lua_pushnil(L);
                    }
                    lua_pushstring(L, target_unit->layer().c_str());
                    if (lua_pcall(L, 3, 0, 0) != 0) {
                        spdlog::warn("OnStopBeingBuilt error: {}",
                                     lua_tostring(L, -1));
                        lua_pop(L, 1);
                    }
                } else {
                    lua_pop(L, 1);
                }
                lua_pop(L, 1); // target_tbl
            }
        }

        // Re-validate target after OnStopBeingBuilt callback
        // (Lua callback may have destroyed the entity)
        target = registry.find(target_id);

        auto* sim_for_stat = get_sim(L);
        // Count only this completion, even if its callback removed or replaced
        // the unit. The registry retains its memory until the tick ends; its
        // removal and completion must both contribute to the army's counts.
        auto* brain = sim_for_stat && completed_here
                          ? sim_for_stat->get_army(completed_here->army())
                          : nullptr;
        if (brain) {
            const BuildEconomy cost = blueprint_build_economy(L, completed_here->blueprint_id());
            brain->record_unit_built(*completed_here, cost.mass, cost.energy);
        }

        // The completed structure now blocks paths until it is removed
        // (after re-validation — only if target survived OnStopBeingBuilt)
        if (target && !target->destroyed() && target->is_unit()) {
            auto* sim = get_sim(L);
            if (sim) sim->occupy_footprint(*static_cast<Unit*>(target));
        }

        // Auto-add completed unit to its army's ArmyPool platoon.
        // Original GPG engine auto-assigns every completed unit to ArmyPool;
        // AI managers (PlatoonFormManager, FactoryBuilderManager) rely on this.
        target = registry.find(target_id);
        if (target && !target->destroyed() && target->is_unit()) {
            auto* completed = static_cast<Unit*>(target);
            auto* sim = get_sim(L);
            if (sim) {
                auto* brain = sim->get_army(completed->army());
                if (brain) {
                    auto* pool = brain->find_platoon_by_name("ArmyPool");
                    if (pool && !pool->has_unit(target_id)) {
                        pool->add_unit(target_id);
                    }
                }
            }
        }

        target = registry.find(target_id);
        if (repairs && target && !target->destroyed() && !order_step_ended() &&
            !command_queue_.empty() && command_queue_.front().command_id == command &&
            command_queue_.front().type == CommandType::Repair &&
            repair_goes_on(*static_cast<Unit*>(target), registry, L)) {
            return;
        }
        if (mobile) {
            leave_building_state();
        }
        tell_stop_build(*this, L, lua_ref_of(registry, target_id),
                        order.empty() ? nullptr : order.c_str());
        if (mobile) {
            work_progress_ = 0.0f;
        }
    } else if (target_id) {
        spdlog::debug("finish_build: entity #{} failed/cancelled build of target #{}", entity_id(),
                      target_id);
        // Moho's ~CUnitUpgradeTask: the new unit's ground goes now, before
        // it leaves the sim, and the old one occupies its own again.
        if (auto* sim = get_sim(L); sim && order == "Upgrade") {
            if (const Entity* frame = registry.find(target_id); frame && frame->is_unit()) {
                sim->release_ground(*static_cast<const Unit*>(frame));
            }
            sim->occupy_ground_again(entity_id());
        }

        // Call builder:OnFailedToBuild()
        if (lua_table_ref() >= 0 && !dead()) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
            int builder_tbl = lua_gettop(L);
            lua_pushstring(L, "OnFailedToBuild");
            lua_gettable(L, builder_tbl);
            if (lua_isfunction(L, -1)) {
                lua_pushvalue(L, builder_tbl);
                if (lua_pcall(L, 1, 0, 0) != 0) {
                    spdlog::warn("OnFailedToBuild error: {}",
                                 lua_tostring(L, -1));
                    lua_pop(L, 1);
                }
            } else {
                lua_pop(L, 1);
            }
            lua_pop(L, 1); // builder_tbl
        }
    }
}

void Unit::call_build_callback(lua_State* L, const char* method, Entity* target,
                               const char* order) {
    if (!L || lua_table_ref() < 0 || !target || target->destroyed() ||
        target->lua_table_ref() < 0) {
        return;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    lua_pushstring(L, method);
    lua_gettable(L, -2);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);
        return;
    }
    lua_pushvalue(L, -2);
    lua_rawgeti(L, LUA_REGISTRYINDEX, target->lua_table_ref());
    if (order) {
        lua_pushstring(L, order);
    }
    if (lua_pcall(L, order ? 3 : 2, 0, 0) != 0) {
        spdlog::warn("{} error: {}", method, lua_tostring(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

std::pair<EntityId, std::string> Unit::retire_build(bool keeps_repairing) {
    const EntityId target_id = std::exchange(build_target_id_, EntityId());
    std::string order;
    if (structure_cold_) {
        order = std::exchange(structure_cold_->build_order, std::string());
        structure_cold_->build_time = 0;
        structure_cold_->build_cost_mass = 0;
        structure_cold_->build_cost_energy = 0;
    }
    build_command_id_ = 0;
    build_released_with_order_ = false;
    if (std::exchange(build_repairs_, false) && !keeps_repairing) {
        set_unit_state("Repairing", false);
    }
    if (economy_) {
        economy_->consumption_mass = 0;
        economy_->consumption_energy = 0;
        economy_->consumption_active = false;
    }
    work_progress_ = 0.0f;
    return {target_id, std::move(order)};
}

void Unit::stop_assisting(lua_State* L, EntityRegistry* registry, bool task_ends) {
    const auto [target_id, order] = retire_build(!task_ends);
    // A callback may clear the queue again or begin a new task.
    if (L && registry && target_id) {
        tell_stop_build(*this, L, lua_ref_of(*registry, target_id),
                        order.empty() ? nullptr : order.c_str(), task_ends);
    }
}

void Unit::drop_rebuild() {
    build_command_id_ = 0;
    work_progress_ = 0.0f;
}

void Unit::fail_build(EntityRegistry& registry, lua_State* L) {
    const std::string& bo = build_order();
    if (bo == "MobileBuild" || bo == "Repair") {
        release_build(L, registry);
        return;
    }
    const int frame_ref = lua_ref_of(registry, build_target_id_);
    const std::string order = bo;
    finish_build(registry, L, false);
    tell_build_failed(*this, L, frame_ref, order.c_str());
}

namespace {

/// self:method(other, was, now) on a unit's script, an error logged (Moho's
/// CScriptObject::RunScript_OnBuildProgress and RunScript_OnBeingBuiltProgress).
void run_progress_script(lua_State* L, EntityRegistry& registry, EntityId self_id,
                         const char* method, EntityId other_id, f32 was, f32 now) {
    const Entity* self = registry.find(self_id);
    if (!self || self->lua_table_ref() < 0) return;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, self->lua_table_ref());
    const int t = lua_gettop(L);
    lua_pushstring(L, method);
    lua_gettable(L, t);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, t);
        const Entity* other = registry.find(other_id);
        if (other && other->lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, other->lua_table_ref());
        } else {
            lua_pushnil(L);
        }
        lua_pushnumber(L, was);
        lua_pushnumber(L, now);
        if (lua_pcall(L, 4, 0, 0) != 0) {
            log_script_warning(registry.find(self_id), method, lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);
}

} // namespace

void Unit::report_build_progress(lua_State* L, EntityRegistry& registry, EntityId target_id) {
    const Entity* target = registry.find(target_id);
    if (!target) return;
    const f32 was = build_progress_seen_;
    const f32 now = target->fraction_complete();
    build_progress_seen_ = now;
    // DidCrossBuildProgressBand
    const auto crossed = [&](f32 band) { return was < band && now >= band; };
    if (!L || !(crossed(0.25f) || crossed(0.5f) || crossed(0.75f))) return;
    const EntityId self_id = entity_id();
    run_progress_script(L, registry, self_id, "OnBuildProgress", target_id, was, now);
    run_progress_script(L, registry, target_id, "OnBeingBuiltProgress", self_id, was, now);
}

void Unit::seen_while_paused(lua_State* L, f32 fraction) {
    if (const SimState* sim = L ? get_sim(L) : nullptr; sim && sim->faf_exe()) {
        build_progress_seen_ = fraction;
    }
}

void Unit::leave_building_state() {
    if (!command_queue_.empty()) {
        command_queue_.front().building = false;
    }
}

void Unit::release_build(lua_State* L, EntityRegistry& registry) {
    if (build_order() != "MobileBuild") {
        stop_assisting(L, &registry);
        return;
    }
    // ~CUnitMobileBuildTask: Building goes before its scripts run, the work progress after.
    const f32 progress = work_progress_;
    const auto [target_id, order] = retire_build();
    mobile_build_ended_ = true;
    leave_building_state();
    work_progress_ = progress;
    if (target_id) {
        tell_stop_build(*this, L, lua_ref_of(registry, target_id), order.c_str());
    }
    if (dead() || !order_step_ended()) {
        call_lua_method(L, "OnFailedToBuild");
    }
    work_progress_ = 0.0f;
}

bool Unit::mobile_build_unmade() const {
    return !build_target_id_ && !mobile_build_ended_ && !command_queue_.empty() &&
           command_queue_.front().type == CommandType::BuildMobile && command_queue_.front().begun;
}

void Unit::end_transport_tasks(SimContext& ctx) {
    // The top of Moho's task stack goes first: a load before the AssistMove it runs for.
    if (pickup_phase_ != PickupPhase::None ||
        (has_unit_state(UnitState::AssistMoving) && has_unit_state(UnitState::TransportLoading))) {
        finish_pickup(false, ctx.L);
        if (order_step_ended()) {
            return;
        }
    }
    if (beam_up_ticks_ > 0) {
        abandon_beam_up(ctx.terrain, ctx.L);
        if (order_step_ended()) {
            return;
        }
    }
    end_call_states();
    if (has_unit_state(UnitState::AssistMoving)) {
        end_assist_move(ctx);
        if (order_step_ended()) {
            return;
        }
    }
    if (std::exchange(teleporting_, false)) {
        surface_collision_ = true;
        call_lua_method(ctx.L, "OnFailedTeleport");
    }
}

void Unit::end_work(SimContext& ctx) {
    EntityRegistry& registry = ctx.registry;
    lua_State* L = ctx.L;
    const bool unmade = mobile_build_unmade();
    // Destroyed before this, its tasks' scripts still run (~Unit).
    const bool before = std::exchange(destroyed_before_orders_, destroyed());
    end_transport_tasks(ctx);
    destroyed_before_orders_ = before;
    if (is_reclaiming()) {
        stop_reclaiming(L, &registry);
    }
    if (is_repairing()) {
        stop_repairing(L, registry);
    }
    if (is_capturing()) {
        stop_capturing(L, registry);
    }
    if (silo_assist_id_) {
        end_silo_assist(L, registry);
    }
    if (build_target_id_ && !factory_assist_build_) {
        if (build_order() == "Upgrade") {
            cancel_upgrade(registry, L);
        } else {
            fail_build(registry, L);
        }
    }
    end_guard_build(registry, L);
    if (awaits_rebuild()) {
        drop_rebuild();
    }
    if (unmade) {
        release_navigator();
        mobile_build_ended_ = true;
        call_lua_method(L, "OnFailedToBuild");
    }
    if (is_enhancing()) {
        cancel_enhance(L);
    }
    end_script_task(L);
    aim_builder_arms(nullptr, L);
    free_order_reservation(ctx.sim);
    if (std::exchange(sacrifice_order_, 0) != 0) {
        destroy_through_script(registry, L);
    }
}

void Unit::begin_reclaim(EntityId target_id, lua_State* L, EntityRegistry& registry) {
    reclaim_target_id_ = target_id;
    auto* target = registry.find(target_id);
    // Moho's CUnitReclaimTask: a tick in Starting, then Processing until the
    // arm is on target, before it first reclaims anything but a unit it wears down.
    reclaim_wait_ = target && !reclaim_wears_down(*target) ? 3 : 0;
    if (target) {
        const Vector3 at = target->position();
        aim_builder_arms(&at, L);
    }
    if (L) {
        call_lua_method_with_entity(L, "OnStartReclaim", target);
    }
}

void Unit::stop_reclaiming(lua_State* L, EntityRegistry* registry, bool moved) {
    // A script that clears the orders as it hears of the stop would stop it again
    if (ending_reclaim_) return;
    if (L && registry && reclaim_target_id_) {
        ending_reclaim_ = true;
        call_lua_method_with_entity(L, "OnStopReclaim", registry->find(reclaim_target_id_));
        ending_reclaim_ = false;
    }
    if (economy_) {
        economy_->reclaim_mass = 0;
        economy_->reclaim_energy = 0;
    }
    if (reclaim_target_id_) {
        work_progress_ = 0.0f;
        focus_entity_id_ = EntityId();
    }
    // CUnitReclaimTask::OnEvent leaves Reclaiming: its destructor clears it, or a script
    if (!moved) {
        set_unit_state("Reclaiming", false);
    }
    reclaim_target_id_ = EntityId();
    reclaim_time_ = 0;
    reclaim_wait_ = 0;
    aim_builder_arms(nullptr, L);
}

/// Helper: call OnReclaimed on target, then ensure it's marked destroyed.
void Unit::call_on_reclaimed(EntityId target_id, EntityRegistry& registry, lua_State* L) {
    auto* target = registry.find(target_id);
    if (!target || target->destroyed()) return;

    run_on_reclaimed(*target, L);

    // Re-validate after pcall (Lua callback may have destroyed the entity)
    target = registry.find(target_id);
    if (target && !target->destroyed()) {
        registry.destroy(*target);
    }
}

void Unit::run_on_reclaimed(Entity& target, lua_State* L) {
    if (target.lua_table_ref() >= 0 && lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, target.lua_table_ref());
        int target_tbl = lua_gettop(L);
        lua_pushstring(L, "OnReclaimed");
        lua_gettable(L, target_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, target_tbl); // self
            lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
            if (lua_pcall(L, 2, 0, 0) != 0) {
                spdlog::warn("OnReclaimed error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // target_tbl
    }
}

bool Unit::reclaim_arm_ready(const Entity& target) const {
    const f32 dx = target.position().x - position().x;
    const f32 dz = target.position().z - position().z;
    return builder_on_target_ || dx * dx + dz * dz <= 1.0f;
}

bool Unit::awaits_arm() {
    arm_awaited_ = !builder_on_target_;
    return arm_awaited_;
}

bool Unit::turns_to_face(const Vector3& at) {
    if (!need_to_face_target_to_build_) {
        return false;
    }
    const f32 dx = at.x - position().x;
    const f32 dz = at.z - position().z;
    const f32 len = std::sqrt(dx * dx + dz * dz);
    if (len <= 0.0f) {
        return false;
    }
    const f32 yaw = quat_yaw(orientation());
    if ((osc::dmath::sin(yaw) * dx + osc::dmath::cos(yaw) * dz) / len > 0.95f) {
        attack_facing_ = {};
        return false;
    }
    attack_facing_ = {dx / len, 0.0f, dz / len};
    arm_awaited_ = true;
    return true;
}

bool Unit::reclaim_wears_down(const Entity& target) {
    return target.is_unit() && !static_cast<const Unit&>(target).is_being_built();
}

namespace {

// FAF's StopReclaimWhenPaused: a paused reclaimer's task steps a prop by this, for nothing.
constexpr f32 kHeldReclaimRate = 1e-8f;

} // namespace

void Unit::reclaim_from_health(Entity& target) {
    if (target.max_health() <= 0.0f) {
        return;
    }
    // min(health's share, fraction), as the shipped exe takes it (0x6267EB)
    const f32 share = target.health() / target.max_health();
    if (target.fraction_complete() > share) {
        target.set_fraction_complete(share);
    }
}

f32 Unit::reclaim_step(Entity& target, f32 amount) {
    if (!target.is_unit()) {
        if (amount != 0.0f && target.is_prop() && target.registry()) {
            target.registry()->coords_to_tail(target);
        }
        target.set_fraction_complete(std::max(0.0f, target.fraction_complete() - amount));
        return target.fraction_complete();
    }
    auto& unit = static_cast<Unit&>(target);
    unit.materialize(-amount);
    // Its health no more than max x min(fraction, health's share), set only
    // when that differs (Entity::SetHealth at 0x6269FD)
    if (unit.max_health() > 0.0f) {
        const f32 share = std::min(unit.fraction_complete(), unit.health() / unit.max_health());
        const f32 capped = unit.max_health() * share;
        if (capped != unit.health()) {
            unit.set_health(capped);
        }
    }
    return unit.fraction_complete();
}

bool Unit::wear_down(Unit& target) const {
    f32 delta = target.max_health() / reclaim_time_;
    if (target.regen_rate() > 0.0f) {
        delta += target.regen_rate() * 0.1f;
    }
    if (target.health() <= delta) {
        return false;
    }
    target.set_health(target.health() - delta);
    return true;
}

EntityId Unit::reclaim_into_wreck(EntityId target_id, EntityRegistry& registry, lua_State* L) {
    auto* target = registry.find(target_id);
    if (!target || target->destroyed()) {
        return EntityId();
    }
    const int target_ref = target->lua_table_ref();
    run_on_reclaimed(*target, L);

    EntityId wreck_id{};
    if (L && target_ref >= 0) {
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, target_ref);
        const int self = lua_gettop(L);
        lua_pushstring(L, "CreateWreckageProp");
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            lua_pushnumber(L, 0);
            if (lua_pcall(L, 2, 1, 0) != 0) {
                spdlog::warn("CreateWreckageProp error: {}", lua_tostring(L, -1));
            } else if (lua_istable(L, -1)) {
                lua_pushstring(L, "_c_object");
                lua_rawget(L, -2);
                auto* wreck = static_cast<Entity*>(lua_touserdata(L, -1));
                if (wreck && registry.find(wreck->entity_id()) == wreck && !wreck->destroyed()) {
                    wreck_id = wreck->entity_id();
                }
            }
        }
        lua_settop(L, top);
    }

    target = registry.find(target_id);
    if (target && !target->destroyed()) {
        registry.destroy(*target);
    }
    return wreck_id;
}

bool Unit::progress_reclaim(bool held, ArmyBrain* army, EntityRegistry& registry, lua_State* L) {
    auto* target = registry.find(reclaim_target_id_);
    if (!target || target->destroyed() || !target->reclaimable()) {
        stop_reclaiming(L, &registry);
        return false;
    }

    if (reclaim_time_ <= 0) {
        stop_reclaiming(L, &registry);
        return false;
    }

    if (const f32 was = target->fraction_complete(); was > 0.0f) {
        const f32 rate = held ? kHeldReclaimRate : 1.0f / reclaim_time_;
        const f32 left = reclaim_step(*target, rate);
        work_progress_ = 1.0f - left;
        if (!held) {
            award_reclaim(army, was - left, rate);
        }
        if (left > 0.0f) {
            return true;
        }
    }
    // A unit under construction reclaimed to nothing isn't ended by the task (CUnitReclaimTask's
    // Complete, Steam 0x62687E-0x626B4F): its own decay check (Unit::decay, Moho's Unit tick)
    // finds it with no health and calls its OnDecayed, retail's Destroy -- no OnReclaimed, no
    // end effects. The task waits for it to go, and ends the tick after (above).
    if (target->is_unit() && static_cast<const Unit*>(target)->is_being_built()) {
        return true;
    }
    // The task ends the tick after its target goes (CUnitReclaimTask::TaskTick).
    call_on_reclaimed(reclaim_target_id_, registry, L);
    spdlog::debug("Reclaim complete: entity #{} finished reclaiming #{}", entity_id(),
                  reclaim_target_id_);
    return true;
}

BuildEconomy blueprint_build_economy(lua_State* L, const std::string& blueprint_id) {
    BuildEconomy out;
    if (blueprints::push_blueprint(L, blueprint_id)) {
        lua_pushstring(L, "Economy");
        lua_gettable(L, -2);
        if (lua_istable(L, -1)) {
            const auto field = [&](const char* name, f64& v) {
                lua_pushstring(L, name);
                lua_gettable(L, -2);
                if (lua_isnumber(L, -1)) v = lua_tonumber(L, -1);
                lua_pop(L, 1);
            };
            field("BuildTime", out.time);
            field("BuildCostMass", out.mass);
            field("BuildCostEnergy", out.energy);
        }
        lua_pop(L, 2); // Economy, the blueprint
    }
    return out;
}

namespace {

Entity* shield_focus(const Unit& unit, EntityRegistry& registry) {
    if (!unit.focus_entity_id() || !unit.has_category("SHIELD")) {
        return nullptr;
    }
    Entity* focus = registry.find(unit.focus_entity_id());
    return focus && !focus->destroyed() ? focus : nullptr;
}

bool script_bool(lua_State* L, const Entity& entity, const char* method) {
    if (entity.lua_table_ref() < 0) {
        return false;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, entity.lua_table_ref());
    lua_pushstring(L, method);
    lua_gettable(L, -2);
    bool out = false;
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, -2);
        if (lua_pcall(L, 1, 1, 0) == 0) {
            out = lua_toboolean(L, -1) != 0;
        } else {
            spdlog::warn("{} error: {}", method, lua_tostring(L, -1));
        }
    }
    lua_pop(L, 2);
    return out;
}

f32 script_number(lua_State* L, const Entity& entity, const char* field) {
    if (entity.lua_table_ref() < 0) {
        return 0.0f;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, entity.lua_table_ref());
    lua_pushstring(L, field);
    lua_gettable(L, -2);
    const f32 out = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
    lua_pop(L, 2);
    return out;
}

f32 blueprint_regen_assist_mult(lua_State* L, const std::string& blueprint_id) {
    f32 out = 1.0f;
    const int top = lua_gettop(L);
    if (blueprints::push_blueprint(L, blueprint_id)) {
        for (const char* key : {"Defense", "Shield", "RegenAssistMult"}) {
            if (!lua_istable(L, -1)) {
                break;
            }
            lua_pushstring(L, key);
            lua_gettable(L, -2);
        }
        if (lua_isnumber(L, -1)) {
            out = static_cast<f32>(lua_tonumber(L, -1));
        }
    }
    lua_settop(L, top);
    return out;
}

} // namespace

bool Unit::shield_needs_repair(EntityRegistry& registry, lua_State* L) {
    const Entity* bubble = shield_focus(*this, registry);
    return bubble && bubble->health() < bubble->max_health() && script_bool(L, *this, "ShieldIsOn");
}

bool Unit::enhances() const {
    return enhancing_ || has_unit_state("Enhancing");
}

bool Unit::upgrades() const {
    return (!command_queue_.empty() && command_queue_.front().type == CommandType::Upgrade &&
            command_queue_.front().begun) ||
           has_unit_state("Upgrading");
}

void Unit::inherit_work(Unit& target, lua_State* L) {
    clear_inherited_work(L);
    const bool inherits = target.enhances();
    if (inherits || structure_cold_) {
        ensure_structure_cold().repair_inherits_work = inherits;
    }
    if (inherits) {
        call_lua_method_with_entity(L, "InheritWork", &target);
    }
}

void Unit::clear_inherited_work(lua_State* L) {
    if (!repair_inherits_work()) {
        return;
    }
    structure_cold_->repair_inherits_work = false;
    call_lua_method(L, "ClearWork");
}

bool Unit::take_on_repair(const Unit& target, lua_State* L) {
    const BuildEconomy costs = blueprint_build_economy(L, target.unit_id());
    if (costs.time <= 0) {
        return false;
    }
    auto& sc = ensure_structure_cold();
    sc.repair_build_time = costs.time;
    sc.repair_cost_mass = costs.mass;
    sc.repair_cost_energy = costs.energy;
    repair_target_id_ = target.entity_id();
    auto& ec = economy();
    ec.consumption_mass = costs.mass * static_cast<f64>(build_rate_) / costs.time;
    ec.consumption_energy = costs.energy * static_cast<f64>(build_rate_) / costs.time;
    ec.consumption_active = true;
    return true;
}

bool Unit::repair_goes_on(Unit& target, EntityRegistry& registry, lua_State* L) {
    if ((target.health() >= target.max_health() && !target.shield_needs_repair(registry, L) &&
         !target.short_of_fuel()) ||
        !take_on_repair(target, L)) {
        return false;
    }
    set_unit_state(UnitState::Repairing, true);
    work_progress_ = target.health() / target.max_health();
    return true;
}

bool Unit::start_repair(const UnitCommand& cmd, EntityRegistry& registry,
                        lua_State* L) {
    auto* target = registry.find(cmd.target_id);
    if (!target || target->destroyed() || !target->is_unit()) return false;
    auto* target_unit = static_cast<Unit*>(target);

    // Don't repair units that are being built (use build-assist instead)
    if (target_unit->is_being_built()) return false;
    if (target->health() >= target->max_health() &&
        !target_unit->shield_needs_repair(registry, L) && !target_unit->enhances() &&
        !target_unit->short_of_fuel()) {
        return false;
    }

    if (!take_on_repair(*target_unit, L)) {
        return false;
    }

    spdlog::debug("start_repair: entity #{} repairing #{} "
                  "(BuildTime={:.0f} BuildRate={:.1f})",
                  entity_id(), cmd.target_id, structure_cold_->repair_build_time, build_rate_);

    // The repaired unit is its focus (CBuildTaskHelper::SetFocus, from
    // CUnitRepairTask): OnAssignedFocusEntity, then OnStartBuild
    notify_focus_assigned(L);

    // Call builder:OnStartBuild(target, "Repair")
    // FA Lua detects order=="Repair" and routes to OnStartRepair internally
    if (lua_table_ref() >= 0 && target->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        int builder_tbl = lua_gettop(L);
        lua_pushstring(L, "OnStartBuild");
        lua_gettable(L, builder_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, builder_tbl); // self
            lua_rawgeti(L, LUA_REGISTRYINDEX, target->lua_table_ref());
            lua_pushstring(L, "Repair");
            if (lua_pcall(L, 3, 0, 0) != 0) {
                spdlog::warn("OnStartBuild(Repair) error: {}",
                             lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // builder_tbl
    }

    // Re-validate target after lua_pcall
    target = registry.find(repair_target_id_);
    if (!target || target->destroyed()) {
        stop_repairing(L, registry);
        return false;
    }
    set_unit_state("Repairing", true);

    return true;
}

bool Unit::progress_repair(f64 dt, EntityRegistry& registry, lua_State* L,
                            f32 efficiency) {
    auto* target = registry.find(repair_target_id_);
    if (!target || target->destroyed()) {
        stop_repairing(L, registry);
        return false;
    }

    const f64 repair_build_time = structure_cold_ ? structure_cold_->repair_build_time : 0.0;
    if (repair_build_time <= 0) {
        stop_repairing(L, registry);
        return false;
    }
    auto& target_unit = static_cast<Unit&>(*target);
    if (paused_) {
        // FA-Binary-Patches, CBuildTaskHelper::UpdateWorkProgress
        if (registry.faf_exe()) {
            work_progress_ = target_unit.fraction_complete();
        }
        return true;
    }
    // Moho's CBuildTaskHelper::UpdateWorkProgress
    if (target_unit.enhances()) {
        f32 progress = script_number(L, target_unit, "WorkProgress");
        if (progress >= 1.0f) {
            stop_repairing(L, registry);
            return false;
        }
        if (efficiency != 0.0f) {
            const f32 build_time = script_number(L, target_unit, "WorkItemBuildTime");
            const f32 advanced = 1.0f / (build_time / build_rate_) * efficiency * 0.1f + progress;
            progress = advanced > 1.0f ? 1.0f : advanced;
            target_unit.set_work_progress(progress);
            if (L && target_unit.lua_table_ref() >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, target_unit.lua_table_ref());
                lua_pushstring(L, "WorkProgress");
                lua_pushnumber(L, progress);
                lua_rawset(L, -3);
                lua_pop(L, 1);
            }
        }
        work_progress_ = progress;
        return true;
    }

    // Moho's build step (ComputeBuildProgressDelta), in its order of operations
    f32 step = 1.0f / (static_cast<f32>(repair_build_time) / build_rate_) * efficiency *
               static_cast<f32>(dt);

    // Moho's CBuildTaskHelper::UpdateWorkProgress: a SHIELD unit's focus entity is its bubble.
    const bool damaged = target->health() < target->max_health();
    Entity* bubble = shield_focus(target_unit, registry);
    if (bubble && efficiency != 0.0f) {
        // Moho asks ShieldIsOn only of an undamaged unit, so a damaged one's
        // bubble regains health while off. FAF's patched exe always asks, and
        // repairs only the hull of a damaged one that is off
        // (FA-Binary-Patches hooks/ShieldRepairRegenFix.hook).
        const bool on =
            (damaged && !registry.faf_exe()) || script_bool(L, target_unit, "ShieldIsOn");
        if (!damaged && !on) {
            stop_repairing(L, registry);
            return false;
        }
        if (on && bubble->health() < bubble->max_health()) {
            f32 mult = blueprint_regen_assist_mult(L, target_unit.unit_id());
            if (mult != 0.0f) {
                if (damaged) {
                    mult *= 2.0f;
                    step *= 0.5f;
                }
                const f32 regen = script_number(L, *bubble, "RegenRate") * static_cast<f32>(dt);
                // FA-Binary-Patches section/Fixes/ShieldRepairEfficiency.cpp
                f32 repair = regen * build_rate_;
                if (registry.faf_exe()) {
                    repair *= efficiency;
                }
                bubble->set_health(
                    std::min(bubble->max_health(), bubble->health() + repair / mult));
            }
        }
    }

    if (efficiency != 0.0f && target_unit.short_of_fuel()) {
        f32 fuel = target_unit.fuel_recharge_rate_ / target_unit.fuel_use_time_ * 0.1f;
        if (damaged) {
            step *= 0.5f;
            fuel *= 0.5f;
        }
        target_unit.fuel_ratio_ = std::min(fuel + target_unit.fuel_ratio_, 1.0f);
    }

    target_unit.materialize(step);
    if (is_repairing()) { // OnHealthChanged may have ended it
        work_progress_ = target->health() / target->max_health();
    }

    const bool rest_whole = target_unit.fuel_use_time_ > 0.0f
                                ? !target_unit.short_of_fuel()
                                : !bubble || bubble->health() >= bubble->max_health();
    if ((target->health() >= target->max_health() && rest_whole) || repair_inherits_work()) {
        spdlog::debug("repair complete: entity #{} finished repairing #{}", entity_id(),
                      repair_target_id_);
        stop_repairing(L, registry);
        return false; // repair done
    }
    return true; // still repairing
}

void Unit::stop_repairing(lua_State* L, EntityRegistry& registry, bool task_ends) {
    EntityId target_id = repair_target_id_;

    // Zero repair state BEFORE lua_pcall to prevent re-entrant double-callback
    repair_target_id_ = EntityId();
    if (structure_cold_) {
        structure_cold_->repair_build_time = 0;
        structure_cold_->repair_cost_mass = 0;
        structure_cold_->repair_cost_energy = 0;
        if (task_ends) {
            structure_cold_->repair_inherits_work = false;
        }
    }

    // Clear economy drain
    if (economy_) {
        economy_->consumption_mass = 0;
        economy_->consumption_energy = 0;
        economy_->consumption_active = false;
    }
    // Moho's CUnitRepairTask clears Repairing as it ends, whoever set it
    // (FAF's Unit.OnStartRepair sets it from Lua)
    if (task_ends) {
        set_unit_state("Repairing", false);
    }
    work_progress_ = 0.0f;

    // Call builder:OnStopBuild(target) — FA handles OnStopRepair inside
    if (target_id) {
        tell_stop_build(*this, L, lua_ref_of(registry, target_id), "Repair", task_ends);
    }
}

namespace {

/// One answer to captor:GetCaptureCosts(target), as Moho's CUnitCaptureTask
/// takes it (RunScriptMultiRet): exactly three values, seconds, energy and
/// mass, as floats (Moho's Lua numbers), else none. Retail's Unit answers
/// half the target's BuildTime over the captor's build rate, times its
/// CaptureTimeMultiplier, and the target's BuildCostEnergy. A unit with no
/// such method (no script: the engine's tests) answers retail's formula.
std::optional<std::array<f32, 3>> ask_capture_costs(lua_State* L, const Unit& captor,
                                                    const Unit& target) {
    const int top = lua_gettop(L);
    if (captor.lua_table_ref() >= 0 && target.lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, captor.lua_table_ref());
        const int self = lua_gettop(L);
        lua_pushstring(L, "GetCaptureCosts");
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            lua_rawgeti(L, LUA_REGISTRYINDEX, target.lua_table_ref());
            if (lua_pcall(L, 2, LUA_MULTRET, 0) != 0) {
                log_script_warning(&captor, "GetCaptureCosts", lua_tostring(L, -1));
                lua_settop(L, top);
                return std::nullopt;
            }
            // A number past a float's range is infinite, as Moho's float Lua has it
            const auto number = [&](int i) {
                const f64 v = lua_tonumber(L, i);
                constexpr f64 kMax = std::numeric_limits<f32>::max();
                return v > kMax    ? std::numeric_limits<f32>::infinity()
                       : v < -kMax ? -std::numeric_limits<f32>::infinity()
                                   : static_cast<f32>(v);
            };
            std::optional<std::array<f32, 3>> costs;
            if (lua_gettop(L) - self == 3) {
                costs = std::array<f32, 3>{number(self + 1), number(self + 2), number(self + 3)};
            }
            lua_settop(L, top);
            return costs;
        }
        lua_settop(L, top);
    }
    if (captor.build_rate() <= 0) return std::nullopt;
    f64 build_time = 10.0;
    f64 energy = 100.0;
    if (blueprints::push_blueprint(L, target.unit_id())) {
        lua_pushstring(L, "Economy");
        lua_gettable(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "BuildTime");
            lua_gettable(L, -2);
            if (lua_isnumber(L, -1)) build_time = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_pushstring(L, "BuildCostEnergy");
            lua_gettable(L, -2);
            if (lua_isnumber(L, -1)) energy = lua_tonumber(L, -1);
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);
    return std::array<f32, 3>{static_cast<f32>(build_time / captor.build_rate() / 2.0),
                              static_cast<f32>(energy), 0.0f};
}

/// What capturing a unit takes one captor: its ticks, and the energy and
/// mass over them.
struct CaptureCosts {
    i32 ticks = 0;
    f32 energy = 0.0f;
    f32 mass = 0.0f;
};

/// Moho's CUnitCaptureTask totals the costs as it starts: the target's
/// answer, then each live unit attached to it (a transport's cargo among
/// them) adds its own. Each answer's seconds count as ticks, at least one,
/// the running total cut to whole ticks (cvttss2si) each time; the costs are
/// at least 0. None when the target's own answer fails (the task then ends);
/// an attached unit's failing is passed over.
std::optional<CaptureCosts> capture_costs(lua_State* L, const Unit& captor, const Unit& target,
                                          const EntityRegistry& registry) {
    CaptureCosts costs;
    bool past_range = false;
    const auto add_ticks = [&](f32 seconds) {
        const f32 ticks = static_cast<f32>(costs.ticks) + std::max(1.0f, seconds * 10.0f);
        if (!(ticks < 2147483648.0f)) {
            past_range = true;
            return;
        }
        costs.ticks = static_cast<i32>(ticks);
    };
    const auto own = ask_capture_costs(L, captor, target);
    if (!own) return std::nullopt;
    add_ticks((*own)[0]);
    costs.energy = (*own)[1];
    costs.mass = (*own)[2];
    // What is attached to it, then the cargo it carries (Moho's attached
    // entities). Its own answer ran scripts: the target may be gone.
    std::vector<EntityId> held;
    if (const Entity* still = registry.find(target.entity_id()); still == &target) {
        for (const auto& c : target.children()) held.push_back(c.entity_id);
        for (const EntityId id : target.cargo_ids()) held.push_back(id);
    }
    for (const EntityId id : held) {
        const Entity* e = registry.find(id);
        if (!e || e->destroyed() || !e->is_unit() || static_cast<const Unit*>(e)->is_dying()) {
            continue;
        }
        const auto more = ask_capture_costs(L, captor, static_cast<const Unit&>(*e));
        if (!more) continue;
        add_ticks((*more)[0]);
        costs.energy += (*more)[1];
        costs.mass += (*more)[2];
    }
    if (past_range) return std::nullopt;
    costs.energy = std::max(costs.energy, 0.0f);
    costs.mass = std::max(costs.mass, 0.0f);
    return costs;
}

} // namespace

bool Unit::start_capture(const UnitCommand& cmd, EntityRegistry& registry, lua_State* L) {
    // Its order's target, kept: the scripts below may take the order away
    const EntityId target_id = cmd.target_id;
    Entity* target = registry.find(target_id);
    if (!target || !target->is_unit() || static_cast<Unit*>(target)->is_being_built()) {
        return false;
    }
    aim_builder_arms_at(static_cast<const Unit&>(*target), L);
    if (order_step_ended()) {
        return false;
    }
    target = registry.find(target_id);
    if (!target || !target->is_unit()) {
        return false;
    }
    const std::optional<CaptureCosts> costs =
        capture_costs(L, *this, static_cast<const Unit&>(*target), registry);
    if (order_step_ended()) {
        return false;
    }
    if (!costs) {
        spdlog::warn("Failed to get valid capture costs from the target");
        return false;
    }
    target = registry.find(target_id); // its scripts ran
    if (!target || !target->is_unit()) return false;
    auto* target_unit = static_cast<Unit*>(target);

    // Its share a tick (Moho's mCaptureRate), asked from the army as the
    // ticks go; each tick paid moves it on by the target's count of captors
    capture_ticks_ = costs->ticks;
    capture_progress_ = 0;
    work_progress_ = 0.0f;
    const f32 energy_rate = costs->energy / static_cast<f32>(capture_ticks_);
    const f32 mass_rate = costs->mass / static_cast<f32>(capture_ticks_);
    {
        auto& ec = economy();
        ec.capture_energy = energy_rate / SimState::SECONDS_PER_TICK;
        ec.capture_mass = mass_rate / SimState::SECONDS_PER_TICK;
        ec.capture_request = {};
        ec.capture_request.ask(mass_rate, energy_rate);
    }
    set_capture_target_id(target_id);
    set_target_blip_id(cmd.blip);
    ++target_unit->captor_count_;
    target_unit->note_target_world_changed();

    spdlog::info("start_capture: entity #{} capturing #{} ({} ticks, {:.1f} energy, {:.1f} mass; "
                 "{} captor(s))",
                 entity_id(), target_id, capture_ticks_, costs->energy, costs->mass,
                 target_unit->captor_count_);

    // DoCallback(true): the target hears OnStartBeingCaptured, then the
    // captor OnStartCapture (each script may end the capture, or the unit)
    const auto going = [&] { return !order_step_ended() && capture_target_id_ == target_id; };
    if (!going()) return false;
    target = registry.find(target_id);
    if (target && target->is_unit()) {
        static_cast<Unit*>(target)->call_lua_method_with_entity(L, "OnStartBeingCaptured", this);
    }
    if (!going()) return false;
    call_lua_method_with_entity(L, "OnStartCapture", registry.find(target_id));
    return going();
}

bool Unit::progress_capture(EntityRegistry& registry, lua_State* L, bool paid) {
    Entity* target = registry.find(capture_target_id_);
    if (!target || !target->is_unit()) {
        stop_capturing(L, registry);
        return false;
    }
    if (paid) {
        capture_progress_ = std::min(
            capture_progress_ + static_cast<const Unit*>(target)->captor_count_, capture_ticks_);
        work_progress_ = static_cast<f32>(capture_progress_) / static_cast<f32>(capture_ticks_);
    }
    if (capture_progress_ < capture_ticks_) return true;

    // TASKSTATE_Complete: the captor hears OnStopCapture, the target
    // OnStopBeingCaptured and OnCaptured, whose script hands it over
    // (ChangeUnitArmy makes the captor's army a new unit). Moho does nothing
    // more; a script that doesn't leaves the unit where it was. Then the task
    // ends: a target alive still loses its captor (the task's DoCallback).
    const EntityId target_id = capture_target_id_;
    spdlog::info("capture complete: entity #{} captured #{}", entity_id(), target_id);
    call_lua_method_with_entity(L, "OnStopCapture", target);
    for (const char* heard : {"OnStopBeingCaptured", "OnCaptured"}) {
        target = registry.find(target_id);
        if (target && target->is_unit()) {
            static_cast<Unit*>(target)->call_lua_method_with_entity(L, heard, this);
        }
    }
    stop_capturing(L, registry);
    return false;
}

void Unit::stop_capturing(lua_State* L, EntityRegistry& registry) {
    // Cleared before any script runs (one may end it again)
    const EntityId target_id = capture_target_id_;
    set_capture_target_id(EntityId());
    capture_ticks_ = 0;
    capture_progress_ = 0;
    if (economy_) {
        economy_->capture_energy = 0;
        economy_->capture_mass = 0;
    }
    work_progress_ = 0.0f;
    if (!target_id) return;
    set_target_blip_id(EntityId());

    // DoCallback(false): a target dead, or queued for deletion, hears
    // nothing; one alive loses a captor (it is BeingCaptured while any are
    // left), then hears OnFailedBeingCaptured, and the captor
    // OnFailedCapture.
    Entity* target = registry.find(target_id);
    if (!target || target->destroyed() || !target->is_unit()) return;
    auto* target_unit = static_cast<Unit*>(target);
    if (target_unit->is_dying()) return;
    target_unit->captor_count_ = std::max(target_unit->captor_count_ - 1, 0);
    target_unit->note_target_world_changed();
    target_unit->call_lua_method_with_entity(L, "OnFailedBeingCaptured", this);
    call_lua_method_with_entity(L, "OnFailedCapture", registry.find(target_id));
}

// --- Stats/telemetry system ---

void Unit::set_stat(const std::string& key, f64 value) {
    ensure_rare_lua().stats[key] = value;
}

f64 Unit::get_stat(const std::string& key, f64 default_val) const {
    if (!rare_lua_) return default_val;
    auto it = rare_lua_->stats.find(key);
    return (it != rare_lua_->stats.end()) ? it->second : default_val;
}

bool Unit::has_stat(const std::string& key) const {
    return rare_lua_ && rare_lua_->stats.count(key) > 0;
}

// --- Enhancement system ---

bool Unit::has_enhancement(const std::string& enh) const {
    if (!enhance_) return false;
    for (const auto& [slot, name] : enhance_->enhancements) {
        if (name == enh) return true;
    }
    return false;
}

void Unit::add_enhancement(const std::string& slot, const std::string& enh) {
    ensure_enhance().enhancements[slot] = enh;
}

void Unit::remove_enhancement(const std::string& enh) {
    if (!enhance_) return;
    for (auto it = enhance_->enhancements.begin(); it != enhance_->enhancements.end(); ++it) {
        if (it->second == enh) {
            enhance_->enhancements.erase(it);
            return;
        }
    }
}

bool Unit::start_enhance(const UnitCommand& cmd, lua_State* L,
                         const blueprints::BlueprintStore* store) {
    auto& enh = ensure_enhance();
    enh.enhance_name = cmd.blueprint_id;
    enh.enhance_slot.clear();

    // Read the enhancement from Blueprint.Enhancements[name]
    f64 enh_build_time = 0, enh_cost_mass = 0, enh_cost_energy = 0;

    const blueprints::BlueprintEntry* entry =
        store ? store->find(blueprint_id()) : nullptr;
    if (entry) {
        store->push_lua_table(*entry, L);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "Enhancements");
            lua_gettable(L, -2);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, enh.enhance_name.c_str());
                lua_gettable(L, -2);
                if (lua_istable(L, -1)) {
                    lua_pushstring(L, "BuildTime");
                    lua_gettable(L, -2);
                    if (lua_isnumber(L, -1)) enh_build_time = lua_tonumber(L, -1);
                    lua_pop(L, 1);

                    lua_pushstring(L, "BuildCostMass");
                    lua_gettable(L, -2);
                    if (lua_isnumber(L, -1)) enh_cost_mass = lua_tonumber(L, -1);
                    lua_pop(L, 1);

                    lua_pushstring(L, "BuildCostEnergy");
                    lua_gettable(L, -2);
                    if (lua_isnumber(L, -1)) enh_cost_energy = lua_tonumber(L, -1);
                    lua_pop(L, 1);

                    lua_pushstring(L, "Slot");
                    lua_gettable(L, -2);
                    if (lua_type(L, -1) == LUA_TSTRING) enh.enhance_slot = lua_tostring(L, -1);
                    lua_pop(L, 1);
                }
                lua_pop(L, 1); // enh entry
            }
            lua_pop(L, 1); // Enhancements
        }
        lua_pop(L, 1); // blueprint
    }

    if (enh_build_time <= 0 || build_rate_ <= 0) {
        spdlog::warn("start_enhance: invalid BuildTime ({}) or BuildRate ({}) "
                     "for enhancement '{}' on entity #{}",
                     enh_build_time, build_rate_, enh.enhance_name, entity_id());
        enh.enhance_name.clear();
        return false;
    }

    enh.enhance_build_time = enh_build_time;
    work_progress_ = 0.0f;

    // Set economy drain
    {
        auto& ec = economy();
        ec.consumption_mass =
            enh_cost_mass * static_cast<f64>(build_rate_) / enh.enhance_build_time;
        ec.consumption_energy =
            enh_cost_energy * static_cast<f64>(build_rate_) / enh.enhance_build_time;
        ec.consumption_active = true;
    }
    set_unit_state("Upgrading", true);

    // Call self:OnWorkBegin(enhancement_name)
    if (lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        int self_tbl = lua_gettop(L);
        lua_pushstring(L, "OnWorkBegin");
        lua_gettable(L, self_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self_tbl); // self
            lua_pushstring(L, enh.enhance_name.c_str());
            if (lua_pcall(L, 2, 0, 0) != 0) {
                spdlog::warn("OnWorkBegin error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
                lua_pop(L, 1); // self_tbl
                // Cancel on error
                if (economy_) {
                    economy_->consumption_mass = 0;
                    economy_->consumption_energy = 0;
                    economy_->consumption_active = false;
                }
                set_unit_state("Upgrading", false);
                enh.enhance_build_time = 0;
                enh.enhance_name.clear();
                return false;
            }
        } else {
            lua_pop(L, 1); // non-function
        }
        lua_pop(L, 1); // self_tbl
    }

    enhancing_ = true;
    spdlog::info("start_enhance: entity #{} enhancing '{}' "
                 "(BuildTime={:.0f} BuildRate={:.1f} CostMass={:.0f} CostEnergy={:.0f})",
                 entity_id(), enh.enhance_name, enh.enhance_build_time, build_rate_, enh_cost_mass,
                 enh_cost_energy);
    return true;
}

bool Unit::progress_enhance(f64 dt, lua_State* L, f32 efficiency) {
    if (!enhance_ || enhance_->enhance_build_time <= 0 || build_rate_ <= 0) {
        cancel_enhance(L);
        return false;
    }
    if (paused_) {
        return true;
    }

    // EnhanceTask counts on in its script's WorkProgress, SetWorkProgress copying that each tick
    const f32 current =
        lua_table_ref() >= 0 ? script_number(L, *this, "WorkProgress") : work_progress_;
    work_progress_ = std::min(1.0f, current + static_cast<f32>(static_cast<f64>(build_rate_) /
                                                               enhance_->enhance_build_time * dt) *
                                                  efficiency);

    // Update WorkProgress on Lua table
    if (lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        lua_pushstring(L, "WorkProgress");
        lua_pushnumber(L, work_progress_);
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }

    if (work_progress_ >= 1.0f) {
        finish_enhance(L);
        return false; // done
    }
    return true; // still in progress
}

void Unit::finish_enhance(lua_State* L) {
    auto& enh = ensure_enhance();
    ending_enhance_ = true; // done: a script that clears the orders doesn't cancel it
    work_progress_ = 1.0f;

    // Clear economy drain
    if (economy_) {
        economy_->consumption_mass = 0;
        economy_->consumption_energy = 0;
        economy_->consumption_active = false;
    }

    // Call self:OnWorkEnd(enhancement_name)
    if (lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        int self_tbl = lua_gettop(L);
        lua_pushstring(L, "OnWorkEnd");
        lua_gettable(L, self_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self_tbl); // self
            lua_pushstring(L, enh.enhance_name.c_str());
            if (lua_pcall(L, 2, 0, 0) != 0) {
                spdlog::warn("OnWorkEnd error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // self_tbl
    }
    ending_enhance_ = false;

    // Also add to the C++ enhancement map (slot read in start_enhance)
    if (!enh.enhance_slot.empty()) enh.enhancements[enh.enhance_slot] = enh.enhance_name;

    spdlog::info("finish_enhance: entity #{} completed enhancement '{}'", entity_id(),
                 enh.enhance_name);
    enhancing_ = false;
    set_unit_state("Upgrading", false);
    enh.enhance_build_time = 0;
    work_progress_ = 0.0f;
    enh.enhance_name.clear();
}

void Unit::cancel_enhance(lua_State* L) {
    // A script that clears the orders as it hears of the end would cancel it again
    if (ending_enhance_) return;
    // Call self:OnWorkFail(enhancement_name)
    if (lua_table_ref() >= 0 && enhance_ && !enhance_->enhance_name.empty()) {
        ending_enhance_ = true;
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        int self_tbl = lua_gettop(L);
        lua_pushstring(L, "OnWorkFail");
        lua_gettable(L, self_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self_tbl);
            lua_pushstring(L, enhance_->enhance_name.c_str());
            if (lua_pcall(L, 2, 0, 0) != 0) {
                spdlog::warn("OnWorkFail error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // self_tbl
        ending_enhance_ = false;
    }

    // Clear economy drain
    if (economy_) {
        economy_->consumption_mass = 0;
        economy_->consumption_energy = 0;
        economy_->consumption_active = false;
    }

    enhancing_ = false;
    set_unit_state("Upgrading", false);
    work_progress_ = 0.0f;
    if (enhance_) {
        enhance_->enhance_build_time = 0;
        enhance_->enhance_name.clear();
    }
}

// ---------------------------------------------------------------------------
// Intel system
// ---------------------------------------------------------------------------

bool Unit::is_intel_enabled(std::string_view type) const {
    if (const auto t = find_unit_intel_type(type)) {
        return is_intel_enabled(*t);
    }
    if (!rare_lua_ || !rare_lua_->custom_intel_states) return false;
    const auto it = rare_lua_->custom_intel_states->find(std::string(type));
    return it != rare_lua_->custom_intel_states->end() && it->second.enabled;
}

f32 Unit::get_intel_radius(std::string_view type) const {
    if (const auto t = find_unit_intel_type(type)) {
        return get_intel_radius(*t);
    }
    if (!rare_lua_ || !rare_lua_->custom_intel_states) return 0.0f;
    const auto it = rare_lua_->custom_intel_states->find(std::string(type));
    return it != rare_lua_->custom_intel_states->end() ? it->second.radius : 0.0f;
}

void Unit::init_intel(std::string_view type, f32 radius) {
    // A new handle, off until EnableIntel (Moho's InitIntel)
    if (const auto t = find_unit_intel_type(type)) {
        const auto idx = static_cast<size_t>(*t);
        const u16 bit = static_cast<u16>(1u << idx);
        intel_present_mask_ |= bit;
        intel_enabled_mask_ = static_cast<u16>(intel_enabled_mask_ & ~bit);
        intel_radii_[idx] = radius;
        if (*t == UnitIntelType::Cloak) {
            set_cloaked(false);
        } else if (*t == UnitIntelType::RadarStealth) {
            set_radar_stealth(false);
        } else if (*t == UnitIntelType::SonarStealth) {
            set_sonar_stealth(false);
        }
        if (idx < kIntelSources) intel_dirty_ = true;
    } else {
        auto& custom = ensure_rare_lua().custom_intel_states;
        if (!custom) {
            custom = std::make_unique<std::unordered_map<std::string, IntelState>>();
        }
        (*custom)[std::string(type)] = IntelState{radius, false};
    }
    intel_states_cache_dirty_ = true;
}

void Unit::add_intel(std::string_view type, f32 radius) {
    if (const auto t = find_unit_intel_type(type)) {
        const auto idx = static_cast<size_t>(*t);
        const u16 bit = static_cast<u16>(1u << idx);
        if ((intel_present_mask_ & bit) != 0) return;
        intel_present_mask_ |= bit;
        intel_enabled_mask_ = static_cast<u16>(intel_enabled_mask_ & ~bit);
        intel_radii_[idx] = radius;
        if (idx < kIntelSources) intel_dirty_ = true;
    } else {
        auto& custom = ensure_rare_lua().custom_intel_states;
        if (!custom) {
            custom = std::make_unique<std::unordered_map<std::string, IntelState>>();
        }
        if (!custom->try_emplace(std::string(type), IntelState{radius, false}).second) {
            return;
        }
    }
    intel_states_cache_dirty_ = true;
}

void Unit::enable_intel(std::string_view type) {
    if (const auto t = find_unit_intel_type(type)) {
        const auto idx = static_cast<size_t>(*t);
        const u16 bit = static_cast<u16>(1u << idx);
        if ((intel_present_mask_ & bit) == 0) return;
        intel_enabled_mask_ |= bit;
        if (*t == UnitIntelType::Cloak) {
            set_cloaked(true);
        } else if (*t == UnitIntelType::RadarStealth) {
            set_radar_stealth(true);
        } else if (*t == UnitIntelType::SonarStealth) {
            set_sonar_stealth(true);
        }
        if (idx < kIntelSources) {
            intel_dirty_ = true;
            note_target_world_changed();
            note_intel_world_changed();
        }
        intel_states_cache_dirty_ = true;
        return;
    }
    if (!rare_lua_ || !rare_lua_->custom_intel_states) return;
    const auto it = rare_lua_->custom_intel_states->find(std::string(type));
    if (it == rare_lua_->custom_intel_states->end()) return;
    it->second.enabled = true;
    intel_states_cache_dirty_ = true;
}

void Unit::disable_intel(std::string_view type) {
    if (const auto t = find_unit_intel_type(type)) {
        const auto idx = static_cast<size_t>(*t);
        const u16 bit = static_cast<u16>(1u << idx);
        if ((intel_present_mask_ & bit) != 0) {
            intel_enabled_mask_ = static_cast<u16>(intel_enabled_mask_ & ~bit);
            if (idx < kIntelSources) {
                intel_dirty_ = true;
                note_target_world_changed();
                note_intel_world_changed();
            }
            intel_states_cache_dirty_ = true;
        }
        if (*t == UnitIntelType::Cloak) {
            set_cloaked(false);
        } else if (*t == UnitIntelType::RadarStealth) {
            set_radar_stealth(false);
        } else if (*t == UnitIntelType::SonarStealth) {
            set_sonar_stealth(false);
        }
        return;
    }
    if (!rare_lua_ || !rare_lua_->custom_intel_states) return;
    const auto it = rare_lua_->custom_intel_states->find(std::string(type));
    if (it != rare_lua_->custom_intel_states->end()) {
        it->second.enabled = false;
        intel_states_cache_dirty_ = true;
    }
}

bool Unit::disable_maintenance_intel() {
    static constexpr u16 kMaintenanceIntelMask = static_cast<u16>(
        ((u16{1} << kUnitIntelCount) - 1u) & ~(u16{1} << static_cast<u8>(UnitIntelType::Vision)));
    const u16 hit = static_cast<u16>(intel_enabled_mask_ & kMaintenanceIntelMask);
    if (hit == 0) return false;
    intel_enabled_mask_ = static_cast<u16>(intel_enabled_mask_ & ~hit);
    if ((hit & static_cast<u16>(1u << static_cast<u8>(UnitIntelType::Cloak))) != 0) {
        set_cloaked(false);
    }
    if ((hit & static_cast<u16>(1u << static_cast<u8>(UnitIntelType::RadarStealth))) != 0) {
        set_radar_stealth(false);
    }
    if ((hit & static_cast<u16>(1u << static_cast<u8>(UnitIntelType::SonarStealth))) != 0) {
        set_sonar_stealth(false);
    }
    if ((hit & 0xFFu) != 0) {
        intel_dirty_ = true;
        note_target_world_changed();
        note_intel_world_changed();
    }
    intel_states_cache_dirty_ = true;
    return true;
}

void Unit::set_intel_radius(std::string_view type, f32 radius) {
    if (const auto t = find_unit_intel_type(type)) {
        const auto idx = static_cast<size_t>(*t);
        const u16 bit = static_cast<u16>(1u << idx);
        intel_present_mask_ |= bit;
        intel_radii_[idx] = radius;
        if (idx < kIntelSources) {
            intel_dirty_ = true;
            note_target_world_changed();
            note_intel_world_changed();
        }
    } else {
        auto& custom = ensure_rare_lua().custom_intel_states;
        if (!custom) {
            custom = std::make_unique<std::unordered_map<std::string, IntelState>>();
        }
        (*custom)[std::string(type)].radius = radius;
    }
    intel_states_cache_dirty_ = true;
}

const std::unordered_map<std::string, IntelState>& Unit::intel_states() const {
    const auto* custom = rare_lua_ ? rare_lua_->custom_intel_states.get() : nullptr;
    if (intel_present_mask_ == 0 && (!custom || custom->empty())) {
        static const std::unordered_map<std::string, IntelState> kEmpty;
        return kEmpty;
    }
    auto& cache = ensure_rare_lua().intel_states_cache;
    if (intel_states_cache_dirty_ || !cache) {
        if (!cache) {
            cache = std::make_unique<std::unordered_map<std::string, IntelState>>();
        } else {
            cache->clear();
        }
        u16 mask = intel_present_mask_;
        while (mask != 0) {
            const auto idx = static_cast<size_t>(std::countr_zero(mask));
            const u16 bit = static_cast<u16>(1u << idx);
            cache->emplace(kUnitIntelNames[idx],
                           IntelState{intel_radii_[idx], (intel_enabled_mask_ & bit) != 0});
            mask = static_cast<u16>(mask & (mask - 1));
        }
        if (rare_lua_->custom_intel_states) {
            for (const auto& [k, v] : *rare_lua_->custom_intel_states) {
                cache->emplace(k, v);
            }
        }
        intel_states_cache_dirty_ = false;
    }
    return *cache;
}

// ---------------------------------------------------------------------------
// Transport system
// ---------------------------------------------------------------------------

TransportSlots* Unit::transport_slots() {
    if ((!transport_cold_ || !transport_cold_->transport_slots) && bone_data()) {
        const TransportLayout layout =
            structure_cold_ ? structure_cold_->transport_layout : TransportLayout{};
        ensure_transport_cold().transport_slots =
            std::make_unique<TransportSlots>(*bone_data(), layout);
    }
    return transport_cold_ ? transport_cold_->transport_slots.get() : nullptr;
}

bool Unit::transport_can_carry(const Unit& cargo) {
    if (!cargo.is_mobile() || cargo.has_category("AIR") != is_staging_platform() ||
        (cargo.has_category("COMMAND") && !has_category("CANTRANSPORTCOMMANDER"))) {
        return false;
    }
    const TransportSlots* slots = transport_slots();
    return !slots || slots->can_carry_class(cargo.transport_class());
}

bool Unit::has_transport_ai() const {
    return has_command_cap("RULEUCC_Transport") || has_category("PODSTAGINGPLATFORM") ||
           is_staging_platform();
}

bool Unit::transport_has_space_for(const Unit& cargo) {
    if (const TransportSlots* slots = transport_slots(); slots && slots->has_points())
        return slots->has_space_for(cargo.transport_class());
    return transport_capacity_ <= 0 || static_cast<i32>(cargo_ids().size()) < transport_capacity_;
}

i32 Unit::transport_attach_bone() const {
    // Moho's GetBestAttachPoint.
    const i32 bone = bone_data() ? bone_data()->find_bone("AttachPoint") : -1;
    if (bone < 0 && motion_type_ == "RULEUMT_Air") return 0;
    return bone;
}

void Unit::warp(const map::Terrain* terrain, const Vector3& at, lua_State* L) {
    run_waiting_manipulators();
    Vector3 p = at;
    if (terrain) {
        const char* layer = starting_layer(footprint().caps, has_category("EXPERIMENTAL"), *terrain,
                                           at.x, at.z, has_category("FERRYBEACON"));
        lifts_off_ = false;
        // Whatever dive a sub was in is over: it starts afresh on its layer
        if (sub_elevation_ != 0.0f || vert_motion_ != VertMotion::None) {
            sub_elevation_ = 0.0f;
            vert_motion_ = VertMotion::None;
            set_unit_state("MovingDown", false);
            set_unit_state("MovingUp", false);
            vert_event_ = VertEvent::Top;
        }
        if (std::strcmp(layer, "Sub") == 0) {
            start_submerged();
            p.y = terrain->water_elevation() + sub_elevation();
        } else {
            set_layer(layer);
            if (std::strcmp(layer, "Water") == 0) {
                p.y = terrain->water_elevation();
            } else if (std::strcmp(layer, "Air") == 0) {
                set_current_altitude(elevation_target());
                p.y = air_floor(terrain, at.x, at.z) + elevation_target();
            } else {
                p.y = terrain->get_terrain_height(at.x, at.z);
                lifts_off_ = can_fly(); // an experimental aircraft: from the ground
            }
        }
    }
    set_position(p);
    motion_pos_ = p;
    set_motion_target(p);
    note_snap(); // a jump, not drawn sliding there
    place_now();
    if (!has_motion()) {
        if (SimState* sim = sim_state()) {
            sim->update_intel(*this);
        }
    }
    // CUnitMotion::Warp advances its coords twice: no velocity is left to coast on.
    ground_speed_ = 0;
    reset_lift_ground();
    // CUnitMotion::Warp's target is where it now is, and the navigator's
    // move is aborted
    abort_move();
    // Unit::Warp then looks at the terrain type where it now is
    update_terrain_type(terrain, p, L);
}

f32 Unit::air_floor(const map::Terrain* terrain, f32 x, f32 z) const {
    if (!terrain) return 0.0f;
    return fly_in_water_ ? terrain->get_terrain_height(x, z) : terrain->get_surface_height(x, z);
}

f32 Unit::track_lift_ground(const map::Terrain* terrain, f32 look_distance, u32 tick, f32 dt,
                            bool landing) {
    lift_tick_ = tick;
    if (!terrain) {
        return 1.0f;
    }
    const Vector3 pos = pending_position();
    if (!lift_ground_set_) {
        lift_ground_ = terrain->get_surface_height(pos.x, pos.z);
        lift_ground_set_ = true;
    }
    const f32 lift_factor = air_combat_rules().lift_factor;
    const f32 look_speed = std::min(max_airspeed_ * speed_mult_ * 5.0f, look_distance);
    f32 look = 0.0f;
    bool used_prepass = false;
    if (const StepPrepass* pre = g_step_prepass;
        pre && pre->unit == this && pre->has_air_lift && pre->terrain_epoch &&
        *pre->terrain_epoch == pre->snapshot_terrain_epoch &&
        pre->air_fly_in_water == fly_in_water_ && unit_same_f32(pre->air_look_speed, look_speed) &&
        unit_same_vec3(pre->snapshot_pending_pos, pos)) {
        look = pre->air_look_height;
        used_prepass = true;
    } else {
        look = terrain->look_ahead_for_max_terrain(pos.x, pos.z, fly_in_water_, look_speed);
    }
    f32 factor = 1.0f;
    if (std::max(look - pos.y, 0.0f) > lift_factor && look_speed > 1.0f) {
        const f32 half = look_speed * 0.5f;
        const f32 near_raw =
            (used_prepass && g_step_prepass->has_air_near)
                ? g_step_prepass->air_near_height
                : terrain->look_ahead_for_max_terrain(pos.x, pos.z, fly_in_water_, half);
        const f32 near = near_raw * 1.5f;
        factor = rising_ground_slowdown(std::max(near - pos.y, 0.0f), half);
    }
    lift_ground_ = next_lift_ground(lift_ground_, look, lift_factor, dt, landing);
    return factor;
}

f32 Unit::track_lift_ground_readonly(const map::Terrain* terrain, f32 look_distance, f32 dt,
                                     bool landing, f32& out_lift_ground,
                                     bool& out_lift_ground_set) const {
    out_lift_ground = lift_ground_;
    out_lift_ground_set = lift_ground_set_;
    if (!terrain) {
        return 1.0f;
    }
    const Vector3 pos = pending_position();
    if (!out_lift_ground_set) {
        out_lift_ground = terrain->get_surface_height(pos.x, pos.z);
        out_lift_ground_set = true;
    }
    const f32 lift_factor = air_combat_rules().lift_factor;
    const f32 look_speed = std::min(max_airspeed_ * speed_mult_ * 5.0f, look_distance);
    const f32 look = terrain->look_ahead_for_max_terrain(pos.x, pos.z, fly_in_water_, look_speed);
    f32 factor = 1.0f;
    if (std::max(look - pos.y, 0.0f) > lift_factor && look_speed > 1.0f) {
        const f32 half = look_speed * 0.5f;
        const f32 near_raw = terrain->look_ahead_for_max_terrain(pos.x, pos.z, fly_in_water_, half);
        const f32 near = near_raw * 1.5f;
        factor = rising_ground_slowdown(std::max(near - pos.y, 0.0f), half);
    }
    out_lift_ground = next_lift_ground(out_lift_ground, look, lift_factor, dt, landing);
    return factor;
}

f32 Unit::lift_steer(f32 want, bool winged, const map::Terrain* terrain) const {
    if (!winged) {
        return want;
    }
    const Vector3 pos = pending_position();
    const Quaternion q = pending_orientation();
    const f32 up_y = 1.0f - 2.0f * (q.x * q.x + q.z * q.z);
    return winged_lift(want, up_y, air_combat_rules().lift_factor, elevation_target_ * 0.5f,
                       pos.y - air_floor(terrain, pos.x, pos.z));
}

void Unit::set_lift_velocity(f32 v) {
    const f32 dy = v - lift_velocity_;
    if (air_flight_ || dy != 0.0f) {
        ensure_air_flight().air_dv.y = dy;
    }
    lift_velocity_ = v;
}

BodyMass Unit::body_mass() const {
    return sim::body_mass(average_density_, size_x_, size_y_, size_z_, inertia_tensor_);
}

f32 Unit::air_turn_rate() const {
    const Quaternion q = pending_orientation();
    return quat_rotate(q, body_spin(q, air_spin_, body_mass().inv_inertia)).y;
}

void Unit::set_air_turn_rate(f32 rate) {
    air_spin_ = momentum_of(pending_orientation(), {0.0f, rate, 0.0f}, body_mass().inv_inertia);
}

f32 Unit::transport_load_factor(const EntityRegistry& registry) const {
    const f32 own = load_metric();
    // FAF's patched exe has CalcTransportLoadFactor answer 1: a loaded
    // transport flies as an empty one (FA-Binary-Patches
    // hooks/RemoveTransportLoadFactor.cpp)
    if (registry.faf_exe() || !transport_cold_ || transport_cold_->cargo_ids.empty() ||
        own <= 0.0f) {
        return 1.0f;
    }
    f32 carried = 0.0f;
    for (const EntityId id : transport_cold_->cargo_ids) {
        const Entity* e = registry.find(id);
        if (e && e->is_unit()) {
            carried += static_cast<const Unit*>(e)->load_metric();
        }
    }
    return (carried + own) / own;
}

void Unit::hang_from(const Unit& transport) {
    const TransportSlots* slots = transport.built_transport_slots();
    const TransportSlots::Slot* slot = slots ? slots->slot_of(entity_id()) : nullptr;
    if (const auto& cargo = transport.cargo_ids();
        !slot && std::find(cargo.begin(), cargo.end(), entity_id()) != cargo.end()) {
        // A transport without attach points, which Moho never loads.
        set_position(transport.pending_position());
        return;
    }
    // Stored: Moho's TransportAddToStorage.
    const i32 own_bone = slot ? slot->unit_bone : -1;
    const i32 held_by = slot ? slot->bone : -1;
    const BonePose at =
        attached_moho(unit_bone_local_transform(*this, own_bone),
                      compose_moho(BonePose{}, transport.bone_world_transform(held_by)));
    set_position(at.position);
    set_orientation(at.rotation);
}

void Unit::release_stale_slots(const EntityRegistry& registry) {
    if (!transport_cold_ || !transport_cold_->transport_slots) return;
    auto& tc = *transport_cold_;
    std::vector<EntityId> stale;
    for (const TransportSlots::Slot& slot : tc.transport_slots->slots()) {
        const Entity* e = registry.find(slot.unit_id);
        const auto* u =
            e && !e->destroyed() && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
        const bool aboard =
            u && u->transport_id() == entity_id() &&
            std::find(tc.cargo_ids.begin(), tc.cargo_ids.end(), slot.unit_id) != tc.cargo_ids.end();
        // A unit given a slot for the pickup keeps it while it still comes (M206m).
        const bool coming = u && !u->is_dying() &&
                            ((u->calls_transport(entity_id()) &&
                              std::find(tc.pickup_ids.begin(), tc.pickup_ids.end(), slot.unit_id) !=
                                  tc.pickup_ids.end()) ||
                             u->docks_at(entity_id())); // an aircraft on its way to dock (M206r)
        if (!aboard && !coming) stale.push_back(slot.unit_id);
    }
    for (const EntityId id : stale) {
        tc.transport_slots->release(id);
    }
}

void Unit::remove_cargo(EntityId id) {
    if (!transport_cold_) return;
    auto& c = transport_cold_->cargo_ids;
    c.erase(std::remove(c.begin(), c.end(), id), c.end());
}

void Unit::attach_to_transport(Unit* transport, EntityRegistry& registry,
                               lua_State* L) {
    // A free slot of the unit's class (M206l); a transport without attach
    // points counts its Class1Capacity instead. Scripts hear the bone.
    std::string bone_name = "Attachpoint";
    if (TransportSlots* slots = transport->transport_slots(); slots && slots->has_points()) {
        const std::optional<i32> bone =
            slots->assign(entity_id(), transport_class_, transport_attach_bone());
        if (!bone) {
            spdlog::warn("Transport #{} has no free slot for #{} (class {})",
                         transport->entity_id(), entity_id(), transport_class_);
            return;
        }
        bone_name = transport->bone_data()->bones[static_cast<size_t>(*bone)].name;
    } else if (!transport->transport_has_space_for(*this)) {
        spdlog::warn("Transport #{} is full (capacity {}), cannot attach #{}",
                     transport->entity_id(), transport->transport_capacity(),
                     entity_id());
        return;
    }

    set_transport_id(transport->entity_id());
    transport->add_cargo(entity_id());
    set_unit_state("Attached", true);
    if (!notify_attached(L)) {
        return;
    }
    abort_move();
    ground_speed_ = 0; // aboard, it no longer drives
    // Boarding pops the unit onto its bone; the renderer jumps it.
    hang_from(*transport);
    note_snap();

    spdlog::debug("Transport: entity #{} loaded onto transport #{}", entity_id(),
                  transport->entity_id());

    // Lua callback: transport:OnTransportAttach(bone, cargo)
    // FA Lua chains to cargo:OnAttachedToTransport internally
    if (transport->lua_table_ref() >= 0 && lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, transport->lua_table_ref());
        int transport_tbl = lua_gettop(L);
        lua_pushstring(L, "OnTransportAttach");
        lua_gettable(L, transport_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, transport_tbl); // self (transport)
            lua_pushstring(L, bone_name.c_str());
            lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref()); // cargo
            if (lua_pcall(L, 3, 0, 0) != 0) {
                spdlog::warn("OnTransportAttach error: {}",
                             lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1); // non-function
        }
        lua_pop(L, 1); // transport_tbl
    }
}

bool Unit::notify_attached(lua_State* L) {
    if (!is_mobile()) {
        return true;
    }
    raise_motion_horz(MotionHorz::Stopped, L);
    if (!in_registry()) {
        return false;
    }
    set_vert_event("Bottom", L);
    return in_registry();
}

bool Unit::take_holder_layer(SimContext& ctx) {
    if (!is_mobile() || is_being_built()) {
        return true;
    }
    const EntityId holder_id = transport_id_ ? transport_id_ : parent_entity_id();
    const Entity* e = holder_id ? ctx.registry.find(holder_id) : nullptr;
    if (!e || e->destroyed() || !e->is_unit()) {
        return true;
    }
    const auto& holder = static_cast<const Unit&>(*e);
    const EntityId focus = holder.focus_id() ? holder.focus_id() : holder.focus_entity_id();
    if (focus == entity_id() || holder.layer_ == layer_) {
        return true;
    }
    set_layer_with_callback(holder.layer(), ctx.L);
    return in_registry();
}

bool Unit::footprint_fits(const map::PathfindingGrid& grid) const {
    const f32 half_x = std::max(footprint_size_x(), 1.0f) * 0.5f;
    const f32 half_z = std::max(footprint_size_z(), 1.0f) * 0.5f;
    constexpr f32 kInside = 0.01f; // the footprint's own edge cells only
    u32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
    grid.world_to_grid(position().x - half_x + kInside, position().z - half_z + kInside, x0, z0);
    grid.world_to_grid(position().x + half_x - kInside, position().z + half_z - kInside, x1, z1);
    const bool amphibious = is_amphibious() || is_hover();
    for (u32 gz = z0; gz <= z1; ++gz)
        for (u32 gx = x0; gx <= x1; ++gx)
            if (!grid.is_passable_for(gx, gz, "Land", naval_draft_, amphibious)) return false;
    return true;
}

void Unit::detach_cargo(std::vector<EntityId> ids, EntityRegistry& registry, lua_State* L,
                        const map::Terrain* terrain, bool heard, bool skip_ballistic, bool queued) {
    // Taken off the cargo list first (safety against modification during
    // Lua callbacks), in cargo order.
    std::vector<EntityId> snapshot;
    if (transport_cold_) {
        std::erase_if(transport_cold_->cargo_ids, [&](EntityId id) {
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) return false;
            snapshot.push_back(id);
            return true;
        });
    }

    const bool staging = is_staging_platform();
    for (EntityId cargo_id : snapshot) {
        auto* cargo_entity = registry.find(cargo_id);
        if (!cargo_entity || (cargo_entity->destroyed() && !queued) || !cargo_entity->is_unit()) {
            continue;
        }
        auto* cargo = static_cast<Unit*>(cargo_entity);

        cargo->set_transport_id(EntityId());
        cargo->set_unit_state("Attached", false);
        // It leaves from where it hangs, its slot given up (M206l); a transport without slots
        // drops it at its origin.
        std::string bone_name = "Attachpoint";
        TransportSlots* slots = transport_cold_ ? transport_cold_->transport_slots.get() : nullptr;
        const TransportSlots::Slot* slot = slots ? slots->slot_of(cargo_id) : nullptr;
        if (slot) {
            bone_name = bone_data()->bones[static_cast<size_t>(slot->bone)].name;
            slots->release(cargo_id);
        } else {
            cargo->set_position(pending_position());
        }
        const bool falls = terrain && !skip_ballistic && cargo->has_motion() && !cargo->can_fly();
        if (falls) {
            cargo->let_go(orientation(), false, terrain, L);
        } else {
            // CUnitMotion::NotifyDetached
            if (!skip_ballistic && cargo->is_mobile() && cargo->layer() != "Air") {
                cargo->set_layer_with_callback("Air", L);
                if (!cargo->in_registry()) {
                    continue;
                }
            }
            cargo->set_orientation(
                euler_to_quat(quat_yaw(cargo->pending_orientation()), 0.0f, 0.0f));
            if (staging && cargo->is_air_unit()) {
                // An aircraft leaving a staging platform stays where it sat, and
                // flies from there (M206r; Moho resets only its height hold).
                cargo->fly_on_from_here(terrain);
            } else if (terrain) {
                cargo->stand_on_ground(terrain, cargo->pending_position(),
                                       cargo->pending_orientation());
            }
            cargo->note_snap();
        }

        spdlog::debug("Transport: entity #{} unloaded from transport #{}", cargo_id, entity_id());

        // Lua callback: transport:OnTransportDetach(bone, cargo)
        // FA Lua chains to cargo:OnDetachedFromTransport internally
        if (heard && lua_table_ref() >= 0 && cargo->lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
            int transport_tbl = lua_gettop(L);
            lua_pushstring(L, "OnTransportDetach");
            lua_gettable(L, transport_tbl);
            if (lua_isfunction(L, -1)) {
                lua_pushvalue(L, transport_tbl); // self (transport)
                lua_pushstring(L, bone_name.c_str());
                lua_rawgeti(L, LUA_REGISTRYINDEX, cargo->lua_table_ref());
                if (lua_pcall(L, 3, 0, 0) != 0) {
                    spdlog::warn("OnTransportDetach error: {}",
                                 lua_tostring(L, -1));
                    lua_pop(L, 1);
                }
            } else {
                lua_pop(L, 1); // non-function
            }
            lua_pop(L, 1); // transport_tbl
        }
        if (falls && heard) {
            cargo->stop_motion(false); // TransportDetachUnit ends with its navigator's AbortMove
        }
    }
}

namespace {

const char* motion_horz_name(Unit::MotionHorz motion) {
    switch (motion) {
    case Unit::MotionHorz::Stopped: return "Stopped";
    case Unit::MotionHorz::Cruise: return "Cruise";
    case Unit::MotionHorz::TopSpeed: return "TopSpeed";
    case Unit::MotionHorz::Stopping: return "Stopping";
    }
    return "Stopped";
}

} // namespace

/// Moho reports a unit's horizontal motion as it starts, reaches top speed,
/// slows and stops. Retail's Unit script plays move sounds and effects on it
/// and passes it to every weapon (FiringRandomnessWhileMoving, packing to
/// move).
void Unit::update_motion_horz(lua_State* L, bool crossing, const Vector3& from) {
    MotionHorz next = MotionHorz::Stopped;
    if (can_fly() && (immobile_ || is_stunned())) {
        raise_motion_horz(next, L);
        return;
    }
    if (is_air_unit()) {
        // CalcMoveAir: the planar speed of the unit's last step against its top speed.
        const f32 ground =
            std::sqrt(tick_velocity_.x * tick_velocity_.x + tick_velocity_.z * tick_velocity_.z);
        const EntityRegistry* reg = registry();
        f32 top = max_airspeed_ * speed_mult_ / (reg ? transport_load_factor(*reg) : 1.0f);
        if (!command_queue_.empty() && command_queue_.front().speed_cap > 0.0f) {
            top = std::min(top, command_queue_.front().speed_cap);
        }
        const AirFlightCold* af = air_flight_.get();
        if (af && af->horz_far) {
            next = ground > top * 0.080000006f ? MotionHorz::TopSpeed : MotionHorz::Cruise;
        } else if (!(af && af->horz_combat)) {
            next = top * 0x1.47ae16p-8f > ground ? MotionHorz::Stopped : MotionHorz::Stopping;
        } else {
            next = MotionHorz::Cruise;
        }
    } else if (common_move_ != CommonMove::None) {
        next = common_motion_horz(from);
    } else {
        // From its speed: at rest, braking to a halt, at full speed, or on
        // the way up to it.
        const f32 speed = std::abs(ground_speed_);
        // A turn in place is a move (Moho's ProcessCommonMotionState): it
        // starts as Cruise, goes on as Stopping, and ends Stopped.
        if (speed <= 1e-3f && turned_in_place_)
            next = motion_horz_ == MotionHorz::Stopped ? MotionHorz::Cruise : MotionHorz::Stopping;
        else if (speed <= 1e-3f) next = MotionHorz::Stopped;
        else if (target_speed_ <= 1e-3f) next = MotionHorz::Stopping;
        else if (speed >= 0.99f * top_speed_) next = MotionHorz::TopSpeed;
        else next = MotionHorz::Cruise;
        // TransitionBetweenLayers fails Moho's CalcMoveCommon: ProcessCommonMotionState(false)
        if (crossing) {
            next = MotionHorz::Stopped;
        }
    }
    raise_motion_horz(next, L);
}

void Unit::raise_motion_horz(MotionHorz next, lua_State* L) {
    if (next == motion_horz_) return;
    const MotionHorz old = motion_horz_;
    motion_horz_ = next;

    if (L && lua_table_ref() >= 0) {
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        const int self = lua_gettop(L);
        lua_pushstring(L, "OnMotionHorzEventChange");
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            lua_pushstring(L, motion_horz_name(next));
            lua_pushstring(L, motion_horz_name(old));
            if (lua_pcall(L, 3, 0, 0) != 0) {
                const char* err = lua_tostring(L, -1);
                const std::string message =
                    "OnMotionHorzEventChange error: " + std::string(err ? err : "(unknown)");
                spdlog::warn("{}", message);
                if (test_status::count_lua_failures()) {
                    test_status::record_failure(message);
                }
            }
        }
        lua_settop(L, top);
    }
    if (motion_horz_ == MotionHorz::Stopped && in_registry()) {
        if (SimState* sim = sim_state()) {
            sim->update_intel(*this);
        }
    }
}

Unit::MotionHorz Unit::common_motion_horz(const Vector3& at) const {
    if (common_move_ == CommonMove::Stood) {
        return MotionHorz::Stopped;
    }
    const Vector3& v = motion_velocity_;
    if (std::sqrt((v.z * v.z + v.y * v.y) + v.x * v.x) > nav_speed() * 0.080000006f) {
        return MotionHorz::TopSpeed;
    }
    const f32 dx = motion_target_.x - at.x;
    const f32 dz = motion_target_.z - at.z;
    const bool near = effective_speed() > std::sqrt(dx * dx + dz * dz) ||
                      (!immobile_ && !is_stunned() && navigator_.motion_node_stops());
    if (motion_horz_ != MotionHorz::Stopped && near) {
        return MotionHorz::Stopping;
    }
    return MotionHorz::Cruise;
}

namespace {

const char* motion_turn_name(Unit::MotionTurn turn) {
    switch (turn) {
    case Unit::MotionTurn::Straight: return "Straight";
    case Unit::MotionTurn::Turn: return "Turn";
    case Unit::MotionTurn::SharpTurn: return "SharpTurn";
    }
    return "Straight";
}

} // namespace

void Unit::update_motion_turn(lua_State* L) {
    const MotionTurn next = drove_ ? motion_turn_next_ : MotionTurn::Straight;
    if (next == motion_turn_) return;
    const MotionTurn old = motion_turn_;
    motion_turn_ = next;
    if (!L || lua_table_ref() < 0) return;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, "OnMotionTurnEventChange");
    lua_gettable(L, self);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        lua_pushstring(L, motion_turn_name(next));
        lua_pushstring(L, motion_turn_name(old));
        if (lua_pcall(L, 3, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                "OnMotionTurnEventChange error: " + std::string(err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
    }
    lua_settop(L, top);
}

f32 Unit::separation_radius() const {
    const CollisionShape& s = collision_shape();
    switch (s.type) {
    case CollisionShapeType::BOX: return std::max(s.sx, s.sz);
    case CollisionShapeType::SPHERE: return s.sx;
    case CollisionShapeType::NONE: break;
    }
    return 0;
}

void Unit::add_impulse(const Vector3& impulse, bool moving) {
    if (is_dying() || is_being_built_ || is_air_unit()) return;
    if (moving) in_state_transition_ = true;
    motion_velocity_ = {impulse.x + motion_velocity_.x * 0.5f,
                        impulse.y + motion_velocity_.y * 0.5f,
                        impulse.z + motion_velocity_.z * 0.5f};
    motion_accel_ = {impulse.x + motion_accel_.x * 0.5f, impulse.y + motion_accel_.y * 0.5f,
                     impulse.z + motion_accel_.z * 0.5f};
    // mFormationTopSpeed * 0.2, against a tick's step, as the binary compares them.
    const f32 most = nav_speed() * 0.2f;
    const Vector3& v = motion_velocity_;
    const f32 speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (speed > most && speed > 0) {
        const f32 scale = most / speed;
        motion_velocity_ = {v.x * scale, v.y * scale, v.z * scale};
        motion_accel_ = motion_velocity_;
    }
    surface_collision_ = true;
    pushed_ = true;
}

bool Unit::coast_moho(const map::Terrain* terrain) {
    target_speed_ = 0;
    motion_accel_ = {};
    if (parent_entity_id() || !has_motion()) {
        ground_speed_ = 0;
        motion_velocity_ = {};
        return false;
    }
    Vector3 v = motion_velocity_;
    if (v.x * v.x + v.y * v.y + v.z * v.z < 0.000001f && !turned_in_place_) {
        motion_velocity_ = {};
        motion_pos_ = pending_position();
        ground_speed_ = 0;
        // Still, it is snapped to the ground only when its motion asks (CalcMoveLand:
        // mProcessSurfaceCollision, set as it is made and as it is pushed).
        if (surface_collision_ && terrain && !is_hover() && snaps_to_ground()) {
            stand_on_ground(terrain, pending_position(), pending_orientation(), false);
        }
        return false;
    }
    if (terrain && !is_hover()) {
        if (const StepPrepass* pre = g_step_prepass;
            pre && pre->unit == this && pre->has_coast_moho && pre->terrain_epoch &&
            *pre->terrain_epoch == pre->snapshot_terrain_epoch && !turned_in_place_ &&
            !in_teleport_state() && pre->snapshot_snaps_to_ground == snaps_to_ground() &&
            unit_same_f32(pre->coast_accel_mult, accel_mult_) &&
            pre->coast_platform == active_raised_platform_id() &&
            unit_same_vec3(pre->snapshot_motion_vel, v) &&
            unit_same_vec3(pre->snapshot_pending_pos, pending_position()) &&
            unit_same_quat(pre->snapshot_pending_ori, pending_orientation())) {
            motion_velocity_ = pre->coast_next_vel;
            motion_pos_ = pre->coast_next_motion_pos;
            ground_speed_ = pre->coast_next_ground_speed;
            set_position(pre->coast_next_pos);
            set_orientation(pre->coast_next_ori);
            return true;
        }
    }
    v = braked(v);
    motion_velocity_ = v;
    Vector3 p = pending_position();
    p.x += v.x;
    p.z += v.z;
    motion_pos_ = {p.x, p.y + v.y, p.z}; // where it coasted to, before the ground snap
    const f32 heading = quat_yaw(pending_orientation());
    ground_speed_ = (v.x * osc::dmath::sin(heading) + v.z * osc::dmath::cos(heading)) * 10.0f;
    if (terrain && !is_hover() && in_teleport_state() && !surface_collision_) {
        set_position(motion_pos_);
    } else if (terrain && !is_hover()) {
        stand_on_ground(terrain, p, pending_orientation(), false);
    } else {
        set_position(p);
    }
    return true;
}

Vector3 Unit::braked(const Vector3& v) const {
    const f32 rate = drive_.max_brake > 0 ? drive_.max_brake : drive_.max_accel;
    const f32 brake = rate * accel_mult_ * 0.0099999998f;
    // Its velocity damped to 0.8, and braked against by up to its brake.
    Vector3 against{-v.x, -v.y, -v.z};
    const f32 len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (len > brake && len > 0) {
        const f32 scale = brake / len;
        against = {against.x * scale, against.y * scale, against.z * scale};
    }
    return {against.x + v.x * 0.80000001f, against.y + v.y * 0.80000001f,
            against.z + v.z * 0.80000001f};
}

bool Unit::brake_in_place(bool moho) {
    target_speed_ = 0;
    motion_accel_ = {};
    const Vector3& v = motion_velocity_;
    if (!moho || parent_entity_id() || !has_motion() ||
        (v.x * v.x + v.y * v.y + v.z * v.z < 0.000001f && !turned_in_place_)) {
        motion_velocity_ = {};
        motion_pos_ = pending_position();
        ground_speed_ = 0;
        return turned_in_place_;
    }
    motion_velocity_ = braked(v);
    const Vector3& p = pending_position();
    motion_pos_ = {p.x + motion_velocity_.x, p.y + motion_velocity_.y, p.z + motion_velocity_.z};
    const f32 heading = quat_yaw(pending_orientation());
    ground_speed_ = (motion_velocity_.x * osc::dmath::sin(heading) +
                     motion_velocity_.z * osc::dmath::cos(heading)) *
                    10.0f;
    return true;
}

void Unit::set_motion_target(const Vector3& p) {
    const SimState* sim = navigator_.sim_state();
    motion_target_ = sim ? sim->keep_motion_target(p, army()) : p;
}

void Unit::stop_motion(bool through) {
    const Vector3& p = position();
    const Vector3& v = motion_velocity_;
    const f32 len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (!through || len == 0.0f) {
        motion_target_ = p;
        return;
    }
    const f32 ahead = 100.0f / len;
    motion_target_ = {p.x + v.x * ahead, p.y + v.y * ahead, p.z + v.z * ahead};
}

bool Unit::coast(f64 dt, const map::Terrain* terrain) {
    target_speed_ = 0;
    if (ground_speed_ == 0) {
        return false;
    }
    if (parent_entity_id()) {
        ground_speed_ = 0;
        return false;
    }
    const f32 step = static_cast<f32>(dt);
    // Moho's CUnitMotion::CalcMoveCommon with no spline node (faf-re): under
    // 0.001 a tick it stops; else its velocity is damped to 0.8 and braked by
    // up to MaxBrake (MaxAcceleration if none), which leaves a slow one going
    // back a fifth of its speed. Retail's Striker after a move: 2.04, 1.29,
    // 0.69, 0.21, then still. A unit made without its blueprint's physics
    // stops at once.
    const f32 old_speed = ground_speed_;
    if (std::abs(old_speed) * step < 0.001f) {
        ground_speed_ = 0;
        return false;
    }
    const f32 rate = drive_.max_brake > 0 ? drive_.max_brake : drive_.max_accel;
    const f32 brake = rate > 0 ? rate * accel_mult_ * step : std::abs(old_speed);
    const f32 braked = std::min(std::abs(old_speed), brake);
    ground_speed_ = 0.8f * old_speed - (old_speed > 0 ? braked : -braked);
    // Along the way it was going (last tick's velocity), as Moho brakes the
    // velocity vector: its hull may turn under it now, to its weapons' work
    // (face_weapons_work), and braking along the hull curved the stop.
    Vector3 p = pending_position();
    const f32 travel = std::sqrt(velocity_.x * velocity_.x + velocity_.z * velocity_.z);
    if (travel > 1e-4f) {
        // Signed against the way it was going: backward once braked past still.
        const f32 along = ground_speed_ * (old_speed > 0 ? 1.0f : -1.0f) * step / travel;
        p.x += velocity_.x * along;
        p.z += velocity_.z * along;
    } else {
        const f32 heading = quat_yaw(pending_orientation());
        p.x += osc::dmath::sin(heading) * ground_speed_ * step;
        p.z += osc::dmath::cos(heading) * ground_speed_ * step;
    }
    if (terrain) {
        stand_on_ground(terrain, p, pending_orientation());
    } else {
        set_position(p);
    }
    return true;
}

namespace {

Vector3 normalized(const Vector3& v) {
    const f32 length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (length <= 0.0f) {
        return {};
    }
    const f32 inv = 1.0f / length;
    return {v.x * inv, v.y * inv, v.z * inv};
}

Quaternion quat_normalized(const Quaternion& q) {
    const f32 length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (length <= 0.0f) {
        return q;
    }
    const f32 inv = 1.0f / length;
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

} // namespace

// Moho's COORDS_Tilt and BuildTiltShortestArcDelta (faf-re Entity.cpp,
// QuaternionMath.cpp). Its up is read off as the rotation matrix's middle
// column, which stays near unit length when `q` is a little off it, so a
// turn carries that error along. Rotating (0, 1, 0) by `q` would scale up by
// |q|^2 and the turn as much again: a unit tilted each tick as it is jostled
// had its error cubed each time: |q| passed 10^4 in a crowd within 1,500.
Quaternion tilt_to(const Quaternion& q, const Vector3& normal) {
    const Vector3 n = normalized(normal);
    if (n.x == 0.0f && n.y == 0.0f && n.z == 0.0f) {
        return q;
    }
    const Vector3 up{2.0f * (q.y * q.x - q.w * q.z), 1.0f - 2.0f * (q.z * q.z + q.x * q.x),
                     2.0f * (q.z * q.y + q.w * q.x)};
    const Vector3 h = normalized({up.x + n.x, up.y + n.y, up.z + n.z});
    Quaternion delta;
    // The dot summed (z, x) then y (BuildTiltShortestArcDelta, 0x0050CBC4).
    delta.w = (up.z * h.z + up.x * h.x) + up.y * h.y;
    if (delta.w == 0.0f) {
        // Exactly upside down: no half-way vector, so a half turn about an
        // axis square to up, away from its shorter lane of x and y (in
        // double, as the binary's x87 code).
        if (std::abs(up.x) < std::abs(up.y)) {
            const f64 inv = 1.0 / std::sqrt(f64{up.y} * up.y + f64{up.z} * up.z);
            delta.x = 0.0f;
            delta.y = static_cast<f32>(inv * up.z);
            delta.z = static_cast<f32>(-inv * up.y);
        } else {
            const f64 inv = 1.0 / std::sqrt(f64{up.x} * up.x + f64{up.z} * up.z);
            delta.y = 0.0f;
            delta.x = static_cast<f32>(-inv * up.z);
            delta.z = static_cast<f32>(inv * up.x);
        }
    } else {
        delta.x = up.y * h.z - up.z * h.y;
        delta.y = up.z * h.x - up.x * h.z;
        delta.z = up.x * h.y - up.y * h.x;
    }
    // delta * q, grouped as COORDS_Tilt inlines it (0x0050B8DA).
    const Quaternion& d = delta;
    return {((q.z * d.y + q.x * d.w) + q.w * d.x) - q.y * d.z,
            ((q.w * d.y + q.x * d.z) + q.y * d.w) - q.z * d.x,
            ((q.w * d.z + q.z * d.w) + q.y * d.x) - q.x * d.y,
            ((q.w * d.w - q.x * d.x) - q.y * d.y) - q.z * d.z};
}

// Moho's CUnitMotion::SnapToGround (from CalcMoveHover and CalcMoveLand).
Unit::GroundStance Unit::ground_stance(const map::Terrain* terrain, f32 x, f32 z,
                                       const Quaternion& facing, bool normalize) const {
    if (!terrain) {
        return {pending_position().y, facing};
    }
    if (const StepPrepass* pre = g_step_prepass;
        pre && pre->unit == this && pre->has_ground_stance && pre->terrain_epoch &&
        *pre->terrain_epoch == pre->snapshot_terrain_epoch &&
        pre->ground_stance_normalize == normalize &&
        pre->snapshot_snaps_to_ground == snaps_to_ground() &&
        pre->ground_stance_platform == active_raised_platform_id() &&
        unit_same_f32(pre->snapshot_pending_pos.x, x) &&
        unit_same_f32(pre->snapshot_pending_pos.z, z) &&
        unit_same_quat(pre->snapshot_pending_ori, facing)) {
        return pre->ground_stance_result;
    }
    if (!snaps_to_ground()) {
        const Unit* platform = raised_platform();
        const f32 ground =
            walks_seabed() ? terrain->get_terrain_height(x, z) : terrain->get_surface_height(x, z);
        return {platform ? ground + platform->raised_platform_height(x, z) : ground, facing};
    }
    return snap_stance(terrain, x, z, facing, normalize);
}

Unit::GroundStance Unit::snap_stance(const map::Terrain* terrain, f32 x, f32 z,
                                     const Quaternion& facing, bool normalize) const {
    const Unit* platform = raised_platform();
    const bool hover = is_hover();
    // Moho's MultQuadVec: QuatToMatrix's rows (products pre-doubled), each dotted with the
    // offset from zero up, x then y then z.
    const f32 x2 = facing.x * 2.0f, y2 = facing.y * 2.0f, z2 = facing.z * 2.0f;
    const f32 wx = facing.w * x2, wy = facing.w * y2, wz = facing.w * z2;
    const f32 xx = facing.x * x2, xy = facing.x * y2, xz = facing.x * z2;
    const f32 yy = facing.y * y2, yz = facing.y * z2, zz = facing.z * z2;
    const f32 rows[3][3] = {{1.0f - (zz + yy), xy - wz, xz + wy},
                            {xy + wz, 1.0f - (zz + xx), yz - wx},
                            {xz - wy, yz + wx, 1.0f - (yy + xx)}};
    const auto mult_quad_vec = [&](f32 dx, f32 dz) {
        Vector3 out;
        f32* lanes[3] = {&out.x, &out.y, &out.z};
        const f32 in[3] = {dx, 0.0f, dz};
        for (int r = 0; r < 3; ++r) {
            f32 acc = 0.0f;
            for (int c = 0; c < 3; ++c) acc = in[c] * rows[r][c] + acc;
            *lanes[r] = acc;
        }
        return out;
    };
    const auto corner = [&](f32 dx, f32 dz) {
        const Vector3 d = mult_quad_vec(dx, dz);
        Vector3 c{x + d.x, terrain->get_terrain_height(x + d.x, z + d.z), z + d.z};
        if (hover && terrain->has_water()) {
            c.y = std::max(c.y, terrain->water_elevation());
        }
        if (platform) {
            c.y += platform->raised_platform_height(c.x, c.z);
        }
        return c;
    };
    const f32 hx = size_x_ * 0.5f;
    const f32 hz = size_z_ * 0.5f;
    const Vector3 fr = corner(hx, hz);
    const Vector3 fl = corner(-hx, hz);
    const Vector3 bl = corner(-hx, -hz);
    const Vector3 br = corner(hx, -hz);
    f32 y = (br.y + bl.y + fl.y + fr.y) * 0.25f;
    if (stand_upright_ || sink_lower_) {
        const f32 centre = terrain->get_terrain_height(x, z);
        const f32 lo = std::min({fr.y, fl.y, bl.y, br.y, centre});
        const f32 hi = std::max({fr.y, fl.y, bl.y, br.y, centre});
        y -= (hi - lo) * 0.25f;
    }
    const Vector3 d0{br.x - fl.x, br.y - fl.y, br.z - fl.z};
    const Vector3 d1{bl.x - fr.x, bl.y - fr.y, bl.z - fr.z};
    Vector3 normal = stand_upright_ ? Vector3{0.0f, 1.0f, 0.0f}
                                    : Vector3{d0.y * d1.z - d0.z * d1.y, d0.z * d1.x - d0.x * d1.z,
                                              d0.x * d1.y - d0.y * d1.x};
    if (hover) {
        y += elevation_;
        // The tilt is added to the normal first, the wobble to that sum (SnapToGround,
        // 0x006C1C15).
        if (motion_fx_) {
            normal.x = (motion_fx_->hover_tilt.x + normal.x) + motion_fx_->wobble_offset.x;
            normal.y = (motion_fx_->hover_tilt.y + normal.y) + motion_fx_->wobble_offset.y;
            normal.z = (motion_fx_->hover_tilt.z + normal.z) + motion_fx_->wobble_offset.z;
        }
    }
    // Moho's MoveTo normalizes the orientation SnapToGround tilted (faf-re CUnitMotion.cpp).
    const Quaternion tilted = tilt_to(facing, normal);
    return {y, normalize ? quat_normalized(tilted) : tilted};
}

namespace {

// Moho's VecLimitLengthTo.
void limit_length(Vector3& v, f32 max_length) {
    const f32 length_sq = v.x * v.x + v.y * v.y + v.z * v.z;
    if (max_length * max_length >= length_sq) {
        return;
    }
    const f32 scale = max_length / std::sqrt(length_sq);
    v.x *= scale;
    v.y *= scale;
    v.z *= scale;
}

} // namespace

void Unit::tick_hover(const map::Terrain* terrain, u32 tick, SimRandom& random, bool moho,
                      bool surface_collision) {
    if (!is_hover() || can_fly() || is_being_built_ || immobile_ || is_stunned() ||
        parent_entity_id()) {
        return;
    }
    const Vector3& accel = motion_accel_;

    const HoverPhysics& h = hover_physics_;
    auto& fx = ensure_motion_fx();
    const f32 bank = h.max_acceleration > 0 ? h.banking_slope / h.max_acceleration : 0.0f;
    fx.hover_tilt.x = fx.hover_tilt.x * 0.8f + accel.x * 10.0f * bank * 0.2f;
    fx.hover_tilt.y = fx.hover_tilt.y * 0.8f;
    fx.hover_tilt.z = fx.hover_tilt.z * 0.8f + accel.z * 10.0f * bank * 0.2f;

    if (tick % 5 == 0) {
        fx.wobble_target.x = random.range(-h.wobble_factor, h.wobble_factor);
        fx.wobble_target.z = random.range(-h.wobble_factor, h.wobble_factor);
    }
    Vector3 push{fx.wobble_target.x - fx.wobble_offset.x, fx.wobble_target.y - fx.wobble_offset.y,
                 fx.wobble_target.z - fx.wobble_offset.z};
    limit_length(push, h.wobble_speed * 0.1f);
    fx.wobble_velocity.x += push.x;
    fx.wobble_velocity.y += push.y;
    fx.wobble_velocity.z += push.z;
    limit_length(fx.wobble_velocity, h.wobble_speed);
    fx.wobble_offset.x = fx.wobble_offset.x * 0.98f + fx.wobble_velocity.x;
    fx.wobble_offset.y = fx.wobble_offset.y * 0.98f + fx.wobble_velocity.y;
    fx.wobble_offset.z = fx.wobble_offset.z * 0.98f + fx.wobble_velocity.z;

    if (terrain && (!in_teleport_state() || surface_collision)) {
        // With Moho pathing the tilt is left for MoveTo to normalize, once, after it.
        stand_on_ground(terrain, pending_position(), pending_orientation(), !moho);
    }
    surface_collision_ = false;
    if (moho) normalize_pending_orientation();
}

void Unit::stand_on_ground(const map::Terrain* terrain, Vector3 at, const Quaternion& facing,
                           bool normalize) {
    const GroundStance stance = ground_stance(terrain, at.x, at.z, facing, normalize);
    at.y = stance.y;
    set_position(at);
    set_orientation(stance.orientation);
}

bool Unit::left_raised_platform() const {
    const EntityRegistry* registry = this->registry();
    if (!registry || !structure_cold_ || structure_cold_->raised_platform_id) {
        return false;
    }
    const Entity* e = registry->find(structure_cold_->last_raised_platform_id);
    return e && !e->destroyed();
}

const Unit* Unit::raised_platform() const {
    const EntityRegistry* registry = this->registry();
    if (!registry || !structure_cold_ || !structure_cold_->raised_platform_id) {
        return nullptr;
    }
    const Entity* e = registry->find(structure_cold_->raised_platform_id);
    return e && e->is_unit() && !e->destroyed() ? static_cast<const Unit*>(e) : nullptr;
}

EntityId Unit::active_raised_platform_id() const {
    const Unit* rp = raised_platform();
    return (rp && !rp->is_dying()) ? rp->entity_id() : EntityId{};
}

bool Unit::keeps_raised_platform(bool meets, bool crossed, const Vector3& from) const {
    if (on_water_path()) {
        return true;
    }
    if (snaps_to_ground() && (crossed || immobile_ || is_stunned())) {
        return true;
    }
    if (snaps_to_ground() && common_move_ != CommonMove::None) {
        return !meets &&
               (common_move_ == CommonMove::Stood || (!is_hover() && in_teleport_state()));
    }
    return !meets && pending_position().x == from.x && pending_position().z == from.z;
}

void Unit::find_raised_platform() {
    if (!structure_cold_) {
        return;
    }
    structure_cold_->last_raised_platform_id = structure_cold_->raised_platform_id;
    structure_cold_->raised_platform_id = EntityId();
    if (structure_cold_->raised_platform_candidates.empty()) {
        return;
    }
    const EntityRegistry* registry = this->registry();
    if (!registry) {
        return;
    }
    const Vector3 at = position();
    f32 nearest_d2 = std::numeric_limits<f32>::infinity();
    for (const EntityId id : structure_cold_->raised_platform_candidates) {
        const Entity* e = registry->find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        const auto& u = static_cast<const Unit&>(*e);
        if (u.is_mobile() || !u.has_raised_platforms()) {
            continue;
        }
        const Vector3 p = u.position();
        const f32 dx = at.x - p.x;
        const f32 dy = at.y - p.y;
        const f32 dz = at.z - p.z;
        const f32 d2 = (dx * dx + dz * dz) + dy * dy;
        if (d2 < nearest_d2) {
            nearest_d2 = d2;
            structure_cold_->raised_platform_id = id;
        }
    }
}

f32 Unit::raised_platform_height(f32 x, f32 z) const {
    if (dying_ || !structure_cold_ || structure_cold_->raised_platforms.empty()) {
        return 0.0f;
    }
    const Vector3 at = position();
    const auto& platforms = structure_cold_->raised_platforms;
    const size_t quads = platforms.size() / 12;
    for (size_t i = 0; i < quads; ++i) {
        const f32* q = &platforms[i * 12];
        const f32 x0 = q[0] + at.x;
        const f32 z0 = q[1] + at.z;
        const f32 x1 = q[3] + at.x;
        const f32 z2 = q[7] + at.z;
        const f32 x3 = q[9] + at.x;
        const f32 z3 = q[10] + at.z;
        if (x > x3 || x0 > x || z > z3 || z0 > z) {
            continue;
        }
        const f32 u = (x - x0) / (x1 - x0);
        const f32 v = (z - z0) / (z2 - z0);
        const f32 left = (q[8] - q[2]) * v + q[2];
        const f32 right = (q[11] - q[5]) * v + q[5];
        return u * (right - left) + left;
    }
    return 0.0f;
}

bool Unit::on_valid_layer() const {
    const MotionType m = motion_type_.kind();
    switch (layer_.kind()) {
    case UnitLayer::Land:
        return m == MotionType::Land || m == MotionType::AmphibiousFloating ||
               m == MotionType::Amphibious || m == MotionType::Biped || m == MotionType::Hover;
    case UnitLayer::Seabed: return m == MotionType::Amphibious;
    case UnitLayer::Sub: return m == MotionType::SurfacingSub;
    case UnitLayer::Water:
        return m == MotionType::Water || m == MotionType::AmphibiousFloating ||
               m == MotionType::SurfacingSub || m == MotionType::Hover;
    default: return true;
    }
}

bool Unit::update_ground_under(const map::Terrain* terrain, lua_State* L) {
    update_current_layer(terrain, L);
    if (!in_registry()) {
        return false;
    }
    const Vector3& tv = tick_velocity_;
    if (!can_fly() && !immobile_ && !is_stunned() &&
        tv.x * tv.x + tv.y * tv.y + tv.z * tv.z > 0.000001f) {
        update_terrain_type(terrain, position(), L);
    }
    return in_registry();
}

void Unit::update_current_layer(const map::Terrain* terrain, lua_State* L) {
    // Run from the motion task, for a surface unit that moved last tick (its
    // velocity, per tick, over 0.001), not held still or stunned (faf-re
    // CUnitMotion::UpdateCurrentLayer).
    if (!terrain || is_air_unit() || immobile_ || is_stunned()) return;
    const Vector3& tv = tick_velocity_;
    if (!(tv.x * tv.x + tv.y * tv.y + tv.z * tv.z > 0.000001f)) {
        return;
    }
    const Vector3& v = velocity_;
    const bool floats = is_hover() || motion_type_ == "RULEUMT_AmphibiousFloating";
    f32 ground = 0.0f;
    if (const StepPrepass* pre = g_step_prepass;
        pre && pre->unit == this && pre->has_layer_terrain && pre->terrain_epoch &&
        *pre->terrain_epoch == pre->snapshot_terrain_epoch &&
        unit_same_vec3(pre->snapshot_pos, position())) {
        ground = pre->layer_terrain_height;
    } else {
        ground = terrain->get_terrain_height(position().x, position().z);
    }
    // A map without water has its surface far below.
    f32 surface = terrain->has_water() ? terrain->water_elevation() : -10000.0f;
    // A land footprint's water begins LayerChangeOffsetHeight from the surface.
    if (walks_seabed() || floats) surface += layer_change_offset_;
    if (ground <= surface) {
        if (surface > ground && layer_ == "Land") {
            if (walks_seabed()) {
                set_layer_with_callback("Seabed", L);
            } else if (floats) {
                if (layer_transition_duration_ != 0.0f) {
                    const Vector3& at = position();
                    const GroundStance stance =
                        snap_to_water(*terrain, at.x, at.z, orientation(), 0.0f);
                    begin_layer_transition({at.x, stance.y, at.z}, stance.orientation);
                }
                set_layer_with_callback("Water", L);
            }
        }
        return;
    }
    if (layer_ == "Seabed") {
        if (walks_seabed()) set_layer_with_callback("Land", L);
    } else if (layer_ == "Water" && (floats || motion_type_ == "RULEUMT_Water")) {
        // It climbs onto the ground it is heading for: ten ticks of its velocity on, so the
        // blend doesn't drag it back down the shore (SnapToGround there)
        if (layer_transition_duration_ != 0.0f) {
            const f32 lead = 10.0f * static_cast<f32>(SimState::SECONDS_PER_TICK);
            const Vector3& at = position();
            const f32 x = at.x + v.x * lead;
            const f32 z = at.z + v.z * lead;
            const GroundStance stance = snap_stance(terrain, x, z, orientation());
            begin_layer_transition({x, stance.y, z}, stance.orientation);
        }
        set_layer_with_callback("Land", L);
    }
}

void Unit::begin_layer_transition(const Vector3& to, const Quaternion& to_facing) {
    auto& fx = ensure_motion_fx();
    fx.layer_transition_ticks = 1.0f;
    fx.layer_transition_from = position();
    fx.layer_transition_from_facing = orientation();
    fx.layer_transition_to = to;
    fx.layer_transition_to_facing = to_facing;
    // Its motion's velocity is kept while it crosses (CalcMoveCommon returns before the move).
    fx.layer_transition_step = tick_velocity_;
}

void Unit::transition_between_layers() {
    if (!motion_fx_) return;
    auto& fx = *motion_fx_;
    // Linear in its place, the short way round in its facing, a tick at a time over the
    // duration's ticks, ending on the tick before the last.
    const f32 span = layer_transition_duration_ * 10.0f;
    const f32 progress = fx.layer_transition_ticks / span;
    set_position(vec3_lerp(fx.layer_transition_from, fx.layer_transition_to, progress));
    set_orientation(
        quat_nlerp(fx.layer_transition_from_facing, fx.layer_transition_to_facing, progress));
    fx.layer_transition_ticks += 1.0f;
    surface_collision_ = false;
    if (fx.layer_transition_ticks >= span) fx.layer_transition_ticks = 0.0f;
}

void Unit::update_terrain_type(const map::Terrain* terrain, const Vector3& at, lua_State* L) {
    if (!terrain) return;
    // The cell at its footprint's corner, to the nearest, as a short; off the map, 'Default' (1)
    const auto cell = [](f32 v) {
        return static_cast<f32>(static_cast<i16>(static_cast<i32>(std::lrint(v))));
    };
    const u8 was = terrain_type_;
    if (const StepPrepass* pre = g_step_prepass;
        pre && pre->unit == this && pre->has_layer_terrain && !can_fly() && pre->terrain_epoch &&
        *pre->terrain_epoch == pre->snapshot_terrain_epoch &&
        unit_same_vec3(pre->snapshot_pos, at) &&
        unit_same_f32(pre->snapshot_foot_x, footprint().size_x) &&
        unit_same_f32(pre->snapshot_foot_z, footprint().size_z)) {
        terrain_type_ = pre->terrain_type_value;
    } else {
        terrain_type_ = terrain->terrain_type(cell(at.x - footprint().size_x * 0.5f),
                                              cell(at.z - footprint().size_z * 0.5f));
    }
    if (terrain_type_ == was || !L || lua_table_ref() < 0) return;
    // Its script's OnTerrainTypeChange(self, new, old) (CScriptObject's
    // RunScript_OnTerrainTypeChange), an error logged, not raised
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, "OnTerrainTypeChange");
    lua_gettable(L, self);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        push_terrain_type(L, terrain_type_);
        if (was == 0) {
            lua_pushnil(L);
        } else {
            push_terrain_type(L, was);
        }
        if (lua_pcall(L, 3, 0, 0) != 0) {
            log_script_warning(this, "OnTerrainTypeChange", lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);
}

void Unit::free_landing_reservation(SimState& sim) {
    if (!air_flight_) return;
    OccupancyRect& r = air_flight_->idle_landing.reserved;
    if (r.x1 > r.x0 && r.z1 > r.z0) sim.reserve_ground(r, false);
    r = {};
}

void Unit::reserve_for_order(u32 order, const Vector3& place, SimState* sim) {
    free_order_reservation(sim);
    auto& res = ensure_structure_cold().order_reservation;
    res = {true, order, footprint_rect(footprint(), place.x, place.z)};
    if (sim) {
        sim->reserve_ground(res.reserved, true);
    }
}

void Unit::free_order_reservation(SimState* sim) {
    if (!structure_cold_) return;
    const OccupancyRect& r = structure_cold_->order_reservation.reserved;
    if (sim && r.x1 > r.x0 && r.z1 > r.z0) {
        sim->reserve_ground(r, false);
    }
    structure_cold_->order_reservation = {};
}

const OccupancyRect& Unit::reserved_ground() const {
    if (structure_cold_ && structure_cold_->order_reservation.held) {
        return structure_cold_->order_reservation.reserved;
    }
    static const OccupancyRect kEmpty{};
    return air_flight_ ? air_flight_->idle_landing.reserved : kEmpty;
}

void Unit::take_off(SimContext& ctx) {
    lifts_off_ = false;
    if (air_flight_) {
        air_flight_->idle_landing.descending = false;
        air_flight_->idle_landing.idle_since = 0;
    }
    if (ctx.sim) free_landing_reservation(*ctx.sim);
    set_layer_with_callback("Air", ctx.L);
    if (order_step_ended()) {
        return;
    }
    current_altitude_ = 0;
    set_unit_state("MovingDown", false);
}

bool Unit::circles_its_work() const {
    return circles(*this) && (is_building() || is_repairing() || is_reclaiming() ||
                              is_capturing() || silo_assist_id_);
}

bool Unit::tick_work_circling(f64 dt, SimContext& ctx, bool flown) {
    if (!ctx.sim || !circles_its_work()) {
        return false;
    }
    // An attack it circles is its order's to fly.
    if (!command_queue_.empty() && command_queue_.front().type == CommandType::Attack &&
        command_queue_.front().engaged)
        return false;
    navigator_.abort_move();
    if (flown) {
        return false;
    }
    const bool flying_combat = air_flight_ && air_flight_->air_combat.flying;
    CircleAround around;
    around.center = flying_combat ? air_flight_->air_combat.circle_anchor : pending_position();
    if (is_building() || is_repairing() || silo_assist_id_) {
        const Entity* focus = ctx.registry.find(is_building()    ? build_target_id_
                                                : is_repairing() ? repair_target_id_
                                                                 : silo_assist_id_);
        if (focus && !focus->destroyed()) around.center = focus->position();
    }
    around.move_goal = flying_combat ? air_flight_->air_combat.circle_anchor : pending_position();
    fly_circling(*this, around, *ctx.sim, ctx.terrain, static_cast<f32>(dt));
    return true;
}

void Unit::fly_on_from_here(const map::Terrain* terrain) {
    heading_ = quat_yaw(pending_orientation());
    pitch_ = 0.0f;
    bank_angle_ = 0.0f;
    current_airspeed_ = 0.0f;
    if (terrain) {
        const Vector3& at = pending_position();
        current_altitude_ = at.y - air_floor(terrain, at.x, at.z);
    }
}

bool Unit::tick_idle_landing(f64 dt, SimContext& ctx, bool flown) {
    // Not one under construction: it neither moves nor flies yet.
    if (!can_fly() || dying_ || is_being_built() || parent_entity_id() || !ctx.sim ||
        !ctx.terrain) {
        return false;
    }
    SimState& sim = *ctx.sim;
    lua_State* L = ctx.L;
    const bool touched_down = air_flight_ && air_flight_->idle_landing.descending &&
                              layer_ == air_flight_->idle_landing.layer;
    if (!is_air_unit() && !touched_down) {
        return false;
    }
    const u32 now = sim.tick_count();
    if (!command_queue_.empty()) {
        if (air_flight_) {
            air_flight_->idle_landing.idle_since = 0;
        }
    } else if (IdleLanding& idle = ensure_air_flight().idle_landing; idle.idle_since == 0) {
        idle.idle_since = now;
    }
    if (!command_queue_.empty() || navigator_.busy()) {
        if (air_flight_ && air_flight_->idle_landing.descending) {
            air_flight_->idle_landing.descending = false;
            free_landing_reservation(sim);
            set_unit_state("MovingDown", false);
        }
        return false;
    }
    IdleLanding& land = ensure_air_flight().idle_landing;
    if (flown) {
        return false;
    }
    const Vector3 pos = pending_position();
    // CalcMoveAir takes its speed before it looks for a place to land
    const bool through = navigator_.speed_through_goal();
    const auto hold = [&] {
        if (!navigator_.air_hold()) {
            navigator_.set_air_hold(air_stop_point());
        }
        AirMove move;
        move.target = *navigator_.air_hold();
        move.elevation = elevation_target_;
        move.top_speed = through;
        fly_air_move(*this, move, &sim, ctx.terrain, static_cast<f32>(dt));
        return true;
    };
    Vector3 aim = land.target;
    if (!land.descending) {
        const auto wait = static_cast<i32>(auto_land_time_ * 10.0f);
        if (wait <= 0 || land.idle_since == 0 || now <= land.idle_since + static_cast<u32>(wait)) {
            return hold();
        }
        if (transport_hover_height_ > 0 && transport_cold_ && !transport_cold_->cargo_ids.empty()) {
            const bool wet =
                ctx.terrain->has_water() &&
                ctx.terrain->get_terrain_height(pos.x, pos.z) <= ctx.terrain->water_elevation();
            hover_low(dt, ctx, wet ? "Water" : "Land");
            return true;
        }
        if (!navigator_.air_hold()) {
            navigator_.set_air_hold(air_stop_point());
        }
        Vector3 target = *navigator_.air_hold();
        aim = target;
        const f32 gx = target.x - pos.x;
        const f32 gz = target.z - pos.z;
        if (gx * gx + gz * gz > start_turn_distance_ * start_turn_distance_) {
            return hold();
        }
        if (!prepare_move(*this, *ctx.terrain, sim.occupancy(), sim.move_bounds(army()), target, 0,
                          nullptr, {true, &sim})) {
            land.idle_since = now; // and looks again later
            set_unit_state("CannotFindPlaceToLand", true);
            update_speed_through();
            return hold();
        }
        if (has_unit_state(UnitState::CannotFindPlaceToLand)) {
            set_unit_state("CannotFindPlaceToLand", false);
            update_speed_through();
        }
        // Its own footprint's rect there (COORDS_ToGridRect), reserved.
        land.reserved = footprint_rect(footprint(), target.x, target.z);
        sim.reserve_ground(land.reserved, true);
        land.descending = true;
        land.target = target;
        const bool wet =
            ctx.terrain->has_water() &&
            ctx.terrain->get_terrain_height(target.x, target.z) <= ctx.terrain->water_elevation();
        land.layer = wet ? "Water" : "Land";
    }
    const f32 dx = aim.x - pos.x;
    const f32 dz = aim.z - pos.z;
    if (dx * dx + dz * dz > start_turn_distance_ * start_turn_distance_) {
        set_unit_state("MovingDown", false);
        AirMove move;
        move.target = aim;
        move.elevation = elevation_target_;
        fly_air_move(*this, move, &sim, ctx.terrain, static_cast<f32>(dt));
        return true;
    }
    set_unit_state("MovingDown", true);
    const bool over = dx * dx + dz * dz < 0.25f;
    if (over && (touched_down || pos.y - air_floor(ctx.terrain, pos.x, pos.z) < 0.1f)) {
        free_landing_reservation(sim);
        land.descending = false;
        current_altitude_ = 0;
        current_airspeed_ = 0;
        rest_air_body();
        set_unit_state("MovingDown", false);
        if (layer_ != land.layer) {
            set_layer_with_callback(land.layer, L);
        }
        if (!in_registry()) {
            return true;
        }
        set_vert_event("Bottom", L);
        return true;
    }
    AirMove move;
    move.target = aim;
    move.elevation = over ? 0.0f : elevation_target_ * 0.5f;
    move.landing = true;
    const bool touched = fly_air_move(*this, move, &sim, ctx.terrain, static_cast<f32>(dt));
    if (touched && over) {
        set_layer_with_callback(land.layer, L);
    } else if (touched_down) {
        set_layer_with_callback("Air", L);
    }
    return true;
}

void Unit::fly_unflown_tick(f64 dt, SimContext& ctx) {
    if (!ctx.sim || !is_air_unit() || !can_fly() || dying_ || is_crashing() || is_being_built() ||
        parent_entity_id() || transport_id_ || is_stunned() || immobile_) {
        return;
    }
    const u32 now = ctx.sim->tick_count();
    if (now == 0 || flew_at(now) || (has_flown() && !flew_at(now - 1))) {
        return;
    }
    if (!navigator_.air_hold()) {
        navigator_.set_air_hold(air_stop_point());
    }
    AirMove move;
    move.target = *navigator_.air_hold();
    move.elevation = elevation_target_;
    move.top_speed = navigator_.speed_through_goal();
    move.winged = flies_winged_on_guard(*this);
    fly_air_move(*this, move, ctx.sim, ctx.terrain, static_cast<f32>(dt));
}

void Unit::rest_air_body() {
    air_velocity_ = {};
    if (air_flight_) air_flight_->air_dv = {};
    air_spin_ = {};
    lift_velocity_ = 0.0f;
}

bool Unit::raise_air_vert_event(lua_State* L) {
    const AirFlightCold& af = *air_flight_;
    const bool hovered = vert_event_ == VertEvent::Hover;
    if (!af.comes_down) {
        set_unit_state(UnitState::MovingUp, false);
        if (af.horz_far) {
            set_unit_state(UnitState::MovingDown, false);
        }
    }
    if (!af.comes_down_final && !af.horz_combat &&
        (vert_event_ == VertEvent::Bottom || vert_event_ == VertEvent::Hover)) {
        set_unit_state(UnitState::MovingUp, true);
    }
    if (has_unit_state(UnitState::MovingDown)) {
        set_vert_event("Down", L);
    } else if (has_unit_state(UnitState::MovingUp)) {
        set_vert_event("Up", L);
    } else if (vert_event_ != VertEvent::Hover) {
        set_vert_event("Top", L);
    }
    if (!in_registry()) {
        return false;
    }
    if (hovered && vert_event_ != VertEvent::Hover && !on_air_layer()) {
        set_layer_with_callback("Air", L);
    }
    return in_registry();
}

void Unit::set_vert_event(const char* event, lua_State* L) {
    const VertEvent next = parse_vert_event(event);
    if (vert_event_ == next) return;
    const std::string& old = vert_event_name(vert_event_);
    vert_event_ = next;
    if (!L || lua_table_ref() < 0) return;
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    const int tbl = lua_gettop(L);
    lua_pushstring(L, "OnMotionVertEventChange");
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        lua_pushstring(L, event);
        lua_pushstring(L, old.c_str());
        if (lua_pcall(L, 3, 0, 0) != 0) {
            spdlog::warn("OnMotionVertEventChange error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

void Unit::start_dive(lua_State* L) {
    vert_motion_ = VertMotion::Down;
    set_unit_state("MovingUp", false);
    set_unit_state("MovingDown", true);
    set_vert_event("Down", L);
}

void Unit::start_surfacing(lua_State* L) {
    vert_motion_ = VertMotion::Up;
    set_unit_state("MovingDown", false);
    set_unit_state("MovingUp", true);
    set_vert_event("Up", L);
}

void Unit::tick_dive(const map::Terrain* terrain, lua_State* L, bool moved, bool normalize) {
    if (!terrain) return;
    const f32 water = terrain->has_water() ? terrain->water_elevation() : -10000.0f;
    bool dived = false;
    f32 speed = 0.0f;
    if (vert_motion_ != VertMotion::None) {
        // Down to its Physics.Elevation, but no deeper than a quarter over
        // the seabed; at DiveSurfaceSpeed/10 a tick, eased along a sine
        // (never under a tenth of that).
        f32 limit = elevation_target_;
        if (limit >= 0.0f) {
            vert_motion_ = VertMotion::None;
            set_unit_state("MovingDown", false);
            set_unit_state("MovingUp", false);
        } else {
            dived = true;
            const Vector3& at = position();
            const f32 floor =
                std::min(0.0f, terrain->get_terrain_height(at.x, at.z) + 0.25f - water);
            limit = std::max(limit, floor);
            f32 phase = std::abs(sub_elevation_ / limit);
            if (phase > 0.5f) phase = 1.0f - phase;
            const f32 base = dive_surface_speed_ * 0.1f;
            // The sine isn't rounded to a float before it is scaled (x87's fsin, then fmul).
            const f64 arc = phase * 3.1415927f;
            speed = std::max(base * 0.1f,
                             static_cast<f32>(osc::dmath::sin(arc) * static_cast<f64>(base)));
            if (vert_motion_ == VertMotion::Up) {
                sub_elevation_ = std::min(0.0f, sub_elevation_ + speed);
                if (sub_elevation_ == 0.0f) {
                    vert_motion_ = VertMotion::None;
                    set_unit_state("MovingUp", false);
                    set_layer_with_callback("Water", L);
                    if (!in_registry()) {
                        return;
                    }
                    set_vert_event("Top", L);
                    if (!in_registry()) {
                        return;
                    }
                }
            } else if (sub_elevation_ - speed > limit) {
                sub_elevation_ -= speed;
            } else {
                sub_elevation_ = limit;
                vert_motion_ = VertMotion::None;
                set_unit_state("MovingDown", false);
                set_layer_with_callback("Sub", L);
                if (!in_registry()) {
                    return;
                }
                set_vert_event("Bottom", L);
                if (!in_registry()) {
                    return;
                }
            }
        }
    }
    const bool has_dive_lean =
        motion_fx_ && motion_fx_->dive_lean.x * motion_fx_->dive_lean.x +
                              motion_fx_->dive_lean.z * motion_fx_->dive_lean.z >
                          0.000001f;
    if (!on_water_path()) {
        return;
    }
    if (moved && structure_cold_) {
        const bool left = left_raised_platform();
        structure_cold_->last_raised_platform_id = structure_cold_->raised_platform_id;
        if (left) {
            // Moho's CalcMoveWater names these two, submerged or not.
            run_on_layer_change(L, "Water", "Land");
            if (!in_registry()) {
                return;
            }
        }
    }
    Vector3 at = pending_position();
    if (!moved && !dived && !has_dive_lean) {
        if (sub_elevation_ != 0.0f) {
            at.y = water + sub_elevation_;
            set_position(at);
        }
        return;
    }
    const GroundStance stance = snap_to_water(*terrain, at.x, at.z, pending_orientation(), speed);
    at.y = stance.y;
    set_position(at);
    set_orientation(normalize ? quat_normalized(stance.orientation) : stance.orientation);
}

Unit::GroundStance Unit::snap_to_water(const map::Terrain& terrain, f32 x, f32 z,
                                       const Quaternion& facing, f32 diving_speed) {
    const Vector3 normal = dive_lean_normal(diving_speed);
    const f32 water = terrain.has_water() ? terrain.water_elevation() : -10000.0f;
    f32 y = std::max(terrain.get_terrain_height(x, z) + 0.25f, water + sub_elevation_);
    if (sub_elevation_ < 0.0f) {
        y = std::min(y, water);
        sub_elevation_ = y - water;
    }
    return {y, tilt_to(facing, normal)};
}

void Unit::add_recoil_impulse(const Vector3& impulse) {
    // Its heading: the current transform's Z axis (0x006B89B0).
    const Quaternion& q = orientation();
    const Vector3 forward{(q.x * q.z + q.w * q.y) * 2.0f, (q.y * q.z - q.w * q.x) * 2.0f,
                          1.0f - (q.x * q.x + q.y * q.y) * 2.0f};
    const f32 length_sq = forward.x * forward.x + forward.y * forward.y + forward.z * forward.z;
    Vector3 along;
    if (length_sq > 0.0f) {
        const f32 scale =
            (impulse.y * forward.y + impulse.z * forward.z + impulse.x * forward.x) / length_sq;
        along = {forward.x * scale, forward.y * scale, forward.z * scale};
    }
    constexpr f32 kRecoilShare = 0.1f;
    auto& fx = ensure_motion_fx();
    fx.recoil_impulse.x += (impulse.x - along.x) * kRecoilShare;
    fx.recoil_impulse.y += (impulse.y - along.y) * kRecoilShare;
    fx.recoil_impulse.z += (impulse.z - along.z) * kRecoilShare;
}

Vector3 Unit::dive_lean_normal(f32 diving_speed) {
    if (!motion_fx_ && vert_motion_ == VertMotion::None) {
        return {0.0f, 1.0f, 0.0f};
    }
    auto& fx = ensure_motion_fx();
    // Its rock first: the recoil, damped, moves the tilt, which the hull's
    // stability pulls back on (0x006C1350). Neither tips it up or down.
    fx.body_tilt.y = 0.0f;
    fx.recoil_impulse.y = 0.0f;
    const f32 damping = 1.0f - fx.roll_damping;
    fx.recoil_impulse = {fx.recoil_impulse.x * damping, fx.recoil_impulse.y * damping,
                         fx.recoil_impulse.z * damping};
    fx.body_tilt = {fx.body_tilt.x + fx.recoil_impulse.x, fx.body_tilt.y + fx.recoil_impulse.y,
                    fx.body_tilt.z + fx.recoil_impulse.z};
    fx.recoil_impulse = {fx.recoil_impulse.x - fx.body_tilt.x * fx.roll_stability,
                         fx.recoil_impulse.y - fx.body_tilt.y * fx.roll_stability,
                         fx.recoil_impulse.z - fx.body_tilt.z * fx.roll_stability};
    Vector3 target;
    if (vert_motion_ != VertMotion::None) {
        const Quaternion& q = orientation();
        const f32 w2 = q.w * 2.0f;
        const f32 x2 = q.x * 2.0f;
        const f32 y2 = q.y * 2.0f;
        const f32 scale = vert_motion_ == VertMotion::Down ? 4.0f : -4.0f;
        target.x = (w2 * q.y + x2 * q.z) * diving_speed * scale;
        target.z = (1.0f - (y2 * q.y + x2 * q.x)) * diving_speed * scale;
    }
    fx.dive_lean.x = target.x * 0.25f + fx.dive_lean.x * 0.75f;
    fx.dive_lean.z = target.z * 0.25f + fx.dive_lean.z * 0.75f;
    return normalized(
        {fx.dive_lean.x + fx.body_tilt.x, 1.0f + fx.body_tilt.y, fx.dive_lean.z + fx.body_tilt.z});
}

void Unit::set_layer_with_callback(const std::string& new_layer, lua_State* L) {
    const std::string old_layer = layer_;
    set_layer(new_layer);
    call_on_layer_change(L, old_layer);
}

void Unit::call_on_layer_change(lua_State* L, const std::string& old_layer) {
    // Update self.Layer on the Lua table
    if (lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        int tbl = lua_gettop(L);

        lua_pushstring(L, "Layer");
        lua_pushstring(L, layer_.c_str());
        lua_rawset(L, tbl);
        lua_pop(L, 1);
        run_on_layer_change(L, layer_.c_str(), old_layer.c_str());
    }
}

void Unit::run_on_layer_change(lua_State* L, const char* new_layer, const char* old_layer) {
    if (lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        const int tbl = lua_gettop(L);
        lua_pushstring(L, "OnLayerChange");
        lua_gettable(L, tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, tbl); // self
            lua_pushstring(L, new_layer);
            lua_pushstring(L, old_layer);
            if (lua_pcall(L, 3, 0, 0) != 0) {
                spdlog::warn("OnLayerChange error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1); // non-function
        }
        lua_pop(L, 1); // tbl
    }
}

// ---------------------------------------------------------------------------
// Lua callback helpers
// ---------------------------------------------------------------------------

bool Unit::call_on_teleport_unit(lua_State* L, const Vector3& location) {
    if (lua_table_ref() < 0) return false;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    const int tbl = lua_gettop(L);
    lua_pushstring(L, "OnTeleportUnit");
    lua_gettable(L, tbl);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    lua_pushvalue(L, tbl); // self
    lua_pushvalue(L, tbl); // teleporter: the unit teleports itself
    lua_newtable(L);       // location
    lua_pushnumber(L, location.x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, location.y);
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, location.z);
    lua_rawseti(L, -2, 3);
    lua_newtable(L);       // orientation: keep the current one
    const auto& q = orientation();
    lua_pushnumber(L, q.x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, q.y);
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, q.z);
    lua_rawseti(L, -2, 3);
    lua_pushnumber(L, q.w);
    lua_rawseti(L, -2, 4);
    if (lua_pcall(L, 4, 0, 0) != 0) {
        spdlog::warn("OnTeleportUnit error: {}", lua_tostring(L, -1));
    }
    lua_settop(L, top);
    return true;
}

void Unit::pause(lua_State* L, bool p) {
    if (!has_command_cap(CommandCap::Pause) && !has_toggle_cap(ToggleCap::GenericToggle)) {
        return;
    }
    if (paused_ == p) {
        return;
    }
    call_lua_method(L, p ? "OnPaused" : "OnUnpaused");
    set_paused(p);
}

void Unit::call_lua_method(lua_State* L, const char* method_name) {
    if (lua_table_ref() < 0) return;
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    int tbl = lua_gettop(L);
    lua_pushstring(L, method_name);
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl); // self
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("{} error: {}", method_name, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1); // non-function
    }
    lua_pop(L, 1); // tbl
}

void Unit::toggle_script_bit(i32 bit, lua_State* L) {
    const u32 mask = 1u << (static_cast<u32>(bit) & 31u);
    if ((toggle_caps_bits_ & mask) == 0) {
        return;
    }
    if (has_unit_state(UnitState::Attached) && registry()) {
        static const CategoryName kTransportation{"TRANSPORTATION"};
        const Entity* parent = registry()->find(transport_id_ ? transport_id_ : parent_entity_id());
        if (parent && parent->is_unit() &&
            static_cast<const Unit*>(parent)->has_category(kTransportation)) {
            return;
        }
    }
    script_bits_ ^= static_cast<u16>(mask);
    request_ui_refresh();
    if (!L || lua_table_ref() < 0) {
        return;
    }
    const char* hook = (script_bits_ & mask) != 0 ? "OnScriptBitSet" : "OnScriptBitClear";
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    lua_pushstring(L, hook);
    lua_gettable(L, top + 1);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, top + 1);
        lua_pushnumber(L, bit);
        if (lua_pcall(L, 2, 0, 0) != 0) {
            spdlog::warn("{} error: {}", hook, lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);
}

void Unit::notify_focus_assigned(lua_State* L) {
    if (L) {
        call_lua_method(L, "OnAssignedFocusEntity");
    }
}

void Unit::call_lua_method_with_entity(lua_State* L, const char* method_name,
                                        Entity* arg_entity) {
    if (lua_table_ref() < 0) return;
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    int tbl = lua_gettop(L);
    lua_pushstring(L, method_name);
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl); // self
        if (arg_entity && arg_entity->lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, arg_entity->lua_table_ref());
        } else {
            lua_pushnil(L);
        }
        if (lua_pcall(L, 2, 0, 0) != 0) {
            spdlog::warn("{} error: {}", method_name, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1); // non-function
    }
    lua_pop(L, 1); // tbl
}

// ---------------------------------------------------------------------------
// Manipulator system
// ---------------------------------------------------------------------------

Manipulator* Unit::add_manipulator(std::unique_ptr<Manipulator> m) {
    if (manipulators_deferred_) {
        run_deferred_pure_manipulators(static_cast<f32>(SimState::SECONDS_PER_TICK));
    }
    if (can_defer_pose_ && !in_manipulator_tick_) {
        ensure_pose();
    }
    m->set_owner(this);
    auto* raw = m.get();
    manipulators_.push_back(std::move(m));
    rebuild_manipulator_flags();
    pose_order_dirty_ = true;
    pose_state_.store((!in_manipulator_tick_ && can_defer_pose_) ? kPosePendingNextTick
                                                                 : kPoseDirty,
                      std::memory_order_release);
    return raw;
}

void Unit::on_bone_data_changed() {
    rebuild_manipulator_flags();
    pose_order_dirty_ = true;
    pose_state_.store(kPoseDirty, std::memory_order_release);
}

bool Unit::aims_alone(const AimManipulator& aim) const {
    const BoneData* bd = bone_data();
    if (!bd || !bd->is_valid(aim.yaw_bone())) {
        return true;
    }
    const auto above = [&](i32 bone) {
        const size_t bone_count = bd->bones.size();
        i32 b = aim.yaw_bone();
        for (size_t steps = 0; b >= 0 && static_cast<size_t>(b) < bone_count && steps < bone_count;
             ++steps) {
            if (b == bone) {
                return true;
            }
            b = bd->bones[static_cast<size_t>(b)].parent_index;
        }
        return false;
    };
    return std::none_of(manipulators_.begin(), manipulators_.end(), [&](const auto& m) {
        if (m.get() == &aim || m->is_destroyed()) {
            return false;
        }
        switch (m->kind()) {
        case Manipulator::Kind::Anim: return true;
        case Manipulator::Kind::Aim: {
            const auto& other = static_cast<const AimManipulator&>(*m);
            return above(other.yaw_bone()) || above(other.pitch_bone());
        }
        case Manipulator::Kind::Slaver:
            return above(static_cast<const SlaverManipulator&>(*m).slave_bone());
        case Manipulator::Kind::Rotate:
        case Manipulator::Kind::Thrust:
        case Manipulator::Kind::BoneEntity: return above(m->bone_index());
        default: return false;
        }
    });
}

void Unit::rebuild_manipulator_flags() {
    ++manipulator_version_;
    set_arms_noted_here(false);
    // W7-S1 + Branch C L7.4: AnimManipulator ensure_pose() hooks are active, so idle units with
    // only an AnimManipulator defer pose recomputation until render capture or Lua bone reads.
    static constexpr bool kDeferAnimManipulator = true;
    has_builder_arm_ = false;
    has_collision_detector_ = false;
    has_slaver_ = false;
    has_aim_manipulator_ = false;
    has_anim_manipulator_ = false;
    has_always_active_pose_ = false;
    has_external_manip_ = false;
    bool has_non_simple_pose = false;
    u64 direct_mask = 0;
    for (const auto& m : manipulators_) {
        if (m->is_destroyed()) continue;
        switch (m->kind()) {
        case Manipulator::Kind::Aim: {
            auto* aim = static_cast<AimManipulator*>(m.get());
            has_aim_manipulator_ = true;
            if (aim->builder_arm()) {
                has_builder_arm_ = true;
                if (aim->enabled() || aim->aims_straight_on_disable()) {
                    has_always_active_pose_ = true;
                }
            } else {
                const i32 yb = aim->yaw_bone();
                const i32 pb = aim->pitch_bone();
                if (yb >= 0 && yb < 64) {
                    direct_mask |= (u64{1} << static_cast<unsigned>(yb));
                } else if (yb >= 64) {
                    has_non_simple_pose = true;
                }
                if (pb >= 0 && pb < 64) {
                    direct_mask |= (u64{1} << static_cast<unsigned>(pb));
                } else if (pb >= 64) {
                    has_non_simple_pose = true;
                }
            }
            break;
        }
        case Manipulator::Kind::CollisionDetector: has_collision_detector_ = true; break;
        case Manipulator::Kind::Slaver: has_slaver_ = true; break;
        case Manipulator::Kind::BoneEntity:
            has_always_active_pose_ = true;
            has_external_manip_ = true;
            break;
        case Manipulator::Kind::Thrust: has_always_active_pose_ = true; break;
        case Manipulator::Kind::Rotate:
        case Manipulator::Kind::Slide: {
            const i32 bi = m->bone_index();
            if (bi >= 0 && bi < 64) {
                direct_mask |= (u64{1} << bi);
            } else if (bi >= 64) {
                has_non_simple_pose = true;
            }
            break;
        }
        case Manipulator::Kind::Anim:
            has_anim_manipulator_ = true;
            if constexpr (!kDeferAnimManipulator) {
                has_non_simple_pose = true;
            }
            break;
        case Manipulator::Kind::FootPlant: break;
        default:
            has_non_simple_pose = true;
            has_external_manip_ = true;
            break;
        }
    }
    for (const auto& m : manipulators_) {
        if (m->kind() == Manipulator::Kind::Aim && !m->is_destroyed()) {
            auto& aim = static_cast<AimManipulator&>(*m);
            aim.set_alone(aims_alone(aim));
        }
    }
    const BoneData* bd = bone_data();
    can_defer_pose_ = false;
    pose_affected_mask_ = ~u64{0};
    if (!has_builder_arm_ && !has_collision_detector_ && !has_always_active_pose_ && !has_slaver_ &&
        !has_non_simple_pose && bd) {
        can_defer_pose_ = true;
        if (!has_anim_manipulator_ && bd->bones.size() <= 64) {
            u64 affected = direct_mask;
            for (size_t i = 0; i < bd->bones.size(); ++i) {
                const i32 p = bd->bones[i].parent_index;
                if (p >= 0 && static_cast<size_t>(p) < i && ((affected >> p) & 1ull) != 0) {
                    affected |= (u64{1} << i);
                }
            }
            pose_affected_mask_ = affected;
        } else {
            pose_affected_mask_ = ~u64{0};
        }
    }
}

namespace {

/// Null the Lua table's pointer to `m` and drop the ref, before `m` is freed.
void detach_manipulator_table(lua_State* L, Manipulator& m) {
    if (!L || m.lua_table_ref() < 0) return;
    lua_rawgeti(L, LUA_REGISTRYINDEX, m.lua_table_ref());
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, nullptr);
        lua_rawset(L, -3);
    }
    lua_pop(L, 1);
    luaL_unref(L, LUA_REGISTRYINDEX, m.lua_table_ref());
    m.set_lua_table_ref(LUA_NOREF);
}

ThreadManager* thread_manager(lua_State* L) {
    lua_pushstring(L, "osc_thread_mgr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* tmgr = static_cast<ThreadManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return tmgr;
}

void wake_waiters(Manipulator& m, lua_State* L) {
    if (!L || !m.has_waiting_thread()) {
        return;
    }
    auto* tmgr = thread_manager(L);
    auto* sim = get_sim(L);
    if (tmgr && sim) {
        tmgr->wake(m, sim->tick_count());
    }
    m.clear_waiting_thread();
}

/// Moho's ~CAniActor deletes a unit's manipulators; ~CTaskEvent destroys their waiting threads.
void kill_waiters(Manipulator& m, lua_State* L) {
    if (!L || !m.has_waiting_thread()) {
        return;
    }
    if (auto* tmgr = thread_manager(L)) {
        tmgr->kill_waiters(m);
    }
    m.clear_waiting_thread();
}

} // namespace

void Unit::release_manipulators(lua_State* L) {
    manipulators_deferred_ = false;
    for (auto& m : manipulators_) {
        kill_waiters(*m, L);
        detach_manipulator_table(L, *m);
    }
    manipulators_.clear();
    pose_order_.clear();
    rebuild_manipulator_flags();
    pose_order_dirty_ = true;
    pose_state_.store(kPoseDirty, std::memory_order_release);
}

void Unit::release_weapon_scripts(lua_State* L, bool run_on_destroy) {
    if (!L) return;
    auto unref = [L](int& ref) {
        if (ref >= 0) luaL_unref(L, LUA_REGISTRYINDEX, ref);
        ref = LUA_NOREF;
    };
    for (i32 i = 0; i < weapon_count(); ++i) {
        auto* w = get_weapon(i);
        if (!w) continue;
        if (w->lua_table_ref >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, w->lua_table_ref);
            if (lua_istable(L, -1)) {
                // The weapon goes with its unit: its script OnDestroy runs
                // first (DefaultProjectileWeapon switches to DeadState,
                // ending its state thread).
                lua_pushstring(L, "OnDestroy");
                lua_gettable(L, -2);
                if (run_on_destroy && lua_isfunction(L, -1)) {
                    lua_pushvalue(L, -2);
                    if (lua_pcall(L, 1, 0, 0) != 0) {
                        spdlog::warn("Weapon OnDestroy error: {}", lua_tostring(L, -1));
                        lua_pop(L, 1);
                    }
                } else {
                    lua_pop(L, 1);
                }
                for (const char* key : {"_c_object", "_c_unit"}) {
                    lua_pushstring(L, key);
                    lua_pushlightuserdata(L, nullptr);
                    lua_rawset(L, -3);
                }
            }
            lua_pop(L, 1);
        }
        unref(w->lua_table_ref);
        unref(w->blueprint_ref);
        unref(w->weapon_priorities_ref);
    }
}

void Unit::remove_manipulator(Manipulator* m) {
    if (manipulators_deferred_) {
        run_deferred_pure_manipulators(static_cast<f32>(SimState::SECONDS_PER_TICK));
    }
    for (auto it = manipulators_.begin(); it != manipulators_.end(); ++it) {
        if (it->get() == m) {
            if (can_defer_pose_ && !in_manipulator_tick_) ensure_pose();
            manipulators_.erase(it);
            if (manipulators_.empty()) {
                pose_order_.clear();
            }
            rebuild_manipulator_flags();
            pose_order_dirty_ = true;
            pose_state_.store((!in_manipulator_tick_ && can_defer_pose_) ? kPosePendingNextTick
                                                                         : kPoseDirty,
                              std::memory_order_release);
            return;
        }
    }
}

void Unit::aim_builder_arms(const Vector3* at, lua_State* L) {
    if (!has_builder_arm_) {
        if (at && L) {
            call_lua_method(L, "OnPrepareArmToBuild");
        }
        return;
    }
    if (at) {
        bool aimed = false;
        for (const auto& m : manipulators_) {
            if (m->kind() != Manipulator::Kind::Aim) {
                continue;
            }
            const auto* arm = static_cast<const AimManipulator*>(m.get());
            if (!arm->builder_arm()) {
                continue;
            }
            const Vector3& t = arm->target();
            aimed = arm->has_target() && t.x == at->x && t.y == at->y && t.z == at->z;
            if (!aimed) {
                break;
            }
        }
        if (aimed) {
            return;
        }
    }
    for (auto& m : manipulators_) {
        if (m->kind() != Manipulator::Kind::Aim) {
            continue;
        }
        auto* arm = static_cast<AimManipulator*>(m.get());
        if (!arm->builder_arm()) {
            continue;
        }
        if (!at) {
            arm->clear_target();
            continue;
        }
        arm->set_target(*at, 0.2617994f);
    }
    if (at && L) {
        call_lua_method(L, "OnPrepareArmToBuild");
    }
}

void Unit::aim_builder_arms_at(const Unit& target, lua_State* L) {
    const Vector3 at = target.bone_world_transform(-1).position;
    aim_builder_arms(&at, L);
}

bool Unit::moves_backward() const {
    const Vector3& v = step_velocity();
    const Vector3 ahead = forward_moho(orientation());
    return v.y * ahead.y + v.z * ahead.z + v.x * ahead.x < 0.0f;
}

f32 Unit::anim_motion_scale() const {
    if (max_speed_ <= 0) {
        return 1.0f;
    }
    const Vector3& v = step_velocity();
    const f32 scale = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z) / max_speed_ * 10.0f;
    // The turn is the last tick's: Moho compares the committed transforms.
    const Quaternion& q = orientation();
    const Quaternion& turned = last_orientation();
    if ((q.x != turned.x || q.y != turned.y || q.z != turned.z || q.w != turned.w) &&
        scale <= 0.25f) {
        return 0.25f;
    }
    return scale;
}

namespace {

/// A disabled aim controller whose weapon AimsStraightOnDisable still runs,
/// and turns its bones back ahead (Moho's CAimManipulator::ManipulatorUpdate).
bool aims_straight_while_disabled(const Manipulator& m) {
    return m.kind() == Manipulator::Kind::Aim &&
           static_cast<const AimManipulator&>(m).aims_straight_on_disable();
}

/// A thread waiting for `m` goes on once it is at its goal -- reached in this
/// tick, or set so between ticks (an animator a script sets to rate 0, say).
void wake_waiting_thread(Manipulator& m, lua_State* L) {
    if (m.is_at_goal()) {
        wake_waiters(m, L);
    }
}

} // namespace

void Unit::tick_manipulators(f32 dt, lua_State* L) {
    if (manipulators_.empty()) {
        if (!pose_.empty()) {
            pose_.clear();
            note_pose_changed();
        }
        pose_order_.clear();
        pose_order_dirty_ = false;
        pose_bone_data_ = bone_data();
        pose_state_.store(kPoseClean, std::memory_order_release);
        return;
    }

    if (has_aim_manipulator_) {
        aim_weapons();
    }

    // W7-S2 Phase B: Defer pure, self-contained, non-Seabed manipulators to the post-unit-walk
    // parallel batch (disjoint per-unit m->tick(dt) + !can_defer_pose_ update_pose()).
    if (g_deferred_manip_sink && can_defer_pure_manipulators()) {
        manipulators_deferred_ = true;
        g_deferred_manip_sink->push_back(this);
        return;
    }

    // If any manipulator may wake a waiting Lua thread while pose was deferred from T-1,
    // materialize the exact T-1 pose BEFORE any manipulator ticks this tick, and suppress
    // mid-loop re-materialization so later manipulators and resumed threads see the exact T-1
    // pose (matching Moho's post-tick UpdatePose timing).
    if (can_defer_pose_) {
        for (const auto& m : manipulators_) {
            if (!m->is_destroyed() && m->has_waiting_thread()) {
                ensure_pose();
                break;
            }
        }
    }

    // By index: a tick may wake script threads, and nothing here may assume
    // the vector is left untouched.
    set_arms_noted_here(false);
    in_manipulator_tick_ = true;
    for (size_t i = 0; i < manipulators_.size(); ++i) {
        Manipulator* m = manipulators_[i].get();
        if (m->is_destroyed() || !(m->enabled() || aims_straight_while_disabled(*m))) continue;
        m->tick(dt);
        if (m->kind() != Manipulator::Kind::Aim) {
            wake_waiting_thread(*m, L);
        }
    }
    in_manipulator_tick_ = false;
    // Free destroyed manipulators, detaching their Lua tables first.
    bool any_destroyed = false;
    for (auto& m : manipulators_) {
        if (m->is_destroyed()) {
            detach_manipulator_table(L, *m);
            any_destroyed = true;
        }
    }
    if (any_destroyed) {
        manipulators_.erase(std::remove_if(manipulators_.begin(), manipulators_.end(),
                                           [](const auto& m) { return m->is_destroyed(); }),
                            manipulators_.end());
        if (manipulators_.empty()) {
            pose_order_.clear();
        }
        rebuild_manipulator_flags();
        pose_order_dirty_ = true;
        pose_state_.store(kPoseDirty, std::memory_order_release);
    } else if (pose_state_.load(std::memory_order_acquire) == kPosePendingNextTick) {
        pose_state_.store(kPoseDirty, std::memory_order_release);
    }
    if (!can_defer_pose_ || aims_in_pose()) {
        update_pose();
    }
    // Moho's aim controllers turn in the pose being built, and tell the builder and the scripts
    // from there.
    if (has_aim_manipulator_) {
        report_tracking(L);
        for (size_t i = 0; i < manipulators_.size(); ++i) {
            Manipulator* m = manipulators_[i].get();
            if (m->kind() != Manipulator::Kind::Aim || m->is_destroyed()) {
                continue;
            }
            auto* arm = static_cast<AimManipulator*>(m);
            if (!arm->builder_arm()) {
                if (arm->enabled() || arm->aims_straight_on_disable()) {
                    wake_waiting_thread(*arm, L);
                }
                continue;
            }
            arm->note_pose();
            if (!arm->enabled()) {
                continue;
            }
            builder_on_target_ = arm->has_target() && arm->on_target();
            if (arm->tracking_untold() && L) {
                arm->set_tracking_told();
                call_lua_method(L, arm->tracking() ? "OnStartBuilderTracking"
                                                   : "OnStopBuilderTracking");
            }
            if (i < manipulators_.size() && manipulators_[i].get() == arm) {
                wake_waiting_thread(*arm, L);
            }
        }
    }
    if (has_collision_detector_) {
        check_collision_detectors(L);
    }
}

void Unit::aim_weapons() {
    if (dying_ || is_stunned() || is_being_built()) {
        return;
    }
    for (const auto& m : manipulators_) {
        if (m->kind() != Manipulator::Kind::Aim || m->is_destroyed()) {
            continue;
        }
        auto& aim = static_cast<AimManipulator&>(*m);
        if (aim.builder_arm() || !(aim.enabled() || aim.aims_straight_on_disable())) {
            continue;
        }
        if (Weapon* weapon = get_weapon(aim.weapon_index())) {
            weapon->aim(aim, *this);
        }
    }
}

void Unit::report_tracking(lua_State* L) {
    struct Change {
        i32 precedence;
        i32 weapon;
        std::string label;
        bool tracking;
    };
    std::vector<Change> changes;
    for (const auto& m : manipulators_) {
        if (m->kind() != Manipulator::Kind::Aim || m->is_destroyed()) {
            continue;
        }
        auto& aim = static_cast<AimManipulator&>(*m);
        if (!aim.builder_arm() && aim.tracking_untold()) {
            aim.set_tracking_told();
            changes.push_back({aim.precedence(), aim.weapon_index(), aim.label(), aim.tracking()});
        }
    }
    std::stable_sort(changes.begin(), changes.end(),
                     [](const Change& a, const Change& b) { return a.precedence < b.precedence; });
    for (const Change& c : changes) {
        if (destroyed() || dying_) {
            return;
        }
        const Weapon* weapon = get_weapon(c.weapon);
        if (weapon && weapon->fires_through_script()) {
            weapon->call_script(L, c.tracking ? "OnStartTracking" : "OnStopTracking",
                                c.label.c_str());
        }
    }
}

void Unit::check_collision_detectors(lua_State* L) {
    if (!has_collision_detector_) return;
    const BoneData* bd = bone_data();
    if (!L || !bd || lua_table_ref() < 0) return;
    struct Crossing {
        const char* callback;
        i32 bone;
        Vector3 at;
    };
    std::vector<Crossing> crossings;
    const map::Terrain* terrain = nullptr;
    for (const auto& m : manipulators_) {
        if (m->kind() != Manipulator::Kind::CollisionDetector || m->is_destroyed() ||
            !m->enabled()) {
            continue;
        }
        auto* detector = static_cast<CollisionDetectorManipulator*>(m.get());
        for (auto& watch : detector->watched()) {
            if (watch.bone < 0 || static_cast<size_t>(watch.bone) >= bd->bones.size()) continue;
            const Vector3 at = bone_world_position(watch.bone);
            if (!detector->terrain_check()) {
                // The bone in the unit's own frame (Moho rotates its offset
                // by the unit's inverse turn): its x tells the scripts the
                // side, left of the unit when positive.
                const Vector3& p = pending_position();
                const Vector3 local = quat_rotate(quat_conjugate(pending_orientation()),
                                                  {at.x - p.x, at.y - p.y, at.z - p.z});
                if (local.y >= CollisionDetectorManipulator::kFootHeight) {
                    watch.below_foot_height = false;
                } else if (!watch.below_foot_height) {
                    watch.below_foot_height = true;
                    crossings.push_back({"OnAnimCollision", watch.bone, local});
                }
                continue;
            }
            if (!terrain) {
                const auto* sim = get_sim(L);
                terrain = sim ? sim->terrain() : nullptr;
                if (!terrain) break;
            }
            // The surface: the terrain, or the water above it.
            f32 surface = terrain->get_terrain_height(at.x, at.z);
            if (terrain->has_water()) surface = std::max(surface, terrain->water_elevation());
            if (!watch.below_surface) {
                if (at.y < surface) {
                    watch.below_surface = true;
                    crossings.push_back({"OnAnimTerrainCollision", watch.bone, at});
                }
            } else if (surface <= at.y) {
                watch.below_surface = false;
                crossings.push_back({"OnNotAnimTerrainCollision", watch.bone, at});
            }
        }
    }
    // The scripts after the walk: they may make or destroy manipulators.
    for (const Crossing& c : crossings) {
        if (lua_table_ref() < 0) return;
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        const int self = lua_gettop(L);
        lua_pushstring(L, c.callback);
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            lua_pushstring(L, bd->bones[static_cast<size_t>(c.bone)].name.c_str());
            lua_pushnumber(L, c.at.x);
            lua_pushnumber(L, c.at.y);
            lua_pushnumber(L, c.at.z);
            if (lua_pcall(L, 5, 0, 0) != 0) {
                const char* err = lua_tostring(L, -1);
                const std::string message =
                    std::string(c.callback) + " error: " + (err ? err : "(unknown)");
                spdlog::warn("{}", message);
                if (test_status::count_lua_failures()) test_status::record_failure(message);
            }
        }
        lua_settop(L, top);
    }
}

bool Unit::bone_affected_by_deferred_pose(i32 bone) const {
    if (!can_defer_pose_ || has_anim_manipulator_) return true;
    if (bone < 0 || bone >= 64) return true;
    return ((pose_affected_mask_ >> bone) & 1ull) != 0;
}

void Unit::ensure_pose() const {
    if (manipulators_deferred_) {
        const_cast<Unit*>(this)->run_deferred_pure_manipulators(
            static_cast<f32>(SimState::SECONDS_PER_TICK));
    }
    if (!can_defer_pose_) return;
    u8 st = pose_state_.load(std::memory_order_acquire);
    if (st == kPoseClean || st == kPosePendingNextTick) return;
    for (;;) {
        if (st == kPoseDirty) {
            if (pose_state_.compare_exchange_strong(st, kPoseComputing, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
                update_pose_locked();
                pose_state_.store(kPoseClean, std::memory_order_release);
                return;
            }
        } else if (st == kPoseComputing) {
            st = pose_state_.load(std::memory_order_acquire);
        } else {
            return;
        }
    }
}

void Unit::update_pose() const {
    const bool dirty = pose_state_.load(std::memory_order_acquire) != kPoseClean;
    const BoneData* bd = bone_data();
    if (!bd || manipulators_.empty()) {
        if (!pose_.empty()) {
            pose_.clear();
            note_pose_changed();
        }
        pose_order_.clear();
        pose_order_dirty_ = false;
        pose_bone_data_ = bd;
        pose_state_.store(kPoseClean, std::memory_order_release);
        return;
    }
    if (!dirty && !pose_order_dirty_ && !has_always_active_pose_ && pose_bone_data_ == bd) {
        return;
    }
    update_pose_locked();
    pose_state_.store(kPoseClean, std::memory_order_release);
}

void Unit::update_pose_locked() const {
    const BoneData* bd = bone_data();
    if (!bd || manipulators_.empty()) {
        if (!pose_.empty()) {
            pose_.clear();
            note_pose_changed();
        }
        pose_order_.clear();
        pose_order_dirty_ = false;
        pose_bone_data_ = bd;
        return;
    }
    const size_t count = bd->bones.size();
    // Lower precedence first; each manipulator applies on top of the ones
    // before it (an animator sets bones, aim and rotators turn them).
    std::vector<Manipulator*>& order = pose_order_;
    if (pose_order_dirty_) {
        order.clear();
        for (const auto& m : manipulators_) {
            if (m->is_destroyed()) continue;
            const Manipulator::Kind k = m->kind();
            if (k == Manipulator::Kind::CollisionDetector || k == Manipulator::Kind::FootPlant) {
                continue;
            }
            if (m->enabled() || aims_straight_while_disabled(*m)) {
                order.push_back(m.get());
            }
        }
        std::stable_sort(order.begin(), order.end(),
                         [](const Manipulator* a, const Manipulator* b) {
                             return a->precedence() < b->precedence();
                         });
        pose_order_dirty_ = false;
    }
    pose_bone_data_ = bd;
    if (order.empty() && !has_slaver_) {
        if (!pose_.empty()) {
            pose_.clear();
            note_pose_changed();
        }
        return;
    }
    PoseLocals& locals = pose_locals_;
    locals.changed = false;
    locals.local.resize(count);
    if (locals.any_model_space || locals.model_space.size() != count) {
        locals.model_space.assign(count, 0);
        locals.any_model_space = false;
    }
    for (size_t i = 0; i < count; ++i) {
        locals.local[i] = {vec3_scaled(bd->bones[i].local_position, bd->model_scale),
                           bd->bones[i].local_rotation};
    }
    for (Manipulator* m : order) m->apply_pose(locals);
    if (has_slaver_) {
        for (const auto& m : manipulators_) {
            if (m->kind() == Manipulator::Kind::Slaver && !m->is_destroyed()) {
                m->after_pose(locals);
            }
        }
    }
    if (!locals.changed) {
        if (!pose_.empty()) {
            pose_.clear(); // the bind pose
            note_pose_changed();
        }
        return;
    }
    // Bones are stored parents first (see the SCM parser).
    pose_.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const i32 parent = bd->bones[i].parent_index;
        pose_[i] = locals.in_model_space(i) || parent < 0 || static_cast<size_t>(parent) >= i
                       ? locals.local[i]
                       : pose_compose(pose_[static_cast<size_t>(parent)], locals.local[i]);
    }
    note_pose_changed();
}

u32 Unit::append_skinning_matrices(std::vector<std::array<f32, 16>>& out) const {
    ensure_pose();
    const BoneData* bd = bone_data();
    if (!bd || pose_.empty() || pose_.size() != bd->bones.size()) {
        return 0;
    }
    const size_t count = pose_.size();
    const size_t start = out.size();
    out.resize(start + count);
    const f32 unscale = bd->model_scale > 0.0f ? 1.0f / bd->model_scale : 1.0f;
    for (size_t i = 0; i < count; ++i) {
        f32 posed[16];
        pose_to_mat4(posed, {vec3_scaled(pose_[i].position, unscale), pose_[i].rotation});
        mat4_multiply(out[start + i].data(), posed, bd->bones[i].inverse_bind_pose.data());
    }
    return static_cast<u32>(count);
}

u32 Unit::compute_skinning_matrices(std::vector<std::array<f32, 16>>& out) const {
    out.clear();
    return append_skinning_matrices(out);
}

std::vector<std::array<f32, 16>> Unit::animated_bone_matrices() const {
    std::vector<std::array<f32, 16>> out;
    if (append_skinning_matrices(out) > 0) {
        return out;
    }
    const BoneData* bd = bone_data();
    if (!bd || bd->bones.empty()) {
        return out;
    }
    static constexpr std::array<f32, 16> kIdentity = {1, 0, 0, 0, 0, 1, 0, 0,
                                                      0, 0, 1, 0, 0, 0, 0, 1};
    out.assign(bd->bones.size(), kIdentity);
    return out;
}

u32 Unit::animated_bone_count() const {
    const BoneData* bd = bone_data();
    return bd ? static_cast<u32>(bd->bones.size()) : 0u;
}

BonePose Unit::bone_pose(i32 bone) const {
    const BoneData* bd = bone_data();
    if (!bd || !bd->is_valid(bone)) return {};
    if (manipulators_deferred_ && bone_affected_by_manipulators(bone)) {
        const_cast<Unit*>(this)->run_deferred_pure_manipulators(
            static_cast<f32>(SimState::SECONDS_PER_TICK));
    }
    if (!in_manipulator_tick_ && pose_awaited()) {
        if (bone_affected_by_deferred_pose(bone)) {
            ensure_pose();
        } else {
            const BoneInfo& info = bd->bones[static_cast<size_t>(bone)];
            return {vec3_scaled(info.world_position, bd->model_scale), info.world_rotation};
        }
    }
    if (static_cast<size_t>(bone) < pose_.size()) return pose_[static_cast<size_t>(bone)];
    const BoneInfo& info = bd->bones[static_cast<size_t>(bone)];
    return {vec3_scaled(info.world_position, bd->model_scale), info.world_rotation};
}

Vector3 Unit::bone_world_position(i32 bone) const {
    const BoneData* bd = bone_data();
    if (!bd || !bd->is_valid(bone)) {
        return pending_position();
    }
    return posed_bone(*bd, bone).position;
}

Vector3 Unit::bone_world_forward(i32 bone) const {
    constexpr Vector3 kAhead{0.0f, 0.0f, 1.0f};
    const BoneData* bd = bone_data();
    if (!bd || !bd->is_valid(bone)) {
        return quat_rotate(pending_orientation(), kAhead);
    }
    return quat_rotate(posed_bone(*bd, bone).rotation, kAhead);
}

Quaternion Unit::bone_world_rotation(i32 bone) const {
    const BoneData* bd = bone_data();
    if (!bd || !bd->is_valid(bone)) {
        return pending_orientation();
    }
    return posed_bone(*bd, bone).rotation;
}

BonePose Unit::bone_world_transform(i32 bone) const {
    const BoneData* bd = bone_data();
    if (bd && bd->is_valid(bone)) {
        return posed_bone(*bd, bone);
    }
    const f32 up = bone == -1 ? size_y_ * 0.5f : 0.0f;
    return compose_moho({pending_position(), pending_orientation()},
                        {{0.0f, up, 0.0f}, Quaternion{}});
}

BonePose Unit::posed_bone(const BoneData& bd, i32 bone) const {
    if (manipulators_deferred_ && bone_affected_by_manipulators(bone)) {
        const_cast<Unit*>(this)->run_deferred_pure_manipulators(
            static_cast<f32>(SimState::SECONDS_PER_TICK));
    }
    bool use_posed = true;
    if (!in_manipulator_tick_ && pose_awaited()) {
        if (bone_affected_by_deferred_pose(bone)) {
            ensure_pose();
        } else {
            use_posed = false;
        }
    }
    if (use_posed) {
        use_posed = !pose_.empty() && pose_locals_.local.size() == bd.bones.size();
    }
    return posed_bone_impl(bd, bone, use_posed);
}

BonePose Unit::posed_bone_impl(const BoneData& bd, i32 bone, bool use_posed) const {
    const auto i = static_cast<size_t>(bone);
    const BonePose local = use_posed
                               ? pose_locals_.local[i]
                               : BonePose{vec3_scaled(bd.bones[i].local_position, bd.model_scale),
                                          bd.bones[i].local_rotation};
    const i32 parent = bd.bones[i].parent_index;
    const bool model_space = use_posed && pose_locals_.in_model_space(i);
    if (model_space || parent < 0 || static_cast<size_t>(parent) >= i) {
        return compose_moho(local, {pending_position(), pending_orientation()});
    }
    return compose_moho(local, posed_bone_impl(bd, parent, use_posed));
}

i32 Unit::target_point_count() const {
    const BoneData* bd = bone_data();
    return bd ? static_cast<i32>(bd->target_bones.size()) : 0;
}

Vector3 Unit::target_point(i32 index) const {
    // FAF's patched exe aims a negative index at the collision box's centre
    // (FA-Binary-Patches hooks/CollisionOffsetFix.hook: Moho's
    // Entity::GetBoneWorldTransform(-1)): the blueprint's CollisionOffset,
    // SizeY/2 up, turned with the unit where it stands. Moho's own is SizeY/2
    // above where the unit moves to this tick, as below.
    if (index < 0 && registry() && registry()->faf_exe()) {
        const CollisionShape& bp = default_collision_shape();
        const Vector3 anchor = bp.type == CollisionShapeType::BOX
                                   ? Vector3{bp.cx, bp.cy, bp.cz}
                                   : Vector3{0.0f, size_y_ * 0.5f, 0.0f};
        const Vector3 c = quat_rotate(orientation(), anchor);
        return {position().x + c.x, position().y + c.y, position().z + c.z};
    }
    const BoneData* bd = bone_data();
    i32 bone = -1;
    if (index >= 0 && bd && !bd->target_bones.empty()) {
        const auto last = static_cast<i32>(bd->target_bones.size()) - 1;
        bone = bd->target_bones[static_cast<size_t>(std::min(index, last))];
    }
    return bone_world_transform(bone).position;
}

i32 Unit::pick_target_point(SimRandom& rng) const {
    const i32 count = target_point_count();
    if (count == 0) return -1;
    return static_cast<i32>(rng.next_int(0, count - 1));
}

bool Unit::pick_target_point_by_water(SimRandom* rng, f32 water, bool above, i32& out) const {
    out = -1;
    const i32 count = target_point_count();
    if (count == 0) return above ? position().y > water : position().y <= water;
    // Moho's test is strict both ways: a point at the surface is neither.
    std::vector<i32> candidates;
    for (i32 i = 0; i < count; ++i) {
        const f32 y = target_point(i).y;
        if (above ? y > water : y < water) candidates.push_back(i);
    }
    if (candidates.empty()) return false;
    if (rng) {
        const auto last = static_cast<i64>(candidates.size()) - 1;
        out = candidates[static_cast<size_t>(rng->next_int(0, last))];
    }
    return true;
}

Vector3 Unit::bone_world_point(i32 bone, const Vector3& local) const {
    Vector3 model = local;
    const BoneData* bd = bone_data();
    if (bd && bd->is_valid(bone)) {
        const BonePose pose = bone_pose(bone);
        const Vector3 turned = quat_rotate(pose.rotation, local);
        model = {pose.position.x + turned.x, pose.position.y + turned.y,
                 pose.position.z + turned.z};
    }
    const Vector3 offset = quat_rotate(pending_orientation(), model);
    const Vector3& at = pending_position();
    return {at.x + offset.x, at.y + offset.y, at.z + offset.z};
}

// ---------------------------------------------------------------------------
// Silo (M206)
// ---------------------------------------------------------------------------

namespace {

/// self:method(weapon) on the unit's script, recording a failure in tests.
void call_with_weapon(lua_State* L, const Unit& unit, const char* method, const Weapon& weapon) {
    if (!L || unit.lua_table_ref() < 0) return;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, unit.lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, method);
    lua_gettable(L, self);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        if (weapon.lua_table_ref >= 0) lua_rawgeti(L, LUA_REGISTRYINDEX, weapon.lua_table_ref);
        else lua_pushnil(L);
        if (lua_pcall(L, 2, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                std::string(method) + " error: " + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
    }
    lua_settop(L, top);
}

/// self:method() on the unit's script as a number, 0 if it fails (logged, as Moho's RunScript).
f32 script_number(lua_State* L, const Unit& unit, const char* method, f32 unscripted) {
    if (!L || unit.lua_table_ref() < 0) {
        return unscripted;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, unit.lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, method);
    lua_gettable(L, self);
    f32 value = 0.0f;
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        if (lua_pcall(L, 1, 1, 0) != 0) {
            log_script_warning(&unit, method, lua_tostring(L, -1));
        } else if (lua_type(L, -1) == LUA_TNUMBER) {
            value = static_cast<f32>(lua_tonumber(L, -1));
        }
    }
    lua_settop(L, top);
    return value;
}

/// A projectile blueprint's Economy: its build time and costs (zero when
/// it has none).
struct MissileCost {
    f64 build_time = 0;
    f64 energy = 0;
    f64 mass = 0;
};
MissileCost missile_cost(lua_State* L, const std::string& projectile_bp_id) {
    MissileCost cost;
    if (!L || projectile_bp_id.empty()) return cost;
    const int top = lua_gettop(L);
    if (!blueprints::push_blueprint(L, projectile_bp_id)) return cost;
    lua_pushstring(L, "Economy");
    lua_rawget(L, -2);
    if (lua_istable(L, -1)) {
        const int econ = lua_gettop(L);
        for (auto [key, out] :
             {std::pair{"BuildTime", &cost.build_time}, std::pair{"BuildCostEnergy", &cost.energy},
              std::pair{"BuildCostMass", &cost.mass}}) {
            lua_pushstring(L, key);
            lua_rawget(L, econ);
            if (lua_type(L, -1) == LUA_TNUMBER) *out = lua_tonumber(L, -1);
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);
    return cost;
}

} // namespace

Weapon* Unit::silo_weapon(bool nuke) const {
    const auto last = std::find_if(weapons_.rbegin(), weapons_.rend(), [nuke](const auto& w) {
        return w->counted_projectile && !w->projectile_bp_id.empty() && w->nuke_weapon == nuke;
    });
    return last == weapons_.rend() ? nullptr : last->get();
}

i32 Unit::silo_max_storage(bool nuke) const {
    const Weapon* w = silo_weapon(nuke);
    return w ? w->max_projectile_storage : 0;
}

i32 Unit::silo_build_count(bool nuke) const {
    if (!silo_) return 0;
    return static_cast<i32>(std::count(silo_->silo_orders.begin(), silo_->silo_orders.end(), nuke));
}

bool Unit::order_silo_build(bool nuke) {
    const Weapon* weapon = silo_weapon(nuke);
    if (!weapon || !weapon->enabled ||
        silo_ammo(nuke) + silo_build_count(nuke) >= weapon->max_projectile_storage) {
        return false;
    }
    ensure_silo().silo_orders.push_back(nuke);
    return true;
}

void Unit::update_silo(lua_State* L, bool billed) {
    if (paused_) {
        return;
    }
    switch (silo_ ? silo_->silo_build.stage : SiloStage::Idle) {
    case SiloStage::Idle:
        if (silo_ && !silo_->silo_orders.empty()) {
            silo_->silo_build.stage = SiloStage::Prepare;
        } else if (auto_mode_ && !order_silo_build(false)) {
            order_silo_build(true);
        }
        return;
    case SiloStage::Prepare: prepare_silo_build(L); return;
    case SiloStage::Active: lay_silo_segment(billed); return;
    case SiloStage::Finish: finish_silo_build(L); return;
    }
}

void Unit::prepare_silo_build(lua_State* L) {
    auto& s = *silo_;
    SiloBuild& b = s.silo_build;
    if (s.silo_orders.empty()) {
        b.stage = SiloStage::Idle;
        return;
    }
    const bool nuke = s.silo_orders.front();
    Weapon* weapon = silo_weapon(nuke);
    const MissileCost cost = weapon ? missile_cost(L, weapon->projectile_bp_id) : MissileCost{};
    if (cost.build_time <= 0) {
        s.silo_orders.pop_front();
        b.stage = SiloStage::Idle;
        return;
    }
    const f32 rate = std::max(0.1f, script_number(L, *this, "GetEconomyBuildRate", build_rate_));
    const f32 energy_adj = script_number(L, *this, "GetEnergyBuildAdjMod", 1.0f);
    const f32 mass_adj = script_number(L, *this, "GetMassBuildAdjMod", 1.0f);
    b.weapon = weapon->weapon_index;
    b.nuke = nuke;
    b.build_time = cost.build_time;
    b.energy = cost.energy;
    b.mass = cost.mass;
    b.segments = static_cast<f32>(cost.build_time) * 10.0f / rate;
    b.segment_cost = {static_cast<f32>(cost.mass) * mass_adj / b.segments,
                      static_cast<f32>(cost.energy) * energy_adj / b.segments};
    economy().silo_request = EconRequest{b.segment_cost, {}};
    b.stage = SiloStage::Active;
    set_silo_upkeep(b.segment_cost);
    set_unit_state("SiloBuildingAmmo", true);
    call_with_weapon(L, *this, "OnSiloBuildStart", *weapon);
}

void Unit::lay_silo_segment(bool billed) {
    SiloBuild& b = silo_->silo_build;
    const std::optional<EconValue> paid =
        billed ? economy().silo_request.take() : std::optional<EconValue>{EconValue{}};
    if (paid) {
        set_maintenance_cost(b.segment_cost);
        economy().spend(*paid, SimState::SECONDS_PER_TICK);
        if (!is_building() && !enhancing_) {
            work_progress_ = b.progress();
        }
        b.laid += 1.0f;
    }
    if (b.laid >= b.segments) {
        b.stage = SiloStage::Finish;
    }
}

void Unit::finish_silo_build(lua_State* L) {
    auto& s = *silo_;
    set_silo_upkeep({});
    set_unit_state("SiloBuildingAmmo", false);
    if (!is_building() && !enhancing_) {
        work_progress_ = 0;
    }
    if (!s.silo_orders.empty()) {
        const bool nuke = s.silo_orders.front();
        const auto index = static_cast<size_t>(s.silo_build.weapon);
        if (index < weapons_.size()) {
            call_with_weapon(L, *this, "OnSiloBuildEnd", *weapons_[index]);
            if (!in_registry()) {
                return;
            }
            call_with_weapon(L, *this, "OnNukeArmed", *weapons_[index]);
            if (!in_registry()) {
                return;
            }
        }
        give_silo_ammo(nuke, 1);
        spdlog::debug("Silo: {} #{} built a {} missile ({} stored)", unit_id_, entity_id(),
                      nuke ? "nuclear" : "tactical", silo_ammo(nuke));
        if (!s.silo_orders.empty()) {
            s.silo_orders.pop_front();
        }
        s.silo_build.laid = 0.0f;
    }
    s.silo_build.stage = SiloStage::Idle;
}

void Unit::set_silo_upkeep(EconValue per_tick) {
    if (!economy_ && per_tick.mass == 0.0f && per_tick.energy == 0.0f) {
        return;
    }
    auto& ec = economy();
    ec.silo_mass = static_cast<f64>(per_tick.mass) / SimState::SECONDS_PER_TICK;
    ec.silo_energy = static_cast<f64>(per_tick.energy) / SimState::SECONDS_PER_TICK;
    ec.maintenance_cost = per_tick;
}

void Unit::abandon_silo_build() {
    if (!silo_) {
        return;
    }
    if (economy_) {
        economy_->silo_request = {};
    }
    if (silo_building()) {
        set_silo_upkeep({});
        set_unit_state("SiloBuildingAmmo", false);
        if (!is_building() && !enhancing_) {
            work_progress_ = 0;
        }
    }
    silo_->silo_build.stage = SiloStage::Idle;
    silo_->silo_build.laid = 0.0f;
}

void Unit::stop_silo_build(lua_State* L) {
    if (std::none_of(weapons_.begin(), weapons_.end(),
                     [](const auto& w) { return w->counted_projectile; })) {
        return;
    }
    if (auto_mode_) {
        auto_mode_ = false;
        call_lua_method(L, "OnAutoModeOff");
        repeat_queue_ = true;
        if (order_step_ended()) {
            return;
        }
    }
    work_progress_ = 0;
    if (!silo_) {
        return;
    }
    SiloBuild& b = silo_->silo_build;
    if (b.stage == SiloStage::Prepare || b.stage == SiloStage::Active) {
        set_silo_upkeep({});
    }
    set_unit_state("SiloBuildingAmmo", false);
    b.stage = SiloStage::Idle;
    silo_->silo_orders.clear();
    b.laid = 0.0f;
}

void Unit::run_stop(lua_State* L) {
    stop_attacker(L);
    if (order_step_ended() || dying_) {
        return;
    }
    stop_silo_build(L);
}

void Unit::set_silo_blocks(i32 blocks) {
    if (silo_ || blocks != 0) {
        ensure_silo().silo_build.laid = static_cast<f32>(blocks);
    }
}

void Unit::end_silo_assist(lua_State* L, EntityRegistry& registry) {
    const EntityId silo = std::exchange(silo_assist_id_, EntityId());
    aim_builder_arms(nullptr, L);
    if (!is_building() && !is_reclaiming() && !is_repairing() && !is_capturing() && !enhancing_) {
        if (economy_) {
            economy_->consumption_energy = 0;
            economy_->consumption_mass = 0;
            economy_->consumption_active = false;
        }
        work_progress_ = 0;
    }
    set_unit_state("Repairing", false);
    tell_stop_build(*this, L, lua_ref_of(registry, silo), "Repair");
}

void Unit::assist_silo_build(f32 rate, f64 dt, f32 efficiency) {
    if (!silo_building()) {
        return;
    }
    SiloBuild& b = silo_->silo_build;
    const f64 step = static_cast<f64>(rate) * dt / b.build_time * efficiency;
    b.laid = std::min(b.segments, b.laid + static_cast<f32>(step * b.segments));
    if (!is_building() && !enhancing_) {
        work_progress_ = b.progress();
    }
    if (b.laid >= b.segments) {
        b.stage = SiloStage::Finish;
    }
}

Weapon* Unit::overcharge_weapon() const {
    for (const auto& w : weapons_) {
        if (w->overcharge) return w.get();
    }
    return nullptr;
}

void Unit::settle_interrupted_orders(lua_State* L) {
    const UnitCommand* head = command_queue_.empty() ? nullptr : &command_queue_.front();
    if (teleporting_ && !(head && head->type == CommandType::Teleport && head->started)) {
        teleporting_ = false;
        surface_collision_ = true;
        call_lua_method(L, "OnFailedTeleport");
    }
}

i32 Unit::launch_weapon(bool nuke) const {
    const auto it = std::find_if(weapons_.begin(), weapons_.end(), [nuke](const auto& w) {
        return w->manual_fire && !w->overcharge && w->nuke_weapon == nuke;
    });
    return it == weapons_.end() ? -1 : static_cast<i32>(it - weapons_.begin());
}

const UnitCommand* Unit::launch_order_for(const Weapon& w) const {
    if (command_queue_.empty()) return nullptr;
    const UnitCommand& head = command_queue_.front();
    if (head.launched) return nullptr;
    if (head.type == CommandType::Overcharge) {
        return head.started && head.engaged && overcharge_weapon() == &w ? &head : nullptr;
    }
    return nullptr;
}

UnitCommand* Unit::launch_order_for(const Weapon& w) {
    return const_cast<UnitCommand*>(std::as_const(*this).launch_order_for(w));
}

void Unit::destroy_all_manipulators() {
    manipulators_.clear();
    pose_order_.clear();
    rebuild_manipulator_flags();
    pose_order_dirty_ = true;
    pose_state_.store(kPoseDirty, std::memory_order_release);
}

} // namespace osc::sim
