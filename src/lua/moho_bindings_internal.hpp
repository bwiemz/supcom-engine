#pragma once

// What the binding files share (M191): moho_bindings.cpp's helpers, the
// class files' (lua/bindings/) and the user bindings'. Internal to the Lua
// libraries: not an API.

#include "core/types.hpp"
#include "sim/entity_id.hpp"
#include "sim/lua_keys.hpp"
#include "sim/lua_sim.hpp"

#include <functional>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <lua.h>
}

namespace osc::audio {
class SoundManager;
}

namespace osc::sim {
class ArmyBrain;
class Entity;
class Manipulator;
class Platoon;
class Projectile;
class SimCallbackQueue;
class SimState;
class Unit;
class Weapon;
struct BoneData;
struct EntityRecord;
struct ReconBlip;
struct UnitCommand;
struct Vector3;
struct WorldSnapshot;
} // namespace osc::sim

namespace osc::ui {
class UIControl;
class UIControlRegistry;
class WorldView;
} // namespace osc::ui

namespace osc::lua {

using sim::get_sim;
sim::Entity* check_entity(lua_State* L, int idx = 1);
/// The live recon blip a handle names, or null: Moho's blip is an entity of its own.
const sim::ReconBlip* check_blip_handle(lua_State* L, int idx);
ui::UIControl* check_control(lua_State* L, int idx = 1);
/// Make `parent` a new control's parent, as Moho's CMauiControl constructor
/// does: linked last among its children, then SetHidden(parent's flag),
/// which runs the control's OnHide (FAF's Grid guards against this early
/// call).
void attach_to_parent(lua_State* L, ui::UIControl& ctrl, ui::UIControl& parent);
ui::WorldView* check_world_view(lua_State* L, int idx = 1);
ui::UIControlRegistry* get_ui_registry(lua_State* L);
/// ClearFrame(head): Moho's user-state global, with the controls' bindings.
int l_ClearFrame(lua_State* L);
sim::SimCallbackQueue* get_callback_queue(lua_State* L);
/// Push a unit as the UI state sees it (a UserUnit), or nil.
void push_unit_for_ui(lua_State* L, sim::Entity* entity);
/// Push an entity's blueprint table; false (nothing pushed) without one.
bool push_entity_blueprint(lua_State* L, const sim::Entity* e);
void to_coord_tail(sim::Entity& e);
/// A LazyVar field `name` on the table at `self_idx`.
void create_lazyvar(lua_State* L, int self_idx, const char* name);
/// Run a new control's OnInit, as Moho's constructors do.
void call_on_init(lua_State* L, int self_idx, const char* what);
/// Call LazyVar:Set(value) on self[name] (errors ignored).
void set_lazyvar_value(lua_State* L, int self_idx, const char* name, f32 value);
/// A table {x, y, z} (or {x, z}) at `idx`: its x and z.
bool read_xz(lua_State* L, int idx, f32& x, f32& z);
/// A player's order for these units, through the command path.
void issue_player_order(lua_State* L, const std::vector<sim::EntityId>& ids,
                        const sim::UnitCommand& cmd, bool clear);
/// A targetless order by its UI name (RULEUCC_Stop, ...), told to OnCommandIssued if `tell`;
/// false for one the engine can't give.
bool issue_targetless_order(lua_State* L, const std::vector<sim::EntityId>& ids,
                            const std::string& name, int data, bool clear, bool tell = true,
                            const std::string& blueprint = {});
/// The command name the UI gives an order (e.g. "Stop" for RULEUCC_Stop).
std::string ui_command_name(const char* name);
/// report_command_issued for a UI script's order with no target, its Lua data
/// at `data` (0: none) the LuaParams.
void report_script_order(lua_State* L, const std::string& type,
                         const std::vector<sim::EntityId>& ids, bool clear, int data,
                         const std::string& blueprint = {});

// ── Shared by the binding files (M191 step 2: moho_bindings.cpp split by
// class into lua/bindings/) ──

/// A binding method: its Lua name and C function.
struct MethodEntry {
    const char* name;
    lua_CFunction func;
};

/// Pre-size a Lua table with `narr` array slots and `nrec` hash slots.
inline void osc_createtable(lua_State* L, int narr, int nrec) {
    lua_createtable(L, narr, nrec);
}

/// Push a 3-element vector table `{x, y, z}` with the shared vector metatable.
void osc_pushvec3(lua_State* L, f32 x, f32 y, f32 z);

/// Single-pass lookup of `_c_object`, `_c_sim_gen`, and `_c_unit` on table at `idx`.
struct CObjectFields {
    void* c_object = nullptr;
    void* c_unit = nullptr;
    u32 sim_gen = 0;
    bool has_c_object = false; // true when _c_object is a lightuserdata (even if nullptr)
    bool has_sim_gen = false;
};

/// Returns true if `idx` is a table and populates `out`.
bool osc_get_cobject(lua_State* L, int idx, CObjectFields& out);

/// Fast direct Table* lookup for callers that only need `_c_object` userdata.
inline void* osc_rawget_cobject(lua_State* L, int idx) {
    void* obj = nullptr;
    const unsigned int flags = lua_get_cobject(L, idx, &obj, nullptr, nullptr);
    return (flags & LUA_COBJECT_OBJ) != 0 ? obj : nullptr;
}

// lua/moho_bindings.cpp
sim::Unit* check_unit(lua_State* L, int idx = 1);
sim::Weapon* check_weapon(lua_State* L, int idx = 1);
sim::Platoon* check_platoon(lua_State* L, int idx = 1);
audio::SoundManager* get_sound_mgr(lua_State* L);
bool extract_sound_table(lua_State* L, int idx, std::string& bank, std::string& cue,
                         std::string* lod_cutoff = nullptr);
void push_vector3(lua_State* L, const sim::Vector3& v);
/// A Vector2 as Moho returns one (SCR_ToLua<Wm3::Vector2f>).
void push_vector2(lua_State* L, f32 x, f32 y);
/// A direction as three numbers, the way retail's bindings return it (see
/// entity_GetBoneDirection); returns 3.
int push_direction(lua_State* L, const sim::Vector3& v);
/// A UI unit object for unit `id` of `army` (a handle by id; UserUnit's
/// methods). push_unit_for_ui makes one from a live entity.
void push_user_unit(lua_State* L, sim::EntityId id, i32 army);
/// Moho's user-side idle test (UserUnit::Tick, SelectUnitsByCategory), with the orders given and
/// not yet run.
std::function<bool(const sim::Unit&)> user_idle_test(lua_State* L);
/// The world as the UI sees it: the sim's current tick, captured the first
/// time the UI asks after each tick (lua/bindings/ui/user_unit.cpp).
const sim::WorldSnapshot* ui_world(lua_State* L);
/// Whether the session of focus army `focus` holds `r`: an observer's (-1) everything; a
/// player's their army's units, the recon blips their army holds, and anything not a unit.
bool session_holds(const sim::WorldSnapshot& world, const sim::EntityRecord& r, int focus);
/// IsDestroyed(obj) in the UI state: Moho's rule -- true unless obj holds a
/// live C object (a _c_object that isn't null, or a unit the UI's tick still
/// shows). FAF's UI asks it of nil controls.
int ui_is_destroyed(lua_State* L);
/// GetBlueprint(unit) in the UI state: the unit's blueprint, as its
/// GetBlueprint method gives it (Moho's cfunc_GetBlueprintUserL).
int ui_GetBlueprint(lua_State* L);
/// Raises Moho's error for a value at `idx` that isn't the game object a
/// function wants (as SCR_FromLua's do).
int game_object_error(lua_State* L, int idx);
/// The UI unit object at `idx` as the UI's tick shows it; null for anything
/// else, or once it is gone.
const sim::EntityRecord* user_unit_record(lua_State* L, int idx);
/// The recon blip a UI unit object at `idx` is, as the UI's tick shows it; else null.
const sim::EntityRecord* user_blip_record(lua_State* L, int idx);
f32 get_unit_threat_for_type(const sim::Unit* unit, const char* type);
void request_world_sound(lua_State* L, const sim::Entity& e, std::string_view bank,
                         std::string_view cue, std::string_view lod_cutoff);
/// Whose error a name no bone has raises: ENTSCR_ResolveBoneIndex's, CAniActor::ResolveBoneIndex's
/// or the animator's own (func_GetAnimationBone).
enum class UnknownBone { Entity, Actor, Animator };
/// The bone a string argument names. One that names none raises `error`, or, on a skeleton that
/// stands in for a missing model, gives `fallback`.
i32 named_bone_arg(lua_State* L, int arg, const sim::BoneData& bones, i32 fallback,
                   UnknownBone error = UnknownBone::Entity);
/// The bone an argument names (named_bone_arg) or numbers. Bone 0 for anything else, and for an
/// entity with no skeleton.
i32 resolve_bone_index(const sim::Entity* e, lua_State* L, int arg,
                       UnknownBone error = UnknownBone::Entity);
/// What one of Moho's draw scale units is in the entity's scale: 1 over a
/// projectile's Display.UniformScale (Moho's draw scale starts there; the
/// entity's scale here multiplies it), else 1.
f32 draw_scale_unit(lua_State* L, const sim::Entity& e);
sim::Vector3 bone_world_position(const sim::Entity* e, i32 bone_idx);
bool under_water(const sim::SimState* sim, const sim::Vector3& p);
/// Its blueprint's Physics on `p`; the speed it is launched at.
f32 apply_script_projectile_physics(lua_State* L, sim::Projectile& p);
std::string lowercase_arg(lua_State* L, int idx);
sim::Manipulator* check_manip_base(lua_State* L);
int been_destroyed_check(lua_State* L);
std::pair<i32, i32> read_dds_dimensions(lua_State* L, const std::string& path);
/// A UI texture's size as Moho takes it: the file's less a border of
/// `border` pixels each side, one unless given (FA's UI textures carry one,
/// which Moho neither counts nor draws)
std::pair<i32, i32> ui_texture_dimensions(lua_State* L, const std::string& path, i32 border = 1);
/// The colour at stack index `idx`, as Moho's SCR_DecodeColor decodes it;
/// a Lua error for an unknown one.
u32 check_color(lua_State* L, int idx);
void update_font_metrics(ui::UIControl* ctrl);
void update_text_advance(ui::UIControl* ctrl);
void push_font_lazyvars(lua_State* L, int self_idx, ui::UIControl* ctrl);

// lua/bindings/sim/entity.cpp
int entity_IsValidBone(lua_State* L);
int entity_GetBoneDirection(lua_State* L);
int entity_GetHeading(lua_State* L);
int entity_Destroy(lua_State* L);
int entity_Kill(lua_State* L);
int entity_SetMesh(lua_State* L);
int entity_SetCollisionShape(lua_State* L);
int entity_RevertCollisionShape(lua_State* L);
int entity_SetUnSelectable(lua_State* L);
int entity_SetDoNotTarget(lua_State* L);
int entity_SetReclaimable(lua_State* L);
bool sound_arg(lua_State* L, int idx, std::string& bank, std::string& cue);

// lua/bindings/sim/aipersonality.cpp
/// Push a brain's personality object (brain:GetPersonality()), made as it
/// is first asked for.
void push_brain_personality(lua_State* L, const sim::ArmyBrain& brain);

// lua/bindings/sim/manipulators.cpp
int sequence_count(lua_State* L, int table_idx);

// lua/bindings/sim/unit.cpp
bool unit_is_idle(const sim::Unit& u);
bool unit_is_idle_but_orders(const sim::Unit& u);

/// The classes' method tables (register_moho_bindings makes moho.* of them).
extern const MethodEntry aibrain_methods[];
extern const MethodEntry aipersonality_methods[];
extern const MethodEntry aim_manipulator_methods[];
extern const MethodEntry animation_manipulator_methods[];
extern const MethodEntry blip_methods[];
extern const MethodEntry builder_arm_methods[];
extern const MethodEntry camera_methods[];
extern const MethodEntry collision_beam_methods[];
extern const MethodEntry entity_category_methods[];
extern const MethodEntry entity_methods[];
extern const MethodEntry ieffect_methods[];
extern const MethodEntry manipulator_methods[];
extern const MethodEntry navigator_methods[];
extern const MethodEntry platoon_methods[];
extern const MethodEntry projectile_methods[];
extern const MethodEntry prop_methods[];
extern const MethodEntry motor_falldown_methods[];
extern const MethodEntry rotate_manipulator_methods[];
extern const MethodEntry script_task_methods[];
extern const MethodEntry shield_methods[];
extern const MethodEntry slide_manipulator_methods[];
extern const MethodEntry ui_bitmap_methods[];
extern const MethodEntry ui_border_methods[];
extern const MethodEntry ui_control_methods[];
extern const MethodEntry ui_cursor_methods[];
extern const MethodEntry ui_discovery_methods[];
extern const MethodEntry ui_dragger_methods[];
extern const MethodEntry ui_edit_methods[];
extern const MethodEntry ui_frame_methods[];
extern const MethodEntry ui_histogram_methods[];
extern const MethodEntry ui_item_list_methods[];
extern const MethodEntry ui_lobby_methods[];
extern const MethodEntry ui_map_preview_methods[];
extern const MethodEntry ui_movie_methods[];
extern const MethodEntry ui_scrollbar_methods[];
extern const MethodEntry ui_text_methods[];
extern const MethodEntry ui_wlduiprovider_methods[];
extern const MethodEntry ui_world_mesh_methods[];
extern const MethodEntry ui_worldview_methods[];
extern const MethodEntry unit_methods[];
/// The UI state's unit objects (lua/bindings/ui/user_unit.cpp).
extern const MethodEntry user_unit_methods[];
extern const MethodEntry weapon_methods[];

} // namespace osc::lua
