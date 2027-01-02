#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/user_bindings.hpp"
#include "renderer/font_cache.hpp"
#include "renderer/renderer.hpp"
#include "renderer/texture_cache.hpp"
#include "renderer/ui_renderer.hpp"
#include "sim/sim_state.hpp"
#include "sim/world_snapshot.hpp"
#include "support/memory_mount.hpp"
#include "support/vulkan_device.hpp"
#include "ui/ui_control.hpp"
#include "ui/world_view.hpp"
#include "vfs/virtual_file_system.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>

TEST_CASE("UIRenderer::collect_ui performs zero GPU slot writes before finish_and_upload",
          "[renderer][ui][overlap]") {
    osc::lua::LuaState ui_lua;
    lua_State* L = ui_lua.raw();
    osc::ui::UIControlRegistry registry;
    auto root_ptr = std::make_unique<osc::ui::UIControl>();
    osc::ui::UIControl* root = root_ptr.get();
    root->set_solid_color(0xFFFFFFFFu);
    root->set_has_solid_color(true);
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, root);
    lua_rawset(L, -3);
    const auto set_num = [&](const char* k, double v) {
        lua_pushstring(L, k);
        lua_pushnumber(L, v);
        lua_rawset(L, -3);
    };
    set_num("Left", 0.0);
    set_num("Top", 0.0);
    set_num("Right", 100.0);
    set_num("Bottom", 50.0);
    set_num("Depth", 1.0);
    lua_pushvalue(L, -1);
    const int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    root->set_lua_table_ref(ref);
    lua_pushstring(L, "__osc_root_frame");
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    registry.add(std::move(root_ptr));

    // Uninitialized UIRenderer has null instance_mapped_ (no GPU device needed):
    // collect_ui runs purely on CPU and stages quads without touching GPU buffers.
    osc::renderer::UIRenderer ui_renderer;
    osc::renderer::TextureCache textures;
    osc::renderer::FontCache fonts;
    ui_renderer.collect_ui(L, registry, textures, fonts, 100, 50, 0.0f, 0.0f);
    CHECK(ui_renderer.has_staged_ui());
    CHECK(ui_renderer.staged_quad_count() == 1);
    CHECK(ui_renderer.quad_count() == 0);
}

TEST_CASE("A replaced UI's split views aren't drawn", "[renderer][ui]") {
    if (!osc::test::vulkan_device()) {
        SKIP("no Vulkan device");
    }

    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<osc::test::MemoryMount>());
    osc::renderer::Renderer r;
    REQUIRE(r.init(800, 600, "replaced_views", /*offscreen=*/true));
    r.init_ui_caches(&vfs);

    const auto make_ui = [&](osc::lua::LuaState& lua, osc::sim::SimState& sim,
                             osc::ui::UIControlRegistry& registry, const char* views) {
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_ui_bindings(lua, registry);
        osc::lua::register_user_bindings(lua);
        lua_State* L = lua.raw();
        lua_pushstring(L, "__osc_renderer");
        lua_pushlightuserdata(L, &r);
        lua_rawset(L, LUA_REGISTRYINDEX);
        const std::string code = std::string(R"(
            drawn = 0
            local function view(camera, left, width)
                local v = {}
                setmetatable(v, { __index = moho.UIWorldView })
                moho.UIWorldView.__init(v, GetFrame(0), camera)
                rawset(v, 'Left', left) rawset(v, 'Top', 0)
                rawset(v, 'Right', left + width) rawset(v, 'Bottom', 600)
                rawset(v, 'Width', width) rawset(v, 'Height', 600)
                rawset(v, 'Depth', 1)
                v:SetCustomRender(true)
                v.OnRenderWorld = function() drawn = drawn + 1 end
            end
        )") + views;
        const auto result = lua.do_string(code);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    };

    osc::sim::WorldEvents events;
    const osc::sim::FrameView view;
    {
        osc::lua::LuaState lua;
        osc::sim::SimState sim(lua.raw(), nullptr);
        osc::ui::UIControlRegistry registry;
        make_ui(lua, sim, registry, "view('WorldCamera', 0, 400) view('WorldCamera2', 400, 400)");
        r.prepare_live_and_ui(view, events, nullptr, lua.raw(), &registry);
        r.prepare_live_and_ui(view, events, nullptr, lua.raw(), &registry);
        REQUIRE(r.drawn_views().size() == 2);
        r.forget_ui_controls();
    }

    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    make_ui(lua, sim, registry, "view('WorldCamera', 0, 800)");
    CHECK(r.drawn_views().size() == 1);
    r.prepare_live_and_ui(view, events, nullptr, lua.raw(), &registry);
    CHECK(r.drawn_views().size() == 1);
    CHECK(r.camera().viewport_width() == 800.0f);
    const auto drawn = lua.do_string("assert(drawn == 1, 'drawn ' .. drawn)");
    INFO((drawn.ok() ? std::string() : drawn.error().message));
    CHECK(drawn.ok());
}
