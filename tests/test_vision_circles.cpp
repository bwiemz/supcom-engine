#include <catch2/catch_test_macros.hpp>

#include "renderer/camera.hpp"
#include "renderer/cartographic_math.hpp"
#include "renderer/shader_utils.hpp"
#include "renderer/vision_renderer.hpp"
#include "sim/world_snapshot.hpp"
#include "support/vulkan_device.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

using namespace osc;
using renderer::vision_circles;

namespace {

/// A world of three armies: 0 the focus army, 1 its ally, 2 its enemy.
struct World {
    sim::WorldSnapshot snap;

    World() {
        snap.armies.resize(3);
        for (auto& a : snap.armies) a.valid = true;
        snap.armies[0].allies = 1u << 1;
        snap.armies[1].allies = 1u << 0;
    }

    /// A unit of `army` at (x, z) with a vision radius (none for 0).
    sim::EntityRecord& unit(u32 id, i32 army, f32 x, f32 z, f32 vision, bool enabled = true) {
        sim::EntityRecord e;
        e.id = sim::EntityId::of(id, 1);
        e.army = army;
        e.is_unit = true;
        e.position = {x, 0, z};
        if (vision > 0.0f) {
            e.intel_offset = static_cast<u32>(snap.intel.size());
            snap.intel.push_back({"Radar", 60.0f, true});
            snap.intel.push_back({"Vision", vision, enabled});
            e.intel_count = 2;
        }
        snap.entities.push_back(e);
        return snap.entities.back();
    }

    std::vector<renderer::RangeRing> circles(i32 focus) const {
        return vision_circles(sim::FrameView(&snap, &snap, 1.0f), focus);
    }
};

} // namespace

TEST_CASE("The fog's circles are the focus army's and its allies' units' vision, in whole units",
          "[renderer][fog]") {
    // UserUnit::Tick: a handle per unit with a vision range, visible when
    // the focus army calls the unit's army an ally (its own included)
    World w;
    w.unit(1, 0, 10.0f, 20.0f, 26.7f);
    w.unit(2, 1, 30.0f, 40.0f, 18.0f);
    w.unit(3, 2, 50.0f, 60.0f, 22.0f);
    w.unit(4, -1, 70.0f, 80.0f, 22.0f); // of no army
    w.unit(5, 0, 90.0f, 90.0f, 0.0f);   // no vision
    const auto c = w.circles(0);
    REQUIRE(c.size() == 2);
    CHECK(c[0].x == 10.0f);
    CHECK(c[0].z == 20.0f);
    CHECK(c[0].inner == 0.0f);
    CHECK(c[0].outer == 26.0f); // the intel's range is whole units
    CHECK(c[1].x == 30.0f);
    CHECK(c[1].outer == 18.0f);
}

TEST_CASE("A unit being built or dying clears no fog, but one with its vision off still does",
          "[renderer][fog]") {
    World w;
    w.unit(1, 0, 10.0f, 10.0f, 20.0f).is_being_built = true;
    w.unit(2, 0, 20.0f, 20.0f, 20.0f).is_dying = true;
    // The unit's handle reads the range alone, not the intel's toggle
    w.unit(3, 0, 30.0f, 30.0f, 20.0f, false);
    const auto c = w.circles(0);
    REQUIRE(c.size() == 1);
    CHECK(c[0].x == 30.0f);
}

TEST_CASE("An observer has no fog circles, and a unit's circle follows it between the ticks",
          "[renderer][fog]") {
    World w;
    w.unit(1, 0, 10.0f, 10.0f, 20.0f);
    CHECK(w.circles(-1).empty());

    World prev;
    prev.unit(1, 0, 0.0f, 0.0f, 20.0f);
    World cur;
    cur.unit(1, 0, 10.0f, 4.0f, 20.0f);
    const auto c = vision_circles(sim::FrameView(&prev.snap, &cur.snap, 0.5f), 0);
    REQUIRE(c.size() == 1);
    CHECK(c[0].x == 5.0f);
    CHECK(c[0].z == 2.0f);
}

TEST_CASE("A script entity's vision draws no fog circle", "[renderer][fog]") {
    // Only units are taken: which army a VizMarker's user entity has isn't
    // known, so its circle would be a guess
    World w;
    w.unit(1, 0, 10.0f, 10.0f, 20.0f).is_unit = false;
    CHECK(w.circles(0).empty());
}

namespace {

struct FogTestVulkan {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    u32 queue_family = 0;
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

        u32 dev_count = 0;
        vkEnumeratePhysicalDevices(instance, &dev_count, nullptr);
        if (dev_count == 0) return false;
        std::vector<VkPhysicalDevice> devs(dev_count);
        vkEnumeratePhysicalDevices(instance, &dev_count, devs.data());
        for (VkPhysicalDevice d : devs) {
            u32 qf_count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qf_count, nullptr);
            std::vector<VkQueueFamilyProperties> qfs(qf_count);
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qf_count, qfs.data());
            for (u32 i = 0; i < qf_count; ++i) {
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

    ~FogTestVulkan() {
        if (device) vkDeviceWaitIdle(device);
        if (pool) vkDestroyCommandPool(device, pool, nullptr);
        if (allocator) vmaDestroyAllocator(allocator);
        if (device) vkDestroyDevice(device, nullptr);
        if (instance) vkDestroyInstance(instance, nullptr);
    }
};

// Simple 3D sloped ground quad [0, 128] x [0, 128] at y = 0.25 * x, painting
// bright grey (200/255) into color and exact depth into D32_SFLOAT.
const char* const kGroundVert = R"glsl(
#version 450
layout(push_constant) uniform Push {
    mat4 viewProj;
} pc;
void main() {
    const vec2 corners[6] = vec2[](
        vec2(0.0, 0.0), vec2(128.0, 0.0), vec2(128.0, 128.0),
        vec2(0.0, 0.0), vec2(128.0, 128.0), vec2(0.0, 128.0)
    );
    vec2 xz = corners[gl_VertexIndex];
    vec3 p = vec3(xz.x, 0.25 * xz.x, xz.y);
    gl_Position = pc.viewProj * vec4(p, 1.0);
}
)glsl";

const char* const kGroundFrag = R"glsl(
#version 450
layout(location = 0) out vec4 outColor;
void main() {
    outColor = vec4(200.0 / 255.0, 200.0 / 255.0, 200.0 / 255.0, 1.0);
}
)glsl";

} // namespace

TEST_CASE("VisionRenderer 2D mask fixes 256-circle wraparound in ortho and 3D depth modes",
          "[renderer][fog]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    using namespace osc::renderer;
    FogTestVulkan vk;
    REQUIRE(vk.init());

    constexpr u32 kSide = 128;
    constexpr f32 kBase = 200.0f / 255.0f;
    constexpr int kLit = 200;
    constexpr int kFogged = 134; // lround(200 * 0.67)

    // Color target (R8G8B8A8_UNORM) + Depth target (D32_SFLOAT, sampled for 3D pass)
    AllocatedImage color{};
    AllocatedImage depth{};
    {
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent = {kSide, kSide, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        REQUIRE(vmaCreateImage(vk.allocator, &ci, &aci, &color.image, &color.allocation, nullptr) ==
                VK_SUCCESS);
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = color.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        REQUIRE(vkCreateImageView(vk.device, &vci, nullptr, &color.view) == VK_SUCCESS);

        ci.format = VK_FORMAT_D32_SFLOAT;
        ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        REQUIRE(vmaCreateImage(vk.allocator, &ci, &aci, &depth.image, &depth.allocation, nullptr) ==
                VK_SUCCESS);
        vci.image = depth.image;
        vci.format = VK_FORMAT_D32_SFLOAT;
        vci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        REQUIRE(vkCreateImageView(vk.device, &vci, nullptr, &depth.view) == VK_SUCCESS);
    }

    // Color-only render pass for orthographic/cartographic fog test
    VkRenderPass ortho_rp = VK_NULL_HANDLE;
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
        REQUIRE(vkCreateRenderPass(vk.device, &rci, nullptr, &ortho_rp) == VK_SUCCESS);
    }
    VkFramebuffer ortho_fb = VK_NULL_HANDLE;
    {
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = ortho_rp;
        fci.attachmentCount = 1;
        fci.pAttachments = &color.view;
        fci.width = kSide;
        fci.height = kSide;
        fci.layers = 1;
        REQUIRE(vkCreateFramebuffer(vk.device, &fci, nullptr, &ortho_fb) == VK_SUCCESS);
    }

    // Readback buffer
    AllocatedBuffer readback{};
    void* readback_mapped = nullptr;
    {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = static_cast<VkDeviceSize>(kSide) * kSide * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        REQUIRE(vmaCreateBuffer(vk.allocator, &bci, &aci, &readback.buffer, &readback.allocation,
                                &info) == VK_SUCCESS);
        readback_mapped = info.pMappedData;
    }

    VisionRenderer vision;
    vision.init(vk.device, vk.allocator, ortho_rp, /*enable_legacy_stencil=*/false);
    vision.set_extent(128.0f, 128.0f);
    vision.set_depth_target(VK_FORMAT_R8G8B8A8_UNORM, depth.view);
    REQUIRE(vision.has_depth_pipeline());

    const auto ortho_vp = cartographic_view_proj(0.0f, 0.0f, 128.0f, 128.0f, -10.0f, 100.0f);
    const VkRect2D full_area{{0, 0}, {kSide, kSide}};

    const auto run_ortho = [&]() -> std::vector<u8> {
        vk.submit([&](VkCommandBuffer cmd) {
            vision.record_mask(cmd, 0);

            VkClearValue clear{};
            clear.color = {{kBase, kBase, kBase, 1.0f}};
            VkRenderPassBeginInfo rbi{};
            rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rbi.renderPass = ortho_rp;
            rbi.framebuffer = ortho_fb;
            rbi.renderArea = full_area;
            rbi.clearValueCount = 1;
            rbi.pClearValues = &clear;
            vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            vision.render(cmd, full_area, ortho_vp.data(), 0);
            vkCmdEndRenderPass(cmd);

            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {kSide, kSide, 1};
            vkCmdCopyImageToBuffer(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   readback.buffer, 1, &copy);
        });
        vmaInvalidateAllocation(vk.allocator, readback.allocation, 0, VK_WHOLE_SIZE);
        const auto* bytes = static_cast<const u8*>(readback_mapped);
        return {bytes, bytes + static_cast<size_t>(kSide) * kSide * 4};
    };

    const auto px = [](const std::vector<u8>& img, u32 x, u32 y) -> std::array<int, 4> {
        const size_t i = (static_cast<size_t>(y) * kSide + x) * 4;
        return {img[i], img[i + 1], img[i + 2], img[i + 3]};
    };

    // 1. 300 overlapping identical-radius allied circles (>256!) stay 100% lit (no wraparound!)
    {
        const std::vector<RangeRing> circles(300, RangeRing{64.0f, 64.0f, 0.0f, 24.0f});
        vision.update(circles, 0);
        const std::vector<u8> img = run_ortho();
        CHECK(vision.mask_ready(0));

        // Center and 8 interior ring points (distance 12 < 24): 100% lit, alpha untouched
        const auto c = px(img, 64, 64);
        CHECK(c[0] == kLit);
        CHECK(c[1] == kLit);
        CHECK(c[2] == kLit);
        CHECK(c[3] == 255);

        int inside_ok = 0;
        int outside_ok = 0;
        for (int k = 0; k < 8; ++k) {
            const f32 a = static_cast<f32>(k) * 0.78539816f;
            const auto in_p = px(img, static_cast<u32>(64.0f + 12.0f * std::cos(a)),
                                 static_cast<u32>(64.0f + 12.0f * std::sin(a)));
            if (in_p[0] == kLit && in_p[1] == kLit && in_p[2] == kLit && in_p[3] == 255)
                ++inside_ok;
            const auto out_p = px(img, static_cast<u32>(64.0f + 34.0f * std::cos(a)),
                                  static_cast<u32>(64.0f + 34.0f * std::sin(a)));
            if (std::abs(out_p[0] - kFogged) <= 1 && std::abs(out_p[1] - kFogged) <= 1 &&
                std::abs(out_p[2] - kFogged) <= 1 && out_p[3] == 255)
                ++outside_ok;
        }
        CHECK(inside_ok == 8);
        CHECK(outside_ok == 8);
    }

    // 2. 0 circles (fog on, army sees nothing): entire frame darkened to 67%, alpha untouched
    {
        vision.update({}, 0);
        const std::vector<u8> img = run_ortho();
        const auto c = px(img, 64, 64);
        CHECK(std::abs(c[0] - kFogged) <= 1);
        CHECK(std::abs(c[1] - kFogged) <= 1);
        CHECK(std::abs(c[2] - kFogged) <= 1);
        CHECK(c[3] == 255);
    }

    // 3. set_off() (observer / fog disabled): untouched
    {
        vision.set_off();
        const std::vector<u8> img = run_ortho();
        const auto c = px(img, 64, 64);
        CHECK(c[0] == kLit);
        CHECK(c[1] == kLit);
        CHECK(c[2] == kLit);
        CHECK(c[3] == 255);
    }

    // 4. 3D perspective scene with sloped terrain + sky (depth=1.0) + 300 overlapping circles
    {
        VkRenderPass scene_rp = VK_NULL_HANDLE;
        {
            std::array<VkAttachmentDescription, 2> atts{};
            atts[0].format = VK_FORMAT_R8G8B8A8_UNORM;
            atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
            atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            atts[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            atts[1].format = VK_FORMAT_D32_SFLOAT;
            atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
            atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

            VkAttachmentReference cref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkAttachmentReference dref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
            VkSubpassDescription sub{};
            sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            sub.colorAttachmentCount = 1;
            sub.pColorAttachments = &cref;
            sub.pDepthStencilAttachment = &dref;

            VkSubpassDependency dep{};
            dep.srcSubpass = 0;
            dep.dstSubpass = VK_SUBPASS_EXTERNAL;
            dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            dep.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            dep.srcAccessMask =
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            dep.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

            VkRenderPassCreateInfo rci{};
            rci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
            rci.attachmentCount = static_cast<u32>(atts.size());
            rci.pAttachments = atts.data();
            rci.subpassCount = 1;
            rci.pSubpasses = &sub;
            rci.dependencyCount = 1;
            rci.pDependencies = &dep;
            REQUIRE(vkCreateRenderPass(vk.device, &rci, nullptr, &scene_rp) == VK_SUCCESS);
        }

        const std::array<VkImageView, 2> fb_views = {color.view, depth.view};
        VkFramebuffer scene_fb = VK_NULL_HANDLE;
        {
            VkFramebufferCreateInfo fci{};
            fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fci.renderPass = scene_rp;
            fci.attachmentCount = static_cast<u32>(fb_views.size());
            fci.pAttachments = fb_views.data();
            fci.width = kSide;
            fci.height = kSide;
            fci.layers = 1;
            REQUIRE(vkCreateFramebuffer(vk.device, &fci, nullptr, &scene_fb) == VK_SUCCESS);
        }

        VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(f32) * 16};
        VkPipelineLayout ground_layout = VK_NULL_HANDLE;
        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        REQUIRE(vkCreatePipelineLayout(vk.device, &plci, nullptr, &ground_layout) == VK_SUCCESS);

        VkShaderModule gv = compile_glsl(vk.device, kGroundVert, "fog_ground.vert", true);
        VkShaderModule gf = compile_glsl(vk.device, kGroundFrag, "fog_ground.frag", false);
        REQUIRE(gv != VK_NULL_HANDLE);
        REQUIRE(gf != VK_NULL_HANDLE);

        VkPipeline ground_pipe = VK_NULL_HANDLE;
        {
            std::array<VkPipelineShaderStageCreateInfo, 2> st{};
            st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                     nullptr,
                     0,
                     VK_SHADER_STAGE_VERTEX_BIT,
                     gv,
                     "main",
                     nullptr};
            st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                     nullptr,
                     0,
                     VK_SHADER_STAGE_FRAGMENT_BIT,
                     gf,
                     "main",
                     nullptr};
            VkPipelineVertexInputStateCreateInfo vi{
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                nullptr,
                0,
                0,
                nullptr,
                0,
                nullptr};
            VkPipelineInputAssemblyStateCreateInfo ia{
                VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
            VkViewport vp_s{0, 0, static_cast<f32>(kSide), static_cast<f32>(kSide), 0.0f, 1.0f};
            VkPipelineViewportStateCreateInfo vps{
                VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                nullptr,
                0,
                1,
                &vp_s,
                1,
                &full_area};
            VkPipelineRasterizationStateCreateInfo ras{};
            ras.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            ras.polygonMode = VK_POLYGON_MODE_FILL;
            ras.cullMode = VK_CULL_MODE_NONE;
            ras.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            ras.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{};
            ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo ds{};
            ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            ds.depthTestEnable = VK_TRUE;
            ds.depthWriteEnable = VK_TRUE;
            ds.depthCompareOp = VK_COMPARE_OP_LESS;
            VkPipelineColorBlendAttachmentState att{};
            att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo bl{};
            bl.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            bl.attachmentCount = 1;
            bl.pAttachments = &att;
            VkGraphicsPipelineCreateInfo pci{};
            pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            pci.stageCount = 2;
            pci.pStages = st.data();
            pci.pVertexInputState = &vi;
            pci.pInputAssemblyState = &ia;
            pci.pViewportState = &vps;
            pci.pRasterizationState = &ras;
            pci.pMultisampleState = &ms;
            pci.pDepthStencilState = &ds;
            pci.pColorBlendState = &bl;
            pci.layout = ground_layout;
            pci.renderPass = scene_rp;
            REQUIRE(vkCreateGraphicsPipelines(vk.device, VK_NULL_HANDLE, 1, &pci, nullptr,
                                              &ground_pipe) == VK_SUCCESS);
        }
        vkDestroyShaderModule(vk.device, gv, nullptr);
        vkDestroyShaderModule(vk.device, gf, nullptr);

        // Perspective camera looking obliquely at the sloped ground plane with sky visible at top
        Camera cam;
        cam.set_target(64.0f, 64.0f);
        cam.set_eye_distance(140.0f);
        const auto persp_vp = cam.view_proj(1.0f);

        const std::vector<RangeRing> circles(300, RangeRing{64.0f, 64.0f, 0.0f, 24.0f});
        vision.update(circles, 0);

        vk.submit([&](VkCommandBuffer cmd) {
            vision.record_mask(cmd, 0);

            std::array<VkClearValue, 2> clears{};
            clears[0].color = {{kBase, kBase, kBase, 1.0f}}; // sky background colour
            clears[1].depthStencil = {1.0f, 0};
            VkRenderPassBeginInfo rbi{};
            rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rbi.renderPass = scene_rp;
            rbi.framebuffer = scene_fb;
            rbi.renderArea = full_area;
            rbi.clearValueCount = static_cast<u32>(clears.size());
            rbi.pClearValues = clears.data();
            vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ground_pipe);
            vkCmdPushConstants(cmd, ground_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(f32) * 16,
                               persp_vp.data());
            vkCmdDraw(cmd, 6, 1, 0, 0);
            vkCmdEndRenderPass(cmd);

            // Apply 3D depth-sampled 2D fog mask over scene color
            vision.render_with_depth(cmd, color.view, kSide, kSide, full_area, persp_vp.data(), 0);

            VkImageMemoryBarrier to_src{};
            to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            to_src.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_src.image = color.image;
            to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &to_src);

            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {kSide, kSide, 1};
            vkCmdCopyImageToBuffer(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   readback.buffer, 1, &copy);
        });
        vmaInvalidateAllocation(vk.allocator, readback.allocation, 0, VK_WHOLE_SIZE);
        const auto* bytes = static_cast<const u8*>(readback_mapped);
        const std::vector<u8> img(bytes, bytes + static_cast<size_t>(kSide) * kSide * 4);

        const auto project = [&](f32 wx, f32 wy, f32 wz) -> std::array<u32, 2> {
            const f32 cx = persp_vp[0] * wx + persp_vp[4] * wy + persp_vp[8] * wz + persp_vp[12];
            const f32 cy = persp_vp[1] * wx + persp_vp[5] * wy + persp_vp[9] * wz + persp_vp[13];
            const f32 cw = persp_vp[3] * wx + persp_vp[7] * wy + persp_vp[11] * wz + persp_vp[15];
            const f32 sx = ((cx / cw) * 0.5f + 0.5f) * static_cast<f32>(kSide);
            const f32 sy = ((cy / cw) * 0.5f + 0.5f) * static_cast<f32>(kSide);
            return {static_cast<u32>(sx), static_cast<u32>(sy)};
        };

        // Sloped ground point (64, 16, 64) inside 300 overlapping circles -> 100% lit!
        const auto in_px = project(64.0f, 16.0f, 64.0f);
        REQUIRE(in_px[0] < kSide);
        REQUIRE(in_px[1] < kSide);
        const auto lit_c = px(img, in_px[0], in_px[1]);
        CHECK(lit_c[0] == kLit);
        CHECK(lit_c[1] == kLit);
        CHECK(lit_c[2] == kLit);
        CHECK(lit_c[3] == 255);

        // Sloped ground point (24, 6, 64) at distance 40 > 24 -> fogged to 67%!
        const auto out_px = project(24.0f, 6.0f, 64.0f);
        REQUIRE(out_px[0] < kSide);
        REQUIRE(out_px[1] < kSide);
        const auto fog_c = px(img, out_px[0], out_px[1]);
        CHECK(std::abs(fog_c[0] - kFogged) <= 1);
        CHECK(std::abs(fog_c[1] - kFogged) <= 1);
        CHECK(std::abs(fog_c[2] - kFogged) <= 1);
        CHECK(fog_c[3] == 255);

        // Top corner sky pixel (depth == 1.0) -> fogged to 67% matching Moho!
        const auto sky_c = px(img, 2, 2);
        CHECK(std::abs(sky_c[0] - kFogged) <= 1);
        CHECK(std::abs(sky_c[1] - kFogged) <= 1);
        CHECK(std::abs(sky_c[2] - kFogged) <= 1);
        CHECK(sky_c[3] == 255);

        vkDestroyPipeline(vk.device, ground_pipe, nullptr);
        vkDestroyPipelineLayout(vk.device, ground_layout, nullptr);
        vkDestroyFramebuffer(vk.device, scene_fb, nullptr);
        vkDestroyRenderPass(vk.device, scene_rp, nullptr);
    }

    vision.destroy(vk.device, vk.allocator);
    vmaDestroyBuffer(vk.allocator, readback.buffer, readback.allocation);
    vkDestroyFramebuffer(vk.device, ortho_fb, nullptr);
    vkDestroyRenderPass(vk.device, ortho_rp, nullptr);
    vkDestroyImageView(vk.device, depth.view, nullptr);
    vmaDestroyImage(vk.allocator, depth.image, depth.allocation);
    vkDestroyImageView(vk.device, color.view, nullptr);
    vmaDestroyImage(vk.allocator, color.image, color.allocation);
}

TEST_CASE("On a large map a vision circle's fog edge is round and the same wherever the others are",
          "[renderer][fog]") {
    if (!osc::test::vulkan_device()) {
        SKIP("no Vulkan device");
    }

    using namespace osc::renderer;
    FogTestVulkan vk;
    REQUIRE(vk.init());

    constexpr u32 kSide = 128;
    constexpr f32 kBase = 200.0f / 255.0f;
    constexpr int kLit = 200;
    constexpr int kFogged = 134;

    AllocatedImage color{};
    {
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent = {kSide, kSide, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        REQUIRE(vmaCreateImage(vk.allocator, &ci, &aci, &color.image, &color.allocation, nullptr) ==
                VK_SUCCESS);
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = color.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        REQUIRE(vkCreateImageView(vk.device, &vci, nullptr, &color.view) == VK_SUCCESS);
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
        fci.pAttachments = &color.view;
        fci.width = kSide;
        fci.height = kSide;
        fci.layers = 1;
        REQUIRE(vkCreateFramebuffer(vk.device, &fci, nullptr, &fb) == VK_SUCCESS);
    }
    AllocatedBuffer readback{};
    void* mapped = nullptr;
    {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = static_cast<VkDeviceSize>(kSide) * kSide * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        REQUIRE(vmaCreateBuffer(vk.allocator, &bci, &aci, &readback.buffer, &readback.allocation,
                                &info) == VK_SUCCESS);
        mapped = info.pMappedData;
    }

    VisionRenderer vision;
    vision.init(vk.device, vk.allocator, rp, /*enable_legacy_stencil=*/false);
    vision.set_extent(4096.0f, 4096.0f);
    const auto vp = cartographic_view_proj(0.0f, 0.0f, 128.0f, 128.0f, -10.0f, 100.0f);
    const VkRect2D area{{0, 0}, {kSide, kSide}};
    const auto draw = [&](const std::vector<RangeRing>& circles) {
        vision.update(circles, 0);
        vk.submit([&](VkCommandBuffer cmd) {
            vision.record_mask(cmd, 0);
            VkClearValue clear{};
            clear.color = {{kBase, kBase, kBase, 1.0f}};
            VkRenderPassBeginInfo rbi{};
            rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rbi.renderPass = rp;
            rbi.framebuffer = fb;
            rbi.renderArea = area;
            rbi.clearValueCount = 1;
            rbi.pClearValues = &clear;
            vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            vision.render(cmd, area, vp.data(), 0);
            vkCmdEndRenderPass(cmd);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {kSide, kSide, 1};
            vkCmdCopyImageToBuffer(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   readback.buffer, 1, &copy);
        });
        vmaInvalidateAllocation(vk.allocator, readback.allocation, 0, VK_WHOLE_SIZE);
        const auto* bytes = static_cast<const u8*>(mapped);
        return std::vector<u8>(bytes, bytes + static_cast<size_t>(kSide) * kSide * 4);
    };

    const RangeRing own{64.0f, 64.0f, 0.0f, 10.0f};
    const std::vector<u8> alone = draw({own});
    const std::vector<u8> with_far = draw({own, {4000.0f, 4000.0f, 0.0f, 20.0f}});
    const std::vector<u8> moved = draw({own, {4000.37f, 4000.37f, 0.0f, 20.0f}});
    const auto differing = [](const std::vector<u8>& a, const std::vector<u8>& b) {
        size_t n = a.size() == b.size() ? 0 : a.size() + b.size();
        for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
            n += a[i] != b[i] ? 1 : 0;
        }
        return n;
    };
    CHECK(differing(with_far, alone) == 0);
    CHECK(differing(moved, with_far) == 0);

    int lit = 0;
    int lit_ok = 0;
    int fogged = 0;
    int fogged_ok = 0;
    for (u32 y = 0; y < kSide; ++y) {
        for (u32 x = 0; x < kSide; ++x) {
            const f32 d =
                std::hypot(static_cast<f32>(x) + 0.5f - 64.0f, static_cast<f32>(y) + 0.5f - 64.0f);
            const int v = with_far[(static_cast<size_t>(y) * kSide + x) * 4];
            if (d <= 9.0f) {
                ++lit;
                lit_ok += v == kLit ? 1 : 0;
            } else if (d >= 11.0f) {
                ++fogged;
                fogged_ok += std::abs(v - kFogged) <= 1 ? 1 : 0;
            }
        }
    }
    CHECK(lit_ok == lit);
    CHECK(fogged_ok == fogged);

    vision.destroy(vk.device, vk.allocator);
    vmaDestroyBuffer(vk.allocator, readback.buffer, readback.allocation);
    vkDestroyFramebuffer(vk.device, fb, nullptr);
    vkDestroyRenderPass(vk.device, rp, nullptr);
    vkDestroyImageView(vk.device, color.view, nullptr);
    vmaDestroyImage(vk.allocator, color.image, color.allocation);
}

TEST_CASE("Over the scene on a large map a vision circle's fog edge is the circle, to the pixel",
          "[renderer][fog]") {
    if (!osc::test::vulkan_device()) {
        SKIP("no Vulkan device");
    }

    using namespace osc::renderer;
    FogTestVulkan vk;
    REQUIRE(vk.init());

    constexpr u32 kSide = 128;
    constexpr f32 kBase = 200.0f / 255.0f;
    constexpr int kLit = 200;
    constexpr int kFogged = 134;

    const auto make_image = [&](VkFormat format, VkImageUsageFlags usage,
                                VkImageAspectFlags aspect) {
        AllocatedImage img{};
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = {kSide, kSide, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        REQUIRE(vmaCreateImage(vk.allocator, &ci, &aci, &img.image, &img.allocation, nullptr) ==
                VK_SUCCESS);
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = img.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {aspect, 0, 1, 0, 1};
        REQUIRE(vkCreateImageView(vk.device, &vci, nullptr, &img.view) == VK_SUCCESS);
        return img;
    };
    AllocatedImage color =
        make_image(VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    AllocatedImage depth = make_image(VK_FORMAT_D32_SFLOAT,
                                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      VK_IMAGE_ASPECT_DEPTH_BIT);
    AllocatedBuffer readback{};
    void* mapped = nullptr;
    {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = static_cast<VkDeviceSize>(kSide) * kSide * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        REQUIRE(vmaCreateBuffer(vk.allocator, &bci, &aci, &readback.buffer, &readback.allocation,
                                &info) == VK_SUCCESS);
        mapped = info.pMappedData;
    }

    VisionRenderer vision;
    vision.init(vk.device, vk.allocator, VK_NULL_HANDLE, /*enable_legacy_stencil=*/false);
    vision.set_extent(4096.0f, 4096.0f);
    vision.set_depth_target(VK_FORMAT_R8G8B8A8_UNORM, depth.view);
    REQUIRE(vision.has_depth_pipeline());

    const auto vp = cartographic_view_proj(54.0f, 54.0f, 74.0f, 74.0f, -10.0f, 100.0f);
    const std::vector<RangeRing> circles = {{64.0f, 64.0f, 0.0f, 5.0f},
                                            {4000.0f, 4000.0f, 0.0f, 20.0f}};
    vision.set_view(64.0f, 64.0f, 20.0f / static_cast<f32>(kSide));
    vision.update(circles, 0);
    const auto barrier = [](VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
                            VkImageLayout from, VkImageLayout to, VkAccessFlags src,
                            VkAccessFlags dst) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {aspect, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    vk.submit([&](VkCommandBuffer cmd) {
        vision.record_mask(cmd, 0);
        const VkImageSubresourceRange color_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const VkImageSubresourceRange depth_range{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        barrier(cmd, color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkClearColorValue base{};
        base.float32[0] = base.float32[1] = base.float32[2] = kBase;
        base.float32[3] = 1.0f;
        vkCmdClearColorImage(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &base, 1,
                             &color_range);
        barrier(cmd, color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        barrier(cmd, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue half{0.5f, 0};
        vkCmdClearDepthStencilImage(cmd, depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &half,
                                    1, &depth_range);
        barrier(cmd, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT);
        vision.render_with_depth(cmd, color.view, kSide, kSide, {{0, 0}, {kSide, kSide}}, vp.data(),
                                 0);
        barrier(cmd, color.image, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kSide, kSide, 1};
        vkCmdCopyImageToBuffer(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.buffer, 1, &copy);
    });
    vmaInvalidateAllocation(vk.allocator, readback.allocation, 0, VK_WHOLE_SIZE);
    const auto* img = static_cast<const u8*>(mapped);

    int lit = 0;
    int lit_ok = 0;
    int fogged = 0;
    int fogged_ok = 0;
    for (u32 y = 0; y < kSide; ++y) {
        for (u32 x = 0; x < kSide; ++x) {
            const f32 wx = 54.0f + (static_cast<f32>(x) + 0.5f) * 20.0f / static_cast<f32>(kSide);
            const f32 wz = 54.0f + (static_cast<f32>(y) + 0.5f) * 20.0f / static_cast<f32>(kSide);
            const f32 d = std::hypot(wx - 64.0f, wz - 64.0f);
            const int v = img[(static_cast<size_t>(y) * kSide + x) * 4];
            if (d <= 4.8f) {
                ++lit;
                lit_ok += v == kLit ? 1 : 0;
            } else if (d >= 5.2f) {
                ++fogged;
                fogged_ok += std::abs(v - kFogged) <= 1 ? 1 : 0;
            }
        }
    }
    CHECK(lit_ok == lit);
    CHECK(fogged_ok == fogged);

    vision.destroy(vk.device, vk.allocator);
    vmaDestroyBuffer(vk.allocator, readback.buffer, readback.allocation);
    vkDestroyImageView(vk.device, depth.view, nullptr);
    vmaDestroyImage(vk.allocator, depth.image, depth.allocation);
    vkDestroyImageView(vk.device, color.view, nullptr);
    vmaDestroyImage(vk.allocator, color.image, color.allocation);
}
