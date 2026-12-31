#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "app/app_internal.hpp"
#include "core/test_status.hpp"
#include "lua/engine_stats.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/user_bindings.hpp"
#include "renderer/command_feedback.hpp"
#include "renderer/renderer.hpp"
#include "sim/sim_state.hpp"
#include "ui/lazyvar.hpp"
#include "ui/ui_control.hpp"
#include "ui/console.hpp"
#include "ui/keymap.hpp"
#include "ui/scroll.hpp"
#include "ui/edit_text.hpp"
#include "ui/ui_dispatch.hpp"
#include "ui/world_view.hpp"
#include "vfs/directory_mount.hpp"
#include "vfs/virtual_file_system.hpp"
#include "support/memory_mount.hpp"
#include "support/temp_path.hpp"
#include "support/tiny_movie.hpp"
#include "support/vulkan_device.hpp"
#include "video/movie_player.hpp"

#include <GLFW/glfw3.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

TEST_CASE("Control:Destroy is safe from its own OnDestroy", "[ui][lua]") {
    // Moho destroys a control's children with it, calling each OnDestroy.
    // Scripts destroy things from OnDestroy -- themselves, their parent --
    // which must not re-run a teardown already in progress (twice-run
    // OnDestroy, a registry ref freed twice, or endless recursion).
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    auto result = lua.do_string(R"(
        destroyed = { a = 0, b = 0, c = 0 }
        local function make(parent, name)
            local c = {}
            setmetatable(c, { __index = moho.control_methods })
            InternalCreateGroup(c, parent)
            c.OnDestroy = function(self) destroyed[name] = destroyed[name] + 1 end
            return c
        end
        local a = make(GetFrame(0), 'a')
        local b = make(a, 'b')
        make(b, 'c')
        b.OnDestroy = function(self)
            destroyed.b = destroyed.b + 1
            a:Destroy()       -- the parent, mid-teardown
            self:Destroy()    -- itself, mid-teardown
        end
        a:Destroy()
        a:Destroy()           -- already gone: a no-op
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    lua_getglobal(L, "destroyed");
    for (const char* name : {"a", "b", "c"}) {
        INFO(name);
        lua_pushstring(L, name);
        lua_rawget(L, -2);
        CHECK(lua_tonumber(L, -1) == 1.0);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

TEST_CASE("Each control constructor runs the control's OnInit, as Moho's do", "[ui][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    const char* kControls[] = {"Group", "Frame",      "Bitmap",    "Text",
                               "Edit",  "ItemList",   "Scrollbar", "Border",
                               "Movie", "MapPreview", "Histogram"};
    for (const char* name : kControls) {
        INFO(name);
        auto result = lua.do_string(std::string(R"(
            inited = false
            local c = setmetatable({}, { __index = { OnInit = function(self) inited = true end } })
            InternalCreate)") + name +
                                    "(c, GetFrame(0))");
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
        lua_State* L = lua.raw();
        lua_getglobal(L, "inited");
        CHECK(lua_toboolean(L, -1));
        lua_pop(L, 1);
    }
}

TEST_CASE("A WorldMesh shows its mesh where its stance puts it once unhidden, until destroyed",
          "[ui][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    auto result = lua.do_string(R"(
        flag = setmetatable({}, { __index = moho.world_mesh_methods })
        InternalCreateWorldMesh(flag)
        meshless_hidden = flag:IsHidden()
        flag:SetMesh({
            MeshName = '/meshes/game/Rally_lod0.scm',
            TextureName = '/meshes/game/Rally_albedo.dds',
            ShaderName = 'RallyPoint',
            UniformScale = 0.10
        })
        flag:SetLifetimeParameter(10)
        flag:SetStance({12, 3, 45})
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(osc::renderer::shown_world_meshes(registry).empty());
    REQUIRE(lua.do_string("return meshless_hidden, flag:IsHidden()").ok());
    CHECK_FALSE(lua_toboolean(lua.raw(), -2));
    CHECK(lua_toboolean(lua.raw(), -1));
    lua_pop(lua.raw(), 2);

    REQUIRE(lua.do_string("flag:SetHidden(false)").ok());
    const auto shown = osc::renderer::shown_world_meshes(registry);
    REQUIRE(shown.size() == 1);
    CHECK(shown[0].spec.mesh_name == "/meshes/game/Rally_lod0.scm");
    CHECK(shown[0].spec.texture_name == "/meshes/game/Rally_albedo.dds");
    CHECK(shown[0].spec.shader_name == "RallyPoint");
    CHECK_THAT(shown[0].spec.uniform_scale, Catch::Matchers::WithinAbs(0.1, 1e-6));
    CHECK(shown[0].lifetime == 10.0f);
    CHECK(shown[0].spec.position.x == 12.0f);
    CHECK(shown[0].spec.position.y == 3.0f);
    CHECK(shown[0].spec.position.z == 45.0f);

    REQUIRE(lua.do_string("flag:Destroy()").ok());
    CHECK(osc::renderer::shown_world_meshes(registry).empty());
}

TEST_CASE("Destroying the root frame clears it but keeps it", "[ui][lua]") {
    // Retail's Load and replay dialogs, opened in a game, destroy the
    // control they were opened over -- GetFrame(0) -- as they leave for the
    // next game. The next game builds its interface on the same frame.
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    auto result = lua.do_string(R"(
        local function make(parent)
            local c = {}
            setmetatable(c, { __index = moho.control_methods })
            InternalCreateGroup(c, parent)
            return c
        end
        local panel = make(GetFrame(0))
        make(panel)
        panel_gone = false
        panel.OnDestroy = function(self) panel_gone = true end
        -- A frame's Destroy is Control's (retail's Frame class derives it).
        moho.control_methods.Destroy(GetFrame(0))
        if not panel_gone then error('what the frame held survived') end
        local after = make(GetFrame(0))
        if moho.control_methods.GetParent(after) ~= GetFrame(0) then
            error('the frame no longer takes children')
        end
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_root_frame");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    auto* root = static_cast<osc::ui::UIControl*>(lua_touserdata(L, -1));
    lua_pop(L, 2);
    REQUIRE(root != nullptr);
    CHECK_FALSE(root->destroyed());
    CHECK(root->children().size() == 1);
}

namespace {
osc::ui::UIControl* control_of(lua_State* L, const char* global) {
    lua_getglobal(L, global);
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    auto* c = static_cast<osc::ui::UIControl*>(lua_touserdata(L, -1));
    lua_pop(L, 2);
    return c;
}
} // namespace

TEST_CASE("UI hit-testing picks the deepest control as Moho does", "[ui][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    // Plain numbers stand in for the layout LazyVars (no LazyVar module here).
    auto result = lua.do_string(R"(
        local function box(parent, l, t, r, b, depth)
            local c = {}
            setmetatable(c, { __index = moho.control_methods })
            InternalCreateGroup(c, parent)
            rawset(c, 'Left', l) rawset(c, 'Top', t)
            rawset(c, 'Right', r) rawset(c, 'Bottom', b)
            rawset(c, 'Width', r - l) rawset(c, 'Height', b - t)
            rawset(c, 'Depth', depth)
            return c
        end
        back = box(GetFrame(0), 0, 0, 100, 100, 10)     -- created first, above
        front = box(GetFrame(0), 50, 50, 150, 150, 5)   -- created later, below
        container = box(GetFrame(0), 200, 0, 400, 100, 20)
        container:DisableHitTest()
        child = box(container, 250, 20, 300, 60, 21)
        first = box(GetFrame(0), 500, 0, 600, 100, 7)   -- a tie: the first made wins
        later = box(GetFrame(0), 550, 50, 650, 150, 7)
        -- Each control's own flag decides: a Grid stays hidden while its
        -- OnHide keeps its cells shown
        grid = box(GetFrame(0), 700, 0, 800, 100, 30)
        cell = box(grid, 710, 10, 750, 50, 31)
        gone = box(grid, 750, 50, 790, 90, 31)
        grid.OnHide = function(self, hidden) return not hidden end
        grid:Hide()
        grid:Show()
        cell:Show()
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_root_frame");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    auto* root = static_cast<osc::ui::UIControl*>(lua_touserdata(L, -1));
    lua_pop(L, 2);
    REQUIRE(root != nullptr);

    osc::ui::UIDispatch dispatch;
    // Overlap: depth decides, not creation order.
    CHECK(dispatch.hit_test(L, root, 75, 75) == control_of(L, "back"));
    CHECK(dispatch.hit_test(L, root, 120, 120) == control_of(L, "front"));
    // A container with hit-testing disabled passes clicks to its children.
    CHECK(dispatch.hit_test(L, root, 260, 30) == control_of(L, "child"));
    CHECK(dispatch.hit_test(L, root, 350, 80) == nullptr);
    // Equal depths: the first in the walk, the first made (Moho's
    // GetTopmostControl keeps a control only for a deeper one). Retail's
    // score screen has its page group over its Continue button so.
    CHECK(dispatch.hit_test(L, root, 575, 75) == control_of(L, "first"));
    CHECK(dispatch.hit_test(L, root, 625, 125) == control_of(L, "later"));
    // A hidden control isn't hit; its shown child is, its hidden one isn't.
    CHECK(dispatch.hit_test(L, root, 720, 20) == control_of(L, "cell"));
    CHECK(dispatch.hit_test(L, root, 770, 70) == nullptr);
    CHECK(dispatch.hit_test(L, root, 795, 95) == nullptr);
    // A control's own HitTest: its bounds, left and top in, right and bottom
    // out (Moho's CMauiControl::HitTest), hidden or hit-test disabled alike
    auto own = lua.do_string(R"(
        assert(back:HitTest(0, 0) and back:HitTest(99, 99), 'inside')
        assert(not back:HitTest(100, 50) and not back:HitTest(50, 100), 'right, bottom out')
        assert(container:HitTest(250, 50), 'a disabled control still answers')
    )");
    INFO((own.ok() ? std::string() : own.error().message));
    CHECK(own.ok());
}

namespace {

std::vector<char> dxt5_bytes(std::uint8_t left_alpha, std::uint8_t right_alpha) {
    std::vector<char> dds(128 + 2 * 16, 0);
    const auto put = [&](std::size_t offset, std::uint32_t value) {
        std::memcpy(&dds[offset], &value, 4);
    };
    put(0, 0x20534444);
    put(4, 124);
    put(12, 4);
    put(16, 8);
    put(76, 32);
    put(80, 0x4);
    put(84, 0x35545844);
    dds[128] = static_cast<char>(left_alpha);
    dds[129] = static_cast<char>(left_alpha);
    dds[144] = static_cast<char>(right_alpha);
    dds[145] = static_cast<char>(right_alpha);
    return dds;
}

void write_dxt5(const std::filesystem::path& file, std::uint8_t left_alpha,
                std::uint8_t right_alpha) {
    const std::vector<char> dds = dxt5_bytes(left_alpha, right_alpha);
    std::ofstream(file, std::ios::binary)
        .write(dds.data(), static_cast<std::streamsize>(dds.size()));
}

class CountingMemoryMount final : public osc::vfs::MountPoint {
public:
    void add(const std::string& path, std::vector<char> data) { inner_.add(path, std::move(data)); }

    std::optional<std::vector<char>> read_file(std::string_view relative_path) const override {
        ++reads_;
        return inner_.read_file(relative_path);
    }

    bool file_exists(std::string_view relative_path) const override {
        return inner_.file_exists(relative_path);
    }

    std::vector<std::string> find_files(std::string_view directory,
                                        std::string_view pattern) const override {
        return inner_.find_files(directory, pattern);
    }

    std::optional<osc::vfs::FileInfo> get_file_info(std::string_view relative_path) const override {
        return inner_.get_file_info(relative_path);
    }

    int reads() const { return reads_; }

private:
    osc::test::MemoryMount inner_;
    mutable int reads_ = 0;
};

} // namespace

TEST_CASE("UseAlphaHitTest hits a bitmap only where its frame's texel has alpha", "[ui][lua]") {
    namespace fs = std::filesystem;
    const fs::path root_dir = osc::test::unique_temp_path("osc_alpha_hit_test");
    fs::create_directories(root_dir / "textures");
    write_dxt5(root_dir / "textures" / "half.dds", 255, 0);
    write_dxt5(root_dir / "textures" / "clear.dds", 0, 0);
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<osc::vfs::DirectoryMount>(root_dir));

    osc::lua::LuaState lua;
    lua.set_vfs(&vfs);
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    auto result = lua.do_string(R"(
        function place(c, l, t, r, b, depth)
            rawset(c, 'Left', l) rawset(c, 'Top', t)
            rawset(c, 'Right', r) rawset(c, 'Bottom', b)
            rawset(c, 'Width', r - l) rawset(c, 'Height', b - t)
            rawset(c, 'Depth', depth)
        end
        under = {}
        setmetatable(under, { __index = moho.control_methods })
        InternalCreateGroup(under, GetFrame(0))
        place(under, 0, 0, 100, 100, 1)
        button = {}
        setmetatable(button, { __index = moho.bitmap_methods })
        InternalCreateBitmap(button, GetFrame(0))
        button:SetNewTexture({'/textures/half.dds', '/textures/clear.dds'})
        place(button, 10, 10, 16, 12, 5)
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    auto* root = control_of(L, "under")->parent();
    auto* button = control_of(L, "button");
    auto* under = control_of(L, "under");
    osc::ui::UIDispatch dispatch;
    CHECK(dispatch.hit_test(L, root, 14.5, 11.5) == button);

    REQUIRE(lua.do_string("button:UseAlphaHitTest(true)").ok());
    CHECK(dispatch.hit_test(L, root, 12.5, 11.5) == button);
    CHECK(dispatch.hit_test(L, root, 13.5, 11.5) == under);

    REQUIRE(lua.do_string("button:SetFrame(1)").ok());
    CHECK(dispatch.hit_test(L, root, 12.5, 11.5) == under);
    fs::remove_all(root_dir);
}

TEST_CASE("mouse_over_ui reuses Renderer's persistent UIDispatch alpha mask cache",
          "[ui][lua][input]") {
    auto mount = std::make_unique<CountingMemoryMount>();
    const CountingMemoryMount* raw_mount = mount.get();
    mount->add("/textures/half.dds", dxt5_bytes(255, 0));

    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(mount));

    osc::lua::LuaState lua;
    lua.set_vfs(&vfs);
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    auto result = lua.do_string(R"(
        button = {}
        setmetatable(button, { __index = moho.bitmap_methods })
        InternalCreateBitmap(button, GetFrame(0))
        button:SetNewTexture('/textures/half.dds')
        button:UseAlphaHitTest(true)
        rawset(button, 'Left', 10) rawset(button, 'Top', 10)
        rawset(button, 'Right', 18) rawset(button, 'Bottom', 14)
        rawset(button, 'Width', 8) rawset(button, 'Height', 4)
        rawset(button, 'Depth', 5)
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    osc::renderer::Renderer renderer;
    lua_pushstring(L, "__osc_renderer");
    lua_pushlightuserdata(L, &renderer);
    lua_rawset(L, LUA_REGISTRYINDEX);

    // First query populates the alpha mask cache on renderer.ui_dispatch();
    // subsequent queries reuse it without touching the VFS again.
    const int before = raw_mount->reads();
    CHECK(osc::app::mouse_over_ui(L, 12.5, 11.5));
    CHECK(raw_mount->reads() == before + 1);
    CHECK_FALSE(osc::app::mouse_over_ui(L, 15.5, 11.5));
    CHECK(osc::app::mouse_over_ui(L, 12.5, 11.5));
    CHECK_FALSE(osc::app::mouse_over_ui(L, 15.5, 11.5));
    CHECK(raw_mount->reads() == before + 1);

    // Forgetting UI controls drops cached alpha masks so the next query reloads once.
    renderer.forget_ui_controls();
    CHECK(osc::app::mouse_over_ui(L, 12.5, 11.5));
    CHECK(raw_mount->reads() == before + 2);
    CHECK_FALSE(osc::app::mouse_over_ui(L, 15.5, 11.5));
    CHECK(raw_mount->reads() == before + 2);

    // Without a registered Renderer, mouse_over_ui still falls back cleanly.
    lua_pushstring(L, "__osc_renderer");
    lua_pushnil(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
    CHECK(osc::app::mouse_over_ui(L, 12.5, 11.5));
    CHECK_FALSE(osc::app::mouse_over_ui(L, 15.5, 11.5));
}

TEST_CASE("forget_ui_controls drops the old UI's world views", "[ui][lua][renderer]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    osc::lua::register_user_bindings(lua);
    osc::renderer::Renderer renderer;
    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_renderer");
    lua_pushlightuserdata(L, &renderer);
    lua_rawset(L, LUA_REGISTRYINDEX);

    auto result = lua.do_string(R"(
        local function view(camera, left)
            local v = {}
            setmetatable(v, { __index = moho.UIWorldView })
            moho.UIWorldView.__init(v, GetFrame(0), camera)
            rawset(v, 'Left', left) rawset(v, 'Top', 0)
            rawset(v, 'Right', left + 400) rawset(v, 'Bottom', 600)
            rawset(v, 'Width', 400) rawset(v, 'Height', 600)
            rawset(v, 'Depth', 1)
        end
        view('WorldCamera', 0)
        view('WorldCamera2', 400)
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    osc::sim::WorldEvents events;
    renderer.prepare_live_and_ui(osc::sim::FrameView{}, events, nullptr, L, &registry);
    REQUIRE(renderer.scene_views().size() == 2);

    renderer.forget_ui_controls();
    CHECK(renderer.scene_views().empty());
}

TEST_CASE("Hiding a control hides its children, each told by OnHide, as Moho's", "[ui][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    auto result = lua.do_string(R"(
        local function group(parent)
            local c = {}
            setmetatable(c, { __index = moho.control_methods })
            InternalCreateGroup(c, parent)
            return c
        end
        heard = {}
        parent = group(GetFrame(0))
        child = group(parent)
        child.OnHide = function(self, hidden) table.insert(heard, hidden) end
        -- A Window's border sits beside it, hidden by its OnHide
        beside = group(GetFrame(0))
        parent.OnHide = function(self, hidden) beside:SetHidden(hidden) end
        -- An OnHide returning true keeps its control, and its children, as
        -- they are
        keeper = group(GetFrame(0))
        kept = group(keeper)
        keeper.OnHide = function() return true end
        -- A control made under a hidden one starts hidden; FAF's combo keeps
        -- its closed list so as its row is shown
        list = group(GetFrame(0))
        list:Hide()
        item = group(list)
        list.OnHide = function(self, hidden) return not hidden end
        list:Show()
        list_then = {list:IsHidden(), item:IsHidden()}
        -- ApplyFunction: the control, then each child (not grandchildren)
        applied = {}
        tree = group(GetFrame(0))
        leaf = group(tree)
        group(leaf)
        tree:ApplyFunction(function(c) table.insert(applied, c) end)

        parent:Hide()
        hidden_then = {parent:IsHidden(), child:IsHidden(), beside:IsHidden()}
        parent:Show()
        shown_then = {parent:IsHidden(), child:IsHidden(), beside:IsHidden()}
        keeper:Hide()
        kept_then = {keeper:IsHidden(), kept:IsHidden()}
        movie = {}
        setmetatable(movie, { __index = moho.control_methods })
        InternalCreateMovie(movie, GetFrame(0))
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    auto check = lua.do_string(R"(
        local function show(t)
            return tostring(t[1]) .. ',' .. tostring(t[2]) .. ',' .. tostring(t[3])
        end
        assert(hidden_then[1] and hidden_then[2] and hidden_then[3], 'Hide: ' .. show(hidden_then))
        assert(not shown_then[1] and not shown_then[2] and not shown_then[3],
               'Show: ' .. show(shown_then))
        assert(heard[1] == true and heard[2] == false, 'OnHide heard ' .. show(heard))
        assert(not kept_then[1] and not kept_then[2], 'kept: ' .. show(kept_then))
        assert(list_then[1] and list_then[2], 'list: ' .. show(list_then))
        assert(table.getn(applied) == 2 and applied[1] == tree and applied[2] == leaf,
               'ApplyFunction reached ' .. table.getn(applied))
        -- A movie takes clicks unless a script says not (a timeline's skip)
        assert(not movie:IsHitTestDisabled(), 'a movie is hit-tested')
    )");
    INFO((check.ok() ? std::string() : check.error().message));
    CHECK(check.ok());
}

TEST_CASE("ClearFrame destroys every control in the head's root frame, as Moho's", "[ui][lua]") {
    // faf-re cfunc_ClearFrameL and CUIManager::ClearChildren: each child of
    // the head's root frame destroyed, its own children first, each told
    // OnDestroy; nil clears every head; a head that isn't one does nothing
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    auto result = lua.do_string(R"(
        log = {}
        local function group(parent, name)
            local c = setmetatable({OnDestroy = function(self) table.insert(log, name) end},
                                   { __index = moho.control_methods })
            InternalCreateGroup(c, parent)
            return c
        end
        local frame = GetFrame(0)
        local a = group(frame, 'a')
        group(a, 'a1')
        group(frame, 'b')
        ClearFrame(1)
        not_a_head = table.concat(log, ',')
        ClearFrame(0)
        head0 = table.concat(log, ',')
        log = {}
        group(frame, 'c')
        ClearFrame()
        all = table.concat(log, ',')
        local ok
        ok, too_many = pcall(ClearFrame, 0, 1)
        assert(not ok)
        frame_left = GetFrame(0) == frame and frame:GetTopmostDepth() == 0
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = lua.raw();
    const auto global = [L](const char* name) {
        lua_getglobal(L, name);
        std::string s = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        if (lua_isboolean(L, -1)) s = lua_toboolean(L, -1) ? "true" : "false";
        lua_pop(L, 1);
        return s;
    };
    CHECK(global("not_a_head").empty());
    CHECK(global("head0") == "a1,a,b");
    CHECK(global("all") == "c");
    CHECK(global("too_many")
              .find("ClearFrame(int head) - destroy all controls in frame, nil head "
                    "will clear all frames\n  expected between 0 and 1 args, but got 2") !=
          std::string::npos);
    CHECK(global("frame_left") == "true");
}

TEST_CASE("A frame's topmost depth is its deepest live control's, as Moho's", "[ui][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    // As retail answers: a hidden control counts, and so do its children
    auto result = lua.do_string(R"(
        local function group(parent, depth)
            local c = setmetatable({}, { __index = moho.control_methods })
            InternalCreateGroup(c, parent)
            rawset(c, 'Depth', depth)
            return c
        end
        local frame = GetFrame(0)
        local g = group(frame, 5000)
        with_group = frame:GetTopmostDepth()
        g:Hide()
        hidden = frame:GetTopmostDepth()
        group(g, 7000)
        with_child = frame:GetTopmostDepth()
        g:Destroy()
        destroyed = frame:GetTopmostDepth()
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    auto global = [L](const char* name) {
        lua_getglobal(L, name);
        const double v = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return v;
    };
    CHECK(global("with_group") == 5000);
    CHECK(global("hidden") == 5000);
    CHECK(global("with_child") == 7000);
    CHECK(global("destroyed") == 0);
}

TEST_CASE("A frame keeps the head SetTargetHead gives it, truncated, and returns itself, as Moho's",
          "[ui][lua]") {
    // faf-re cfunc_CMauiFrameSetTargetHeadL and GetTargetHeadL: a number,
    // stored as an int; exactly the frame and the number, else Moho's errors
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    auto result = lua.do_string(R"(
        local frame = GetFrame(0)
        before = frame:GetTargetHead()
        returned = frame:SetTargetHead(1.75) == frame
        after = frame:GetTargetHead()
        local ok
        ok, too_few = pcall(frame.SetTargetHead, frame)
        assert(not ok)
        ok, not_number = pcall(frame.SetTargetHead, frame, 'one')
        assert(not ok)
        ok, get_extra = pcall(frame.GetTargetHead, frame, 2)
        assert(not ok)
        kept = frame:GetTargetHead()
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = lua.raw();
    const auto global = [L](const char* name) {
        lua_getglobal(L, name);
        std::string s = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        if (lua_isboolean(L, -1)) s = lua_toboolean(L, -1) ? "true" : "false";
        lua_pop(L, 1);
        return s;
    };
    CHECK(global("before") == "0");
    CHECK(global("returned") == "true");
    CHECK(global("after") == "1");
    CHECK(global("kept") == "1");
    CHECK(global("too_few").find(
              "CMauiFrame:SetTargetHead(targetHead)\n  expected 2 args, but got 1") !=
          std::string::npos);
    CHECK(global("not_number").find("attempt to use as number a string value") !=
          std::string::npos);
    CHECK(global("get_extra").find("int GetTargetHead()\n  expected 1 args, but got 2") !=
          std::string::npos);
}

namespace {

/// A UI state with the input fixtures: boxes laid out in plain numbers, each
/// logging the events it handles (and consuming them if `eats` is set).
struct InputFixture {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    osc::ui::UIControlRegistry registry;
    osc::ui::KeyMapRegistry keymap;
    osc::ui::Console console;
    osc::ui::UIDispatch dispatch;

    InputFixture() {
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_ui_bindings(lua, registry);
        lua_State* L = lua.raw();
        lua_pushstring(L, "__osc_keymap_registry");
        lua_pushlightuserdata(L, &keymap);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, "__osc_console");
        lua_pushlightuserdata(L, &console);
        lua_rawset(L, LUA_REGISTRYINDEX);
        osc::lua::register_console_commands(console);
        // Q's name, as keyNames.lua gives it (by virtual-key code).
        REQUIRE(lua.do_string("__names = { ['51'] = 'Q' }").ok());
        lua_getglobal(L, "__names");
        keymap.set_key_names(L, -1);
        lua_pop(L, 1);
        auto result = lua.do_string(R"(
            handled = {}
            hotkeys = 0
            IN_AddKeyMapTable({ Q = { action = 'UI_Lua hotkeys = hotkeys + 1' } })
            function box(name, parent, l, t, r, b, depth)
                local c = {}
                setmetatable(c, { __index = moho.control_methods })
                InternalCreateGroup(c, parent)
                rawset(c, 'Left', l) rawset(c, 'Top', t)
                rawset(c, 'Right', r) rawset(c, 'Bottom', b)
                rawset(c, 'Width', r - l) rawset(c, 'Height', b - t)
                rawset(c, 'Depth', depth)
                c.HandleEvent = function(self, event)
                    table.insert(handled, { who = name, event = event })
                    return self.eats
                end
                return c
            end
            -- The events of a type handled, in order: {who, event} each.
            function of_type(type)
                local out = {}
                for _, e in handled do
                    if e.event.Type == type then table.insert(out, e) end
                end
                return out
            end
            -- Who handled them, as 'a,b,c'.
            function whos(type)
                local names = {}
                for _, e in of_type(type) do table.insert(names, e.who) end
                return table.concat(names, ',')
            end
        )");
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    }
    InputFixture(const InputFixture&) = delete;
    InputFixture& operator=(const InputFixture&) = delete;

    void run(const char* code) {
        auto result = lua.do_string(code);
        INFO(code);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    }
    bool check(const char* expr) {
        auto result = lua.do_string(std::string("__check = ") + expr);
        INFO(expr);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
        lua_State* L = lua.raw();
        lua_getglobal(L, "__check");
        const bool ok = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return ok;
    }
    void deliver() { dispatch.dispatch_events(lua.raw(), registry); }
};

} // namespace

TEST_CASE("A WorldMesh's SetScale, SetColor and parameters set its mesh instance, as Moho's",
          "[ui][lua]") {
    // faf-re cfunc_CUIWorldMesh*L: SetMesh makes the instance at its
    // UniformScale and Color; SetScale and SetColor replace them, and the
    // parameter setters write theirs. FAF's cursor scripts set a hovered
    // mesh's scale and its fraction complete.
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    auto result = lua.do_string(R"(
        ring = setmetatable({}, { __index = moho.world_mesh_methods })
        InternalCreateWorldMesh(ring)
        ring:SetMesh({
            MeshName = '/meshes/game/Rally_lod0.scm',
            TextureName = '/meshes/game/Rally_albedo.dds',
            ShaderName = 'FakeRings',
            UniformScale = 0.3,
            Color = 'red',
        })
        ring:SetHidden(false)
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    auto shown = osc::renderer::shown_world_meshes(registry);
    REQUIRE(shown.size() == 1);
    CHECK_FALSE(shown[0].scale);
    CHECK(shown[0].color == 0xFFFF0000u);
    CHECK(shown[0].fraction_complete == 1.0f);
    CHECK(shown[0].fraction_health == 1.0f);

    REQUIRE(lua.do_string("ring:SetScale({2, 1, 3}) ring:SetColor('8000ff00')"
                          " ring:SetFractionCompleteParameter(0.25)"
                          " ring:SetFractionHealthParameter(0.5) ring:SetAuxiliaryParameter(7)")
                .ok());
    shown = osc::renderer::shown_world_meshes(registry);
    REQUIRE(shown.size() == 1);
    REQUIRE(shown[0].scale);
    CHECK(*shown[0].scale == std::array<float, 3>{2.0f, 1.0f, 3.0f});
    CHECK(shown[0].color == 0x8000FF00u);
    CHECK(shown[0].fraction_complete == 0.25f);
    CHECK(shown[0].fraction_health == 0.5f);
    auto* mesh = control_of(lua.raw(), "ring");
    REQUIRE(mesh);
    CHECK(mesh->world_mesh()->auxiliary == 7.0f);

    // Moho's checks: two arguments, a number, a colour it knows
    CHECK_FALSE(lua.do_string("ring:SetFractionCompleteParameter()").ok());
    CHECK_FALSE(lua.do_string("ring:SetFractionCompleteParameter('half')").ok());
    CHECK_FALSE(lua.do_string("ring:SetColor('no such colour')").ok());
    CHECK_FALSE(lua.do_string("ring:SetScale(2)").ok());

    // A new mesh is a new instance, at its own scale and white
    REQUIRE(lua.do_string("ring:SetMesh({BlueprintID = 'uel0001'}) ring:SetHidden(false)").ok());
    shown = osc::renderer::shown_world_meshes(registry);
    REQUIRE(shown.size() == 1);
    CHECK_FALSE(shown[0].scale);
    CHECK(shown[0].color == 0xFFFFFFFFu);
    CHECK(shown[0].fraction_complete == 1.0f);
}

TEST_CASE("UI events reach Lua with Moho's codes and modifiers", "[ui][lua][input]") {
    InputFixture f;
    f.run("target = box('target', GetFrame(0), 0, 0, 100, 100, 1) target.eats = true");
    f.registry.set_keyboard_focus(control_of(f.lua.raw(), "target"));

    f.dispatch.on_key(GLFW_KEY_ESCAPE, GLFW_PRESS, 0);
    f.dispatch.on_key(GLFW_KEY_F1, GLFW_RELEASE, GLFW_MOD_SHIFT);
    f.deliver();
    CHECK(f.check("of_type('KeyDown')[1].event.KeyCode == 27 "
                  "and of_type('KeyDown')[1].event.RawKeyCode == 27"));
    CHECK(f.check("of_type('KeyUp')[1].event.KeyCode == 342 "
                  "and of_type('KeyUp')[1].event.RawKeyCode == 112 "
                  "and of_type('KeyUp')[1].event.Modifiers.Shift"));

    // The mouse: wx's button numbers, and the buttons held after the event.
    // A key event carries no buttons, even with one held.
    f.run("handled = {}");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0); // at (0, 0)
    f.dispatch.on_key(GLFW_KEY_A, GLFW_PRESS, 0);
    f.dispatch.on_cursor_pos(50, 50);
    f.deliver();
    f.registry.set_keyboard_focus(nullptr);
    CHECK(
        f.check("whos('ButtonPress') == 'target' and of_type('ButtonPress')[1].event.KeyCode == 1 "
                "and of_type('ButtonPress')[1].event.Modifiers.Left "
                "and not of_type('ButtonPress')[1].event.Modifiers.Right"));
    CHECK(f.check("of_type('KeyDown')[1].event.KeyCode == 65 "
                  "and of_type('KeyDown')[1].event.Modifiers.Left == nil"));
    CHECK(f.check("of_type('MouseMotion')[1].event.KeyCode == 0 "
                  "and of_type('MouseMotion')[1].event.RawKeyCode == 0 "
                  "and of_type('MouseMotion')[1].event.Modifiers.Left"));

    f.run("handled = {}");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS, GLFW_MOD_CONTROL);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("of_type('ButtonPress')[1].event.KeyCode == 3 "
                  "and of_type('ButtonPress')[1].event.Modifiers.Right "
                  "and of_type('ButtonPress')[1].event.Modifiers.Left "
                  "and of_type('ButtonPress')[1].event.Modifiers.Ctrl"));
    CHECK(f.check("of_type('ButtonRelease')[1].event.KeyCode == 1 "
                  "and not of_type('ButtonRelease')[1].event.Modifiers.Left "
                  "and of_type('ButtonRelease')[1].event.Modifiers.Right"));
    CHECK(f.check("of_type('ButtonPress')[2].event.KeyCode == 2 "
                  "and of_type('ButtonPress')[2].event.Modifiers.Middle"));
}

TEST_CASE("A side mouse button is a key only where the key names name it, as FAF's game has it",
          "[ui][lua][input]") {
    InputFixture f;
    f.run("target = box('target', GetFrame(0), 0, 0, 100, 100, 1) target.eats = true");
    f.registry.set_keyboard_focus(control_of(f.lua.raw(), "target"));

    // Retail's names stop at MiddleMouse, and its game never sees the side
    // buttons: no key and no button.
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_4, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("table.getn(handled) == 0"));

    // FAF's keyNames.lua names them XButton1 and XButton2.
    lua_State* L = f.lua.raw();
    REQUIRE(f.lua.do_string("__names = { ['05'] = 'XButton1', ['06'] = 'XButton2' }").ok());
    lua_getglobal(L, "__names");
    f.keymap.set_key_names(L, -1);
    lua_pop(L, 1);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_5, GLFW_PRESS, GLFW_MOD_SHIFT);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_5, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("of_type('KeyDown')[1].event.KeyCode == 6 "
                  "and of_type('KeyDown')[1].event.RawKeyCode == 6 "
                  "and of_type('KeyDown')[1].event.Modifiers.Shift "
                  "and of_type('KeyUp')[1].event.KeyCode == 6 "
                  "and table.getn(of_type('ButtonPress')) == 0 "
                  "and table.getn(of_type('ButtonRelease')) == 0"));

    // With no control focused, a binding to the name acts.
    f.registry.set_keyboard_focus(nullptr);
    f.run("IN_AddKeyMapTable({ XButton1 = { action = 'UI_Lua hotkeys = hotkeys + 1' } })");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_4, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_4, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("hotkeys == 1"));
}

TEST_CASE("FlushEvents drops the events not yet handled, as Moho's", "[ui][lua][input]") {
    // faf-re func_FlushEvents: the window's queue is pumped with the input
    // handlers set aside. What is held stays held, and a dropped press makes
    // no double-click of the next.
    InputFixture f;
    f.run("target = box('target', GetFrame(0), 0, 0, 100, 100, 1) target.eats = true");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS, 0);
    f.dispatch.drop_pending_events();
    f.deliver();
    CHECK(f.check("table.getn(handled) == 0"));

    // Where the dropped one was, at once: a press, not a double-click
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.dispatch.on_cursor_pos(10, 10);
    f.deliver();
    CHECK(f.check("table.getn(of_type('ButtonPress')) == 1"));
    CHECK(f.check("table.getn(of_type('ButtonDClick')) == 0"));
    CHECK(f.check("of_type('MouseMotion')[1].event.Modifiers.Right"));

    // A handler that flushes drops the rest of its batch: the second press
    // is never heard
    f.run("handled = {} target.eats = false");
    lua_State* L = f.lua.raw();
    lua_pushlightuserdata(L, &f.dispatch);
    lua_pushcclosure(
        L,
        [](lua_State* s) -> int {
            static_cast<osc::ui::UIDispatch*>(lua_touserdata(s, lua_upvalueindex(1)))
                ->drop_pending_events();
            return 0;
        },
        1);
    lua_setglobal(L, "Flush");
    f.run("target.HandleEvent = function(self, event)"
          "  table.insert(handled, {who = 'target', event = event})"
          "  if event.Type == 'ButtonPress' then Flush() end"
          "  return true end");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_RELEASE, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("table.getn(of_type('ButtonPress')) == 1"));
    CHECK(f.check("table.getn(of_type('ButtonRelease')) == 0"));

    // The Lua function takes no argument; with no window it has nothing to pump
    osc::app::register_session_ui_globals(f.lua);
    f.run("FlushEvents()");
    CHECK(f.check("not pcall(FlushEvents, 1)"));
}

TEST_CASE("The wheel reaches the control under the mouse as Moho's: 120 a notch, the keys held",
          "[ui][lua][input]") {
    InputFixture f;
    f.run("target = box('target', GetFrame(0), 0, 0, 100, 100, 1) target.eats = true");
    f.dispatch.on_cursor_pos(50, 50);
    f.dispatch.on_scroll(0, 1, 0);
    f.dispatch.on_scroll(0, -2, GLFW_MOD_SHIFT | GLFW_MOD_CONTROL);
    f.dispatch.on_scroll(0, 0.25, 0);
    f.dispatch.on_scroll(0, 0.001, 0);
    f.deliver();
    CHECK(f.check("whos('WheelRotation') == 'target,target,target'"));
    CHECK(f.check("of_type('WheelRotation')[1].event.WheelRotation == 120 "
                  "and of_type('WheelRotation')[1].event.WheelDelta == 120 "
                  "and of_type('WheelRotation')[1].event.MouseX == 50 "
                  "and not of_type('WheelRotation')[1].event.Modifiers.Shift"));
    CHECK(f.check("of_type('WheelRotation')[2].event.WheelRotation == -240 "
                  "and of_type('WheelRotation')[2].event.Modifiers.Shift "
                  "and of_type('WheelRotation')[2].event.Modifiers.Ctrl"));
    CHECK(f.check("of_type('WheelRotation')[3].event.WheelRotation == 30"));
    CHECK(f.check("of_type('MouseMotion')[1].event.WheelRotation == 0 "
                  "and of_type('MouseMotion')[1].event.WheelDelta == 0"));

    f.run("handled = {}");
    f.dispatch.on_scroll(1, 0, GLFW_MOD_SHIFT);
    f.dispatch.on_scroll(-1, 0, 0);
    f.deliver();
    CHECK(f.check("table.getn(of_type('WheelRotation')) == 1 "
                  "and of_type('WheelRotation')[1].event.WheelRotation == 120 "
                  "and of_type('WheelRotation')[1].event.Modifiers.Shift"));
}

TEST_CASE("The window's wheel goes to the UI", "[ui][input][renderer]") {
    osc::renderer::Renderer renderer;
    renderer.set_scripted_pointer({0, 0, 0, GLFW_MOD_SHIFT});
    renderer.on_scroll(1, 0);
    CHECK(renderer.ui_dispatch().pending_event_count() == 1);
}

TEST_CASE("A wheel notch scrolls the ItemList under the mouse a line, and a scrollbar its list",
          "[ui][lua][scroll][input]") {
    InputFixture f;
    // Five rows of 20 show: 90 high, at the 14-point font's 18
    f.run(R"(
        list = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(list, GetFrame(0))
        list:SetNewFont('Arial', 14)
        rawset(list, 'Left', 0) rawset(list, 'Top', 0)
        rawset(list, 'Right', 200) rawset(list, 'Bottom', 90)
        rawset(list, 'Width', 200) rawset(list, 'Height', 90) rawset(list, 'Depth', 1)
        for i = 1, 20 do list:AddItem('row ' .. i) end
        corner = box('corner', list, 180, 70, 200, 90, 2)
        local function scrollbar(parent, axis, l, t, r, b)
            local bar = setmetatable({}, { __index = moho.scrollbar_methods })
            InternalCreateScrollbar(bar, parent, axis)
            rawset(bar, 'Left', l) rawset(bar, 'Top', t)
            rawset(bar, 'Right', r) rawset(bar, 'Bottom', b)
            rawset(bar, 'Width', r - l) rawset(bar, 'Height', b - t) rawset(bar, 'Depth', 3)
            bar:SetScrollable(list)
            bar.HandleEvent = function(self, event)
                table.insert(handled, { who = axis, event = event })
                return true
            end
            return bar
        end
        scrollbar(GetFrame(0), 'Vert', 300, 0, 320, 90)
        under = box('under', GetFrame(0), 0, 200, 200, 220, 1)
        scrollbar(under, 'Horz', 0, 200, 200, 220)
    )");
    lua_State* L = f.lua.raw();
    auto* list = control_of(L, "list");
    REQUIRE(list);
    const auto wheel = [&](double x, double y, double notches) {
        f.dispatch.on_cursor_pos(x, y);
        f.dispatch.on_scroll(0, notches, 0);
        f.deliver();
        return list->scroll_top();
    };

    CHECK(wheel(100, 10, -1) == 1);
    CHECK(wheel(100, 10, -1) == 2);
    CHECK(wheel(100, 10, 1) == 1);
    CHECK(wheel(100, 10, -0.1) == 2);

    f.run("list.HandleEvent = function(self, event) return event.Type == 'WheelRotation' end");
    CHECK(wheel(100, 10, -1) == 2);
    f.run("list.HandleEvent = nil");

    CHECK(wheel(190, 80, -1) == 3);
    CHECK(f.check("whos('WheelRotation') == 'corner'"));

    f.run("handled = {}");
    CHECK(wheel(310, 45, -1) == 4);
    CHECK(wheel(100, 210, -1) == 4);
    CHECK(f.check("table.getn(of_type('WheelRotation')) == 0"));
}

TEST_CASE("A wheel notch over a world view zooms its camera about the mouse, unless a control "
          "over it takes it",
          "[ui][lua][input]") {
    InputFixture f;
    lua_State* L = f.lua.raw();
    osc::renderer::Camera camera;
    camera.set_playable_rect(0, 0, 1024, 1024);
    camera.set_viewport(800, 600);
    camera.set_zoom(200);
    osc::ui::WorldView* wv = nullptr;
    {
        auto view = std::make_unique<osc::ui::WorldView>();
        wv = view.get();
        wv->register_camera("WorldCamera", &camera);
        wv->set_own_camera("WorldCamera", &camera);
        f.registry.add(std::move(view));
        f.run("world = {} __root_frame_table = GetFrame(0)");
        lua_getglobal(L, "world");
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, wv);
        lua_rawset(L, -3);
        wv->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        wv->set_parent(control_of(L, "__root_frame_table"));
    }
    // 400 by 300 points from x 100, drawn at twice that in pixels
    f.run(R"(
        rawset(world, 'Left', 100) rawset(world, 'Top', 0)
        rawset(world, 'Right', 500) rawset(world, 'Bottom', 300)
        rawset(world, 'Width', 400) rawset(world, 'Height', 300)
        rawset(world, 'Depth', 1)
        panel = box('panel', GetFrame(0), 100, 0, 200, 100, 5)
        panel.eats = true
        marker = box('marker', world, 400, 200, 420, 220, 2)
    )");
    const auto wheel = [&](double x, double y, double dx, double dy, int mods) {
        const float before = camera.requested_zoom();
        f.dispatch.on_cursor_pos(x, y);
        f.dispatch.on_scroll(dx, dy, mods);
        f.deliver();
        return camera.requested_zoom() - before;
    };

    using Catch::Matchers::WithinAbs;
    CHECK(wheel(300, 150, 0, 1, 0) < 0.0f);
    CHECK_THAT(camera.pivot()[0], WithinAbs(400.0, 0.01));
    CHECK_THAT(camera.pivot()[1], WithinAbs(300.0, 0.01));
    CHECK(wheel(300, 150, 0, -1, 0) > 0.0f);
    CHECK(wheel(410, 210, 0, 1, 0) < 0.0f);
    CHECK_THAT(camera.pivot()[0], WithinAbs(620.0, 0.01));
    CHECK_THAT(camera.pivot()[1], WithinAbs(420.0, 0.01));

    CHECK(wheel(150, 50, 0, 1, 0) == 0.0f);
    f.run("panel.eats = false");
    CHECK(wheel(150, 50, 0, 1, 0) == 0.0f);

    CHECK(wheel(300, 150, 0, 1, GLFW_MOD_SHIFT) < 0.0f);
    CHECK(wheel(300, 150, 1, 0, GLFW_MOD_SHIFT) < 0.0f);
    CHECK(wheel(300, 150, 1, 0, 0) == 0.0f);

    wv->set_input_locked(true);
    CHECK(wheel(300, 150, 0, 1, 0) == 0.0f);
}

TEST_CASE("A press no control eats reaches each control under the mouse once", "[ui][lua][input]") {
    InputFixture f;
    f.run("item = box('item', GetFrame(0), 0, 0, 100, 100, 1) "
          "label = box('label', item, 0, 0, 100, 20, 2)");
    f.dispatch.on_cursor_pos(10, 10);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("whos('ButtonPress') == 'label,item'"));
}

TEST_CASE("The mouse entering or leaving a control is told up its parents until one takes it",
          "[ui][lua][input]") {
    InputFixture f;
    f.run("button = box('button', GetFrame(0), 0, 0, 100, 40, 1) button.eats = true "
          "label = box('label', button, 20, 10, 80, 30, 2)");
    f.dispatch.on_cursor_pos(50, 20);
    f.deliver();
    CHECK(f.check("whos('MouseEnter') == 'label,button'"));

    f.run("handled = {}");
    f.dispatch.on_cursor_pos(5, 5);
    f.deliver();
    CHECK(f.check("whos('MouseExit') == 'label,button' and whos('MouseEnter') == 'button'"));
}

TEST_CASE("An event carries the keys held and its Control, a key's no place, as Moho's",
          "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        button = box('button', GetFrame(0), 0, 0, 100, 40, 1) button.eats = true
        label = box('label', button, 20, 10, 80, 30, 2)
        function seen(type, i)
            local e = of_type(type)[i].event
            local by = e.Control == button and 'button' or e.Control == label and 'label' or 'none'
            local keys = (e.Modifiers.Shift and 'S' or '') .. (e.Modifiers.Ctrl and 'C' or '')
            return of_type(type)[i].who .. ':' .. by .. ':' .. keys
        end
    )");
    f.dispatch.on_cursor_pos(50, 20, GLFW_MOD_SHIFT);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, GLFW_MOD_SHIFT);
    f.deliver();
    CHECK(f.check("seen('MouseEnter', 1) == 'label:label:S' "
                  "and seen('MouseEnter', 2) == 'button:label:S' "
                  "and seen('MouseMotion', 2) == 'button:label:S' "
                  "and seen('ButtonPress', 2) == 'button:label:S'"));

    f.run("handled = {}");
    f.dispatch.on_cursor_pos(5, 5, GLFW_MOD_CONTROL);
    f.dispatch.on_cursor_pos(6, 5, 0);
    f.deliver();
    CHECK(f.check("seen('MouseExit', 2) == 'button:label:C' "
                  "and seen('MouseEnter', 1) == 'button:button:C' "
                  "and seen('MouseMotion', 1) == 'button:button:C' "
                  "and seen('MouseMotion', 2) == 'button:button:'"));

    f.run("handled = {}");
    f.registry.set_keyboard_focus(control_of(f.lua.raw(), "label"));
    f.dispatch.on_key(GLFW_KEY_A, GLFW_PRESS, 0);
    f.dispatch.on_char('a');
    f.deliver();
    CHECK(f.check("seen('KeyDown', 1) == 'label:label:' "
                  "and of_type('KeyDown')[1].event.MouseX == -1 "
                  "and of_type('KeyDown')[1].event.MouseY == -1 "
                  "and of_type('Char')[1].event.MouseX == -1"));
    f.registry.set_keyboard_focus(nullptr);
    f.run("handled = {} AddInputCapture(button)");
    f.dispatch.on_key(GLFW_KEY_A, GLFW_RELEASE, GLFW_MOD_SHIFT);
    f.deliver();
    CHECK(f.check("seen('KeyUp', 1) == 'button:button:S'"));
}

TEST_CASE("The window's cursor goes to the UI with the keys held", "[ui][lua][input][renderer]") {
    InputFixture f;
    f.run("target = box('target', GetFrame(0), 0, 0, 100, 100, 1) target.eats = true");
    osc::renderer::Renderer renderer;
    renderer.set_scripted_pointer({0, 0, 0, GLFW_MOD_SHIFT | GLFW_MOD_ALT});
    renderer.on_cursor_pos(50, 50);
    renderer.ui_dispatch().dispatch_events(f.lua.raw(), f.registry);
    CHECK(f.check("of_type('MouseMotion')[1].event.Modifiers.Shift "
                  "and of_type('MouseMotion')[1].event.Modifiers.Alt "
                  "and not of_type('MouseMotion')[1].event.Modifiers.Ctrl"));
}

TEST_CASE("A scrollbar's script hears none of its events, as Moho's runs none",
          "[ui][lua][scroll][input]") {
    InputFixture f;
    f.run(R"(
        pages = {}
        list = setmetatable({
            GetScrollValues = function(self, axis) return 0, 40, 0, 10 end,
            ScrollPages = function(self, axis, delta) table.insert(pages, tostring(delta)) end,
        }, { __index = moho.control_methods })
        InternalCreateGroup(list, GetFrame(0))
        holder = box('holder', GetFrame(0), 290, 90, 330, 310, 1)
        bar = setmetatable({}, { __index = moho.scrollbar_methods })
        InternalCreateScrollbar(bar, holder, 'Vert')
        rawset(bar, 'Left', 300) rawset(bar, 'Top', 100)
        rawset(bar, 'Right', 320) rawset(bar, 'Bottom', 300)
        rawset(bar, 'Width', 20) rawset(bar, 'Height', 200) rawset(bar, 'Depth', 5)
        bar:SetScrollable(list)
        bar.HandleEvent = function(self, event)
            table.insert(handled, { who = 'bar', event = event })
            return true
        end
    )");
    f.dispatch.on_cursor_pos(310, 260);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("table.concat(pages, ',') == '1'"));
    CHECK(f.check("whos('MouseEnter') == 'holder' and whos('ButtonRelease') == 'holder' "
                  "and whos('ButtonPress') == 'holder' "
                  "and of_type('ButtonPress')[1].event.KeyCode == 3 "
                  "and of_type('ButtonPress')[1].event.Control == bar"));
}

TEST_CASE("An ItemList takes the mouse from its children, and any press on it, as Moho's",
          "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        holder = box('holder', GetFrame(0), 0, 0, 200, 200, 1)
        list = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(list, holder)
        list:SetNewFont('Arial', 14)
        rawset(list, 'Left', 0) rawset(list, 'Top', 0)
        rawset(list, 'Right', 100) rawset(list, 'Bottom', 90)
        rawset(list, 'Width', 100) rawset(list, 'Height', 90)
        rawset(list, 'Depth', 2)
        for i = 1, 3 do list:AddItem('row ' .. i) end
        inner = box('inner', list, 80, 20, 100, 34, 3)
        clicks = {}
        list.OnClick = function(self, row, event)
            local by = event.Control == inner and 'inner' or event.Control == list and 'list' or '?'
            table.insert(clicks, row .. ':' .. event.KeyCode .. ':' .. by)
        end
        over = {}
        list.OnMouseoverItem = function(self, row) table.insert(over, tostring(row)) end
    )");
    const auto move = [&](double x, double y) {
        f.dispatch.on_cursor_pos(x, y);
        f.deliver();
    };
    const auto press = [&](int button) {
        f.dispatch.on_mouse_button(button, GLFW_PRESS, 0, 100.0 * (button + 1));
        f.dispatch.on_mouse_button(button, GLFW_RELEASE, 0);
        f.deliver();
    };

    move(50, 5);
    CHECK(f.check("whos('MouseMotion') == 'holder' and table.getn(over) == 0"));
    f.run("list:ShowMouseoverItem(true) handled = {}");
    move(50, 6);
    move(90, 25);
    CHECK(f.check("table.concat(over, ',') == '0,-1,1'"));
    CHECK(f.check("whos('MouseMotion') == 'inner' and whos('MouseExit') == '' "
                  "and whos('MouseEnter') == 'inner,holder'"));

    press(GLFW_MOUSE_BUTTON_LEFT);
    move(50, 5);
    press(GLFW_MOUSE_BUTTON_RIGHT);
    move(50, 80);
    press(GLFW_MOUSE_BUTTON_LEFT);
    CHECK(f.check("table.concat(clicks, ',') == '1:1:inner,0:3:list'"));
    CHECK(f.check("whos('ButtonPress') == 'inner' and whos('ButtonRelease') == "
                  "'inner,holder,holder,holder'"));

    move(150, 150);
    CHECK(f.check("table.concat(over, ',') == '0,-1,1,-1,0,-1' and whos('MouseExit') == 'inner'"));
}

TEST_CASE("A rebuilt control hears MouseEnter on the next mouse event, as Moho's",
          "[ui][lua][input]") {
    // A factory's build menu rebuilds after a click; its new button under the
    // unmoved mouse never heard MouseEnter, so Button ignored the next click
    // (Ryan, 2026-10-15: queuing engineers took several clicks)
    InputFixture f;
    f.run("old = box('old', GetFrame(0), 0, 0, 100, 100, 1) old.eats = true");
    f.dispatch.on_cursor_pos(50, 50);
    f.deliver();
    CHECK(f.check("whos('MouseEnter') == 'old'"));

    f.run("handled = {} old:Destroy() "
          "new = box('new', GetFrame(0), 0, 0, 100, 100, 1) new.eats = true");
    for (int frame = 0; frame < 60; ++frame) f.deliver(); // no input
    CHECK(f.check("whos('MouseEnter') == ''"));

    // Made and pressed in one batch: the press finds it told first
    f.run("handled = {} new:Destroy() "
          "newer = box('newer', GetFrame(0), 0, 0, 100, 100, 1) newer.eats = true");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("of_type('MouseEnter')[1].who == 'newer' "
                  "and whos('ButtonPress') == 'newer'"));
}

TEST_CASE("DisableHitTest(true) lets the mouse through a control's children too",
          "[ui][lua][input]") {
    InputFixture f;
    f.run("button = box('button', GetFrame(0), 0, 0, 100, 100, 11) "
          "brackets = box('brackets', GetFrame(0), 0, 0, 100, 100, 12) "
          "corner = box('corner', brackets, 0, 0, 100, 100, 12) "
          "brackets:DisableHitTest(true)");
    f.dispatch.on_cursor_pos(50, 50);
    f.deliver();
    CHECK(f.check("whos('MouseEnter') == 'button'"));
}

namespace {

/// Test-mode failure counting, on for a scope (and the tally cleared).
struct CountingLuaFailures {
    CountingLuaFailures() {
        osc::test_status::reset();
        osc::test_status::set_count_lua_failures(true);
    }
    ~CountingLuaFailures() {
        osc::test_status::set_count_lua_failures(false);
        osc::test_status::reset();
    }
    CountingLuaFailures(const CountingLuaFailures&) = delete;
    CountingLuaFailures& operator=(const CountingLuaFailures&) = delete;
};

bool reported(const std::string& what, const std::string& error) {
    for (const auto& m : osc::test_status::failure_messages())
        if (m.find(what) != std::string::npos && m.find(error) != std::string::npos) return true;
    return false;
}

} // namespace

TEST_CASE("A dragger's script errors are reported, as other UI callbacks' are",
          "[ui][lua][input]") {
    // Retail's Button clicks through the Dragger it posts: an error there
    // (the click's own handler, say) must not vanish.
    InputFixture f;
    CountingLuaFailures counting;
    f.run(R"(
        moves = 0
        PostDragger(GetFrame(0), 1, {
            OnMove = function() moves = moves + 1 error('moving') end,
            OnRelease = function() error('letting go') end,
        })
    )");
    f.dispatch.on_cursor_pos(10, 10);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("moves == 1"));
    CHECK(reported("Dragger OnMove", "moving"));
    CHECK(reported("Dragger OnRelease", "letting go"));
    CHECK(osc::test_status::failure_count() == 2);

    // Let go all the same: the next release is the controls' again.
    f.run("screen = box('screen', GetFrame(0), 0, 0, 100, 100, 1) handled = {}");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("whos('ButtonRelease') == 'screen'"));

    f.run("PostDragger(GetFrame(0), 1, { OnCancel = function() error('called off') end })");
    f.dispatch.on_key(GLFW_KEY_ESCAPE, GLFW_PRESS, 0);
    f.deliver();
    CHECK(reported("Dragger OnCancel", "called off"));
    CHECK(osc::test_status::failure_count() == 3);
}

TEST_CASE("A dragger ends only on the release of the button it was posted for",
          "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        screen = box('screen', GetFrame(0), 0, 0, 100, 100, 1)
        handled = {}
        released = 0
        PostDragger(GetFrame(0), 1, {OnRelease = function() released = released + 1 end})
    )");
    f.dispatch.on_cursor_pos(10, 10);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_RIGHT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("released == 0"));
    CHECK(f.check("whos('ButtonRelease') == 'screen'"));

    f.run("handled = {}");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("released == 1"));
    CHECK(f.check("whos('ButtonRelease') == ''"));

    f.run("PostDragger(GetFrame(0), 'RBUTTON', {OnRelease = function() released = 10 end})");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_RIGHT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("released == 10"));
    CHECK(f.check("not pcall(PostDragger, GetFrame(0), 'SPACE', {})"));
}

TEST_CASE("The hover follows the mouse while a dragger is held", "[ui][lua][input]") {
    InputFixture f;
    // A button as retail's button.lua: it clicks on a release only while over it.
    f.run(R"(
        button = box('button', GetFrame(0), 0, 0, 100, 100, 1)
        other = box('other', GetFrame(0), 200, 0, 300, 100, 1)
        over, clicks, told = false, 0, ''
        button.HandleEvent = function(self, event)
            if event.Type == 'MouseEnter' then
                over = true
            elseif event.Type == 'MouseExit' then
                over = false
            elseif event.Type == 'ButtonPress' then
                PostDragger(GetFrame(0), event.Modifiers.Left and 'LBUTTON' or 'RBUTTON', {
                    OnMove = function() told = over and 'over' or 'off' end,
                    OnRelease = function() if over then clicks = clicks + 1 end end,
                })
            end
            return true
        end
    )");
    // Far enough apart that the second isn't a double-click
    double now = 0.0;
    const auto press = [&] {
        f.dispatch.on_cursor_pos(50, 50);
        f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, now += 10.0);
        f.deliver();
    };
    const auto release = [&] {
        f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        f.deliver();
    };

    press();
    f.dispatch.on_cursor_pos(250, 50);
    f.deliver();
    CHECK(f.check("over == false and told == 'off'"));
    CHECK(f.check("whos('MouseEnter') == 'other'"));
    release();
    CHECK(f.check("clicks == 0"));

    press();
    f.dispatch.on_cursor_pos(250, 50);
    f.dispatch.on_cursor_pos(60, 60);
    f.deliver();
    CHECK(f.check("told == 'over'"));
    release();
    CHECK(f.check("clicks == 1"));
}

TEST_CASE("A press or release the topmost control leaves reaches no sibling under it",
          "[ui][lua][input]") {
    InputFixture f;
    f.run("group = box('group', GetFrame(0), 0, 0, 100, 100, 1) "
          "under = box('under', group, 0, 0, 100, 100, 2) under.eats = true "
          "top = box('top', group, 0, 0, 100, 100, 3)");
    f.dispatch.on_cursor_pos(50, 50);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("whos('ButtonPress') == 'top,group'"));
    CHECK(f.check("whos('ButtonRelease') == 'top,group'"));
}

TEST_CASE("An input capture takes the mouse and the keys, as Moho's", "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        other = box('other', GetFrame(0), 0, 0, 100, 100, 1)
        other.eats = true
        screen = box('screen', GetFrame(0), 200, 0, 400, 100, 1)
        inner = box('inner', screen, 250, 20, 300, 60, 2)
    )");
    CHECK(f.check("AnyInputCapture() == false and GetInputCapture() == nil"));
    f.run("AddInputCapture(screen)");
    CHECK(f.check("AnyInputCapture() and GetInputCapture() == screen"));

    // A click over another control goes to the capture instead.
    f.dispatch.on_cursor_pos(50, 50);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("whos('ButtonPress') == 'screen'"));
    CHECK(f.check("not string.find(whos('ButtonPress') .. whos('MouseMotion'), 'other')"));
    // One over the capture's own children reaches them first, then it.
    f.run("handled = {}");
    f.dispatch.on_cursor_pos(260, 30);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("string.find(whos('ButtonRelease'), '^inner,screen')"));

    // With no focus the capture takes the keys, and the key map never sees them.
    f.run("handled = {}");
    f.dispatch.on_key(GLFW_KEY_Q, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("whos('KeyDown') == 'screen' and of_type('KeyDown')[1].event.KeyCode == 81 "
                  "and hotkeys == 0"));
    // The focus comes first.
    f.registry.set_keyboard_focus(control_of(f.lua.raw(), "other"));
    f.run("handled = {}");
    f.dispatch.on_key(GLFW_KEY_Q, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("whos('KeyDown') == 'other' and hotkeys == 0"));
    // Even a key it ignores goes no further: the key map never sees it.
    f.run("other.eats = false handled = {}");
    f.dispatch.on_key(GLFW_KEY_Q, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("whos('KeyDown') == 'other' and hotkeys == 0"));
    f.run("other.eats = true");
    f.registry.set_keyboard_focus(nullptr);

    // Captures stack; removal takes the last entry of that control.
    f.run("AddInputCapture(other) AddInputCapture(screen) AddInputCapture(other)");
    CHECK(f.check("GetInputCapture() == other"));
    f.run("RemoveInputCapture(other)");
    CHECK(f.check("GetInputCapture() == screen"));
    f.run("RemoveInputCapture(screen)");
    CHECK(f.check("GetInputCapture() == other"));
    f.run("RemoveInputCapture(other)");
    CHECK(f.check("GetInputCapture() == screen"));

    // A destroyed control leaves the stack.
    f.run("screen:Destroy()");
    CHECK(f.check("AnyInputCapture() == false and GetInputCapture() == nil"));
    // Without a capture, keys go on to the key map, clicks to what they hit.
    f.run("handled = {}");
    f.dispatch.on_key(GLFW_KEY_Q, GLFW_PRESS, 0);
    f.dispatch.on_cursor_pos(50, 50);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, 10.0);
    f.deliver();
    CHECK(f.check("hotkeys == 1 and whos('ButtonPress') == 'other'"));

    // A held key's auto-repeat acts only for a binding that asks (keyRepeat).
    f.dispatch.on_key(GLFW_KEY_Q, GLFW_REPEAT, 0);
    f.deliver();
    CHECK(f.check("hotkeys == 1"));
    f.run("IN_AddKeyMapTable({ Q = { action = 'UI_Lua hotkeys = hotkeys + 10', keyRepeat = true } "
          "})");
    f.dispatch.on_key(GLFW_KEY_Q, GLFW_REPEAT, 0);
    f.deliver();
    CHECK(f.check("hotkeys == 11"));

    f.run("IN_ClearKeyMap()");
    f.dispatch.on_key(GLFW_KEY_Q, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("hotkeys == 11"));
}

TEST_CASE("Only the Edit with the focus has it, as it moves between them", "[ui][lua][input]") {
    InputFixture f;
    lua_State* L = f.lua.raw();
    f.run(R"(
        function edit()
            local e = setmetatable({}, { __index = moho.edit_methods })
            InternalCreateEdit(e, GetFrame(0))
            return e
        end
        nickname = edit() address = edit() port = edit()
    )");
    auto* nickname = control_of(L, "nickname");
    auto* address = control_of(L, "address");
    auto* port = control_of(L, "port");
    REQUIRE(nickname);
    REQUIRE(address);
    REQUIRE(port);
    const auto focused = [&] {
        return std::vector<bool>{nickname->has_keyboard_focus(), address->has_keyboard_focus(),
                                 port->has_keyboard_focus()};
    };

    // None draws a caret until one takes the focus
    CHECK(focused() == std::vector<bool>{false, false, false});
    f.run("nickname:AcquireFocus()");
    CHECK(focused() == std::vector<bool>{true, false, false});
    // Taken by another, by either of Moho's calls: the first one loses it
    f.run("address:AcquireFocus()");
    CHECK(focused() == std::vector<bool>{false, true, false});
    f.run("moho.control_methods.AcquireKeyboardFocus(port, false)");
    CHECK(focused() == std::vector<bool>{false, false, true});
    // Let go by one without it: the focus stays
    f.run("nickname:AbandonFocus()");
    CHECK(focused() == std::vector<bool>{false, false, true});
    f.run("moho.control_methods.AbandonKeyboardFocus(port)");
    CHECK(focused() == std::vector<bool>{false, false, false});
    CHECK(f.registry.keyboard_focus() == nullptr);

    // A field clicked into takes the focus from the one that had it; one
    // whose script takes the press does not, but the one that had it gives
    // it up all the same (Moho's LosingKeyboardFocus: a press elsewhere)
    f.run("nickname:AcquireFocus()");
    f.run(R"(
        function place(e, l, t, r, b)
            rawset(e, 'Left', l) rawset(e, 'Top', t) rawset(e, 'Right', r) rawset(e, 'Bottom', b)
            rawset(e, 'Width', r - l) rawset(e, 'Height', b - t) rawset(e, 'Depth', 1)
        end
        place(address, 0, 0, 100, 20) place(port, 0, 30, 100, 50)
        port.HandleEvent = function(self, event) return event.Type == 'ButtonPress' end
    )");
    f.dispatch.on_cursor_pos(50, 10);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(focused() == std::vector<bool>{false, true, false});
    CHECK(f.registry.keyboard_focus() == address);
    f.dispatch.on_cursor_pos(50, 40);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(focused() == std::vector<bool>{false, false, false});
    CHECK(f.registry.keyboard_focus() == nullptr);
}

TEST_CASE("The world has the mouse only where no UI, and no capture, holds it",
          "[ui][lua][input]") {
    InputFixture f;
    lua_State* L = f.lua.raw();
    // A world view over the screen, made as UIWorldView.__init makes one.
    {
        auto view = std::make_unique<osc::ui::WorldView>();
        osc::ui::WorldView* wv = view.get();
        f.registry.add(std::move(view));
        f.run("world = {} __root_frame_table = GetFrame(0)");
        lua_getglobal(L, "world");
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, wv);
        lua_rawset(L, -3);
        wv->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        wv->set_parent(control_of(L, "__root_frame_table"));
    }
    f.run(R"(
        rawset(world, 'Left', 0) rawset(world, 'Top', 0)
        rawset(world, 'Right', 400) rawset(world, 'Bottom', 300)
        rawset(world, 'Width', 400) rawset(world, 'Height', 300)
        rawset(world, 'Depth', 1)
        panel = box('panel', GetFrame(0), 0, 0, 100, 100, 5)
    )");
    const auto ui_has = [&](double x, double y) {
        return f.dispatch.ui_has_mouse(L, f.registry, x, y);
    };
    CHECK(ui_has(50, 50));         // the panel
    CHECK_FALSE(ui_has(200, 200)); // the world view
    // A capture takes the mouse from the world...
    f.run("AddInputCapture(panel)");
    CHECK(ui_has(200, 200));
    // ...unless the world view is under it in the capture.
    f.run("RemoveInputCapture(panel) AddInputCapture(GetFrame(0))");
    CHECK_FALSE(ui_has(200, 200));
    CHECK(ui_has(50, 50));
    f.run("RemoveInputCapture(GetFrame(0))");
    CHECK_FALSE(ui_has(200, 200));
}

TEST_CASE("A scrollbar's thumb spans the part of its scrollable shown", "[ui][scroll]") {
    using osc::ui::thumb_span;
    // (rangeMin, rangeMax, visibleMin, visibleMax), as Moho's GetScrollValues
    CHECK(thumb_span({0, 10, 0, 10}, 200, 16).length == 200); // all of it shows
    CHECK(thumb_span({0, 0, 0, 0}, 200, 16).length == 200);   // nothing to scroll
    const auto first = thumb_span({0, 20, 0, 5}, 200, 16);
    CHECK(first.start == 0);
    CHECK(first.length == 50);
    CHECK(thumb_span({0, 20, 10, 15}, 200, 16).start == 100);
    CHECK(thumb_span({0, 20, 15, 20}, 200, 16).start == 150);
    // No shorter than its caps, and still on its track at the end
    const auto last = thumb_span({0, 1000, 999, 1000}, 200, 16);
    CHECK(last.length == 16);
    CHECK(last.start == 184);
}

TEST_CASE("Along its track, a press finds the thumb, and a dragged thumb picks the top",
          "[ui][scroll]") {
    using osc::ui::dragged_top;
    using osc::ui::track_part;
    using osc::ui::TrackPart;
    const osc::ui::ThumbSpan thumb{50, 50};
    CHECK(track_part(thumb, 49) == TrackPart::Before);
    CHECK(track_part(thumb, 50) == TrackPart::Thumb);
    CHECK(track_part(thumb, 99) == TrackPart::Thumb);
    CHECK(track_part(thumb, 100) == TrackPart::After);

    // 40 rows, 10 shown, on a 200 track: the thumb's 150 of travel spans
    // tops 0 to 30, and goes no further either way
    const osc::ui::ScrollValues values{0, 40, 10, 20};
    CHECK(dragged_top(values, 200, 50, 0) == 0);
    CHECK(dragged_top(values, 200, 50, 75) == 15);
    CHECK(dragged_top(values, 200, 50, 150) == 30);
    CHECK(dragged_top(values, 200, 50, 400) == 30);
    CHECK(dragged_top(values, 200, 50, -20) == 0);
    // All of it shows: nothing to drag
    CHECK(dragged_top({0, 10, 0, 10}, 200, 200, 30) == 0);
}

TEST_CASE("A press on a scrollbar's track pages once, and its thumb drags the top shown",
          "[ui][lua][scroll][input]") {
    InputFixture f;
    // 40 rows, 10 shown from row 10, on a 200 high bar at y 100: its thumb
    // is 50 long at 150..200
    f.run(R"(
        pages = {} tops = {} top = 10
        list = setmetatable({
            GetScrollValues = function(self, axis) return 0, 40, top, top + 10 end,
            ScrollPages = function(self, axis, delta) table.insert(pages, tostring(delta)) end,
            ScrollSetTop = function(self, axis, t) table.insert(tops, tostring(t)) end,
        }, { __index = moho.control_methods })
        InternalCreateGroup(list, GetFrame(0))
        bar = setmetatable({}, { __index = moho.scrollbar_methods })
        InternalCreateScrollbar(bar, GetFrame(0), 'Vert')
        rawset(bar, 'Left', 300) rawset(bar, 'Top', 100)
        rawset(bar, 'Right', 320) rawset(bar, 'Bottom', 300)
        rawset(bar, 'Width', 20) rawset(bar, 'Height', 200) rawset(bar, 'Depth', 5)
        bar:SetScrollable(list)
    )");
    const auto press = [&](double y) {
        f.dispatch.on_cursor_pos(310, y);
        f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
        f.deliver();
    };
    const auto release = [&] {
        f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        f.deliver();
    };
    const auto move = [&](double y) {
        f.dispatch.on_cursor_pos(310, y);
        f.deliver();
    };

    // Above the thumb a page up, below it a page down; holding adds none
    press(120);
    move(121);
    release();
    press(260);
    release();
    CHECK(f.check("table.concat(pages, ',') == '-1,1' and table.getn(tops) == 0"));

    // The thumb, taken 10 into it, follows the mouse: its start at 100 of
    // its 150 travel is top 20; past the end, the last top
    press(160);
    move(210);
    move(400);
    release();
    move(250); // let go: no longer dragged
    CHECK(f.check("table.concat(tops, ',') == '20,30' and table.getn(pages) == 2"));
}

TEST_CASE("A scrollbar scrolls an ItemList, which keeps its own place", "[ui][lua][scroll]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    // Five rows show: 90 high, at the 14-point font's 18 (no font file here)
    auto result = lua.do_string(R"(
        list = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(list, GetFrame(0))
        list:SetNewFont('Arial', 14)
        rawset(list, 'Height', 90)
        for i = 1, 20 do list:AddItem('row ' .. i) end
        bar = setmetatable({}, { __index = moho.scrollbar_methods })
        InternalCreateScrollbar(bar, GetFrame(0), 'Vert')
        bar:SetScrollable(list)
        short = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(short, GetFrame(0))
        short:SetNewFont('Arial', 14)
        rawset(short, 'Height', 90)
        for i = 1, 3 do short:AddItem('row ' .. i) end
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    auto* list = control_of(L, "list");
    auto* bar = control_of(L, "bar");
    REQUIRE(list);
    REQUIRE(bar);
    const auto run = [&](const char* code) { REQUIRE(lua.do_string(code).ok()); };
    const auto shown = [&] {
        const auto v = osc::ui::scroll_values(L, *bar);
        return std::vector<float>{v.range_min, v.range_max, v.visible_min, v.visible_max};
    };
    const auto needs = [&](const char* name) {
        run((std::string("needs = ") + name + ":NeedsScrollBar()").c_str());
        lua_getglobal(L, "needs");
        const bool v = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return v;
    };

    CHECK(needs("list"));
    CHECK_FALSE(needs("short"));
    CHECK(shown() == std::vector<float>{0, 20, 0, 5});
    run("bar:DoScrollLines(3)");
    CHECK(shown() == std::vector<float>{0, 20, 3, 8});
    run("bar:DoScrollPages(1)");
    CHECK(list->scroll_top() == 8);
    run("bar:DoScrollLines(100)"); // no further than its last row
    CHECK(shown() == std::vector<float>{0, 20, 15, 20});
    run("bar:DoScrollLines(-100)");
    CHECK(list->scroll_top() == 0);
    run("list:ScrollToBottom()");
    CHECK(list->scroll_top() == 15);
    run("list:ShowItem(2)"); // above: it becomes the top row
    CHECK(list->scroll_top() == 2);
    run("list:ShowItem(9)"); // below: it becomes the top row too (Moho's ShowItem)
    CHECK(list->scroll_top() == 9);
    run("list:ShowItem(19)"); // as far as its rows allow
    CHECK(list->scroll_top() == 15);
    run("list:ShowItem(16)"); // in view: it stays
    CHECK(list->scroll_top() == 15);
    // A dragged thumb's top: the nearest row, within its rows
    osc::ui::scroll_set_top(L, *bar, 7.4f);
    CHECK(list->scroll_top() == 7);
    osc::ui::scroll_set_top(L, *bar, 100);
    CHECK(list->scroll_top() == 15);
}

TEST_CASE("An ItemList takes a press on a row and tells of the row under the mouse",
          "[ui][lua][input]") {
    InputFixture f;
    // A Combo's list over the Combo, as retail's combo.lua lays them: rows
    // 18 high at the 14-point font (no font file here), from the fourth.
    f.run(R"(
        combo = box('combo', GetFrame(0), 0, 0, 100, 200, 1)
        combo.eats = true
        list = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(list, combo)
        list:SetNewFont('Arial', 14)
        rawset(list, 'Left', 0) rawset(list, 'Top', 0)
        rawset(list, 'Right', 100) rawset(list, 'Bottom', 90)
        rawset(list, 'Width', 100) rawset(list, 'Height', 90)
        rawset(list, 'Depth', 2)
        for i = 1, 20 do list:AddItem('row ' .. i) end
        list:ScrollToBottom() list:ShowItem(3)
        list.HandleEvent = function(self, event)
            table.insert(handled, { who = 'list', event = event })
            return self.eats
        end
        clicks = {}
        list.OnClick = function(self, row, event)
            table.insert(clicks, row .. ':' .. event.Type)
        end
        over = {}
        list.OnMouseoverItem = function(self, row) table.insert(over, tostring(row)) end
    )");
    REQUIRE(control_of(f.lua.raw(), "list")->scroll_top() == 3);

    f.dispatch.on_cursor_pos(50, 40);
    f.deliver();
    CHECK(f.check("table.getn(over) == 0"));
    CHECK(control_of(f.lua.raw(), "list")->hover_item() == -1);
    f.dispatch.on_cursor_pos(50, 150);
    f.deliver();
    f.run("list:ShowMouseoverItem(true)");

    // Over its third shown row; along it, no news; off its side, none
    f.dispatch.on_cursor_pos(50, 40);
    f.dispatch.on_cursor_pos(60, 45);
    f.deliver();
    CHECK(f.check("table.concat(over, ',') == '5'"));
    {
        auto* list = control_of(f.lua.raw(), "list");
        CHECK(list->hover_item() == 5);
        list->set_selection(5);
        list->set_item_mo_fg_color(0xFF00FF00);
        list->set_item_mo_bg_color(0xFF0000FF);
        list->set_item_sel_bg_color(0xFFFF0000);
        const auto hovered = osc::ui::item_list_row_colors(*list, 5);
        CHECK(hovered.fg == 0xFF00FF00);
        CHECK(hovered.has_bg);
        CHECK(hovered.bg == 0xFFFF0000);
        list->set_selection(-1);
        CHECK(osc::ui::item_list_row_colors(*list, 5).bg == 0xFF0000FF);
        CHECK_FALSE(osc::ui::item_list_row_colors(*list, 4).has_bg);
    }

    // A press there: its row, the Combo under it not told
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    f.deliver();
    CHECK(f.check("table.concat(clicks, ',') == '5:ButtonPress'"));
    CHECK(f.check("whos('ButtonPress') == 'list'"));

    // One its script takes is the script's (a second later: not a double-click)
    f.run("handled = {} clicks = {} list.eats = true");
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, 10.0);
    f.deliver();
    CHECK(f.check("table.getn(clicks) == 0 and whos('ButtonPress') == 'list'"));

    // Off its rows: -1, and a press goes on to the Combo
    f.run("handled = {} list.eats = nil");
    f.dispatch.on_cursor_pos(50, 150);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("table.concat(over, ',') == '5,-1'"));
    CHECK(f.check("table.getn(clicks) == 0 and whos('ButtonPress') == 'combo'"));
}

TEST_CASE("A second press soon after and close by is a ButtonDClick; an ItemList's row hears "
          "OnDoubleClick",
          "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        target = box('target', GetFrame(0), 0, 0, 100, 100, 1)
        target.eats = true
    )");
    const auto press = [&](double now) {
        f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, now);
        f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0, now);
    };
    f.dispatch.on_cursor_pos(10, 10);
    press(1.0);
    press(1.3); // 0.3 s on, same spot: a double-click
    press(1.6); // the click after one is single (Windows' rule)
    press(1.9); // and this one a double-click again
    f.dispatch.on_cursor_pos(13, 10);
    press(2.0); // 3 pixels off: single
    press(3.0); // 1 s on: single
    f.deliver();
    f.run(R"(
        kinds = {}
        for _, h in ipairs(handled) do
            if h.event.Type == 'ButtonPress' or h.event.Type == 'ButtonDClick' then
                table.insert(kinds, h.event.Type == 'ButtonPress' and 'P' or 'D')
            end
        end
    )");
    CHECK(f.check("table.concat(kinds) == 'PDPDPP'"));
    CHECK(f.check("of_type('ButtonDClick')[1].event.KeyCode == 1 "
                  "and of_type('ButtonDClick')[1].event.Modifiers.Left"));

    // A different button never makes one.
    f.run("handled = {}");
    f.dispatch.on_cursor_pos(10, 10);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, 10.0);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS, 0, 10.1);
    f.deliver();
    CHECK(f.check("table.getn(of_type('ButtonDClick')) == 0"));

    // An ItemList: OnClick for the first, OnDoubleClick for the second.
    f.run(R"(
        target:Destroy()
        list = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(list, GetFrame(0))
        list:SetNewFont('Arial', 14)
        rawset(list, 'Left', 0) rawset(list, 'Top', 0)
        rawset(list, 'Right', 100) rawset(list, 'Bottom', 90)
        rawset(list, 'Width', 100) rawset(list, 'Height', 90)
        rawset(list, 'Depth', 2)
        for i = 1, 5 do list:AddItem('row ' .. i) end
        calls = {}
        list.OnClick = function(self, row, event) table.insert(calls, 'click ' .. row) end
        list.OnDoubleClick = function(self, row, event)
            table.insert(calls, 'double ' .. row .. ' ' .. event.Type)
        end
    )");
    f.dispatch.on_cursor_pos(50, 25);
    press(20.0);
    press(20.2);
    f.deliver();
    CHECK(f.check("table.concat(calls, ',') == 'click 1,double 1 ButtonDClick'"));
}

TEST_CASE("A scrollbar asks a scrollable made in Lua for its values and scrolling",
          "[ui][lua][scroll]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    auto result = lua.do_string(R"(
        scrolled = 0
        group = setmetatable({
            GetScrollValues = function(self, axis) return 0, 30, 6, 16 end,
            ScrollLines = function(self, axis, delta) scrolled = scrolled + delta end,
        }, { __index = moho.control_methods })
        InternalCreateGroup(group, GetFrame(0))
        bar = setmetatable({}, { __index = moho.scrollbar_methods })
        InternalCreateScrollbar(bar, GetFrame(0), 'Vert')
        bar:SetScrollable(group)
        bar:DoScrollLines(2)
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    const auto v = osc::ui::scroll_values(L, *control_of(L, "bar"));
    CHECK(v.range_min == 0);
    CHECK(v.range_max == 30);
    CHECK(v.visible_min == 6);
    CHECK(v.visible_max == 16);
    lua_getglobal(L, "scrolled");
    CHECK(lua_tonumber(L, -1) == 2);
    lua_pop(L, 1);
}

TEST_CASE("A control's class OnFrame, OnKeyboardFocusChange and OnLoseKeyboardFocus are called, "
          "as its own would be",
          "[ui][lua]") {
    InputFixture f;
    f.run(R"(
        frames, changed, lost = 0, 0, 0
        local Class = setmetatable({
            OnFrame = function(self, dt) frames = frames + 1 end,
            OnKeyboardFocusChange = function(self) changed = changed + 1 end,
            OnLoseKeyboardFocus = function(self) lost = lost + 1 end,
        }, { __index = moho.control_methods })
        a = setmetatable({}, { __index = Class })
        InternalCreateGroup(a, GetFrame(0))
        a:SetNeedsFrameUpdate(true)
        b = box('b', GetFrame(0), 0, 0, 10, 10, 1)
        a:AcquireKeyboardFocus(false)
        b:AcquireKeyboardFocus(false)
    )");
    f.dispatch.update_controls(f.lua.raw(), f.registry, 0.1);
    CHECK(f.check("frames == 1"));
    CHECK(f.check("changed == 1 and lost == 0")); // b took it: a is told
    // With the keyboard again, a press on b: a is losing it
    f.run("a:AcquireKeyboardFocus(false)");
    f.dispatch.on_cursor_pos(5, 5);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, 1.0);
    f.deliver();
    CHECK(f.check("lost == 1"));
}

TEST_CASE("Whoever had the keyboard is told as it changes, itself too; an Edit pressed away "
          "from gives it up",
          "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        told = {}
        function watch(c, name)
            c.OnKeyboardFocusChange = function(self) table.insert(told, name .. ' change') end
            c.OnLoseKeyboardFocus = function(self) table.insert(told, name .. ' lose') end
        end
        a = box('a', GetFrame(0), 0, 0, 10, 10, 1)
        b = box('b', GetFrame(0), 20, 0, 30, 10, 1)
        watch(a, 'a') watch(b, 'b')
        a:AcquireKeyboardFocus(false)
        a:AcquireKeyboardFocus(false) -- again: a is told all the same
        b:AcquireKeyboardFocus(false)
        b:AbandonKeyboardFocus()
        a:AbandonKeyboardFocus()      -- a hasn't it: nothing
    )");
    CHECK(f.check("table.concat(told, ',') == 'a change,a change,b change'"));
    CHECK(f.registry.keyboard_focus() == nullptr);

    // A press on the focused control itself: nothing is lost
    f.run("told = {} a:AcquireKeyboardFocus(false)");
    f.dispatch.on_cursor_pos(5, 5);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, 1.0);
    f.deliver();
    CHECK(f.check("table.getn(told) == 0"));
    CHECK(f.registry.keyboard_focus() == control_of(f.lua.raw(), "a"));

    // An Edit with it, a press on b: the Edit gives it up (told), then loses it
    f.run(R"(
        told = {}
        e = setmetatable({}, { __index = moho.edit_methods })
        InternalCreateEdit(e, GetFrame(0))
        watch(e, 'e')
        e:AcquireFocus()
        told = {}
    )");
    f.dispatch.on_cursor_pos(25, 5);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0, 5.0);
    f.deliver();
    CHECK(f.check("table.concat(told, ',') == 'e change,e lose'"));
    CHECK(f.registry.keyboard_focus() == nullptr);
}

TEST_CASE("A focused ItemList's navigation keys move its selection and call OnKeySelect, as "
          "Moho's",
          "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        list = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(list, GetFrame(0))
        list:SetNewFont('Arial', 14)
        local h = list:GetRowHeight() * 3 -- three rows shown
        rawset(list, 'Left', 0) rawset(list, 'Top', 0)
        rawset(list, 'Right', 100) rawset(list, 'Bottom', h)
        rawset(list, 'Width', 100) rawset(list, 'Height', h)
        rawset(list, 'Depth', 2)
        for i = 1, 10 do list:AddItem('row ' .. i) end
        picked = {}
        list.OnKeySelect = function(self, row) table.insert(picked, row .. '/' .. self:GetSelection()) end
        moho.control_methods.AcquireKeyboardFocus(list, false)
    )");
    const auto key = [&](int code) {
        f.dispatch.on_key(code, GLFW_PRESS, 0);
        f.dispatch.on_key(code, GLFW_RELEASE, 0);
        f.deliver();
    };
    const auto top = [&] { return control_of(f.lua.raw(), "list")->scroll_top(); };
    key(GLFW_KEY_DOWN); // from none: the first
    CHECK(f.check("picked[1] == '0/0'"));
    key(GLFW_KEY_DOWN);
    key(GLFW_KEY_DOWN);
    key(GLFW_KEY_DOWN); // row 3, below the three shown: scrolled to the top
    CHECK(f.check("picked[4] == '3/3'"));
    CHECK(top() == 3);
    key(GLFW_KEY_UP); // row 2, above: scrolled to the top
    CHECK(f.check("picked[5] == '2/2'"));
    CHECK(top() == 2);
    key(GLFW_KEY_END);
    CHECK(f.check("picked[6] == '9/9'"));
    CHECK(top() == 7);
    key(GLFW_KEY_HOME);
    CHECK(f.check("picked[7] == '0/0'"));
    CHECK(top() == 0);
    key(GLFW_KEY_PAGE_DOWN); // a page down, its place in the page kept
    CHECK(f.check("picked[8] == '3/3'"));
    CHECK(top() == 3);
    key(GLFW_KEY_PAGE_UP);
    CHECK(f.check("picked[9] == '0/0'"));
    key(GLFW_KEY_PAGE_UP); // the page didn't move: the first row
    CHECK(f.check("picked[10] == '0/0'"));
    key(GLFW_KEY_A); // not a navigation key
    CHECK(f.check("table.getn(picked) == 10"));
    // One its script's HandleEvent takes is the script's
    f.run("list.HandleEvent = function(self, event) return true end");
    key(GLFW_KEY_DOWN);
    CHECK(f.check("table.getn(picked) == 10 and list:GetSelection() == 0"));
}

TEST_CASE("A focus hides the held keys only if taken with blocksKeyDown or by an Edit",
          "[ui][lua][input]") {
    InputFixture f;
    f.run(R"(
        a = box('a', GetFrame(0), 0, 0, 10, 10, 1)
        e = setmetatable({}, { __index = moho.edit_methods })
        InternalCreateEdit(e, GetFrame(0))
    )");
    CHECK_FALSE(f.registry.key_down_blocked());
    f.run("a:AcquireKeyboardFocus(false)");
    CHECK(f.registry.keyboard_focus() == control_of(f.lua.raw(), "a"));
    CHECK_FALSE(f.registry.key_down_blocked());
    f.run("a:AcquireKeyboardFocus(true)");
    CHECK(f.registry.key_down_blocked());
    f.run("a:AbandonKeyboardFocus()");
    CHECK_FALSE(f.registry.key_down_blocked());
    f.run("e:AcquireFocus()");
    CHECK(f.registry.key_down_blocked());
}

TEST_CASE("An Edit's text is edited by character, at its caret", "[ui][edit]") {
    osc::ui::EditText t;
    CHECK(t.insert('a', 0));
    CHECK(t.insert(0xE9, 0));
    CHECK(t.insert('b', 0));
    CHECK(t.text == "a\xC3\xA9"
                    "b");
    t.left();
    CHECK(t.erase_before());
    CHECK(t.text == "ab");
    CHECK(t.caret == 1);
    CHECK(t.erase_after());
    CHECK(t.text == "a");
    CHECK_FALSE(t.erase_after());
    t.home();
    CHECK(t.insert('x', 2));
    CHECK_FALSE(t.insert('y', 2));
    CHECK(t.text == "xa");
    t.end();
    CHECK(t.caret == 2);
}

TEST_CASE("An Edit's caret fades from alpha 62 up to 255 and back every 1.5 s as Moho's does",
          "[ui][lua][edit]") {
    InputFixture f;
    f.run("e = setmetatable({}, { __index = moho.edit_methods })"
          " InternalCreateEdit(e, GetFrame(0))");
    auto* edit = control_of(f.lua.raw(), "e");
    REQUIRE(edit);
    const auto alpha_after = [&](double dt) {
        f.dispatch.update_controls(f.lua.raw(), f.registry, dt);
        return edit->caret_alpha() * 255.0f;
    };
    using Catch::Matchers::WithinAbs;
    CHECK_THAT(edit->caret_alpha() * 255.0f, WithinAbs(62.0, 1e-3));
    CHECK_THAT(alpha_after(0.375), WithinAbs(158.5, 1e-3));
    CHECK_THAT(alpha_after(0.375), WithinAbs(255.0, 1e-3));
    CHECK_THAT(alpha_after(0.375), WithinAbs(158.5, 1e-3));
    CHECK_THAT(alpha_after(0.25), WithinAbs(94.167, 1e-2));
    CHECK_THAT(alpha_after(0.25), WithinAbs(62.0, 1e-3));

    f.run("e:SetCaretCycle(1, '00000000', 'ffffff80')");
    CHECK_THAT(alpha_after(0.5), WithinAbs(128.0, 1e-3));
}

namespace {
/// The test's Lua `calls` log as 'a,b,c', emptied.
std::string took(InputFixture& f) {
    f.run("__took = table.concat(calls, ',') calls = {}");
    lua_State* L = f.lua.raw();
    lua_getglobal(L, "__took");
    std::string s = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return s;
}
} // namespace

TEST_CASE("A playing Bitmap shows each frame until past its duration, telling "
          "OnAnimationFrame(frame), and ends on its last after OnAnimationFinished, as Moho's",
          "[ui][lua][bitmap]") {
    // faf-re CMauiBitmap::Frame and OnPatternEnd (checked against the
    // binary, 0x00780160/0x00780270): OnFrame, then the frame's time runs;
    // once past the frame's duration (not at it) the time starts over and
    // the next frame comes, one a frame at most. At the end, not looping,
    // it stays on the last frame and stops wanting frame updates, then
    // OnAnimationFinished and OnAnimationFrame(last) run.
    InputFixture f;
    f.run(R"(
        calls = {}
        local Class = setmetatable({
            OnFrame = function(self, dt) table.insert(calls, 'onframe') end,
            OnAnimationFrame = function(self, frame) table.insert(calls, 'frame ' .. frame) end,
            OnAnimationFinished = function(self)
                table.insert(calls, 'finished ' .. self:GetFrame())
            end,
        }, { __index = moho.bitmap_methods })
        b = setmetatable({}, { __index = Class })
        InternalCreateBitmap(b, GetFrame(0))
        b:SetNewTexture({'/a.dds', '/b.dds', '/c.dds'})
        b:SetFrameRate(10)
        b:Play()
    )");
    const auto frame = [&](double dt) {
        f.dispatch.update_controls(f.lua.raw(), f.registry, dt);
        return took(f);
    };
    auto* b = control_of(f.lua.raw(), "b");
    REQUIRE(b);
    CHECK(b->needs_frame_update()); // Play wants frame updates
    CHECK(b->frame_texture() == "/a.dds");
    CHECK(frame(0.05) == "onframe");
    CHECK(frame(0.05) == "onframe"); // exactly its duration: not past it
    CHECK(frame(0.05) == "onframe,frame 1");
    CHECK(b->frame_texture() == "/b.dds");
    CHECK(frame(0.35) == "onframe,frame 2"); // one frame, the time over dropped
    CHECK(frame(0.1) == "onframe");
    CHECK(frame(0.05) == "onframe,finished 2,frame 2");
    CHECK_FALSE(b->anim_playing());
    CHECK_FALSE(b->needs_frame_update());
    CHECK(frame(0.5).empty()); // no frame updates now, OnFrame neither
    CHECK(b->frame_texture() == "/c.dds");
}

TEST_CASE("A looping Bitmap starts its pattern over after OnAnimationFinished; SetFrame and Stop "
          "move no frame, as Moho's",
          "[ui][lua][bitmap]") {
    InputFixture f;
    f.run(R"(
        calls = {}
        local Class = setmetatable({
            OnAnimationFrame = function(self, frame) table.insert(calls, 'frame ' .. frame) end,
            OnAnimationFinished = function(self) table.insert(calls, 'finished') end,
            OnAnimationStopped = function(self) table.insert(calls, 'stopped') end,
        }, { __index = moho.bitmap_methods })
        b = setmetatable({}, { __index = Class })
        InternalCreateBitmap(b, GetFrame(0))
        b:SetNewTexture({'/a.dds', '/b.dds', '/c.dds'})
        b:SetLoopPingPongPattern() -- 0 1 2 1, and no looping by itself
        b:Loop(true)
        b:SetFrame(9)              -- clamped into the pattern: its last frame
        b:Play()
    )");
    // 1/12 s a frame until SetFrameRate: 0.1 s is past it
    const auto frame = [&] {
        f.dispatch.update_controls(f.lua.raw(), f.registry, 0.1);
        return took(f);
    };
    auto* b = control_of(f.lua.raw(), "b");
    REQUIRE(b);
    CHECK(took(f).empty());
    CHECK(b->current_frame() == 3);
    CHECK(b->frame_texture() == "/b.dds");
    CHECK(frame() == "finished,frame 0");
    CHECK(b->frame_texture() == "/a.dds");
    CHECK(frame() == "frame 1");
    CHECK(frame() == "frame 2");
    CHECK(b->frame_texture() == "/c.dds");
    CHECK(frame() == "frame 3");
    CHECK(frame() == "finished,frame 0");
    CHECK(b->anim_playing());

    f.run("b:Stop()");
    CHECK(took(f) == "stopped");
    CHECK_FALSE(b->needs_frame_update());
    CHECK(frame().empty());
    CHECK(f.check("b:GetFrame() == 0"));

    // A pattern's texture indices are clamped into its textures
    f.run("b:SetFramePattern({0, 5, -1})");
    CHECK(b->frame_pattern() == std::vector<osc::i32>{0, 2, 0});
}

TEST_CASE("A Bitmap of one texture neither plays nor is told it stopped, as Moho's",
          "[ui][lua][bitmap]") {
    // Moho's Play and Stop act only with more than one texture: retail's
    // Button plays each texture it is given.
    InputFixture f;
    f.run(R"(
        calls = {}
        b = setmetatable({
            OnAnimationFrame = function(self, frame) table.insert(calls, 'frame ' .. frame) end,
            OnAnimationStopped = function(self) table.insert(calls, 'stopped') end,
        }, { __index = moho.bitmap_methods })
        InternalCreateBitmap(b, GetFrame(0))
        b:SetNewTexture('/a.dds')
        b:Play()
        b:Stop()
    )");
    auto* b = control_of(f.lua.raw(), "b");
    REQUIRE(b);
    CHECK_FALSE(b->anim_playing());
    CHECK_FALSE(b->needs_frame_update());
    f.dispatch.update_controls(f.lua.raw(), f.registry, 1.0);
    CHECK(took(f).empty());
}

TEST_CASE("A focused Edit takes typed text and calls its On* methods, as Moho's does",
          "[ui][lua][input][edit]") {
    InputFixture f;
    f.run(R"(
        calls = {}
        local Class = setmetatable({
            OnTextChanged = function(self, new, old) table.insert(calls, 'changed ' .. new .. '<' .. old) end,
            OnCharPressed = function(self, c) table.insert(calls, 'char ' .. c) return c == 63 end,
            OnEnterPressed = function(self, text) table.insert(calls, 'enter ' .. text) end,
            OnEscPressed = function(self, text) table.insert(calls, 'esc ' .. text) return false end,
            OnNonTextKeyPressed = function(self, key, event)
                table.insert(calls, 'key ' .. key .. (event.Modifiers.Shift and ' shift' or ''))
            end,
        }, { __index = moho.edit_methods })
        e = setmetatable({}, { __index = Class })
        InternalCreateEdit(e, GetFrame(0))
    )");
    f.registry.set_keyboard_focus(control_of(f.lua.raw(), "e"));
    f.dispatch.on_char('h');
    f.dispatch.on_char('?');
    f.dispatch.on_char('i');
    f.dispatch.on_key(GLFW_KEY_LEFT, GLFW_PRESS, 0);
    f.dispatch.on_key(GLFW_KEY_BACKSPACE, GLFW_PRESS, 0);
    f.dispatch.on_key(GLFW_KEY_UP, GLFW_PRESS, GLFW_MOD_SHIFT);
    f.dispatch.on_key(GLFW_KEY_ENTER, GLFW_PRESS, 0);
    f.dispatch.on_key(GLFW_KEY_ESCAPE, GLFW_PRESS, 0);
    f.deliver();
    f.registry.set_keyboard_focus(nullptr);
    CHECK(f.check("table.concat(calls, ';') == 'char 104;changed h<;char 63;char 105;changed hi<h;"
                  "changed i<hi;key 38 shift;enter i;changed <i;esc '"));
    CHECK(f.check("e:GetText() == ''"));
}

TEST_CASE("Enter and Esc clear an Edit, or on an empty one drop the focus, unless handled",
          "[ui][lua][input][edit]") {
    InputFixture f;
    f.run(R"(
        sent = {}
        e = setmetatable({}, { __index = setmetatable({
            OnEnterPressed = function(self, text) table.insert(sent, text) return self.keep end,
        }, { __index = moho.edit_methods }) })
        InternalCreateEdit(e, GetFrame(0))
    )");
    f.registry.set_keyboard_focus(control_of(f.lua.raw(), "e"));
    f.dispatch.on_char('h');
    f.dispatch.on_char('i');
    f.dispatch.on_key(GLFW_KEY_ENTER, GLFW_PRESS, 0);
    f.dispatch.on_key(GLFW_KEY_ENTER, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("table.concat(sent, ',') == 'hi,' and e:GetText() == ''"));
    CHECK(f.registry.keyboard_focus() == nullptr);
    f.registry.set_keyboard_focus(control_of(f.lua.raw(), "e"));
    f.run("e.keep = true e:SetText('ok')");
    f.dispatch.on_key(GLFW_KEY_KP_ENTER, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("e:GetText() == 'ok'"));
    CHECK(f.registry.keyboard_focus() == control_of(f.lua.raw(), "e"));

    f.run("e:SetText('')");
    f.dispatch.on_key(GLFW_KEY_ESCAPE, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.registry.keyboard_focus() == nullptr);
}

TEST_CASE("A playing Movie tells OnSubtitle(text) when its subtitle changes, and \"\" once none "
          "is due, as Moho's",
          "[ui][lua][movie]") {
    // Moho's CMauiMovie::Frame (0x0079F1C0): after the movie's frame update
    // (CMovie::UpdatePlaybackFrame, which takes the subtitle due or clears
    // it), a subtitle unlike the one the script was told last is told:
    // OnSubtitle(self, text). Not at the movie's end, where OnFinished runs.
    InputFixture f;
    f.run(R"(
        calls = {}
        m = setmetatable({
            OnSubtitle = function(self, text)
                table.insert(calls, (self == m and 'self' or '?') .. ' ' .. type(text) ..
                                    ' [' .. text .. ']')
            end,
            OnFinished = function(self) table.insert(calls, 'finished') end,
        }, { __index = moho.movie_methods })
        InternalCreateMovie(m, GetFrame(0))
    )");
    auto* movie = control_of(f.lua.raw(), "m");
    REQUIRE(movie);
    auto player = std::make_unique<osc::video::MoviePlayer>();
    REQUIRE(player->open(osc::test::tiny_movie(30))); // 1 s
    player->set_subtitles({{0.25, 0.5, "first"}, {0.5, 0.75, "second"}, {0.75, 0.85, "second"}});
    movie->set_movie_player(std::move(player));
    f.run("m:Play()");
    // The script's `calls` log as 'a,b,c', emptied
    const auto told = [&f] {
        f.run("__took = table.concat(calls, ',') calls = {}");
        lua_State* L = f.lua.raw();
        lua_getglobal(L, "__took");
        std::string s = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        lua_pop(L, 1);
        return s;
    };
    const auto frame = [&] {
        f.dispatch.update_controls(f.lua.raw(), f.registry, 0.125);
        return told();
    };
    CHECK(frame().empty()); // 0.125 s: none yet, and none told
    CHECK(frame() == "self string [first]");
    CHECK(frame().empty());
    CHECK(frame() == "self string [second]");
    CHECK(frame().empty());
    CHECK(frame().empty()); // 0.75 s: another subtitle, the same text
    CHECK(frame() == "self string []");
    CHECK(frame() == "finished");
    CHECK(movie->movie_subtitle().empty());
}

TEST_CASE("A press reaches uimain's OnMouseButtonPress, a module function", "[ui][lua][input]") {
    InputFixture f;
    f.run("target = box('target', GetFrame(0), 0, 0, 100, 100, 1) "
          "__modules = __modules or {} "
          "__modules['/lua/ui/uimain.lua'] = { OnMouseButtonPress = function(e) pressed = e.Type "
          "end }");
    f.dispatch.on_cursor_pos(50, 50);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("pressed == 'ButtonPress'"));
}

TEST_CASE("A press still reaches the control OnMouseButtonPress destroys, not its parents",
          "[ui][lua][input]") {
    InputFixture f;
    f.run("menu = box('menu', GetFrame(0), 0, 0, 100, 100, 1) "
          "entry = box('entry', menu, 0, 0, 100, 20, 2) "
          "__modules = __modules or {} "
          "__modules['/lua/ui/uimain.lua'] = { OnMouseButtonPress = function(e) menu:Destroy() "
          "end }");
    f.dispatch.on_cursor_pos(10, 10);
    f.dispatch.on_mouse_button(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    f.deliver();
    CHECK(f.check("whos('ButtonPress') == 'entry'"));
}

TEST_CASE("Host-key UI LazyVar reader matches read_lazyvar across clean, dirty, and dependent vars",
          "[ui][lua][lazyvar]") {
    osc::lua::LuaState lua;
    auto res = lua.do_string(R"(
        depth_calls = 0
        local lv_mt = {
            __call = function(self)
                if self[1] == nil then
                    self[1] = self.compute()
                end
                return self[1]
            end,
        }
        local function make_lv(val, compute)
            local t = { val, compute = compute }
            function t:SetDirty() self[1] = nil end
            function t:Set(v) self[1] = v end
            return setmetatable(t, lv_mt)
        end

        base_x = make_lv(10, function() return 25 end)
        ctrl = {}
        -- Clean, dirty, plain number, numeric string, and dependent LazyVars:
        ctrl.Left = make_lv(nil, function()
            local v = base_x()
            -- Side effect during Left() marks Right dirty before Right is read!
            ctrl.Right:SetDirty()
            return v + 5
        end)
        ctrl.Top = 40
        ctrl.Right = make_lv(999, function() return ctrl.Left() + 120 end)
        ctrl.Bottom = '260'
        ctrl.Width = make_lv(120, function() return 120 end)
        ctrl.Height = make_lv(nil, function() return 220 end)
        ctrl.Depth = make_lv(nil, function()
            depth_calls = depth_calls + 1
            return 7
        end)
    )");
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());

    lua_State* L = lua.raw();
    lua_getglobal(L, "ctrl");
    const int tbl = lua_gettop(L);

    // 1. read_ui_rect_layout must evaluate Left (which dirties Right), recompute Right & Height,
    //    and MUST NOT evaluate Depth!
    const osc::ui::UILayout rect_only = osc::ui::read_ui_rect_layout(L, tbl);
    CHECK(lua_gettop(L) == tbl);
    CHECK(rect_only.left == 15.0f);
    CHECK(rect_only.top == 40.0f);
    CHECK(rect_only.right == 135.0f);
    CHECK(rect_only.bottom == 260.0f);
    CHECK(rect_only.width == 120.0f);
    CHECK(rect_only.height == 220.0f);
    lua_getglobal(L, "depth_calls");
    CHECK(lua_tonumber(L, -1) == 0.0);
    lua_pop(L, 1);

    // 2. read_ui_layout evaluates Depth too and matches read_lazyvar on every field.
    const osc::ui::UILayout full = osc::ui::read_ui_layout(L, tbl);
    CHECK(lua_gettop(L) == tbl);
    CHECK(full.left == osc::ui::read_lazyvar(L, tbl, "Left"));
    CHECK(full.top == osc::ui::read_lazyvar(L, tbl, "Top"));
    CHECK(full.right == osc::ui::read_lazyvar(L, tbl, "Right"));
    CHECK(full.bottom == osc::ui::read_lazyvar(L, tbl, "Bottom"));
    CHECK(full.width == osc::ui::read_lazyvar(L, tbl, "Width"));
    CHECK(full.height == osc::ui::read_lazyvar(L, tbl, "Height"));
    CHECK(full.depth == 7.0f);
    CHECK(full.depth == osc::ui::read_lazyvar(L, tbl, "Depth"));
    lua_getglobal(L, "depth_calls");
    CHECK(lua_tonumber(L, -1) == 1.0);
    lua_pop(L, 1);

    // 3. Pure-Lua SetDirty() on base_x + Left must immediately be observed (no stale C++ cache!).
    REQUIRE(lua.do_string("base_x:SetDirty() ctrl.Left:SetDirty()").ok());
    const osc::ui::UILayout after_dirty = osc::ui::read_ui_layout(L, tbl);
    CHECK(after_dirty.left == 30.0f);
    CHECK(after_dirty.right == 150.0f);
    CHECK(after_dirty.depth == 7.0f);
    lua_pop(L, 1);
}

TEST_CASE("UIControlRegistry tracks active_frame_controls, world_views, and movies dynamically",
          "[ui][lua]") {
    InputFixture f;
    f.run(R"(
        frame_log = {}
        local function make(name)
            local c = setmetatable({
                OnFrame = function(self, dt)
                    table.insert(frame_log, name)
                    if self.stop_after then self:SetNeedsFrameUpdate(false) end
                    if self.kill_other then self.kill_other:Destroy() end
                end,
            }, { __index = moho.control_methods })
            InternalCreateGroup(c, GetFrame(0))
            return c
        end
        for i = 1, 20 do make('static_' .. i) end
        a = make('a')
        b = make('b')
        c = make('c')
        a:SetNeedsFrameUpdate(true)
        b:SetNeedsFrameUpdate(true)
        c:SetNeedsFrameUpdate(true)
        mov = setmetatable({}, { __index = moho.movie_methods })
        InternalCreateMovie(mov, GetFrame(0))
    )");

    auto* ca = control_of(f.lua.raw(), "a");
    auto* cb = control_of(f.lua.raw(), "b");
    auto* cc = control_of(f.lua.raw(), "c");
    auto* cmov = control_of(f.lua.raw(), "mov");
    REQUIRE(ca);
    REQUIRE(cb);
    REQUIRE(cc);
    REQUIRE(cmov);

    CHECK(f.registry.active_frame_controls() == std::vector<osc::ui::UIControl*>{ca, cb, cc});
    CHECK(f.registry.movies() == std::vector<osc::ui::UIControl*>{cmov});

    // Registering a WorldView directly updates world_views(), and destroying drops it.
    auto wv = std::make_unique<osc::ui::WorldView>();
    osc::ui::WorldView* wv_ptr = wv.get();
    const osc::u32 wv_id = f.registry.add(std::move(wv));
    CHECK(f.registry.world_views() == std::vector<osc::ui::WorldView*>{wv_ptr});
    CHECK(f.registry.get(wv_id) == wv_ptr);

    // Turning NeedsFrameUpdate off and back on preserves ascending control_id() order.
    f.run("a:SetNeedsFrameUpdate(false) a:SetNeedsFrameUpdate(true)");
    CHECK(f.registry.active_frame_controls() == std::vector<osc::ui::UIControl*>{ca, cb, cc});

    // Dynamic disable + destruction mid-OnFrame cleanly skips destroyed/disabled controls.
    f.run("a.stop_after = true; a.kill_other = b");
    f.dispatch.update_controls(f.lua.raw(), f.registry, 0.016);
    CHECK(f.check("table.concat(frame_log, ',') == 'a,c'"));
    CHECK(f.registry.active_frame_controls() == std::vector<osc::ui::UIControl*>{cc});

    // Next frame only 'c' runs.
    f.run("frame_log = {}");
    f.dispatch.update_controls(f.lua.raw(), f.registry, 0.016);
    CHECK(f.check("table.concat(frame_log, ',') == 'c'"));

    // Destroying WorldView and Movie removes them from their compact lists.
    f.registry.destroy(wv_id);
    CHECK(f.registry.world_views().empty());
    CHECK(f.registry.get(wv_id) == nullptr);
    f.run("moho.control_methods.Destroy(mov)");
    CHECK(f.registry.movies().empty());
}

TEST_CASE("UIRenderer grows instance buffers past MAX_UI_QUADS and fuses WorldView collection",
          "[ui][renderer]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    osc::vfs::VirtualFileSystem vfs;
    osc::renderer::Renderer r;
    REQUIRE(r.init(256, 256, "ui_quads_grow", /*offscreen=*/true));
    r.init_ui_caches(&vfs);

    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    // 1. Create 9,000 visible solid-color Bitmap controls (> MAX_UI_QUADS = 8192):
    //    8,500 green quads at depth 10 covering (2, 2, 16x16), followed by 500 red
    //    quads at depth 20 covering (200, 200, 16x16). After depth-sorting, the red
    //    quads sit at instance indices 8500..8999 — strictly beyond MAX_UI_QUADS — so
    //    (208, 208) can only render red if the instance buffer grows dynamically.
    auto res = lua.do_string(R"(
        local root = GetFrame(0)
        rawset(root, 'Left', 0) rawset(root, 'Top', 0)
        rawset(root, 'Right', 256) rawset(root, 'Bottom', 256)
        rawset(root, 'Width', 256) rawset(root, 'Height', 256)
        rawset(root, 'Depth', 0)
        bitmaps = {}
        for i = 1, 9000 do
            local b = setmetatable({}, { __index = moho.bitmap_methods })
            InternalCreateBitmap(b, root)
            if i <= 8500 then
                rawset(b, 'Left', 2) rawset(b, 'Top', 2)
                rawset(b, 'Right', 18) rawset(b, 'Bottom', 18)
                rawset(b, 'Width', 16) rawset(b, 'Height', 16)
                rawset(b, 'Depth', 10)
                b:InternalSetSolidColor('ff00ff00')
            else
                rawset(b, 'Left', 200) rawset(b, 'Top', 200)
                rawset(b, 'Right', 216) rawset(b, 'Bottom', 216)
                rawset(b, 'Width', 16) rawset(b, 'Height', 16)
                rawset(b, 'Depth', 20)
                b:InternalSetSolidColor('ffff0000')
            end
            bitmaps[i] = b
        end
    )");
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());

    auto capture_frame = [&]() -> osc::ImageRGBA8 {
        osc::ImageRGBA8 captured;
        REQUIRE(r.request_capture([&](osc::ImageRGBA8 img) { captured = std::move(img); }));
        r.render_ui_only(lua.raw(), &registry);
        REQUIRE(captured.width == 256);
        REQUIRE(captured.height == 256);
        REQUIRE(captured.pixels.size() == 256u * 256u * 4u);
        return captured;
    };
    auto pixel_at = [](const osc::ImageRGBA8& img, osc::u32 x, osc::u32 y) {
        const size_t off = (static_cast<size_t>(y) * img.width + x) * 4u;
        return std::array<osc::u8, 4>{img.pixels[off], img.pixels[off + 1], img.pixels[off + 2],
                                      img.pixels[off + 3]};
    };

    // Render two frames so both FRAMES_IN_FLIGHT slots grow dynamically past 8,192.
    for (int frame = 0; frame < 2; ++frame) {
        const auto img = capture_frame();
        const auto green_px = pixel_at(img, 8, 8);
        CHECK(green_px[0] < 10);
        CHECK(green_px[1] > 240);
        CHECK(green_px[2] < 10);
        const auto red_px = pixel_at(img, 208, 208);
        CHECK(red_px[0] > 240);
        CHECK(red_px[1] < 10);
        CHECK(red_px[2] < 10);
    }

    // 2. Fused WorldView collection: main WorldView at depth 5 occludes depth-1 red quad
    //    inside its rect while preserving depth-10 blue foreground quad.
    res = lua.do_string(R"(
        for i = 1, 9000 do moho.control_methods.Destroy(bitmaps[i]) end
        bitmaps = nil
        local root = GetFrame(0)
        local function solid(l, t, w, h, d, col)
            local b = setmetatable({}, { __index = moho.bitmap_methods })
            InternalCreateBitmap(b, root)
            rawset(b, 'Left', l) rawset(b, 'Top', t)
            rawset(b, 'Right', l + w) rawset(b, 'Bottom', t + h)
            rawset(b, 'Width', w) rawset(b, 'Height', h)
            rawset(b, 'Depth', d)
            b:InternalSetSolidColor(col)
            return b
        end
        under_world = solid(10, 10, 40, 40, 1, 'ffff0000')
        over_world = solid(100, 10, 40, 40, 10, 'ff0000ff')
        wv = setmetatable({}, { __index = moho.control_methods })
        rawset(wv, 'Left', 0) rawset(wv, 'Top', 0)
        rawset(wv, 'Right', 256) rawset(wv, 'Bottom', 256)
        rawset(wv, 'Width', 256) rawset(wv, 'Height', 256)
        rawset(wv, 'Depth', 5)
    )");
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());

    auto wv = std::make_unique<osc::ui::WorldView>();
    osc::ui::WorldView* wv_ptr = wv.get();
    lua_State* L = lua.raw();
    lua_getglobal(L, "wv");
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, wv_ptr);
    lua_rawset(L, -3);
    wv_ptr->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    lua_pushstring(L, "__osc_root_frame");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    auto* root_ctrl = static_cast<osc::ui::UIControl*>(lua_touserdata(L, -1));
    lua_pop(L, 2);
    REQUIRE(root_ctrl);
    wv_ptr->set_parent(root_ctrl);
    registry.add(std::move(wv));

    const auto img = capture_frame();
    const auto occluded_px = pixel_at(img, 25, 25);
    CHECK(occluded_px[0] < 10);
    CHECK(occluded_px[1] < 10);
    CHECK(occluded_px[2] < 10);
    const auto visible_px = pixel_at(img, 115, 25);
    CHECK(visible_px[0] < 10);
    CHECK(visible_px[1] < 10);
    CHECK(visible_px[2] > 240);
    const auto views = r.ui_views();
    REQUIRE(views.size() == 1);
    CHECK(views[0].x == 0.0f);
    CHECK(views[0].y == 0.0f);
    CHECK(views[0].w == 256.0f);
    CHECK(views[0].h == 256.0f);
}

TEST_CASE("Wave 7 R7d: EngineStats::publish reuses Lua tables in place, updates luaL_setn on new "
          "children, and recovers if clobbered",
          "[ui][stats][wave7]") {
    osc::lua::EngineStats stats;
    stats.set_float("Frame_Time", 16.5f);
    stats.set_float("Frame_FPS", 60.0f);
    stats.set_string("Heap_Total", "128.0M");
    stats.set_int("EntityCount_Unit", 10);

    osc::lua::LuaState lua;
    stats.publish(lua.raw());
    REQUIRE(lua.do_string(R"(
        saved_root = __EngineStats
        saved_frame = __EngineStats.Children[1]
        saved_time = saved_frame.Children[1]
        saved_heap = __EngineStats.Children[2]
        saved_ec = __EngineStats.Children[3]
        assert(saved_time.Value == 16.5)
        assert(table.getn(saved_ec.Children) == 1)
    )")
                .ok());

    // 1. Updating values in place preserves exact Lua table identities (zero table allocs).
    stats.set_float("Frame_Time", 12.25f);
    stats.set_string("Heap_Total", "128.0M");
    stats.set_int("EntityCount_Unit", 42);
    stats.publish(lua.raw());
    REQUIRE(lua.do_string(R"(
        assert(__EngineStats == saved_root, 'root reused')
        assert(__EngineStats.Children[1] == saved_frame, 'frame reused')
        assert(__EngineStats.Children[1].Children[1] == saved_time, 'time reused')
        assert(__EngineStats.Children[1].Children[1].Value == 12.25)
        assert(__EngineStats.Children[2] == saved_heap, 'heap reused')
        assert(__EngineStats.Children[2].Children[1].Value == '128.0M')
        assert(__EngineStats.Children[3] == saved_ec, 'entity count reused')
        assert(__EngineStats.Children[3].Children[1].Value == 42)
    )")
                .ok());

    // 2. Appending a new dynamic child updates table.getn via luaL_setn while keeping parent.
    stats.set_int("EntityCount_Projectile", 7);
    stats.publish(lua.raw());
    REQUIRE(lua.do_string(R"(
        assert(__EngineStats == saved_root)
        assert(__EngineStats.Children[3] == saved_ec)
        assert(table.getn(__EngineStats.Children[3].Children) == 2)
        assert(__EngineStats.Children[3].Children[2].Name == 'Projectile')
        assert(__EngineStats.Children[3].Children[2].Value == 7)
    )")
                .ok());

    // 3. If a UI script clobbers __EngineStats or Children, publish falls back to a clean rebuild.
    REQUIRE(lua.do_string("__EngineStats.Children = 'corrupted'").ok());
    stats.publish(lua.raw());
    REQUIRE(lua.do_string(R"(
        assert(type(__EngineStats.Children) == 'table')
        assert(table.getn(__EngineStats.Children) == 3)
        assert(__EngineStats.Children[3].Children[2].Value == 7)
    )")
                .ok());

    REQUIRE(lua.do_string("__EngineStats = 12345").ok());
    stats.publish(lua.raw());
    REQUIRE(lua.do_string(R"(
        assert(type(__EngineStats) == 'table' and __EngineStats.Name == 'Root')
        assert(table.getn(__EngineStats.Children) == 3)
    )")
                .ok());
}

TEST_CASE("ClearChildren destroys every child control and invokes OnDestroy", "[ui][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);

    auto result = lua.do_string(R"(
        destroyed_log = {}
        local function group(parent, name)
            local c = setmetatable({
                OnDestroy = function(self) table.insert(destroyed_log, name) end
            }, { __index = moho.control_methods })
            InternalCreateGroup(c, parent)
            return c
        end
        local frame = GetFrame(0)
        local parent = group(frame, 'parent')
        local child = group(parent, 'child')
        local grand = group(child, 'grand')
        parent:ClearChildren()
        assert(table.concat(destroyed_log, ',') == 'grand,child', table.concat(destroyed_log, ','))
        assert(child:GetParent() == nil)
        assert(grand:GetParent() == nil)
        assert(parent:GetParent() == frame)
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    CHECK(result.ok());
    // Root = 1, parent = 2, child = 3, grand = 4
    CHECK(registry.get(2) != nullptr);
    CHECK(registry.get(3) == nullptr);
    CHECK(registry.get(4) == nullptr);
}

TEST_CASE("Wave E: UIControlRegistry reclaims destroyed controls and coalesces mouse motion",
          "[ui][perf]") {
    osc::ui::UIControlRegistry reg;
    const osc::u32 id1 = reg.create();
    const osc::u32 id2 = reg.create();
    const osc::u32 id3 = reg.create();
    REQUIRE(reg.count() == 3);

    osc::ui::UIControl* c2 = reg.get(id2);
    REQUIRE(c2 != nullptr);
    osc::ui::UIControl::WorldMesh wm;
    wm.hidden = false;
    c2->set_world_mesh(wm);
    CHECK(reg.world_meshes().size() == 1);

    // Destroy id2 and collect garbage: slot is freed, count drops, world_meshes_ drops it.
    reg.destroy(id2);
    CHECK(reg.count() == 2);
    CHECK(reg.world_meshes().empty());
    CHECK(reg.get(id2) == nullptr);
    reg.collect_garbage();
    CHECK(reg.all()[id2 - 1] == nullptr);
    CHECK(reg.get(id1) != nullptr);
    CHECK(reg.get(id3) != nullptr);

    // Consecutive mouse moves with matching button state coalesce into a single motion event.
    osc::ui::UIDispatch dispatch;
    for (int i = 0; i < 20; ++i) {
        dispatch.on_cursor_pos(10.0 + static_cast<double>(i), 20.0 + static_cast<double>(i));
    }
    CHECK(dispatch.mouse_x() == 29.0);
    CHECK(dispatch.mouse_y() == 39.0);
    CHECK(dispatch.pending_event_count() == 1);
}

TEST_CASE("A destroyed scrollbar lets go of its scrollable", "[ui][lua][scroll]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, registry);
    const auto run = [&](const char* code) {
        const auto result = lua.do_string(code);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    };
    const auto collect = [&] { lua_setgcthreshold(lua.raw(), 0); };

    run(R"(
        weak = setmetatable({}, { __mode = 'v' })
        list = setmetatable({}, { __index = moho.item_list_methods })
        InternalCreateItemList(list, GetFrame(0))
        bar = setmetatable({}, { __index = moho.scrollbar_methods })
        InternalCreateScrollbar(bar, GetFrame(0), 'Vert')
        bar:SetScrollable(list)
        weak[1] = list
        moho.control_methods.Destroy(list)
        list = nil
    )");
    collect();
    run("assert(weak[1])");
    run("moho.control_methods.Destroy(bar)");
    collect();
    run("assert(not weak[1])");
}

namespace {

std::vector<char> scmap_bytes(const std::vector<char>& preview) {
    std::vector<char> map{'M', 'a', 'p', 0x1a};
    const auto zeros = [&](std::size_t count) { map.insert(map.end(), count, 0); };
    const auto put = [&](std::int32_t value) {
        zeros(4);
        std::memcpy(&map[map.size() - 4], &value, 4);
    };
    zeros(26); // the header, up to the preview's length
    put(static_cast<std::int32_t>(preview.size()));
    map.insert(map.end(), preview.begin(), preview.end());
    put(56);                // version
    put(2);                 // width
    put(2);                 // height
    zeros(4 + 9 * 2);       // height scale and heights
    zeros(1 + 3);           // flag and three empty strings
    put(0);                 // no cubemaps
    zeros(23 * 4 + 1 + 12); // lighting, then no water
    return map;
}

struct MapPreviewFixture {
    osc::vfs::VirtualFileSystem vfs;
    const CountingMemoryMount* mount = nullptr;
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    osc::ui::UIControlRegistry registry;

    explicit MapPreviewFixture(const std::vector<char>& preview) {
        auto files = std::make_unique<CountingMemoryMount>();
        files->add("/maps/a.scmap", scmap_bytes(preview));
        mount = files.get();
        vfs.mount("/", std::move(files));
        lua.set_vfs(&vfs);
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_ui_bindings(lua, registry);
        osc::lua::register_user_bindings(lua);
        run(R"(
            function make()
                local c = setmetatable({}, { __index = moho.ui_map_preview_methods })
                InternalCreateMapPreview(c, GetFrame(0))
                return c
            end
        )");
    }

    void run(const char* code) {
        const auto result = lua.do_string(code);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    }

    void set_renderer(osc::renderer::Renderer& renderer) {
        lua_pushstring(lua.raw(), "__osc_renderer");
        lua_pushlightuserdata(lua.raw(), &renderer);
        lua_rawset(lua.raw(), LUA_REGISTRYINDEX);
    }
};

} // namespace

TEST_CASE("A map preview reads no map with nowhere to draw it", "[ui][lua]") {
    MapPreviewFixture f{{}};
    f.run("make():SetTextureFromMap('/maps/a.scmap')");
    CHECK(f.mount->reads() == 0);
}

TEST_CASE("A map preview whose texture is made reads its map no more", "[ui][lua][renderer]") {
    if (!osc::test::vulkan_device()) {
        SKIP("no Vulkan device");
    }

    const auto preview =
        GENERATE(dxt5_bytes(255, 0), std::vector<char>{}, std::vector<char>{'b', 'a', 'd'});
    MapPreviewFixture f{preview};
    osc::renderer::Renderer r;
    REQUIRE(r.init(256, 256, "map_preview_reads", /*offscreen=*/true));
    r.init_ui_caches(&f.vfs);
    f.set_renderer(r);

    const int before = f.mount->reads();
    f.run("first = make() first:SetTextureFromMap('/maps/a.scmap')");
    CHECK(f.mount->reads() == before + 1);
    f.run("second = make()");
    control_of(f.lua.raw(), "second")->set_has_solid_color(true);
    f.run("second:SetTextureFromMap('/maps/a.scmap')");
    CHECK(f.mount->reads() == before + 1);

    lua_State* L = f.lua.raw();
    for (const char* name : {"first", "second"}) {
        INFO(name);
        const auto* control = control_of(L, name);
        CHECK(control->texture_path() == "__osc_mappreview_/maps/a.scmap");
        CHECK_FALSE(control->has_solid_color());
    }
}
