#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/camera.hpp"
#include "renderer/gpu_uploads.hpp"
#include "renderer/minimap_renderer.hpp"
#include "renderer/pipeline_builder.hpp"
#include "renderer/shader_utils.hpp"
#include "renderer/strategic_icon_renderer.hpp"
#include "renderer/texture_cache.hpp"
#include "sim/world_snapshot.hpp"
#include "support/vulkan_device.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using osc::renderer::fit_map_area;
using osc::f32;

TEST_CASE("Minimap area: a square map fills a square view", "[minimap]") {
    const auto a = fit_map_area(10, 20, 200, 200, 512, 512);
    CHECK(a.x == 10);
    CHECK(a.y == 20);
    CHECK(a.w == 200);
    CHECK(a.h == 200);
}

TEST_CASE("Minimap area: a map keeps its aspect, centred in the view", "[minimap]") {
    // FA's minimap window is resizable; a 2:1 map in a square view is
    // letterboxed, so clicks map to the right world position.
    const auto wide = fit_map_area(0, 0, 200, 200, 1024, 512);
    CHECK(wide.x == 0);
    CHECK(wide.w == 200);
    CHECK(wide.h == 100);
    CHECK(wide.y == 50);

    const auto tall = fit_map_area(100, 0, 300, 150, 512, 512);
    CHECK(tall.w == 150);
    CHECK(tall.h == 150);
    CHECK(tall.x == 175);
    CHECK(tall.y == 0);
}

TEST_CASE("Minimap area: no view or no map draws nothing", "[minimap]") {
    CHECK(fit_map_area(0, 0, 0, 200, 512, 512).w == 0);
    CHECK(fit_map_area(0, 0, 200, 200, 0, 512).w == 0);
}

TEST_CASE("Minimap clicks: the whole view is the minimap's", "[minimap]") {
    using osc::renderer::MapArea;
    using osc::renderer::minimap_to_world;
    // A 1024x512 map letterboxed in a 200x200 view: drawn at y 50..150.
    const MapArea view{0, 0, 200, 200};
    const MapArea area = fit_map_area(0, 0, 200, 200, 1024, 512);
    f32 wx = -1, wz = -1;

    REQUIRE(minimap_to_world(view, area, 100, 100, 1024, 512, wx, wz));
    CHECK(wx == 512);
    CHECK(wz == 256);

    // The letterbox margin is still the minimap: no click-through to the
    // world behind it; it maps to the nearest map edge.
    REQUIRE(minimap_to_world(view, area, 50, 10, 1024, 512, wx, wz));
    CHECK(wx == 256);
    CHECK(wz == 0);

    CHECK_FALSE(minimap_to_world(view, area, 250, 100, 1024, 512, wx, wz)); // outside
    CHECK_FALSE(minimap_to_world({}, {}, 0, 0, 1024, 512, wx, wz));        // not drawn
}

TEST_CASE("Cartographic minimap: the view's pixels as the UI clips them", "[minimap]") {
    using Catch::Matchers::WithinAbs;
    using osc::renderer::cartographic_minimap;
    // Left, Top, Width and Height each truncated, as the UI renderer's clip
    // takes them: the frame is drawn at that size, pixel for pixel
    const auto m = cartographic_minimap(40.4f, 30.6f, 241.3f, 180.8f, 1024, 1024);
    REQUIRE(m);
    CHECK(m->rect.x == 40);
    CHECK(m->rect.y == 30);
    CHECK(m->rect.w == 241);
    CHECK(m->rect.h == 180);
    CHECK(m->frame.width == 241);
    CHECK(m->frame.height == 180);
    // A square map in a wide view: the map fills it top to bottom, centred,
    // the world running past its sides (the frame's black)
    CHECK(m->frame.z0 == 0);
    CHECK(m->frame.z1 == 1024);
    CHECK_THAT(m->frame.x0 + m->frame.x1, WithinAbs(1024.0, 1e-3));
    CHECK(m->frame.x0 < 0);
    // A pixel is as many world units each way
    CHECK_THAT((m->frame.x1 - m->frame.x0) / 241.0f, WithinAbs(1024.0f / 180.0f, 1e-3));
}

TEST_CASE("Cartographic minimap: on a scaled display, the device pixels the UI clips it to",
          "[minimap]") {
    using Catch::Matchers::WithinAbs;
    using osc::renderer::cartographic_minimap;
    const auto one = cartographic_minimap(40.4f, 30.6f, 241.3f, 180.8f, 1024, 1024);
    const auto two = cartographic_minimap(40.4f, 30.6f, 241.3f, 180.8f, 1024, 1024, 2.0f);
    REQUIRE(one);
    REQUIRE(two);
    CHECK(two->rect.x == 40);
    CHECK(two->rect.y == 30);
    CHECK(two->rect.w == 241);
    CHECK(two->rect.h == 180);
    CHECK(two->frame.width == 482);
    CHECK(two->frame.height == 360);
    CHECK(two->frame.x0 == one->frame.x0);
    CHECK(two->frame.x1 == one->frame.x1);
    CHECK(two->frame.z0 == one->frame.z0);
    CHECK(two->frame.z1 == one->frame.z1);

    const auto odd = cartographic_minimap(41, 30, 241, 180, 1024, 1024, 1.5f);
    REQUIRE(odd);
    CHECK(odd->frame.width == 362);
    CHECK(odd->frame.height == 270);
    CHECK_THAT(odd->rect.x * 1.5f, WithinAbs(61.0, 1e-4));
    CHECK_THAT((odd->rect.x + odd->rect.w) * 1.5f, WithinAbs(423.0, 1e-4));
    CHECK_THAT(odd->rect.y * 1.5f, WithinAbs(45.0, 1e-4));
    CHECK_THAT((odd->rect.y + odd->rect.h) * 1.5f, WithinAbs(315.0, 1e-4));
}

TEST_CASE("Cartographic minimap: a wide map in a square view runs past its top and bottom",
          "[minimap]") {
    const auto m = osc::renderer::cartographic_minimap(0, 0, 200, 200, 1024, 512);
    REQUIRE(m);
    CHECK(m->frame.x0 == 0);
    CHECK(m->frame.x1 == 1024);
    CHECK(m->frame.z0 == -256);
    CHECK(m->frame.z1 == 768);
}

TEST_CASE("Cartographic minimap: at least a pixel; nothing without a map", "[minimap]") {
    using osc::renderer::cartographic_minimap;
    const auto tiny = cartographic_minimap(5.9f, 5.9f, 0.4f, 0.4f, 512, 512);
    REQUIRE(tiny);
    CHECK(tiny->rect.w == 1);
    CHECK(tiny->frame.width == 1);
    CHECK(tiny->frame.height == 1);
    CHECK_FALSE(cartographic_minimap(0, 0, 200, 200, 0, 512));
    CHECK_FALSE(cartographic_minimap(0, 0, std::nanf(""), 200, 512, 512));
}

TEST_CASE("Minimap world: the whole map shows where fit_map_area fits it", "[minimap]") {
    using Catch::Matchers::WithinAbs;
    using osc::renderer::map_area;
    using osc::renderer::whole_map_world;
    for (const auto& [x, y, w, h, map_w, map_h] :
         std::vector<std::array<f32, 6>>{{10, 20, 200, 200, 512, 512},
                                         {0, 0, 200, 200, 1024, 512},
                                         {100, 0, 300, 150, 512, 512},
                                         {40, 30, 241, 180, 1024, 1024}}) {
        const auto fit = fit_map_area(x, y, w, h, map_w, map_h);
        const auto area = map_area(x, y, w, h, whole_map_world(w, h, map_w, map_h), map_w, map_h);
        CHECK_THAT(area.x, WithinAbs(fit.x, 1e-3));
        CHECK_THAT(area.y, WithinAbs(fit.y, 1e-3));
        CHECK_THAT(area.w, WithinAbs(fit.w, 1e-3));
        CHECK_THAT(area.h, WithinAbs(fit.h, 1e-3));
    }
    CHECK(map_area(0, 0, 200, 200, {}, 512, 512).w == 0);
    CHECK(whole_map_world(200, 200, 0, 512).x1 == 0);
}

TEST_CASE("Minimap world: an orthographic camera's zoom across its viewport, about the pivot",
          "[minimap]") {
    using Catch::Matchers::WithinAbs;
    using Catch::Matchers::WithinRel;
    using osc::renderer::camera_world;
    using osc::renderer::map_area;
    using osc::renderer::MapArea;
    using osc::renderer::minimap_to_world;
    const osc::map::Heightmap ground(256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 1280));
    osc::renderer::Camera camera;
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256, 256);
    camera.set_viewport(250, 200);
    camera.set_ortho(true);
    camera.reset();
    camera.set_max_zoom_mult(1.0f);
    camera.frame(1.0 / 60.0);
    const auto whole = osc::renderer::whole_map_world(250, 200, 256, 256);
    const auto shown = camera_world(camera);
    const f32 down = 256 + osc::renderer::Camera::kBorderSize;
    const f32 across = down * 250 / 200;
    CHECK_THAT(shown.x0, WithinAbs(128 - across / 2 + 0.5, 0.01));
    CHECK_THAT(shown.z0, WithinAbs(128 - down / 2 + 0.5, 0.01));
    CHECK_THAT(shown.x1, WithinAbs(128 + across / 2 + 0.5, 0.01));
    CHECK_THAT(shown.z1, WithinAbs(128 + down / 2 + 0.5, 0.01));

    const MapArea view{0, 0, 250, 200};
    const auto under = [&](const osc::renderer::MinimapWorld& world, f32 mx, f32 my) {
        f32 wx = 0;
        f32 wz = 0;
        const MapArea area = map_area(view.x, view.y, view.w, view.h, world, 256, 256);
        REQUIRE(minimap_to_world(view, area, mx, my, 256, 256, wx, wz));
        return std::array<f32, 2>{wx, wz};
    };
    const auto before = under(shown, 50, 40);
    camera.set_pivot(50, 40);
    camera.zoom(1);
    camera.zoom(1);
    camera.frame(1.0);
    const auto near = camera_world(camera);
    CHECK_THAT(near.x1 - near.x0, WithinRel(camera.requested_zoom(), 1e-4f));
    CHECK(near.x1 - near.x0 < whole.x1 - whole.x0);
    CHECK_THAT((near.z1 - near.z0) * 250.0f / 200.0f, WithinRel(near.x1 - near.x0, 1e-4f));
    const auto after = under(near, 50, 40);
    CHECK_THAT(after[0], WithinAbs(before[0], 0.15));
    CHECK_THAT(after[1], WithinAbs(before[1], 0.15));
    const auto middle = under(near, 125, 100);
    CHECK_THAT(middle[0], WithinAbs(camera.focus_x() + 0.5, 0.01));
    CHECK_THAT(middle[1], WithinAbs(camera.focus_z() + 0.5, 0.01));
}

namespace {

int covered(const std::vector<osc::renderer::UIInstance>& runs, f32 x, f32 y) {
    int n = 0;
    for (const auto& r : runs) {
        if (x >= r.rect[0] && x < r.rect[0] + r.rect[2] && y >= r.rect[1] &&
            y < r.rect[1] + r.rect[3]) {
            ++n;
        }
    }
    return n;
}

} // namespace

TEST_CASE("Minimap camera outline: yellow one-pixel lines, slanted edges too", "[minimap]") {
    using osc::renderer::camera_outline;
    const auto runs =
        camera_outline({{{60, 40}, {140, 40}, {160, 120}, {40, 120}}}, {0, 0, 200, 200});
    REQUIRE_FALSE(runs.empty());
    f32 area = 0;
    for (const auto& r : runs) {
        CHECK((r.rect[2] == 1 || r.rect[3] == 1));
        CHECK(r.color[0] == 1.0f);
        CHECK(r.color[1] == 1.0f);
        CHECK(r.color[2] == 0.0f);
        CHECK(r.color[3] == 1.0f);
        area += r.rect[2] * r.rect[3];
    }
    CHECK(area < 80 + 120 + 2 * 83 + 8);
    CHECK(covered(runs, 50, 80) == 1);
    CHECK(covered(runs, 60, 80) == 0);
    CHECK(covered(runs, 100, 40) == 1);
    CHECK(covered(runs, 100, 80) == 0);
}

TEST_CASE("Minimap camera outline: clipped to the view, not pressed onto its edge", "[minimap]") {
    using osc::renderer::camera_outline;
    const osc::renderer::MapArea view{10, 10, 100, 100};
    const auto runs = camera_outline({{{40, -50}, {80, -50}, {80, 60}, {40, 60}}}, view);
    REQUIRE_FALSE(runs.empty());
    for (const auto& r : runs) {
        CHECK(r.rect[0] >= view.x);
        CHECK(r.rect[1] >= view.y);
        CHECK(r.rect[0] + r.rect[2] <= view.x + view.w);
        CHECK(r.rect[1] + r.rect[3] <= view.y + view.h);
    }
    CHECK(covered(runs, 60, 10) == 0);
    CHECK(covered(runs, 40, 30) == 1);
    CHECK(covered(runs, 60, 60) == 1);
}

namespace {

struct HeadlessVulkan {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    osc::u32 queue_family = 0;
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;

    bool init() {
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.apiVersion = VK_API_VERSION_1_0;
        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;
        if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;

        osc::u32 dev_count = 0;
        vkEnumeratePhysicalDevices(instance, &dev_count, nullptr);
        if (dev_count == 0) return false;
        std::vector<VkPhysicalDevice> devs(dev_count);
        vkEnumeratePhysicalDevices(instance, &dev_count, devs.data());
        for (VkPhysicalDevice d : devs) {
            osc::u32 qf_count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qf_count, nullptr);
            std::vector<VkQueueFamilyProperties> qfs(qf_count);
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qf_count, qfs.data());
            for (osc::u32 i = 0; i < qf_count; ++i) {
                if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                    phys = d;
                    queue_family = i;
                    break;
                }
            }
            if (phys) break;
        }
        if (!phys) return false;

        const f32 prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = queue_family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) return false;
        vkGetDeviceQueue(device, queue_family, 0, &queue);

        VmaAllocatorCreateInfo aci{};
        aci.physicalDevice = phys;
        aci.device = device;
        aci.instance = instance;
        aci.vulkanApiVersion = VK_API_VERSION_1_0;
        if (vmaCreateAllocator(&aci, &allocator) != VK_SUCCESS) return false;

        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.queueFamilyIndex = queue_family;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(device, &pci, nullptr, &pool) != VK_SUCCESS) return false;
        return true;
    }

    template <class RecordFn> void submit(RecordFn&& fn) const {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        REQUIRE(vkAllocateCommandBuffers(device, &ai, &cmd) == VK_SUCCESS);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        REQUIRE(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        fn(cmd);
        REQUIRE(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        REQUIRE(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        REQUIRE(vkQueueWaitIdle(queue) == VK_SUCCESS);
        vkFreeCommandBuffers(device, pool, 1, &cmd);
    }

    ~HeadlessVulkan() {
        if (device) vkDeviceWaitIdle(device);
        if (pool) vkDestroyCommandPool(device, pool, nullptr);
        if (allocator) vmaDestroyAllocator(allocator);
        if (device) vkDestroyDevice(device, nullptr);
        if (instance) vkDestroyInstance(instance, nullptr);
    }
};

std::vector<osc::u8> make_icon_pixels(osc::u32 w, osc::u32 h, std::array<osc::u8, 3> border) {
    // Border (2px) keeps its own saturated colour; interior is mid-grey (128,128,128)
    // so StrategicIconPS replaces interior pixels with the unit's army colour.
    std::vector<osc::u8> px(static_cast<size_t>(w) * h * 4, 0);
    for (osc::u32 y = 0; y < h; ++y) {
        for (osc::u32 x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            const bool is_border = x < 2 || x + 2 >= w || y < 2 || y + 2 >= h;
            px[i + 0] = is_border ? border[0] : 128;
            px[i + 1] = is_border ? border[1] : 128;
            px[i + 2] = is_border ? border[2] : 128;
            px[i + 3] = 255;
        }
    }
    return px;
}

} // namespace

TEST_CASE("StrategicIconRenderer packs icons into 2D atlas and renders >5,000 icons in 1 draw call",
          "[renderer][strategic_icons][minimap]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    using namespace osc;
    using namespace osc::renderer;

    HeadlessVulkan vk;
    REQUIRE(vk.init());

    GpuUploads uploads;
    uploads.init(vk.device, vk.allocator, vk.pool, vk.queue);

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dsl_ci{};
    dsl_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl_ci.bindingCount = 1;
    dsl_ci.pBindings = &binding;
    VkDescriptorSetLayout tex_ds_layout = VK_NULL_HANDLE;
    REQUIRE(vkCreateDescriptorSetLayout(vk.device, &dsl_ci, nullptr, &tex_ds_layout) == VK_SUCCESS);

    VkSamplerCreateInfo samp_ci{};
    samp_ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samp_ci.magFilter = VK_FILTER_LINEAR;
    samp_ci.minFilter = VK_FILTER_LINEAR;
    samp_ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samp_ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samp_ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samp_ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler sampler = VK_NULL_HANDLE;
    REQUIRE(vkCreateSampler(vk.device, &samp_ci, nullptr, &sampler) == VK_SUCCESS);

    TextureCache tex_cache;
    tex_cache.init(vk.device, vk.allocator, uploads, tex_ds_layout, sampler, nullptr);

    // Offscreen 256x256 RGBA8 target + UI pipeline (identical to Renderer::create_ui_pipeline)
    constexpr u32 kW = 256;
    constexpr u32 kH = 256;
    AllocatedImage target{};
    {
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent = {kW, kH, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        REQUIRE(vmaCreateImage(vk.allocator, &ci, &aci, &target.image, &target.allocation,
                               nullptr) == VK_SUCCESS);
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = target.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        REQUIRE(vkCreateImageView(vk.device, &vci, nullptr, &target.view) == VK_SUCCESS);
    }

    VkRenderPass rp = VK_NULL_HANDLE;
    {
        VkAttachmentDescription att{};
        att.format = VK_FORMAT_R8G8B8A8_UNORM;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkRenderPassCreateInfo rci{};
        rci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rci.attachmentCount = 1;
        rci.pAttachments = &att;
        rci.subpassCount = 1;
        rci.pSubpasses = &sub;
        REQUIRE(vkCreateRenderPass(vk.device, &rci, nullptr, &rp) == VK_SUCCESS);
    }
    VkFramebuffer fb = VK_NULL_HANDLE;
    {
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = rp;
        fci.attachmentCount = 1;
        fci.pAttachments = &target.view;
        fci.width = kW;
        fci.height = kH;
        fci.layers = 1;
        REQUIRE(vkCreateFramebuffer(vk.device, &fci, nullptr, &fb) == VK_SUCCESS);
    }

    VkPipeline ui_pipeline = VK_NULL_HANDLE;
    VkPipelineLayout ui_layout = VK_NULL_HANDLE;
    {
        VkShaderModule uiv = compile_glsl(vk.device, shaders::ui_vert, "ui.vert", true);
        VkShaderModule uif = compile_glsl(vk.device, shaders::ui_frag, "ui.frag", false);
        REQUIRE(uiv != VK_NULL_HANDLE);
        REQUIRE(uif != VK_NULL_HANDLE);
        VkVertexInputBindingDescription vb{0, sizeof(UIInstance), VK_VERTEX_INPUT_RATE_INSTANCE};
        std::array<VkVertexInputAttributeDescription, 3> attrs = {{
            {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
            {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, sizeof(f32) * 4},
            {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, sizeof(f32) * 8},
        }};
        PipelineBuilder b;
        b.set_shaders(uiv, uif)
            .set_vertex_input(&vb, 1, attrs.data(), static_cast<u32>(attrs.size()))
            .set_depth_test(false, false)
            .set_blend(true)
            .set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE)
            .set_push_constant(sizeof(f32) * 2, VK_SHADER_STAGE_VERTEX_BIT)
            .set_descriptor_set_layout(tex_ds_layout);
        ui_pipeline = b.build(vk.device, rp, &ui_layout);
        vkDestroyShaderModule(vk.device, uiv, nullptr);
        vkDestroyShaderModule(vk.device, uif, nullptr);
        REQUIRE(ui_pipeline != VK_NULL_HANDLE);
    }

    // Upload 8 distinct 16x16 icon pairs (rest + selected) and 1 oversized 256x256 fallback icon
    const std::array<std::array<u8, 3>, 8> kBorders = {{
        {255, 0, 0},
        {0, 255, 0},
        {0, 0, 255},
        {255, 255, 0},
        {255, 0, 255},
        {0, 255, 255},
        {255, 128, 0},
        {255, 255, 255},
    }};
    const std::array<u8, 3> kSelectedBorder = {0, 255, 128};
    const std::string dir = StrategicIconRenderer::kIconDirectory;
    for (u32 i = 0; i < 8; ++i) {
        const auto rest_px = make_icon_pixels(16, 16, kBorders[i]);
        const auto sel_px = make_icon_pixels(16, 16, kSelectedBorder);
        REQUIRE(tex_cache.upload_rgba(dir + "ticon_" + std::to_string(i) + "_rest.dds",
                                      rest_px.data(), 16, 16) != nullptr);
        REQUIRE(tex_cache.upload_rgba(dir + "ticon_" + std::to_string(i) + "_selected.dds",
                                      sel_px.data(), 16, 16) != nullptr);
    }
    const auto huge_px = make_icon_pixels(256, 256, {255, 0, 128});
    REQUIRE(tex_cache.upload_rgba(dir + "ticon_huge_rest.dds", huge_px.data(), 256, 256) !=
            nullptr);
    REQUIRE(tex_cache.upload_rgba(dir + "ticon_huge_selected.dds", huge_px.data(), 256, 256) !=
            nullptr);
    uploads.submit();
    uploads.finish();

    // Minimal Lua __blueprints table matching Moho's strategic icon fields
    lua_State* L = lua_open();
    REQUIRE(L != nullptr);
    const char* bp_script = R"lua(
        __blueprints = {
            bp_0 = { StrategicIconName = 'ticon_0', StrategicIconSortPriority = 100, Air = { CanFly = false } },
            bp_1 = { StrategicIconName = 'ticon_1', StrategicIconSortPriority = 100, Air = { CanFly = false } },
            bp_2 = { StrategicIconName = 'ticon_2', StrategicIconSortPriority = 100, Air = { CanFly = false } },
            bp_3 = { StrategicIconName = 'ticon_3', StrategicIconSortPriority = 100, Air = { CanFly = false } },
            bp_4 = { StrategicIconName = 'ticon_4', StrategicIconSortPriority = 100, Air = { CanFly = true  } },
            bp_5 = { StrategicIconName = 'ticon_5', StrategicIconSortPriority = 100, Air = { CanFly = true  } },
            bp_6 = { StrategicIconName = 'ticon_6', StrategicIconSortPriority = 10,  Air = { CanFly = false } },
            bp_7 = { StrategicIconName = 'ticon_7', StrategicIconSortPriority = 100, Air = { CanFly = false } },
            bp_huge = { StrategicIconName = 'ticon_huge', StrategicIconSortPriority = 100, Air = { CanFly = false } },
        }
    )lua";
    REQUIRE(lua_dostring(L, bp_script) == 0);

    StrategicIconRenderer icons;
    icons.init(vk.device, vk.allocator);
    icons.set_always(true);
    std::vector<std::string> preload_ids = {"bp_0", "bp_1", "bp_2", "bp_3",
                                            "bp_4", "bp_5", "bp_6", "bp_7"};
    icons.preload(preload_ids, tex_cache, L);
    REQUIRE(icons.has_pending_atlas_updates());
    vk.submit([&](VkCommandBuffer cmd) { icons.record_atlas_updates(cmd); });
    CHECK_FALSE(icons.has_pending_atlas_updates());
    CHECK(icons.packed_atlas_icon_count() >= 16);

    // Top-down orthographic view covering [0, 256] x [0, 256] -> exact 1:1 world-to-pixel
    const auto vp = cartographic_view_proj(0.0f, 0.0f, 256.0f, 256.0f, -10.0f, 100.0f);
    Camera cam;
    cam.set_target(128.0f, 128.0f);
    cam.set_eye_distance(300.0f);

    // Build snapshot with 5,500 mixed-texture units (exceeding legacy 4,096 cap!)
    sim::WorldSnapshot snap;
    snap.armies.resize(2);
    snap.armies[0].valid = true;
    snap.armies[0].has_color = true;
    snap.armies[0].r = 250;
    snap.armies[0].g = 20;
    snap.armies[0].b = 20;
    snap.armies[1].valid = true;
    snap.armies[1].has_color = true;
    snap.armies[1].r = 20;
    snap.armies[1].g = 60;
    snap.armies[1].b = 250;

    std::unordered_set<sim::EntityId> selected_ids;
    const std::array<InternedString, 8> bps = {
        InternedString("bp_0"), InternedString("bp_1"), InternedString("bp_2"),
        InternedString("bp_3"), InternedString("bp_4"), InternedString("bp_5"),
        InternedString("bp_6"), InternedString("bp_7"),
    };

    // 4 units stacked at (128, 128) across the 4 Moho runs: ground -> air -> high -> selected
    auto add_unit = [&](u32 id, u32 bp_idx, i32 army, f32 x, f32 z) {
        sim::EntityRecord e;
        e.id = sim::EntityId::of(id, 1);
        e.army = army;
        e.is_unit = true;
        e.blueprint_id = bps[bp_idx];
        e.position = {x, 0.0f, z};
        snap.entities.push_back(e);
    };
    add_unit(1, 0, 0, 128.0f, 128.0f); // ground (red interior, border 0)
    add_unit(2, 4, 0, 128.0f, 128.0f); // air
    add_unit(3, 6, 0, 128.0f, 128.0f); // high priority
    add_unit(4, 7, 1, 128.0f, 128.0f); // selected (blue interior, kSelectedBorder on top!)
    selected_ids.insert(sim::EntityId::of(4, 1));

    // Isolated probe icon at (32, 32): bp_2 (border={0,0,255}), army 0 (interior={250,20,20})
    add_unit(5, 2, 0, 32.0f, 32.0f);

    // Remaining 5,495 interleaved units in the lower strip (y in 180..240)
    for (u32 id = 6; id <= 5500; ++id) {
        const f32 x = 16.0f + static_cast<f32>((id * 37u) % 224u);
        const f32 z = 180.0f + static_cast<f32>((id * 13u) % 60u);
        add_unit(id, id % 8u, static_cast<i32>(id & 1u), x, z);
    }

    const sim::FrameView fv(&snap, &snap, 1.0f);
    icons.set_frame_index(0);
    icons.update(fv, cam, vp, &selected_ids, tex_cache, kW, kH, L);

    CHECK(icons.quad_count() == 5500);
    CHECK(icons.instance_capacity(0) >= 8192);
    CHECK(icons.group_count() == 1);
    CHECK(icons.quad_textures().size() == 5500);

    // Render all 5,500 icons in 1 draw call and read back the framebuffer
    AllocatedBuffer readback{};
    void* readback_mapped = nullptr;
    {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = static_cast<VkDeviceSize>(kW) * kH * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        REQUIRE(vmaCreateBuffer(vk.allocator, &bci, &aci, &readback.buffer, &readback.allocation,
                                &info) == VK_SUCCESS);
        readback_mapped = info.pMappedData;
    }

    vk.submit([&](VkCommandBuffer cmd) {
        VkClearValue clear{};
        clear.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderPassBeginInfo rbi{};
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rbi.renderPass = rp;
        rbi.framebuffer = fb;
        rbi.renderArea = {{0, 0}, {kW, kH}};
        rbi.clearValueCount = 1;
        rbi.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline);
        icons.render(cmd, ui_layout, {{0, 0}, {kW, kH}}, 1.0f);
        vkCmdEndRenderPass(cmd);

        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kW, kH, 1};
        vkCmdCopyImageToBuffer(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.buffer, 1, &copy);
    });
    vmaInvalidateAllocation(vk.allocator, readback.allocation, 0, VK_WHOLE_SIZE);
    const auto* rgba = static_cast<const u8*>(readback_mapped);
    const auto px_at = [&](u32 x, u32 y) -> std::array<u8, 4> {
        const size_t i = (static_cast<size_t>(y) * kW + x) * 4;
        return {rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
    };

    // Stacked icon at (128, 128) covers [120..135]: selected run (bp_7, army 1) must be on top!
    const auto stacked_border = px_at(120, 120);
    CHECK(stacked_border[0] == kSelectedBorder[0]);
    CHECK(stacked_border[1] == kSelectedBorder[1]);
    CHECK(stacked_border[2] == kSelectedBorder[2]);
    const auto stacked_center = px_at(128, 128);
    CHECK(stacked_center[0] == 20);
    CHECK(stacked_center[1] == 60);
    CHECK(stacked_center[2] == 250);

    // Isolated probe icon at (32, 32) covers [24..39]: border={0,0,255}, army 0={250,20,20}
    const auto probe_border = px_at(24, 24);
    CHECK(probe_border[0] == 0);
    CHECK(probe_border[1] == 0);
    CHECK(probe_border[2] == 255);
    const auto probe_center = px_at(32, 32);
    CHECK(probe_center[0] == 250);
    CHECK(probe_center[1] == 20);
    CHECK(probe_center[2] == 20);
    // 1px outside probe icon must stay black (zero atlas gutter bleed!)
    const auto outside = px_at(23, 24);
    CHECK(outside[0] == 0);
    CHECK(outside[1] == 0);
    CHECK(outside[2] == 0);

    // Oversized icon (>128x128) cleanly falls back to its own descriptor set without dropping
    {
        sim::EntityRecord huge;
        huge.id = sim::EntityId::of(9999, 1);
        huge.army = 0;
        huge.is_unit = true;
        huge.blueprint_id = InternedString("bp_huge");
        huge.position = {128.0f, 0.0f, 128.0f};
        snap.entities.push_back(huge);
        icons.update(fv, cam, vp, &selected_ids, tex_cache, kW, kH, L);
        CHECK(icons.quad_count() == 5501);
        CHECK(icons.group_count() >= 2); // atlas group + oversized fallback group
        snap.entities.pop_back();
    }

    // MinimapRenderer: >2,048 units (5,500 units!) grow past legacy 2,048 cap and batch into
    // 1 single atlas descriptor set in both paint_direct() and paint()!
    {
        std::vector<u16> heights(17 * 17, 0);
        map::Terrain terrain(map::Heightmap(16, 16, 1.0f / 128.0f, std::move(heights)), 0.0f,
                             false);
        MinimapRenderer minimap;
        minimap.init(vk.device, vk.allocator);
        minimap.set_icons(&icons);
        minimap.build_terrain_texture(terrain, tex_cache);
        uploads.submit();
        uploads.finish();
        minimap.set_frame_index(0);

        // Move units inside [0, 16] x [0, 16] so all 5,500 appear on the minimap
        for (auto& e : snap.entities) {
            e.position.x = std::clamp(e.position.x / 16.0f, 0.5f, 15.5f);
            e.position.z = std::clamp(e.position.z / 16.0f, 0.5f, 15.5f);
        }
        minimap.paint_direct(fv, cam, tex_cache, 0.0f, 0.0f, 200.0f, 200.0f, kW, kH, &selected_ids,
                             L);
        CHECK(minimap.quad_count() >= 5501);
        CHECK(minimap.instance_capacity(0) >= 8192);
        // Background quad + 1 atlased icon group (+ optional camera outline): <= 3 draw groups!
        CHECK(minimap.draw_group_count() <= 3);

        std::vector<UIQuad> painted;
        minimap.paint(fv, cam, tex_cache, 0.0f, 0.0f, 200.0f, 200.0f, kW, kH, &selected_ids, L,
                      painted);
        REQUIRE(painted.size() >= 5501);
        u32 atlas_quads = 0;
        for (const UIQuad& q : painted) {
            if (q.texture_ds == icons.icon_atlas_descriptor()) ++atlas_quads;
        }
        CHECK(atlas_quads == 5500);
        minimap.destroy(vk.device, vk.allocator);
    }

    // Cleanup
    vmaDestroyBuffer(vk.allocator, readback.buffer, readback.allocation);
    icons.destroy(vk.device, vk.allocator);
    lua_close(L);
    vkDestroyPipeline(vk.device, ui_pipeline, nullptr);
    vkDestroyPipelineLayout(vk.device, ui_layout, nullptr);
    vkDestroyFramebuffer(vk.device, fb, nullptr);
    vkDestroyRenderPass(vk.device, rp, nullptr);
    vkDestroyImageView(vk.device, target.view, nullptr);
    vmaDestroyImage(vk.allocator, target.image, target.allocation);
    tex_cache.destroy(vk.device, vk.allocator);
    vkDestroySampler(vk.device, sampler, nullptr);
    vkDestroyDescriptorSetLayout(vk.device, tex_ds_layout, nullptr);
    uploads.destroy();
}
