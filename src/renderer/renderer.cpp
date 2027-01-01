#define VMA_IMPLEMENTATION
#include "renderer/renderer.hpp"
#include "renderer/render_scripts.hpp"
#include "renderer/vk_cmd.hpp"
#include "core/cursor.hpp"
#include "core/fullscreen.hpp"
#include "core/ui_registry_keys.hpp"

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}
#include "renderer/dds_decode.hpp"
#include "vfs/virtual_file_system.hpp"
#include "renderer/dds_parser.hpp"
#include "platform/native_fullscreen.hpp"
#include "platform/paths.hpp"
#include "core/profiler.hpp"
#include "renderer/pipeline_builder.hpp"
#include "renderer/shader_utils.hpp"
#include "renderer/terrain_mesh.hpp"
#include "sim/game_colors.hpp"
#include "sim/scm_parser.hpp"
#include "sim/world_snapshot.hpp"
#include "map/terrain.hpp"
#include "renderer/terrain_normal_maps.hpp"
#include "renderer/window.hpp"
#include "renderer/frustum.hpp"
#include "renderer/decal_math.hpp"
#include "renderer/map_border.hpp"
#include "renderer/minimap_meshes.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/intel_grid.hpp"
#include "ui/world_view.hpp"

#include <VkBootstrap.h>
#include <GLFW/glfw3.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <ostream>
#include <sstream>
#include <unordered_map>

/// Log a Vulkan/VMA error with file and line context.
#define VK_CHECK(call) do { \
    VkResult vk_check_res_ = (call); \
    if (vk_check_res_ != VK_SUCCESS) \
        spdlog::error("Vulkan error {} at {}:{}: {}", \
                      static_cast<int>(vk_check_res_), __FILE__, __LINE__, #call); \
} while(0)

namespace osc::renderer {

namespace {
/// Alpha carries the frame's glow (M211e): what doesn't glow writes colour only.
constexpr VkColorComponentFlags kColorOnly =
    VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
constexpr VkColorComponentFlags kColorAndGlow = kColorOnly | VK_COLOR_COMPONENT_A_BIT;
/// FA's bloom tuning (faf-re CRenFrame, CBloomRenderer): ren_BloomGlowCopyScale,
/// ren_BloomBlurKernelScale and ren_BloomBlurCount, as the game ships them.
constexpr f32 kBloomGlowCopyScale = 2.0f;
constexpr f32 kBloomBlurKernelScale = 1.5f;
constexpr int kBloomBlurCount = 2;
/// `view_proj` (column-major) seen through the water's plane y = e, as
/// Moho mirrors its view for the reflection (M213b): the world's (x, 2e - y,
/// z). Its columns: y's negated, and 2e of y's added to the translation.
std::array<f32, 16> mirrored_view_proj(const std::array<f32, 16>& vp, f32 e) {
    std::array<f32, 16> m = vp;
    for (size_t r = 0; r < 4; ++r) {
        m[4 + r] = -vp[4 + r];
        m[12 + r] = vp[12 + r] + 2.0f * e * vp[4 + r];
    }
    return m;
}

/// The meshes' vertex input: binding 0 the SCM vertex (pos, normal, uv,
/// bone indices and weights, tangent, binormal), binding 1 the instance
/// (model matrix, colour, colour lookup, time, parameter, scroll).
struct MeshVertexInput {
    std::array<VkVertexInputBindingDescription, 2> bindings{};
    std::array<VkVertexInputAttributeDescription, 16> attrs{};
};

MeshVertexInput mesh_vertex_input() {
    MeshVertexInput in;
    auto& bindings = in.bindings;
    auto& attrs = in.attrs;
    bindings[0].binding = 0;
    bindings[0].stride = static_cast<u32>(sizeof(sim::SCMMesh::Vertex));
    bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    bindings[1].binding = 1;
    bindings[1].stride = sizeof(MeshInstance);
    bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
    attrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};               // position
    attrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, sizeof(f32) * 3}; // normal
    attrs[2] = {2, 0, VK_FORMAT_R32G32_SFLOAT, sizeof(f32) * 6};    // UV
    attrs[3] = {3, 1, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(MeshInstance, model) + 0};
    attrs[4] = {4, 1, VK_FORMAT_R32G32B32A32_SFLOAT,
                offsetof(MeshInstance, model) + sizeof(f32) * 4};
    attrs[5] = {5, 1, VK_FORMAT_R32G32B32A32_SFLOAT,
                offsetof(MeshInstance, model) + sizeof(f32) * 8};
    attrs[6] = {6, 1, VK_FORMAT_R32G32B32A32_SFLOAT,
                offsetof(MeshInstance, model) + sizeof(f32) * 12};
    attrs[7] = {7, 1, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(MeshInstance, r)}; // color
    attrs[8] = {8, 0, VK_FORMAT_R8G8B8A8_UINT,
                offsetof(sim::SCMMesh::Vertex, bone_indices)}; // bone_indices
    attrs[9] = {9, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
                offsetof(sim::SCMMesh::Vertex, bone_weights)}; // bone_weights
    attrs[10] = {10, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(sim::SCMMesh::Vertex, tx)}; // tangent
    attrs[11] = {11, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(sim::SCMMesh::Vertex, bx)}; // binormal
    attrs[12] = {12, 1, VK_FORMAT_R32_SFLOAT, offsetof(MeshInstance, color_lookup)};
    attrs[13] = {13, 1, VK_FORMAT_R32_SFLOAT, offsetof(MeshInstance, shader_time)};
    attrs[14] = {14, 1, VK_FORMAT_R32_SFLOAT, offsetof(MeshInstance, parameter)};
    attrs[15] = {15, 1, VK_FORMAT_R32G32_SFLOAT, offsetof(MeshInstance, scroll_u)};
    return in;
}
} // namespace

void Renderer::on_scroll(f64 x_offset, f64 y_offset) {
    i32 mods = 0;
    if (is_key_pressed(GLFW_KEY_LEFT_SHIFT) || is_key_pressed(GLFW_KEY_RIGHT_SHIFT)) {
        mods |= GLFW_MOD_SHIFT;
    }
    if (is_key_pressed(GLFW_KEY_LEFT_CONTROL) || is_key_pressed(GLFW_KEY_RIGHT_CONTROL)) {
        mods |= GLFW_MOD_CONTROL;
    }
    if (is_key_pressed(GLFW_KEY_LEFT_ALT) || is_key_pressed(GLFW_KEY_RIGHT_ALT)) {
        mods |= GLFW_MOD_ALT;
    }
    ui_dispatch_.on_scroll(x_offset, y_offset, mods);
}

bool Renderer::init(u32 width, u32 height, const std::string& title,
                    bool offscreen) {
    offscreen_ = offscreen;
    particle_system_.set_record_drawn(offscreen_);
    beam_renderer_.set_record_drawn(offscreen_);
    trail_renderer_.set_record_drawn(offscreen_);
    if (!create_window(width, height, title, offscreen)) return false;

    const auto close_window = [this] {
        if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
        window_.reset();
        return false;
    };

    vkb::Instance vkb_inst;
    if (!create_instance(offscreen, vkb_inst)) return close_window();

    if (!create_surface(offscreen)) return close_window();

    if (!create_logical_device(vkb_inst)) return close_window();

    // Swapchain
    if (!create_swapchain(width, height)) return close_window();

    // Depth image, with a stencil for the range overlays' volumes (FA's
    // D24S8): the first of these the device can attach
    for (const VkFormat f : {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT}) {
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(physical_device_, f, &props);
        if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            depth_format_ = f;
            break;
        }
    }
    if (!has_stencil()) spdlog::warn("No depth-stencil format: range overlays won't draw");
    {
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(physical_device_, depth_format_, &props);
        depth_sampled_supported_ =
            (props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    }
    create_depth_image();

    // Render pass & framebuffers
    create_render_pass();
    create_framebuffers();

    // Command pool + buffers, and the frames' sync objects
    create_command_objects();

    // The texture, bone and terrain descriptor set layouts
    create_descriptor_layouts();

    // The texture and lookup samplers
    create_samplers();

    // Shadow resources (must be created before pipelines — shadow_ds_layout_ is referenced)
    create_shadow_resources();

    // The frame's targets (must be created before pipelines — frame_.scene_pass() is
    // needed for scene pipeline builds now that all scene draws target the offscreen scene)
    create_frame_targets();

    // Pipelines (scene pipelines built against frame_.scene_pass())
    create_pipelines();

    // The passes and renderers built on those: shadow casters, bloom, UI,
    // overlays, the scene's effects, sky, water, minimap, icons, HUD
    init_sub_renderers();

    initialized_ = true;
    spdlog::info("Renderer initialized ({}x{})", width, height);
    return true;
}

bool Renderer::create_window(u32 width, u32 height, const std::string& title, bool offscreen) {
    if (offscreen) {
        width = static_cast<u32>(std::lround(static_cast<f32>(width) * offscreen_scale_));
        height = static_cast<u32>(std::lround(static_cast<f32>(height) * offscreen_scale_));
    }
    window_ =
        open_window(static_cast<int>(width), static_cast<int>(height), title.c_str(), offscreen);
    if (!window_) return false;
    // The system's cursor stays hidden until FA's cursor is made it
    // (update_system_cursor); offscreen, the engine draws FA's
    glfwSetInputMode(window_.get(), GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
    window_width_ = width;
    window_height_ = height;
    camera_.set_viewport(static_cast<f32>(width), static_cast<f32>(height));
    // The camera's targets are the world's entities as they are drawn
    camera_.set_entity_lookup([this](sim::EntityId id, CameraEntityPose& out) {
        const sim::EntityRecord* e = camera_view_.find(id);
        if (!e) return false;
        const sim::Vector3 p = camera_view_.position(*e);
        const sim::Quaternion q = camera_view_.orientation(*e);
        out.pos = {p.x, p.y, p.z};
        out.orient = {q.x, q.y, q.z, q.w};
        return true;
    });

    glfwSetWindowUserPointer(window_.get(), this);
    glfwSetScrollCallback(window_.get(), [](GLFWwindow* w, double x_offset, double y_offset) {
        if (auto* r = static_cast<Renderer*>(glfwGetWindowUserPointer(w))) {
            r->on_scroll(x_offset, y_offset);
        }
    });
    glfwSetKeyCallback(window_.get(), [](GLFWwindow* w, int key, int, int action, int mods) {
        if (auto* r = static_cast<Renderer*>(glfwGetWindowUserPointer(w)))
            r->ui_dispatch_.on_key(key, action, mods);
    });
    glfwSetMouseButtonCallback(window_.get(), [](GLFWwindow* w, int button, int action, int mods) {
        if (auto* r = static_cast<Renderer*>(glfwGetWindowUserPointer(w)))
            r->ui_dispatch_.on_mouse_button(button, action, mods);
    });
    glfwSetCursorPosCallback(window_.get(), [](GLFWwindow* w, double x, double y) {
        if (auto* r = static_cast<Renderer*>(glfwGetWindowUserPointer(w)))
            r->ui_dispatch_.on_cursor_pos(x, y);
    });
    glfwSetCharCallback(window_.get(), [](GLFWwindow* w, unsigned int codepoint) {
        if (auto* r = static_cast<Renderer*>(glfwGetWindowUserPointer(w)))
            r->ui_dispatch_.on_char(codepoint);
    });
    // A resize rebuilds the swapchain before the next frame (M217h): Wayland
    // and some drivers never report the old one out of date
    glfwSetFramebufferSizeCallback(window_.get(), [](GLFWwindow* w, int, int) {
        if (auto* r = static_cast<Renderer*>(glfwGetWindowUserPointer(w)))
            r->on_framebuffer_resized();
    });
    return true;
}

#ifdef __APPLE__
// The Vulkan driver manifest to add on macOS. KosmicKrisp (Mesa's driver on
// Metal 4, in the LunarG SDK; Khronos recommends it over MoltenVK on Apple
// silicon) first, on the macOS 26 it needs; then MoltenVK from Homebrew, from
// /usr/local, or from the SDK. Newest SDK first; the SDK installs each
// version in its own directory. Empty when nothing is installed.
static std::string macos_driver_manifest() {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> sdks;
    if (const char* home = std::getenv("HOME")) {
        for (const auto& e : fs::directory_iterator(fs::path(home) / "VulkanSDK", ec))
            sdks.push_back(e.path());
    }
    std::sort(sdks.rbegin(), sdks.rend());
    const auto sdk_icd = [&](const char* name) -> std::string {
        for (const auto& sdk : sdks) {
            const fs::path icd = sdk / "macOS/share/vulkan/icd.d" / name;
            if (fs::exists(icd, ec)) return icd.string();
        }
        return {};
    };
    if (__builtin_available(macOS 26.0, *)) {
        if (std::string icd = sdk_icd("libkosmickrisp_icd.json"); !icd.empty()) return icd;
    }
    for (const char* icd : {"/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json",
                            "/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json",
                            "/usr/local/share/vulkan/icd.d/MoltenVK_icd.json"}) {
        if (fs::exists(icd, ec)) return icd;
    }
    return sdk_icd("MoltenVK_icd.json");
}
#endif

bool Renderer::create_instance(bool offscreen, vkb::Instance& vkb_inst) {
    // Vulkan instance (vk-bootstrap). Validation: on in debug builds, off in
    // release; OSC_VK_VALIDATION=0/1 overrides either way.
    bool validation =
#ifdef NDEBUG
        false;
#else
        true;
#endif
    if (const char* v = std::getenv("OSC_VK_VALIDATION")) validation = v[0] == '1';
#ifdef __APPLE__
    // macOS has no system Vulkan driver, and the vcpkg-built loader searches
    // only its own install prefix for ICD manifests. Add the one the user
    // has installed unless they already chose drivers.
    if (!std::getenv("VK_DRIVER_FILES") && !std::getenv("VK_ICD_FILENAMES")) {
        const std::string icd = macos_driver_manifest();
        if (!icd.empty()) {
            spdlog::info("Vulkan driver manifest: {}", icd);
            platform::set_env_default("VK_ADD_DRIVER_FILES", icd);
        }
    }
#endif
#ifdef OSC_VULKAN_LAYER_PATH
    if (validation) platform::set_env_default("VK_ADD_LAYER_PATH", OSC_VULKAN_LAYER_PATH);
#endif
    if (validation) {
        auto sys = vkb::SystemInfo::get_system_info();
        if (!sys || !sys.value().validation_layers_available) {
            spdlog::warn("Vulkan validation requested but VK_LAYER_KHRONOS_validation "
                         "is not installed; running without it");
            validation = false;
        }
    }
    vkb::InstanceBuilder inst_builder;
    inst_builder.set_app_name("OpenSupCom")
        .request_validation_layers(validation)
        .require_api_version(1, 0, 0);
    if (offscreen && std::getenv("OSC_HEADLESS_SURFACE")) {
        inst_builder.set_headless(true)
            .enable_extension(VK_KHR_SURFACE_EXTENSION_NAME)
            .enable_extension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME);
    }
    if (validation) inst_builder.set_debug_callback(&Renderer::vulkan_debug_callback);
    auto inst_ret = inst_builder.build();
    if (inst_ret) {
        spdlog::info("Vulkan validation: {}", validation ? "enabled" : "disabled");
    }

    if (!inst_ret) {
        spdlog::error("Failed to create Vulkan instance: {}",
                      inst_ret.error().message());
        return false;
    }

    vkb_inst = inst_ret.value();
    instance_ = vkb_inst.instance;
    debug_messenger_ = vkb_inst.debug_messenger;
    return true;
}

bool Renderer::create_surface(bool offscreen) {
    // Surface
    if (offscreen && std::getenv("OSC_HEADLESS_SURFACE")) {
        auto create_headless = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
            vkGetInstanceProcAddr(instance_, "vkCreateHeadlessSurfaceEXT"));
        VkHeadlessSurfaceCreateInfoEXT hs_ci{};
        hs_ci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
        if (!create_headless ||
            create_headless(instance_, &hs_ci, nullptr, &surface_) != VK_SUCCESS) {
            spdlog::error("Offscreen rendering needs VK_EXT_headless_surface, "
                          "which this Vulkan driver does not provide");
            return false;
        }
        spdlog::info("Rendering offscreen (headless surface)");
    } else if (glfwCreateWindowSurface(instance_, window_.get(), nullptr, &surface_) !=
               VK_SUCCESS) {
        spdlog::error("Failed to create window surface");
        return false;
    }
    return true;
}

bool Renderer::create_logical_device(const vkb::Instance& vkb_inst) {
    // Physical device — require BC texture compression + anisotropic filtering
    VkPhysicalDeviceFeatures required_features{};
    required_features.textureCompressionBC = VK_TRUE;
    required_features.samplerAnisotropy = VK_TRUE;

    vkb::PhysicalDeviceSelector selector(vkb_inst);
    auto phys_ret = selector
        .set_surface(surface_)
        .set_minimum_version(1, 0)
        .set_required_features(required_features)
        .select();

    if (!phys_ret) {
        spdlog::error("No suitable Vulkan GPU found: {}",
                      phys_ret.error().message());
        return false;
    }

    auto vkb_phys = phys_ret.value();
    physical_device_ = vkb_phys.physical_device;
    spdlog::info("Vulkan GPU: {}", vkb_phys.name);
    device_name_ = vkb_phys.name;
    VkPhysicalDeviceProperties phys_props{};
    vkGetPhysicalDeviceProperties(physical_device_, &phys_props);
    max_anisotropy_ = std::max(1.0f, phys_props.limits.maxSamplerAnisotropy);
    max_mip_lod_bias_ = std::max(0.0f, phys_props.limits.maxSamplerLodBias);
    max_image_dim_ = std::max(1024u, phys_props.limits.maxImageDimension2D);

    // Pipeline statistics, where the device has them: the render benchmark's
    // primitive and shader counts (M223b).
    VkPhysicalDeviceFeatures optional_features{};
    optional_features.pipelineStatisticsQuery = VK_TRUE;
    const bool pipeline_statistics = vkb_phys.enable_features_if_present(optional_features);

    // Logical device
    vkb::DeviceBuilder dev_builder(vkb_phys);
    auto dev_ret = dev_builder.build();
    if (!dev_ret) {
        spdlog::error("Failed to create Vulkan device: {}",
                      dev_ret.error().message());
        return false;
    }

    const auto& vkb_dev = dev_ret.value();
    device_ = vkb_dev.device;

    auto gq = vkb_dev.get_queue(vkb::QueueType::graphics);
    auto gqi = vkb_dev.get_queue_index(vkb::QueueType::graphics);
    if (!gq || !gqi) {
        spdlog::error("Failed to get graphics queue");
        return false;
    }
    graphics_queue_ = gq.value();
    graphics_queue_family_ = gqi.value();
    gpu_queries_.init(physical_device_, device_, graphics_queue_family_, pipeline_statistics,
                      FRAMES_IN_FLIGHT);

    // VMA allocator
    VmaAllocatorCreateInfo alloc_ci{};
    alloc_ci.physicalDevice = physical_device_;
    alloc_ci.device = device_;
    alloc_ci.instance = instance_;
    if (vmaCreateAllocator(&alloc_ci, &allocator_) != VK_SUCCESS) {
        spdlog::error("Failed to create VMA allocator");
        return false;
    }
    return true;
}

void Renderer::create_command_objects() {
    // Command pool + buffer
    VkCommandPoolCreateInfo pool_ci{};
    pool_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_ci.queueFamilyIndex = graphics_queue_family_;
    pool_ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VK_CHECK(vkCreateCommandPool(device_, &pool_ci, nullptr, &cmd_pool_));

    VkCommandBufferAllocateInfo cmd_ai{};
    cmd_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmd_ai.commandPool = cmd_pool_;
    cmd_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd_ai.commandBufferCount = FRAMES_IN_FLIGHT;
    vkAllocateCommandBuffers(device_, &cmd_ai, cmd_buf_);
    uploads_.init(device_, allocator_, cmd_pool_, graphics_queue_);

    // Sync objects (one set per frame in flight)
    VkFenceCreateInfo fence_ci{};
    fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_ci.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    VkSemaphoreCreateInfo sem_ci{};
    sem_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        VK_CHECK(vkCreateFence(device_, &fence_ci, nullptr, &render_fence_[i]));
        VK_CHECK(vkCreateSemaphore(device_, &sem_ci, nullptr, &present_semaphore_[i]));
    }
}

void Renderer::create_descriptor_layouts() {
    // Texture descriptor set layout (set=0, binding=0: combined image sampler)
    {
        VkDescriptorSetLayoutBinding sampler_binding{};
        sampler_binding.binding = 0;
        sampler_binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sampler_binding.descriptorCount = 1;
        sampler_binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutCreateInfo ds_ci{};
        ds_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ds_ci.bindingCount = 1;
        ds_ci.pBindings = &sampler_binding;
        VK_CHECK(vkCreateDescriptorSetLayout(device_, &ds_ci, nullptr, &texture_ds_layout_));
    }

    // Bone SSBO descriptor set layout (set=1, binding=0: storage buffer)
    {
        VkDescriptorSetLayoutBinding ssbo_binding{};
        ssbo_binding.binding = 0;
        ssbo_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ssbo_binding.descriptorCount = 1;
        ssbo_binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

        VkDescriptorSetLayoutCreateInfo ds_ci{};
        ds_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ds_ci.bindingCount = 1;
        ds_ci.pBindings = &ssbo_binding;
        VK_CHECK(vkCreateDescriptorSetLayout(device_, &ds_ci, nullptr, &bone_ds_layout_));
    }

    // Terrain texture descriptor set layout (set=0): bindings 0-1: blend maps,
    // 2-10: stratum albedo, 11-19: stratum normal, 20: unused (it was the fog
    // of war's grid; white), 21: the
    // map's normal maps (M212e), 22: the upper stratum's albedo (all combined
    // image samplers), 23: the strata's sizes (a uniform buffer, M212a).
    {
        // 24 and 25: the water ramp and the water map (M213a); 26: the normal
        // target (M212e).
        std::array<VkDescriptorSetLayoutBinding, 27> terrain_bindings{};
        for (u32 i = 0; i < 27; i++) {
            terrain_bindings[i].binding = i;
            terrain_bindings[i].descriptorType = i == kTerrainStrataBinding
                                                     ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                     : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            terrain_bindings[i].descriptorCount = 1;
            terrain_bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }

        VkDescriptorSetLayoutCreateInfo ds_ci{};
        ds_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ds_ci.bindingCount = static_cast<u32>(terrain_bindings.size());
        ds_ci.pBindings = terrain_bindings.data();
        VK_CHECK(vkCreateDescriptorSetLayout(device_, &ds_ci, nullptr,
                                    &terrain_tex_ds_layout_));
    }
}

void Renderer::create_samplers() {
    // 3D world texture sampler (trilinear, configurable anisotropy & mip bias, repeat wrap)
    const f32 aniso = std::clamp(video_options_.anisotropy, 1.0f, max_anisotropy_);
    const f32 max_bias = std::min(2.0f, max_mip_lod_bias_);
    const f32 mip_bias = std::clamp(video_options_.mip_lod_bias, -max_bias, max_bias);
    VkSamplerCreateInfo sampler_ci{};
    sampler_ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler_ci.magFilter = VK_FILTER_LINEAR;
    sampler_ci.minFilter = VK_FILTER_LINEAR;
    sampler_ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampler_ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler_ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler_ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler_ci.mipLodBias = mip_bias;
    sampler_ci.anisotropyEnable = aniso > 1.0f ? VK_TRUE : VK_FALSE;
    sampler_ci.maxAnisotropy = aniso;
    sampler_ci.maxLod = 16.0f;
    VK_CHECK(vkCreateSampler(device_, &sampler_ci, nullptr, &texture_sampler_));
    active_anisotropy_ = aniso;
    active_mip_lod_bias_ = mip_bias;

    // UI/bloom/cubemap sampler: unbiased trilinear repeat so UI fonts and post-process
    // targets stay crisp and immune to 3D mip LOD bias changes.
    sampler_ci.mipLodBias = 0.0f;
    sampler_ci.anisotropyEnable = max_anisotropy_ > 1.0f ? VK_TRUE : VK_FALSE;
    sampler_ci.maxAnisotropy = std::min(8.0f, max_anisotropy_);
    VK_CHECK(vkCreateSampler(device_, &sampler_ci, nullptr, &ui_sampler_));

    // FA's lookup textures clamp (mesh.fx anisotropicSampler, insectSampler)
    sampler_ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ci.anisotropyEnable = VK_FALSE;
    VK_CHECK(vkCreateSampler(device_, &sampler_ci, nullptr, &lookup_sampler_));
}

void Renderer::init_sub_renderers() {
    // Shadow depth-only pipelines (need shadow_map_'s pass + bone_ds_layout_)
    shadow_casters_.create(device_, shadow_map_.map_pass(), bone_ds_layout_, texture_ds_layout_);

    // Bloom post-processing pipelines (fullscreen triangle passes)
    bloom_.create_pipelines(render_pass_, texture_ds_layout_);

    // UI renderer instance buffer
    ui_renderer_.init(device_, allocator_);
    movie_textures_.init(device_, allocator_, &texture_cache_);
    ui_renderer_.set_movie_textures(&movie_textures_);

    // Overlay renderer (health bars, selection, command lines)
    overlay_renderer_.init(device_, allocator_);

    // FA's particles, in the scene pass (M214c)
    particle_renderer_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_);
    // Scripts' decals and splats, in the scene pass (M212c)
    runtime_decals_.init(device_, allocator_, frame_.scene_pass(), terrain_tex_ds_layout_,
                         shadow_ds_layout_, texture_ds_layout_);
    // FA's beams, in the scene pass too (M214a)
    beam_renderer_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_);
    command_graph_renderer_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_);
    world_shapes_batch_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_,
                             WorldShapes::kMaxQuads, "WorldShapes");
    selection_renderer_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_);
    if (has_stencil()) range_renderer_.init(device_, allocator_, frame_.scene_pass());
    resource_icon_renderer_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_);
    projectile_icon_renderer_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_);
    // FA's trails, likewise (M214b)
    trail_renderer_.init(device_, allocator_, frame_.scene_pass(), texture_ds_layout_);
    // FA's sky (M210b)
    sky_renderer_.init(device_, allocator_, frame_.scene_pass());
    // The cartographic view (the minimap's map), and the range rings and fog
    // drawn into its frame
    cartographic_.init(device_, allocator_, depth_format_, texture_ds_layout_, frame_.scene_pass());
    create_minimap_mesh_pipelines();
    if (has_stencil()) {
        minimap_ranges_.init(device_, allocator_, cartographic_.frame_pass());
        minimap_vision_.init(device_, allocator_, cartographic_.frame_pass());
        main_frame_ranges_.init(device_, allocator_, cartographic_.frame_pass());
        // The playable area's boundary, in the world and in the frames
        boundary_renderer_.init(device_, frame_.scene_pass());
        frame_boundary_.init(device_, cartographic_.frame_pass());
        // The world's fog of war, drawn as Moho's RenderFogOfWar draws it
        vision_renderer_.init(device_, allocator_, frame_.scene_pass());
        if (depth_only_view_) {
            vision_renderer_.set_depth_target(VK_FORMAT_R8G8B8A8_UNORM, depth_only_view_);
        }
    }
    // FA's water (M213a)
    water_renderer_.init(device_, allocator_, frame_.scene_pass());
    water_renderer_.set_frame_images(
        {.refraction = frame_.refraction().view, .reflection = frame_.reflection().view});
    // The refracting particles bend the same copy, made again for them.
    particle_renderer_.set_background(frame_.refraction().view);

    // Minimap renderer
    minimap_renderer_.init(device_, allocator_);

    // Strategic icon renderer
    strategic_icon_renderer_.init(device_, allocator_);
    economy_overlay_renderer_.init(device_, allocator_);

    // What the player's intel shows, for everything that draws units (M215a)
    unit_renderer_.set_recon(&recon_);
    unit_renderer_.set_playable_rect(&playable_rect_);
    minimap_units_.set_recon(&recon_);
    minimap_units_.set_playable_rect(&playable_rect_);
    strategic_icon_renderer_.set_recon(&recon_);
    overlay_renderer_.set_recon(&recon_);
    minimap_renderer_.set_icons(&strategic_icon_renderer_);
    particle_system_.set_recon(&recon_);

    // HUD renderer (economy bars)
    hud_renderer_.init(device_, allocator_);

    // Selection info panel
    selection_info_renderer_.init(device_, allocator_);

    // Profile overlay
    profile_overlay_.init(device_, allocator_);
}

bool Renderer::create_swapchain(u32 width, u32 height) {
    // Frame capture (screenshots, golden images) copies out of the swapchain
    // image, which needs TRANSFER_SRC usage -- only request it if supported.
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, surface_, &caps);
    capture_supported_ =
        (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;

    vkb::SwapchainBuilder builder(physical_device_, device_, surface_);
    builder.set_desired_format({VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR})
        .set_desired_present_mode(vsync_ ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_MAILBOX_KHR)
        .add_fallback_present_mode(vsync_ ? VK_PRESENT_MODE_FIFO_KHR
                                          : VK_PRESENT_MODE_IMMEDIATE_KHR)
        .add_fallback_present_mode(VK_PRESENT_MODE_FIFO_KHR)
        .set_desired_extent(width, height)
        .set_old_swapchain(swapchain_);
    if (capture_supported_) {
        builder.add_image_usage_flags(VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    }
    auto sc_ret = builder.build();

    if (!sc_ret) {
        spdlog::error("Failed to create swapchain: {}",
                      sc_ret.error().message());
        return false;
    }

    auto vkb_sc = sc_ret.value();
    swapchain_ = vkb_sc.swapchain;
    swapchain_format_ = vkb_sc.image_format;
    swapchain_images_ = vkb_sc.get_images().value();
    swapchain_image_views_ = vkb_sc.get_image_views().value();

    if (window_width_ != vkb_sc.extent.width || window_height_ != vkb_sc.extent.height)
        resized_ = true;
    window_width_ = vkb_sc.extent.width;
    window_height_ = vkb_sc.extent.height;
    present_mode_ = vkb_sc.present_mode;
    const f32 scale = ui_scale_;
    refresh_ui_scale();
    if (ui_scale_ != scale) {
        resized_ = true;
    }

    // One render-finished semaphore per image (the device is idle here: first
    // creation, or recreate_swapchain() after vkDeviceWaitIdle).
    for (auto sem : render_finished_) vkDestroySemaphore(device_, sem, nullptr);
    render_finished_.assign(swapchain_images_.size(), VK_NULL_HANDLE);
    VkSemaphoreCreateInfo sem_ci{};
    sem_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (auto& sem : render_finished_) {
        VK_CHECK(vkCreateSemaphore(device_, &sem_ci, nullptr, &sem));
    }

    return true;
}

void Renderer::create_depth_image() {
    VkImageCreateInfo img_ci{};
    img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = depth_format_;
    img_ci.extent = {window_width_, window_height_, 1};
    img_ci.mipLevels = 1;
    img_ci.arrayLayers = 1;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (depth_sampled_supported_) {
        img_ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    }

    VmaAllocationCreateInfo alloc_ci{};
    alloc_ci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    alloc_ci.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    VK_CHECK(vmaCreateImage(allocator_, &img_ci, &alloc_ci,
                   &depth_image_.image, &depth_image_.allocation, nullptr));

    VkImageViewCreateInfo view_ci{};
    view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_ci.image = depth_image_.image;
    view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_ci.format = depth_format_;
    view_ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (has_stencil()) view_ci.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    view_ci.subresourceRange.levelCount = 1;
    view_ci.subresourceRange.layerCount = 1;
    VK_CHECK(vkCreateImageView(device_, &view_ci, nullptr, &depth_image_.view));

    if (depth_sampled_supported_) {
        view_ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        VK_CHECK(vkCreateImageView(device_, &view_ci, nullptr, &depth_only_view_));
    }
}

void Renderer::create_render_pass() {
    VkAttachmentDescription color_att{};
    color_att.format = swapchain_format_;
    color_att.samples = VK_SAMPLE_COUNT_1_BIT;
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color_att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentDescription depth_att{};
    depth_att.format = depth_format_;
    depth_att.samples = VK_SAMPLE_COUNT_1_BIT;
    depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth_att.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depth_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    depth_att.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference color_ref{};
    color_ref.attachment = 0;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference depth_ref{};
    depth_ref.attachment = 1;
    depth_ref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;
    subpass.pDepthStencilAttachment = &depth_ref;

    std::array<VkAttachmentDescription, 2> attachments = {color_att, depth_att};

    std::array<VkSubpassDependency, 2> deps{};
    // Incoming: external writes complete before we start
    // The depth image is shared by every frame in flight, so the previous
    // frame's depth writes (early AND late tests) must finish before this
    // frame clears and writes it.
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    // Outgoing: color writes visible to subsequent fragment reads (bloom compatibility)
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo rp_ci{};
    rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_ci.attachmentCount = static_cast<u32>(attachments.size());
    rp_ci.pAttachments = attachments.data();
    rp_ci.subpassCount = 1;
    rp_ci.pSubpasses = &subpass;
    rp_ci.dependencyCount = static_cast<u32>(deps.size());
    rp_ci.pDependencies = deps.data();

    VK_CHECK(vkCreateRenderPass(device_, &rp_ci, nullptr, &render_pass_));
}

void Renderer::create_framebuffers() {
    framebuffers_.resize(swapchain_image_views_.size());
    for (size_t i = 0; i < swapchain_image_views_.size(); i++) {
        std::array<VkImageView, 2> views = {swapchain_image_views_[i],
                                             depth_image_.view};

        VkFramebufferCreateInfo fb_ci{};
        fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb_ci.renderPass = render_pass_;
        fb_ci.attachmentCount = static_cast<u32>(views.size());
        fb_ci.pAttachments = views.data();
        fb_ci.width = window_width_;
        fb_ci.height = window_height_;
        fb_ci.layers = 1;

        VK_CHECK(vkCreateFramebuffer(device_, &fb_ci, nullptr, &framebuffers_[i]));
    }
}

void Renderer::create_shadow_resources() {
    // Moho's shadow map (M210c): its targets, passes and blur.
    shadow_map_.create(device_, allocator_, effective_shadow_map_size(), texture_ds_layout_);

    // --- Light UBO (LightUboData, persistently mapped, per-frame for FIF safety) ---
    static_assert(sizeof(LightUboData) == 160, "LightUBO is std140: a mat4 and six vec4s");
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        VkBufferCreateInfo ubo_ci{};
        ubo_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ubo_ci.size = sizeof(LightUboData);
        ubo_ci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

        VmaAllocationCreateInfo alloc_ci{};
        alloc_ci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

        VmaAllocationInfo info{};
        VK_CHECK(vmaCreateBuffer(allocator_, &ubo_ci, &alloc_ci,
                        &light_ubo_[i].buffer, &light_ubo_[i].allocation, &info));
        light_ubo_mapped_[i] = info.pMappedData;
    }
    upload_lighting();

    // --- Shadow descriptor set layout (binding 0: the shadow map, point-sampled,
    // binding 1: light UBO, bindings 2-4: the environment cubes meshes reflect,
    // "<default>", "<aeon>" and "<seraphim>", M211a/b; 5-6: FA's anisotropic and
    // insect lookups, M211b; 7: the shadow map, bilinear, white outside, the
    // meshes' PCF; 8: the terrain's mask, likewise, M210c; 9: MeshRenderer's
    // dissolve noise, the clutter's) ---
    {
        std::array<VkDescriptorSetLayoutBinding, 10> bindings{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_VERTEX_BIT;

        for (u32 b = 2; b < 10; ++b) {
            bindings[b].binding = b;
            bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[b].descriptorCount = 1;
            bindings[b].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }

        VkDescriptorSetLayoutCreateInfo ds_ci{};
        ds_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ds_ci.bindingCount = static_cast<u32>(bindings.size());
        ds_ci.pBindings = bindings.data();
        VK_CHECK(vkCreateDescriptorSetLayout(device_, &ds_ci, nullptr, &shadow_ds_layout_));
    }

    // --- Shadow descriptor pool + per-frame sets ---
    {
        std::array<VkDescriptorPoolSize, 2> pool_sizes{};
        pool_sizes[0] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 9 * FRAMES_IN_FLIGHT};
        pool_sizes[1] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, FRAMES_IN_FLIGHT};

        VkDescriptorPoolCreateInfo pool_ci{};
        pool_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pool_ci.maxSets = FRAMES_IN_FLIGHT;
        pool_ci.poolSizeCount = static_cast<u32>(pool_sizes.size());
        pool_ci.pPoolSizes = pool_sizes.data();
        VK_CHECK(vkCreateDescriptorPool(device_, &pool_ci, nullptr, &shadow_ds_pool_));

        for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
            VkDescriptorSetAllocateInfo alloc_info{};
            alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            alloc_info.descriptorPool = shadow_ds_pool_;
            alloc_info.descriptorSetCount = 1;
            alloc_info.pSetLayouts = &shadow_ds_layout_;
            VK_CHECK(vkAllocateDescriptorSets(device_, &alloc_info, &shadow_ds_[i]));
        }
        update_shadow_descriptors();
    }

    spdlog::info("Shadow resources created (the map, the light UBO, the lit shaders' sets)");
}

void Renderer::update_shadow_descriptors() {
    if (!shadow_map_.ready()) return;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        if (!shadow_ds_[i] || !light_ubo_[i].buffer) continue;
        VkDescriptorImageInfo img_info{};
        img_info.sampler = shadow_map_.point_sampler();
        img_info.imageView = shadow_map_.map_view();
        img_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorImageInfo pcf_info = img_info;
        pcf_info.sampler = shadow_map_.linear_sampler();
        VkDescriptorImageInfo mask_info = pcf_info;
        mask_info.imageView = shadow_map_.mask_view();

        VkDescriptorBufferInfo buf_info{};
        buf_info.buffer = light_ubo_[i].buffer;
        buf_info.offset = 0;
        buf_info.range = sizeof(LightUboData);

        std::array<VkWriteDescriptorSet, 4> writes{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = shadow_ds_[i];
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &img_info;

        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = shadow_ds_[i];
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[1].pBufferInfo = &buf_info;
        writes[2] = writes[0];
        writes[2].dstBinding = 7;
        writes[2].pImageInfo = &pcf_info;
        writes[3] = writes[0];
        writes[3].dstBinding = 8;
        writes[3].pImageInfo = &mask_info;

        vkc::update_descriptor_sets(device_, static_cast<u32>(writes.size()), writes.data(), 0,
                                    nullptr);
    }
}

u32 Renderer::sanitize_shadow_map_size(u32 requested, u32 max_dim) {
    const u32 hi = std::min(4096u, std::max(512u, max_dim));
    const u32 clamped = std::clamp(requested, 512u, hi);
    u32 best = 512u;
    for (u32 cand = 512u; cand <= hi; cand *= 2u) {
        if (std::abs(static_cast<i64>(cand) - static_cast<i64>(clamped)) <=
            std::abs(static_cast<i64>(best) - static_cast<i64>(clamped))) {
            best = cand;
        }
        if (cand > hi / 2u) break;
    }
    return best;
}

void Renderer::apply_ultra_visuals_preset(VideoOptions& opts, bool enable, f32 max_anisotropy,
                                          u32 max_image_dim) {
    if (enable) {
        opts.ultra_visuals = true;
        opts.graphics_fidelity = kFidelitySupported;
        opts.shadow_fidelity = kShadowFidelitySupported;
        opts.shadow_blur = true;
        opts.shadow_map_size =
            sanitize_shadow_map_size(max_image_dim >= 4096u ? 4096u : 2048u, max_image_dim);
        opts.shadow_lod = 650.0f;
        opts.shadow_coeff = 4.0f;
        opts.shadow_bias = 0.003f;
        opts.anisotropy = std::clamp(16.0f, 1.0f, std::max(1.0f, max_anisotropy));
        opts.mip_lod_bias = -0.5f;
        opts.lod_scale = 2.5f;
        opts.vfx_lod_scale = 2.5f;
        opts.fxaa = true;
    } else {
        opts.ultra_visuals = false;
        opts.shadow_fidelity = 3;
        opts.shadow_map_size = kShadowSize;
        opts.shadow_lod = kShadowLod;
        opts.shadow_coeff = kShadowCoeff;
        opts.shadow_bias = kShadowBias;
        opts.anisotropy = std::clamp(8.0f, 1.0f, std::max(1.0f, max_anisotropy));
        opts.mip_lod_bias = 0.0f;
        opts.lod_scale = 1.0f;
        opts.vfx_lod_scale = 1.0f;
        opts.fxaa = false;
    }
}

void Renderer::set_ultra_visuals(bool enable) {
    apply_ultra_visuals_preset(video_options_, enable, max_anisotropy_, max_image_dim_);
}

f32 Renderer::effective_lod_metric_scale() const {
    const f32 cam_scale = std::clamp(video_options_.camera_lod_scale, 0.1f, 4.0f);
    const f32 ren_scale = std::clamp(video_options_.lod_scale, 0.25f, 8.0f);
    return std::clamp(cam_scale / ren_scale, 0.05f, 8.0f);
}

f32 Renderer::effective_vfx_lod_scale() const {
    const f32 cam_scale = std::clamp(video_options_.camera_lod_scale, 0.1f, 4.0f);
    const f32 vfx_scale = std::clamp(video_options_.vfx_lod_scale, 0.25f, 8.0f);
    return std::clamp(vfx_scale / cam_scale, 0.25f, 16.0f);
}

u32 Renderer::effective_shadow_map_size() const {
    if (video_options_.shadow_map_size != kShadowSize) {
        return sanitize_shadow_map_size(video_options_.shadow_map_size, max_image_dim_);
    }
    if (shadow_fidelity() >= 4) {
        return sanitize_shadow_map_size(2048u, max_image_dim_);
    }
    return kShadowSize;
}

void Renderer::update_terrain_samplers() {
    if (!terrain_tex_ds_ || !texture_sampler_) return;
    std::array<VkDescriptorImageInfo, 18> infos{};
    std::array<VkWriteDescriptorSet, 18> writes{};
    u32 count = 0;
    for (u32 i = 2; i < 20; ++i) {
        if (!terrain_tex_views_[i]) continue;
        infos[count].sampler = texture_sampler_;
        infos[count].imageView = terrain_tex_views_[i];
        infos[count].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        writes[count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[count].dstSet = terrain_tex_ds_;
        writes[count].dstBinding = i;
        writes[count].descriptorCount = 1;
        writes[count].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[count].pImageInfo = &infos[count];
        ++count;
    }
    if (count > 0) {
        vkc::update_descriptor_sets(device_, count, writes.data(), 0, nullptr);
    }
    bind_unused_terrain_slot();
    if (terrain_upper_view_) {
        VkDescriptorImageInfo upper_info{};
        upper_info.sampler = texture_sampler_;
        upper_info.imageView = terrain_upper_view_;
        upper_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = terrain_tex_ds_;
        write.dstBinding = 22;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &upper_info;
        vkc::update_descriptor_sets(device_, 1, &write, 0, nullptr);
    }
}

void Renderer::sync_dynamic_visual_resources() {
    if (!device_) return;
    const u32 desired_shadow = effective_shadow_map_size();
    const bool need_shadow = shadow_map_.ready() && shadow_map_.size() != desired_shadow;

    const f32 desired_aniso = std::clamp(video_options_.anisotropy, 1.0f, max_anisotropy_);
    const f32 max_bias = std::min(2.0f, max_mip_lod_bias_);
    const f32 desired_bias = std::clamp(video_options_.mip_lod_bias, -max_bias, max_bias);
    const bool need_sampler = texture_sampler_ != VK_NULL_HANDLE &&
                              (std::abs(desired_aniso - active_anisotropy_) > 0.01f ||
                               std::abs(desired_bias - active_mip_lod_bias_) > 0.005f);

    if (!need_shadow && !need_sampler) return;

    vkDeviceWaitIdle(device_);

    if (need_shadow) {
        shadow_casters_.destroy();
        shadow_map_.destroy();
        shadow_map_.create(device_, allocator_, desired_shadow, texture_ds_layout_);
        shadow_casters_.create(device_, shadow_map_.map_pass(), bone_ds_layout_,
                               texture_ds_layout_);
        update_shadow_descriptors();
        spdlog::info("Shadow map resized to {}x{}", desired_shadow, desired_shadow);
    }

    if (need_sampler) {
        VkSamplerCreateInfo sampler_ci{};
        sampler_ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sampler_ci.magFilter = VK_FILTER_LINEAR;
        sampler_ci.minFilter = VK_FILTER_LINEAR;
        sampler_ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sampler_ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sampler_ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sampler_ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sampler_ci.mipLodBias = desired_bias;
        sampler_ci.anisotropyEnable = desired_aniso > 1.0f ? VK_TRUE : VK_FALSE;
        sampler_ci.maxAnisotropy = desired_aniso;
        sampler_ci.maxLod = 16.0f;
        VkSampler next_sampler = VK_NULL_HANDLE;
        if (vkCreateSampler(device_, &sampler_ci, nullptr, &next_sampler) == VK_SUCCESS &&
            next_sampler != VK_NULL_HANDLE) {
            VkSampler old_sampler = texture_sampler_;
            texture_sampler_ = next_sampler;
            active_anisotropy_ = desired_aniso;
            active_mip_lod_bias_ = desired_bias;
            texture_cache_.set_sampler(texture_sampler_);
            update_terrain_samplers();
            if (old_sampler) vkDestroySampler(device_, old_sampler, nullptr);
            spdlog::info("3D texture sampler updated (anisotropy={:.1f}x, mip_lod_bias={:.2f})",
                         desired_aniso, desired_bias);
        }
    }
}

void Renderer::upload_lighting() {
    const map::ScmapLighting& l = lighting_;
    LightUboData d{};
    for (int i = 0; i < 3; ++i) {
        // As the map stores it: Moho hands SunDirection to the shaders
        // unnormalized (retail maps' have unit length).
        d.sun_direction[i] = l.sun_direction[i];
        d.sun_color[i] = l.sun_color[i];
        d.sun_ambience[i] = l.sun_ambience[i];
        d.shadow_fill[i] = l.shadow_fill[i];
    }
    d.sun_color[3] = l.multiplier;
    // The terrain technique: 0 TTerrain, 1 TTerrainXP, 2 TTerrainGlow
    d.sun_ambience[3] = terrain_xp_ ? 1.0f : (terrain_glow_ ? 2.0f : 0.0f);
    for (int i = 0; i < 4; ++i) d.specular[i] = l.specular[i];
    for (u32 f = 0; f < FRAMES_IN_FLIGHT; ++f) {
        if (!light_ubo_mapped_[f]) continue;
        // The matrix (the first 64 bytes) and the shadow's state (the last
        // 16) are the shadow pass's, each frame.
        std::memcpy(static_cast<char*>(light_ubo_mapped_[f]) +
                        offsetof(LightUboData, sun_direction),
                    reinterpret_cast<const char*>(&d) + offsetof(LightUboData, sun_direction),
                    offsetof(LightUboData, shadow) - offsetof(LightUboData, sun_direction));
    }
}

void Renderer::record_shadow_pass(u32 fi, const std::array<f32, 16>& view_proj) {
    if (!shadow_map_.ready() || !light_ubo_mapped_[fi]) return;
    PROFILE_ZONE("Render::shadow_pass");

    // Moho's light camera (Shadow::PrepareLightCamera, M210c): none at
    // shadow fidelity 0, past ren_ShadowLOD, or with no terrain in view;
    // without one nothing is shadowed.
    std::optional<std::array<f32, 16>> light;
    if (shadow_fidelity() > 0 && height_bounds_) {
        ShadowView sight;
        sight.view_proj = view_proj;
        sight.forward = view_camera_->direction();
        sight.zoom = view_camera_->zoom();
        sight.sun = {lighting_.sun_direction[0], lighting_.sun_direction[1],
                     lighting_.sun_direction[2]};
        sight.shadow_lod = std::clamp(video_options_.shadow_lod, 50.0f, 4000.0f);
        sight.shadow_coeff = std::clamp(video_options_.shadow_coeff, 1.0f, 12.0f);
        light = shadow_camera(sight, *height_bounds_);
    }
    shadow_camera_valid_ = light.has_value();
    static constexpr std::array<f32, 16> kIdentity = {1, 0, 0, 0, 0, 1, 0, 0,
                                                      0, 0, 1, 0, 0, 0, 0, 1};
    const std::array<f32, 16> light_vp = light ? *light : kIdentity;
    auto* ubo = static_cast<char*>(light_ubo_mapped_[fi]);
    std::memcpy(ubo, light_vp.data(), sizeof(f32) * 16);
    const f32 bias = std::clamp(video_options_.shadow_bias, 0.0001f, 0.05f);
    const std::array<f32, 4> state = {shadow_camera_valid_ ? 1.0f : 0.0f, bias,
                                      static_cast<f32>(shadow_map_.size()), 0.0f};
    std::memcpy(ubo + offsetof(LightUboData, shadow), state.data(), sizeof(state));

    if (!light) {
        shadow_map_.ensure_shader_read_layout(cmd_);
        return;
    }

    // The map: the terrain (R its depth over 128, G 1), then the meshes
    // and the placeholder cubes (R their depth, G 0).
    shadow_map_.begin_map(cmd_);
    {
        ShadowCasters::Frame casters;
        casters.terrain = &terrain_mesh_;
        casters.units = &unit_renderer_;
        casters.bones = bone_ds_[fi];
        casters.albedo_fallback = texture_cache_.fallback_descriptor();
        casters.lane = static_cast<u32>(fidelity());
        casters.capture_dispatch = record_dispatch_;
        casters.strategic = strategic_icon_renderer_.is_strategic_zoom();
        shadow_casters_.record(cmd_, light_vp, casters);
    }
    vkCmdEndRenderPass(cmd_);

    // The terrain's mask, B: Moho's blur, or a copy of the map's G.
    shadow_map_.record_mask(cmd_, video_options_.shadow_blur);
    ++shadow_passes_recorded_;
}

void Renderer::create_pipelines() {
    // Compile shaders from embedded GLSL
    auto tv = compile_glsl(device_, shaders::terrain_vert, "terrain.vert", true);
    auto tf = compile_glsl(device_, shaders::terrain_frag(), "terrain.frag", false);
    auto uv = compile_glsl(device_, shaders::unit_vert, "unit.vert", true);
    auto uf = compile_glsl(device_, shaders::unit_frag, "unit.frag", false);
    auto mv = compile_glsl(device_, shaders::mesh_vert, "mesh.vert", true);
    auto mf = compile_glsl(device_, shaders::mesh_frag, "mesh.frag", false);
    auto dv = compile_glsl(device_, shaders::decal_lit_vert, "decal_lit.vert", true);
    auto df = compile_glsl(device_, shaders::decal_lit_frag(), "decal_lit.frag", false);

    // Abort if any shader failed to compile
    if (!tv || !tf || !uv || !uf || !mv || !mf || !dv || !df) {
        spdlog::error("One or more shaders failed to compile");
        auto safe_destroy = [&](VkShaderModule m) {
            if (m) vkDestroyShaderModule(device_, m, nullptr);
        };
        safe_destroy(tv); safe_destroy(tf); safe_destroy(uv);
        safe_destroy(uf);
        safe_destroy(mv); safe_destroy(mf);
        safe_destroy(dv); safe_destroy(df);
        return;
    }

    create_terrain_pipelines(tv, tf);

    create_unit_pipeline(uv, uf);

    create_mesh_pipelines(mv, mf);

    create_decal_pipelines(dv, df);

    create_ui_pipeline();

    // Destroy shader modules (already compiled into pipelines)
    vkDestroyShaderModule(device_, tv, nullptr);
    vkDestroyShaderModule(device_, tf, nullptr);
    vkDestroyShaderModule(device_, uv, nullptr);
    vkDestroyShaderModule(device_, uf, nullptr);
    vkDestroyShaderModule(device_, mv, nullptr);
    vkDestroyShaderModule(device_, mf, nullptr);
    vkDestroyShaderModule(device_, dv, nullptr);
    vkDestroyShaderModule(device_, df, nullptr);
}

void Renderer::create_terrain_pipelines(VkShaderModule tv, VkShaderModule tf) {
    // --- Terrain pipeline ---
    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = sizeof(TerrainVertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    std::array<VkVertexInputAttributeDescription, 2> attrs{};
    attrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};               // position
    attrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, sizeof(f32) * 3}; // normal

    // Push constant: mat4 viewProj(64) + mapW(4) + mapH(4) + pad(8) + eye(12) = 92B
    const auto terrain_builder = [&](VkShaderModule frag) {
        PipelineBuilder b;
        b.set_shaders(tv, frag)
            .set_vertex_input(&binding, 1, attrs.data(), static_cast<u32>(attrs.size()))
            .set_depth_test(true, true)
            .set_cull_mode(VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE)
            .set_push_constant(92, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
            .set_descriptor_set_layout(terrain_tex_ds_layout_) // set=0: terrain textures
            .add_descriptor_set_layout(shadow_ds_layout_);     // set=1: shadow
        return b;
    };
    terrain_pipeline_ = terrain_builder(tf).build(device_, frame_.scene_pass(), &terrain_layout_);
    // The low fidelity terrain (M212h; LowFidelityTerrain, then its
    // lighting): the same vertices, sets and push block.
    VkShaderModule low =
        compile_glsl(device_, shaders::terrain_low_frag(), "terrain_low.frag", false);
    if (low) {
        terrain_low_pipeline_ =
            terrain_builder(low).build(device_, frame_.scene_pass(), &terrain_low_layout_);
        vkDestroyShaderModule(device_, low, nullptr);
    }
    VkShaderModule skirt =
        compile_glsl(device_, shaders::terrain_skirt_frag, "terrain_skirt.frag", false);
    if (skirt) {
        terrain_skirt_pipeline_ =
            terrain_builder(skirt)
                .set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE)
                .set_color_write_mask(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT)
                .build(device_, frame_.scene_pass(), &terrain_skirt_layout_);
        vkDestroyShaderModule(device_, skirt, nullptr);
    }

    // --- The terrain in the normal pass (M212e): its normals into the
    // normal target, depth-tested and written, as TTerrainNormals draws. ---
    {
        VkShaderModule nf =
            compile_glsl(device_, shaders::terrain_normal_frag(), "terrain_normal.frag", false);
        VkVertexInputBindingDescription binding{};
        binding.binding = 0;
        binding.stride = sizeof(TerrainVertex);
        binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        std::array<VkVertexInputAttributeDescription, 2> attrs{};
        attrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};               // position
        attrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, sizeof(f32) * 3}; // normal
        if (nf)
            terrain_normal_pipeline_ =
                PipelineBuilder()
                    .set_shaders(tv, nf)
                    .set_vertex_input(&binding, 1, attrs.data(), static_cast<u32>(attrs.size()))
                    .set_depth_test(true, true)
                    .set_cull_mode(VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE)
                    .set_push_constant(92,
                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
                    .set_descriptor_set_layout(terrain_tex_ds_layout_) // set=0: terrain textures
                    .add_descriptor_set_layout(shadow_ds_layout_)      // set=1: its light
                    .build(device_, frame_.scene_pass(), &terrain_normal_layout_);
        if (nf) vkDestroyShaderModule(device_, nf, nullptr);
    }
}

void Renderer::create_unit_pipeline(VkShaderModule uv, VkShaderModule uf) {
    // --- Unit pipeline (instanced cubes — fallback) ---
    std::array<VkVertexInputBindingDescription, 2> bindings{};
    // Binding 0: per-vertex cube data
    bindings[0].binding = 0;
    bindings[0].stride = sizeof(f32) * 6; // pos + normal
    bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    // Binding 1: per-instance data
    bindings[1].binding = 1;
    bindings[1].stride = sizeof(CubeInstance);
    bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;

    std::array<VkVertexInputAttributeDescription, 5> attrs{};
    attrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};                            // position
    attrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, sizeof(f32) * 3};              // normal
    attrs[2] = {2, 1, VK_FORMAT_R32G32B32_SFLOAT, offsetof(CubeInstance, x)};    // instancePos
    attrs[3] = {3, 1, VK_FORMAT_R32_SFLOAT, offsetof(CubeInstance, scale)};      // scale
    attrs[4] = {4, 1, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(CubeInstance, r)}; // color

    unit_pipeline_ =
        PipelineBuilder()
            .set_shaders(uv, uf)
            .set_vertex_input(bindings.data(), static_cast<u32>(bindings.size()), attrs.data(),
                              static_cast<u32>(attrs.size()))
            .set_depth_test(true, true)
            .set_blend(true)
            .set_cull_mode(VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE)
            .set_push_constant(sizeof(f32) * 19, // viewProj(64) + eye(12) = 76B
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
            .set_descriptor_set_layout(shadow_ds_layout_) // set=0: shadow
            .set_color_write_mask(kColorOnly)             // the glow in alpha stays (M211e)
            .build(device_, frame_.scene_pass(), &unit_layout_);
}

void Renderer::create_mesh_pipelines(VkShaderModule mv, VkShaderModule mf) {
    // --- Mesh pipeline (real SCM meshes, GPU skinning, per-instance model matrix + texture) ---
    const MeshVertexInput input = mesh_vertex_input();
    const auto& bindings = input.bindings;
    const auto& attrs = input.attrs;

    // Push constant: mat4 viewProj (64B) + uint boneBase (4B) + uint bonesPerInst (4B) + vec3
    // eye (12B) + uint technique (4B, M211b) + uint pass + float time (8B, M211f) + uint
    // mirrored + float surface (8B, M213b) = 104B
    // Opaque meshes write their glow to alpha (M211e); fading ones blend
    // by their alpha and write colour only; the build overlays that
    // write alpha blend it too, as D3D9 does (M211f); UEF's build cube
    // leaves depth unwritten (M211g). The layouts match.
    // The order marks (CommandFeedback) blend colour with no depth test;
    // the map border's second pass writes its glow alone. OuterCloud is the
    // cube's state but tests strictly less (Depth_Enable_Less_Write_None);
    // Explosion the fade's, testing strictly less (Depth_Enable_Less).
    enum class Blend {
        Opaque,
        Fade,
        Overlay,
        FadeNoDepthWrite,
        Feedback,
        GlowOnly,
        OuterCloud,
        NukeEMP,
        NukeQuantum,
        Phalanx,
        QuantumGate,
        Explosion
    };
    const auto build_mesh = [&](Blend blend, VkPipelineLayout* layout) {
        const bool less = blend == Blend::OuterCloud || blend == Blend::NukeEMP ||
                          blend == Blend::NukeQuantum || blend == Blend::Phalanx ||
                          blend == Blend::QuantumGate || blend == Blend::Explosion;
        const VkBlendFactor src =
            blend == Blend::Phalanx ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA;
        const bool no_depth_write =
            blend == Blend::FadeNoDepthWrite || (less && blend != Blend::Explosion);
        const bool colour_only = blend == Blend::Fade || blend == Blend::FadeNoDepthWrite ||
                                 blend == Blend::OuterCloud || blend == Blend::Feedback ||
                                 blend == Blend::Explosion;
        constexpr VkColorComponentFlags kGlowOnly = VK_COLOR_COMPONENT_A_BIT;
        constexpr VkColorComponentFlags kRedBlueGlow =
            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkColorComponentFlags written = colour_only ? kColorOnly : kColorAndGlow;
        if (blend == Blend::GlowOnly) {
            written = kGlowOnly;
        } else if (blend == Blend::NukeQuantum) {
            written = kRedBlueGlow;
        }
        return PipelineBuilder()
            .set_shaders(mv, mf)
            .set_vertex_input(bindings.data(), static_cast<u32>(bindings.size()), attrs.data(),
                              static_cast<u32>(attrs.size()))
            .set_depth_test(blend != Blend::Feedback, !no_depth_write && blend != Blend::Feedback)
            .set_depth_compare(less ? VK_COMPARE_OP_LESS : VK_COMPARE_OP_LESS_OR_EQUAL)
            .set_blend(blend != Blend::Opaque && blend != Blend::GlowOnly)
            .set_color_blend(src, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
            .set_alpha_blend(src, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
            .set_color_write_mask(written)
            .set_cull_mode(blend == Blend::QuantumGate ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT,
                           VK_FRONT_FACE_COUNTER_CLOCKWISE)
            .set_push_constant(sizeof(f32) * 16 + sizeof(u32) * 2 + sizeof(f32) * 3 +
                                   sizeof(u32) * 2 + sizeof(f32) + sizeof(u32) + sizeof(f32) +
                                   sizeof(u32) * 2,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
            .set_descriptor_set_layout(texture_ds_layout_) // set=0: albedo
            .add_descriptor_set_layout(bone_ds_layout_)    // set=1: bone SSBO
            .add_descriptor_set_layout(texture_ds_layout_) // set=2: specteam
            .add_descriptor_set_layout(texture_ds_layout_) // set=3: normal map
            .add_descriptor_set_layout(shadow_ds_layout_)  // set=4: shadow
            .add_descriptor_set_layout(texture_ds_layout_) // set=5: lookup
            .add_descriptor_set_layout(texture_ds_layout_) // set=6: secondary
            .build(device_, frame_.scene_pass(), layout);
    };
    mesh_pipeline_ = build_mesh(Blend::Opaque, &mesh_layout_);
    mesh_fade_pipeline_ = build_mesh(Blend::Fade, &mesh_fade_layout_);
    mesh_overlay_pipeline_ = build_mesh(Blend::Overlay, &mesh_overlay_layout_);
    mesh_cube_pipeline_ = build_mesh(Blend::FadeNoDepthWrite, &mesh_cube_layout_);
    mesh_feedback_pipeline_ = build_mesh(Blend::Feedback, &mesh_feedback_layout_);
    mesh_glow_pipeline_ = build_mesh(Blend::GlowOnly, &mesh_glow_layout_);
    mesh_outer_cloud_pipeline_ = build_mesh(Blend::OuterCloud, &mesh_outer_cloud_layout_);
    mesh_nuke_emp_pipeline_ = build_mesh(Blend::NukeEMP, &mesh_nuke_emp_layout_);
    mesh_nuke_quantum_pipeline_ = build_mesh(Blend::NukeQuantum, &mesh_nuke_quantum_layout_);
    mesh_phalanx_pipeline_ = build_mesh(Blend::Phalanx, &mesh_phalanx_layout_);
    mesh_quantum_gate_pipeline_ = build_mesh(Blend::QuantumGate, &mesh_quantum_gate_layout_);
    mesh_explosion_pipeline_ = build_mesh(Blend::Explosion, &mesh_explosion_layout_);

    // The shields' (M211k): their own shaders, the mesh's input, push
    // block and sets, and mesh.fx's states. Each depth-tests; only the
    // fill writes depth (and nothing else). Blending RGBA blends the
    // glow in alpha by the colour's factors, as D3D9 does.
    VkShaderModule sv = compile_glsl(device_, shaders::shield_vert(), "shield.vert", true);
    VkShaderModule sf = compile_glsl(device_, shaders::shield_frag(), "shield.frag", false);
    const auto build_shield = [&](ShieldState state, VkPipelineLayout* layout) {
        const bool added = state == ShieldState::AddRGB || state == ShieldState::AddRGBA;
        const VkBlendFactor dst = added ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        VkColorComponentFlags mask = kColorAndGlow;
        if (state == ShieldState::AddRGB) mask = kColorOnly;
        else if (state == ShieldState::Fill) mask = 0;
        return PipelineBuilder()
            .set_shaders(sv, sf)
            .set_vertex_input(bindings.data(), static_cast<u32>(bindings.size()), attrs.data(),
                              static_cast<u32>(attrs.size()))
            .set_depth_test(true,
                            state == ShieldState::Fill || state == ShieldState::BlendDepthWrite)
            .set_blend(state != ShieldState::Fill)
            .set_color_blend(VK_BLEND_FACTOR_SRC_ALPHA, dst)
            .set_alpha_blend(VK_BLEND_FACTOR_SRC_ALPHA, dst)
            .set_color_write_mask(mask)
            .set_cull_mode(state == ShieldState::BlendUnculled ? VK_CULL_MODE_NONE
                                                               : VK_CULL_MODE_BACK_BIT,
                           VK_FRONT_FACE_COUNTER_CLOCKWISE)
            .set_push_constant(sizeof(f32) * 16 + sizeof(u32) * 2 + sizeof(f32) * 3 +
                                   sizeof(u32) * 2 + sizeof(f32) + sizeof(u32) + sizeof(f32) +
                                   sizeof(u32) * 2,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
            .set_descriptor_set_layout(texture_ds_layout_) // set=0: albedo
            .add_descriptor_set_layout(bone_ds_layout_)    // set=1: bone SSBO
            .add_descriptor_set_layout(texture_ds_layout_) // set=2: specular
            .add_descriptor_set_layout(texture_ds_layout_) // set=3: normal map
            .add_descriptor_set_layout(shadow_ds_layout_)  // set=4: light, environment
            .add_descriptor_set_layout(texture_ds_layout_) // set=5: lookup
            .add_descriptor_set_layout(texture_ds_layout_) // set=6: secondary
            .build(device_, frame_.scene_pass(), layout);
    };
    for (u32 i = 0; i < kShieldStates; ++i)
        shield_pipelines_[i] = build_shield(static_cast<ShieldState>(i), &shield_layouts_[i]);
    vkDestroyShaderModule(device_, sv, nullptr);
    vkDestroyShaderModule(device_, sf, nullptr);

    // A cartographic view's meshes (cartographic P6): mesh.fx's
    // cartographic passes' states, the meshes' input and culling. Push:
    // viewProj, the bones' base and count, surfaceElevation, minimum and
    // maximum elevation, technique and pass (92 bytes). Sets: the albedo,
    // the bones, the height ramp.
    VkShaderModule cv =
        compile_glsl(device_, shaders::cartographic_mesh_vert(), "cartographic_mesh.vert", true);
    VkShaderModule cf =
        compile_glsl(device_, shaders::cartographic_mesh_frag(), "cartographic_mesh.frag", false);
    if (cv && cf) {
        for (u32 i = 0; i < kCartographicMeshStates; ++i)
            cartographic_mesh_pipelines_[i] = build_cartographic_mesh_pipeline(
                cv, cf, static_cast<CartographicMeshState>(i), frame_.scene_pass(),
                &cartographic_mesh_layouts_[i]);
    }
    if (cv) vkDestroyShaderModule(device_, cv, nullptr);
    if (cf) vkDestroyShaderModule(device_, cf, nullptr);
}

VkPipeline Renderer::build_cartographic_mesh_pipeline(VkShaderModule cv, VkShaderModule cf,
                                                      CartographicMeshState state,
                                                      VkRenderPass pass, VkPipelineLayout* layout) {
    using S = CartographicMeshState;
    const MeshVertexInput input = mesh_vertex_input();
    const bool blend = state == S::UnitColour || state == S::Shield;
    VkColorComponentFlags mask = kColorOnly;
    if (state == S::UnitGlow) mask = VK_COLOR_COMPONENT_A_BIT;
    else if (state == S::OpaqueAlpha) mask = kColorAndGlow;
    return PipelineBuilder()
        .set_shaders(cv, cf)
        .set_vertex_input(input.bindings.data(), static_cast<u32>(input.bindings.size()),
                          input.attrs.data(), static_cast<u32>(input.attrs.size()))
        .set_depth_test(state != S::UnitGlow, state != S::UnitGlow && state != S::Shield)
        .set_blend(blend)
        .set_color_blend(VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
        .set_color_write_mask(mask)
        .set_cull_mode(VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE)
        .set_push_constant(sizeof(f32) * 16 + sizeof(u32) * 2 + sizeof(f32) * 3 + sizeof(u32) * 2,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
        .set_descriptor_set_layout(texture_ds_layout_) // set=0: albedo
        .add_descriptor_set_layout(bone_ds_layout_)    // set=1: bone SSBO
        .add_descriptor_set_layout(texture_ds_layout_) // set=2: the height ramp
        .build(device_, pass, layout);
}

void Renderer::create_minimap_mesh_pipelines() {
    // The cartographic minimap's meshes (RenderMeshes after Stage 1): the
    // same pipelines, made for the minimap output's pass (8-bit, its own
    // depth), which exists once the cartographic renderer is made
    VkRenderPass pass = cartographic_.output_pass();
    if (!pass) return;
    VkShaderModule cv =
        compile_glsl(device_, shaders::cartographic_mesh_vert(), "cartographic_mesh.vert", true);
    VkShaderModule cf =
        compile_glsl(device_, shaders::cartographic_mesh_frag(), "cartographic_mesh.frag", false);
    if (cv && cf) {
        for (u32 i = 0; i < kCartographicMeshStates; ++i)
            minimap_mesh_pipelines_[i] = build_cartographic_mesh_pipeline(
                cv, cf, static_cast<CartographicMeshState>(i), pass, &minimap_mesh_layouts_[i]);
    }
    if (cv) vkDestroyShaderModule(device_, cv, nullptr);
    if (cf) vkDestroyShaderModule(device_, cf, nullptr);
}

void Renderer::create_decal_pipelines(VkShaderModule dv, VkShaderModule df) {
    // --- The map's decals (M212b): the terrain's vertices, lit as the
    // terrain is, blended over it (TDecals / TDecalsXP: SrcAlpha /
    // InvSrcAlpha, RGB, depth LessEqual unwritten, FA's bias in the shader).
    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = sizeof(TerrainVertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    std::array<VkVertexInputAttributeDescription, 2> attrs{};
    attrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};               // position
    attrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, sizeof(f32) * 3}; // normal

    // Push constant: viewProj (64) + u, v, map/alpha/XP, eye (4 vec4s) = 128B.
    // Every decal technique's pipeline takes these sets and this block.
    const auto decal_builder = [&](VkShaderModule frag, VkShaderModule vert = VK_NULL_HANDLE) {
        PipelineBuilder b;
        b.set_shaders(vert ? vert : dv, frag)
            .set_vertex_input(&binding, 1, attrs.data(), static_cast<u32>(attrs.size()))
            .set_depth_test(true, false)
            .set_cull_mode(VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE)
            .set_push_constant(sizeof(f32) * 32,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
            .set_descriptor_set_layout(terrain_tex_ds_layout_) // set=0: the terrain's
            .add_descriptor_set_layout(shadow_ds_layout_)      // set=1: shadow and light
            .add_descriptor_set_layout(texture_ds_layout_)     // set=2: albedo
            .add_descriptor_set_layout(texture_ds_layout_)     // set=3: specular
            .add_descriptor_set_layout(texture_ds_layout_);    // set=4: the mask
        return b;
    };
    decal_pipeline_ = decal_builder(df)
                          .set_blend(true)
                          .set_color_write_mask(kColorOnly) // the glow in alpha stays (M211e)
                          .build(device_, frame_.scene_pass(), &decal_layout_);
    // The glowing decals (M212d; TDecalsGlow): One/One into alpha alone,
    // the frame's glow. The glow masks (TDecalGlowMask): no blending,
    // colour and glow both written.
    VkShaderModule glow =
        compile_glsl(device_, shaders::decal_glow_frag(), "decal_glow.frag", false);
    VkShaderModule glow_mask =
        compile_glsl(device_, shaders::decal_glow_mask_frag(), "decal_glow_mask.frag", false);
    if (glow)
        decal_glow_pipeline_ = decal_builder(glow)
                                   .set_blend(true)
                                   .set_alpha_blend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE)
                                   .set_color_write_mask(VK_COLOR_COMPONENT_A_BIT)
                                   .build(device_, frame_.scene_pass(), &decal_glow_layout_);
    if (glow_mask)
        decal_glow_mask_pipeline_ =
            decal_builder(glow_mask)
                .set_color_write_mask(kColorAndGlow)
                .build(device_, frame_.scene_pass(), &decal_glow_mask_layout_);
    // The normal decals (M212e; TDecalsNormals): into the normal
    // target's RG, SrcAlpha / InvSrcAlpha.
    VkShaderModule normals =
        compile_glsl(device_, shaders::decal_normal_frag(), "decal_normal.frag", false);
    if (normals)
        decal_normal_pipeline_ =
            decal_builder(normals)
                .set_blend(true)
                .set_color_write_mask(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT)
                .build(device_, frame_.scene_pass(), &decal_normal_layout_);
    // The water's albedo decals (M212g; TDecalsWaterAlbedo): on its
    // surface, SrcAlpha / InvSrcAlpha into RGB.
    VkShaderModule water_vert =
        compile_glsl(device_, shaders::decal_water_vert, "decal_water.vert", true);
    VkShaderModule water_frag =
        compile_glsl(device_, shaders::decal_water_frag, "decal_water.frag", false);
    if (water_vert && water_frag)
        decal_water_pipeline_ = decal_builder(water_frag, water_vert)
                                    .set_blend(true)
                                    .set_color_write_mask(kColorOnly)
                                    .build(device_, frame_.scene_pass(), &decal_water_layout_);
    if (glow) vkDestroyShaderModule(device_, glow, nullptr);
    if (glow_mask) vkDestroyShaderModule(device_, glow_mask, nullptr);
    if (normals) vkDestroyShaderModule(device_, normals, nullptr);
    if (water_vert) vkDestroyShaderModule(device_, water_vert, nullptr);
    if (water_frag) vkDestroyShaderModule(device_, water_frag, nullptr);
}

void Renderer::create_ui_pipeline() {
    // --- UI 2D pipeline (screen-space textured quads, no depth, alpha blend) ---
    auto uiv = compile_glsl(device_, shaders::ui_vert, "ui.vert", true);
    auto uif = compile_glsl(device_, shaders::ui_frag, "ui.frag", false);
    if (uiv && uif) {
        // Only per-instance input (no per-vertex — quad generated from gl_VertexIndex)
        VkVertexInputBindingDescription binding{};
        binding.binding = 0;
        binding.stride = sizeof(UIInstance);
        binding.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;

        std::array<VkVertexInputAttributeDescription, 3> attrs{};
        attrs[0] = {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0};                   // rect (x,y,w,h)
        attrs[1] = {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, sizeof(f32) * 4};     // uvRect
        attrs[2] = {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, sizeof(f32) * 8};     // color

        const auto builder = [&] {
            PipelineBuilder b;
            b.set_shaders(uiv, uif)
                .set_vertex_input(&binding, 1, attrs.data(), static_cast<u32>(attrs.size()))
                .set_depth_test(false, false)
                .set_blend(true)
                .set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE)
                .set_push_constant(sizeof(f32) * 2, VK_SHADER_STAGE_VERTEX_BIT)
                .set_descriptor_set_layout(texture_ds_layout_);
            return b;
        };
        ui_pipeline_ = builder().build(device_, render_pass_, &ui_layout_);
        scene_ui_pipeline_ =
            builder()
                .set_color_write_mask(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT)
                .build(device_, frame_.scene_pass(), &scene_ui_layout_);
    }
    if (uiv) vkDestroyShaderModule(device_, uiv, nullptr);
    if (uif) vkDestroyShaderModule(device_, uif, nullptr);
}


void Renderer::create_frame_targets() {
    u32 w = window_width_;
    u32 h = window_height_;
    frame_.create(device_, allocator_, w, h, depth_format_, depth_image_.view);
    reflection_dirty_ = true;
    reflection_layout_ready_ = false;

    bloom_.create(device_, allocator_, w, h, frame_.scene_color().view, texture_ds_layout_,
                  ui_sampler_);

    water_renderer_.set_frame_images(
        {.refraction = frame_.refraction().view, .reflection = frame_.reflection().view});
    bind_normal_target(); // the terrain reads the new one (M212e)
    // The refracting particles bend the same copy, made again for them.
    particle_renderer_.set_background(frame_.refraction().view);
    spdlog::info("Frame targets created ({}x{})", w, h);
}

void Renderer::destroy_frame_targets() {
    bloom_.destroy();

    frame_.destroy();
}

void Renderer::destroy_decal_buffers() {
    const auto destroy = [&](AllocatedBuffer& b) {
        if (b.buffer) vmaDestroyBuffer(allocator_, b.buffer, b.allocation);
        b = {};
    };
    destroy(decal_indices_);
}

void Renderer::add_command_feedback_blip(FeedbackBlipSpec spec) {
    // Made at the session's game tick, as material.x keeps it (the shader
    // time's whole ticks, already wrapped at 36000).
    feedback_blips_.add(std::move(spec), std::floor(unit_renderer_.shader_time()));
}

void Renderer::inject_feedback_blips(lua_State* L, const std::vector<WorldMeshDraw>& world_meshes) {
    if (feedback_blips_.blips().empty() && world_meshes.empty()) {
        return;
    }
    sim::Vector3 eye;
    view_camera_->eye_position(eye.x, eye.y, eye.z);
    sim::Vector3 forward{view_camera_->focus_x() - eye.x, view_camera_->focus_y() - eye.y,
                         view_camera_->focus_z() - eye.z};
    const f32 length =
        std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
    if (length <= 0.0f) {
        return;
    }
    forward = {forward.x / length, forward.y / length, forward.z / length};
    // A world mesh (`world`, else a blip) takes its SetScale, SetColor and
    // parameters (Moho's MeshInstance), its parameter as its technique reads it
    const auto inject = [&](const FeedbackBlipSpec& spec, f32 created_tick, f32 parameter,
                            f32 lod_cutoff, const WorldMeshDraw* world = nullptr) {
        // MeshName at its UniformScale, else the blueprint's LOD 0 mesh at
        // the blueprint's; the albedo and shader are the blip's either way.
        const GPUMesh* mesh = nullptr;
        f32 scale = spec.uniform_scale;
        if (!spec.mesh_name.empty()) {
            mesh = mesh_cache_.get_file(spec.mesh_name, spec.texture_name, spec.shader_name);
        } else if (!spec.blueprint_id.empty() && L) {
            mesh = spec.texture_name.empty()
                       ? mesh_cache_.get(spec.blueprint_id, L)
                       : mesh_cache_.get_file(mesh_cache_.mesh_file(spec.blueprint_id, L),
                                              spec.texture_name, spec.shader_name);
            scale = mesh_cache_.blueprint_scale(spec.blueprint_id, L);
        }
        if (!mesh) {
            return;
        }
        // Its one LOD, to a metric of 1000; CommandFeedbackVS grows it with
        // the metric so it reads the same size from afar.
        const f32 raw_lod = lod_metric(spec.position, eye, forward, view_camera_->fov());
        const f32 lod = raw_lod * effective_lod_metric_scale();
        if (lod > lod_cutoff) {
            return;
        }
        std::array<f32, 3> axes{scale, scale, scale};
        if (world && world->scale) axes = *world->scale;
        if (is_feedback_technique(mesh->technique)) {
            const f32 grow = feedback_distance_scale(raw_lod);
            for (f32& a : axes) a *= grow;
        }
        MeshInstance inst{};
        const auto model = feedback_model(spec.position, axes);
        std::copy(model.begin(), model.end(), inst.model);
        const u32 color = world ? world->color : 0xFFFFFFFFu;
        inst.a = static_cast<f32>((color >> 24) & 0xFFu) / 255.0f;
        inst.r = static_cast<f32>((color >> 16) & 0xFFu) / 255.0f;
        inst.g = static_cast<f32>((color >> 8) & 0xFFu) / 255.0f;
        inst.b = static_cast<f32>(color & 0xFFu) / 255.0f;
        inst.shader_time = created_tick;
        inst.parameter = world
                             ? world_mesh_parameter(*world, is_feedback_technique(mesh->technique),
                                                    mesh_parameter(mesh->technique) ==
                                                        MeshParameter::FractionHealth)
                             : parameter;
        unit_renderer_.inject_mesh(mesh, inst, &texture_cache_);
    };
    for (const FeedbackBlip& blip : feedback_blips_.blips()) {
        // The lifetime parameter, in ticks (material.y, PARAM_LIFETIME)
        inject(blip.spec, blip.created_tick, blip.spec.duration * 10.0f, kFeedbackLodCutoff);
    }
    for (const WorldMeshDraw& world_mesh : world_meshes) {
        inject(world_mesh.spec, world_mesh.created_tick, world_mesh.lifetime, world_mesh.lod_cutoff,
               &world_mesh);
    }
}

void Renderer::inject_map_border(lua_State* L, const std::vector<std::string>& meshes) {
    if (meshes.empty() || !terrain_ || !height_bounds_) {
        return;
    }
    // Over the heightfield as it is now (UpdateMeshStances, each frame)
    const Box field = height_bounds_->box();
    const f32 offset = terrain_->cartographic().imager_elevation_offset;
    for (const std::string& id : meshes) {
        const GPUMesh* mesh = mesh_cache_.get(id, L);
        if (!mesh) {
            continue;
        }
        MeshInstance inst{};
        const auto model = map_border_model(field, offset, mesh_cache_.mesh_uniform_scale(id, L));
        std::copy(model.begin(), model.end(), inst.model);
        inst.r = inst.g = inst.b = inst.a = 1.0f;
        unit_renderer_.inject_mesh(mesh, inst, &texture_cache_);
    }
}

void Renderer::clear_scene() {
    clear_dispatch();
    uploads_.finish();
    vkDeviceWaitIdle(device_);
    feedback_blips_.clear();         // the old world's order marks
    selection_renderer_.clear_blinky_boxes(); // and its blinking units
    range_blueprints_.clear();       // read again from the next UI state
    minimap_renderer_.begin_frame(); // no minimap (or its clicks) until drawn again
    recon_.clear();                  // a new world: nothing seen of it yet
    playable_rect_.clear();          // nor hidden

    terrain_mesh_.destroy(device_, allocator_);
    unit_renderer_.destroy(device_, allocator_);
    minimap_units_.destroy(device_, allocator_);
    minimap_meshes_gathered_ = false;
    has_active_carto_ = false;
    minimap_record_slot_.reset();
    mesh_cache_.forget_reaches(); // the next map's blueprints
    mesh_cache_.invalidate_textures();
    water_renderer_.clear();
    sky_renderer_.clear();
    cartographic_.clear(texture_cache_);

    if (bone_ds_pool_) {
        vkDestroyDescriptorPool(device_, bone_ds_pool_, nullptr);
        bone_ds_pool_ = VK_NULL_HANDLE;
        for (auto& ds : bone_ds_) ds = VK_NULL_HANDLE;
        for (auto& ds : minimap_bone_ds_) ds = VK_NULL_HANDLE;
    }
    if (terrain_tex_ds_pool_) {
        vkDestroyDescriptorPool(device_, terrain_tex_ds_pool_, nullptr);
        terrain_tex_ds_pool_ = VK_NULL_HANDLE;
        terrain_tex_ds_ = VK_NULL_HANDLE;
    }
    terrain_tex_views_.fill(VK_NULL_HANDLE);
    terrain_upper_view_ = VK_NULL_HANDLE;

    stored_decals_.clear();
    decal_frames_.clear();
    decal_mask_ds_ = VK_NULL_HANDLE;
    // build_scene makes them again for the next map: a game started from
    // another leaked the last one's otherwise.
    destroy_decal_buffers();
    // Textures made for this map, cached by name: the next map's would
    // otherwise be this one's. The minimap lets go of its first, so a reload
    // that fails before the next map is built draws no minimap rather than a
    // destroyed texture.
    minimap_renderer_.forget_terrain();
    if (caches_initialized_) {
        for (const char* key : {"__terrain_blend0", "__terrain_blend1", "__terrain_normal_maps",
                                "__osc_minimap_terrain", "__water_map", "__water_fresnel"})
            texture_cache_.evict(key);
    }
    // The waves' particles point into the wave system's blueprints (M213c):
    // the particles go first.
    particle_system_.clear();
    wave_system_.clear();
    runtime_decals_.clear();
    emitter_bp_cache_.clear();
    terrain_ = nullptr;
    terrain_source_ = nullptr;
    terrain_snapshot_.reset();
    height_bounds_.reset();
    shadow_camera_valid_ = false;
    beam_bp_cache_.clear();
    // The trails' segments point into their blueprint cache (M214b).
    trail_renderer_.clear();
    trail_bp_cache_.clear();
    strategic_icon_renderer_.forget_blueprints(); // likewise the icons' (M215c)
    strategic_icon_renderer_.set_team_color_mode(false);
    strategic_icon_renderer_.set_team_palette({});
    economy_overlay_renderer_.forget_params();
    economy_overlay_renderer_.set_enabled(false);

    terrain_map_width_ = 0;
    terrain_map_height_ = 0;
    frame_events_.clear();
    prepared_views_.clear();
    frame_prepared_ = false;
    ui_collected_this_frame_ = false;
    main_world_view_resources_ = true;
    last_prewarmed_effect_serial_ = 0;
    fog_circles_serial_ = 0;
    fog_circles_army_ = -2;
    vision_renderer_.set_off();
    minimap_vision_.set_off();
    destroy_terrain_strata_ubo();
    camera_.set_ground(nullptr, false, 0.0f);
    cameras_.for_each_other([](Camera& camera) { camera.set_ground(nullptr, false, 0.0f); });
    ground_.reset();
    camera_view_ = sim::FrameView{}; // the old world's entities are gone
}

void Renderer::create_terrain_strata_ubo(const std::vector<map::StratumInfo>& strata,
                                         u32 normal_tile_w, u32 normal_tile_h) {
    destroy_terrain_strata_ubo();
    // A stratum's texture repeats every `size` world units (FA's tile is the
    // map's size over it). An unset or zero size stands at 1.
    TerrainStrataData d{};
    const auto size = [](f32 v) { return v > 0.0f ? v : 1.0f; };
    for (size_t i = 0; i < 10; ++i) {
        const bool have = i < strata.size();
        d.albedo_size[i] = size(have ? strata[i].albedo_scale : 1.0f);
        if (i < 9) d.normal_size[i] = size(have ? strata[i].normal_scale : 1.0f);
    }
    // normalSize8.yz: a normal-map tile's size, in texels a world unit each
    // (M212e).
    d.normal_size[9] = static_cast<f32>(std::max(1u, normal_tile_w));
    d.normal_size[10] = static_cast<f32>(std::max(1u, normal_tile_h));

    VkBufferCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = sizeof(d);
    ci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    VmaAllocationCreateInfo alloc_ci{};
    alloc_ci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    VK_CHECK(vmaCreateBuffer(allocator_, &ci, &alloc_ci, &terrain_strata_ubo_.buffer,
                             &terrain_strata_ubo_.allocation, &info));
    std::memcpy(info.pMappedData, &d, sizeof(d));
    vmaFlushAllocation(allocator_, terrain_strata_ubo_.allocation, 0, VK_WHOLE_SIZE);
}

void Renderer::destroy_terrain_strata_ubo() {
    if (terrain_strata_ubo_.buffer) {
        vmaDestroyBuffer(allocator_, terrain_strata_ubo_.buffer, terrain_strata_ubo_.allocation);
        terrain_strata_ubo_ = {};
    }
}

void Renderer::build_scene(const map::Terrain* terrain, blueprints::BlueprintStore* store,
                           const std::vector<std::string>& preload,
                           vfs::VirtualFileSystem* vfs, lua_State* L) {
    vfs_ = vfs;
    // The effects' blueprints, as registered: the store's tables are in `L`.
    emitter_bp_cache_.set_blueprints(store);
    beam_bp_cache_.set_blueprints(store);
    trail_bp_cache_.set_blueprints(store);
    terrain_source_ = terrain;
    terrain_snapshot_ = terrain ? std::make_unique<map::Terrain>(*terrain) : nullptr;
    terrain_ = terrain_snapshot_.get();
    terrain = terrain_; // every render subsystem uses owned heights
    if (!terrain) {
        spdlog::warn("No terrain loaded — skipping scene build");
        return;
    }

    // The ground the camera's focus sits on: a copy, as the sim's terrain
    // is replaced on a reload.
    ground_ = terrain->heightmap();
    ground_flattenings_ = terrain->flattenings().size();
    ground_resets_ = terrain->flattenings_resets();
    // The range overlays' volumes span the map's heights, as the minimap's
    // and its fog's do
    set_volume_heights(terrain->heightmap());
    camera_.set_ground(&*ground_, terrain->has_water(), terrain->water_elevation());
    // The light camera fits the terrain in view (M210c).
    height_bounds_ = std::make_unique<HeightBounds>(*ground_);

    terrain_mesh_.build(*terrain, uploads_);
    // The map's light (M210a).
    lighting_ = terrain->lighting();
    terrain_xp_ = terrain->environment().terrain_shader == "TTerrainXP";
    terrain_glow_ = terrain->environment().terrain_shader == "TTerrainGlow";
    terrain_time_.reset();
    upload_lighting();

    unit_renderer_.build(allocator_, uploads_);
    minimap_units_.build(allocator_, uploads_);

    // Initialize mesh cache, texture cache, and preload meshes
    if (vfs && store) {
        if (!caches_initialized_) {
            texture_cache_.init(device_, allocator_, uploads_, texture_ds_layout_, texture_sampler_,
                                vfs, ui_sampler_);
            font_cache_.init(device_, allocator_, uploads_, texture_ds_layout_, ui_sampler_, vfs);
            caches_initialized_ = true;
        }
        // Every scene's, not only the first's: a front end's caches
        // (init_ui_caches) have no mesh cache, and every game launched from
        // one drew its units as cubes. The meshes it has loaded stay while
        // its blueprints do.
        mesh_cache_.init(device_, allocator_, uploads_, vfs, store);
        unit_renderer_.preload_meshes(preload, mesh_cache_, &texture_cache_, L);
        // Their strategic icons, as Moho loads a blueprint's with it (M215c).
        strategic_icon_renderer_.preload(preload, texture_cache_, L);
    }
    // The colour tables that pick each army's row of a lookup (M211c), and
    // an unidentified blip's colour (M215a)
    if (L) {
        sim::GameColors colors = sim::read_game_colors(L);
        recon_.set_unidentified_color(colors.unidentified_color);
        strategic_icon_renderer_.set_team_colors(colors.team_colors);
        minimap_units_.set_game_colors(colors);
        unit_renderer_.set_game_colors(std::move(colors));
    }
    // The cubes and lookups meshes shade with (M211a/b), once the texture
    // cache is up.
    bind_mesh_environment(terrain->environment());

    // Bone SSBO descriptor pool and per-frame sets
    create_bone_descriptors();

    // FA's water: its quad, water map, Fresnel table and textures (M213a),
    // before the terrain, which is tinted under it by the water map.
    water_renderer_.build(*terrain, texture_cache_);
    // The shoreline's wave generators, out of step from the start (M213c)
    wave_system_.load(terrain->waves(), wave_clock_);
    // The map's sky dome (M210b)
    sky_renderer_.build(*terrain, texture_cache_);

    // The map's normal maps (M212e), whose tile size the strata's block holds.
    const TerrainNormalMaps normal_maps = terrain_normal_maps(*terrain);

    // Load terrain stratum textures and create terrain descriptor set
    bind_terrain_strata(*terrain, normal_maps);

    // Binding 20, no longer read: white, so the set is whole
    bind_unused_terrain_slot();

    // The map's normal maps (M212e; binding 21), which the normal pass's
    // basis samples, and the normal target it draws (binding 26).
    bind_terrain_normal_maps(normal_maps);

    // The map's lit decals (M212b) and retail's decal mask (M212c).
    load_map_decals(*terrain);

    // Build minimap terrain texture
    minimap_renderer_.build_terrain_texture(*terrain, texture_cache_);
    // and the cartographic map's lookups, which retail's minimap draws
    cartographic_.build(*terrain, texture_cache_);
    has_active_carto_ = false;
    minimap_record_slot_.reset();

    // Build strategic icon atlas
    strategic_icon_renderer_.build_atlas(texture_cache_);

    // The view's size before the reset: the farthest zoom takes its aspect
    camera_.set_viewport(static_cast<f32>(window_width_), static_cast<f32>(window_height_));
    camera_.init(static_cast<f32>(terrain->map_width()),
                 static_cast<f32>(terrain->map_height()));

    spdlog::info("Scene built");
}

void Renderer::create_bone_descriptors() {
    if (!unit_renderer_.bone_ssbo_buffer(0) || !bone_ds_layout_) return;
    // The world view's units' sets and the minimap's
    VkDescriptorPoolSize pool_size{};
    pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pool_size.descriptorCount = FRAMES_IN_FLIGHT * 2;

    VkDescriptorPoolCreateInfo pool_ci{};
    pool_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_ci.maxSets = FRAMES_IN_FLIGHT * 2;
    pool_ci.poolSizeCount = 1;
    pool_ci.pPoolSizes = &pool_size;
    VK_CHECK(vkCreateDescriptorPool(device_, &pool_ci, nullptr, &bone_ds_pool_));

    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        VkDescriptorSetAllocateInfo alloc_info{};
        alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        alloc_info.descriptorPool = bone_ds_pool_;
        alloc_info.descriptorSetCount = 1;
        alloc_info.pSetLayouts = &bone_ds_layout_;
        VK_CHECK(vkAllocateDescriptorSets(device_, &alloc_info, &bone_ds_[i]));
        write_bone_descriptor(i);
        if (minimap_units_.bone_ssbo_buffer(i)) {
            VK_CHECK(vkAllocateDescriptorSets(device_, &alloc_info, &minimap_bone_ds_[i]));
            write_minimap_bone_descriptor(i);
        }
    }
}

void Renderer::bind_unused_terrain_slot() {
    if (!terrain_tex_ds_) return;
    VkDescriptorImageInfo info{};
    info.sampler = texture_sampler_;
    info.imageView = texture_cache_.fallback_view();
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = terrain_tex_ds_;
    write.dstBinding = 20;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    if (info.imageView) vkc::update_descriptor_sets(device_, 1, &write, 0, nullptr);
}

void Renderer::bind_terrain_normal_maps(const TerrainNormalMaps& normal_maps) {
    if (!terrain_tex_ds_) return;
    const GPUTexture* maps =
        normal_maps.dds.empty()
            ? texture_cache_.upload_rgba("__terrain_normal_maps", normal_maps.rgba.data(),
                                         normal_maps.width, normal_maps.height)
            : texture_cache_.get_raw("__terrain_normal_maps", normal_maps.dds);
    VkDescriptorImageInfo info{};
    info.sampler = water_renderer_.clamp_sampler();
    info.imageView = maps ? maps->image.view : texture_cache_.normal_fallback_view();
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = terrain_tex_ds_;
    write.dstBinding = 21;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkc::update_descriptor_sets(device_, 1, &write, 0, nullptr);
    bind_normal_target();
    spdlog::info("Normal maps: {}x{} in tiles of {}x{}{}", normal_maps.width, normal_maps.height,
                 normal_maps.tile_width, normal_maps.tile_height,
                 normal_maps.dds.empty() ? " (made from the heights)" : "");
}

void Renderer::load_map_decals(const map::Terrain& terrain) {
    if (!terrain.decals().empty() && decal_pipeline_) {
        std::vector<u32> indices;
        for (const map::DecalInfo& d : terrain.decals()) {
            const std::optional<DecalTechnique> technique = decal_technique(d.type);
            if (!technique) continue; // Water Mask and Water Normals: never drawn
            if (d.scale_x == 0.0f || d.scale_y == 0.0f || d.scale_z == 0.0f) continue;
            StoredDecal sd;
            sd.albedo_path = d.texture_path;
            sd.spec_path = d.texture2_path;
            sd.technique = *technique;
            sd.rotation_y = d.rotation_y;
            decal_texture_matrix(d, sd.u, sd.v);
            f32 min_x = 0, min_z = 0, max_x = 0, max_z = 0;
            decal_bounds(d, min_x, min_z, max_x, max_z);
            sd.mid_x = (min_x + max_x) * 0.5f;
            sd.mid_z = (min_z + max_z) * 0.5f;
            sd.ground_y = terrain.get_terrain_height(sd.mid_x, sd.mid_z);
            sd.radius = 0.5f * std::hypot(max_x - min_x, max_z - min_z);
            sd.cut_off_lod = d.cut_off_lod;
            sd.near_cut_off_lod = d.near_cut_off_lod;
            sd.first_index = static_cast<u32>(indices.size());
            terrain_mesh_.collect_indices(min_x, min_z, max_x, max_z, indices);
            sd.index_count = static_cast<u32>(indices.size()) - sd.first_index;
            if (sd.index_count == 0) continue;
            // Loaded with the map, as Moho loads a map's decal textures: the
            // first frame shows them, every frame of an animated one too.
            const auto& albedo_seq = decal_frames(sd.albedo_path);
            sd.animated_albedo = albedo_seq.size() > 1;
            for (const std::string& frame : albedo_seq) (void)texture_cache_.get_blocking(frame);
            if (!sd.spec_path.empty()) {
                const auto& spec_seq = decal_frames(sd.spec_path);
                sd.animated_spec = spec_seq.size() > 1;
                for (const std::string& frame : spec_seq) (void)texture_cache_.get_blocking(frame);
            }
            if (!sd.animated_albedo) {
                if (const GPUTexture* t = texture_cache_.drawable(sd.albedo_path)) {
                    sd.cached_albedo_ds = t->descriptor_set;
                }
            }
            if (!sd.animated_spec) {
                if (sd.spec_path.empty()) {
                    sd.cached_spec_ds = texture_cache_.specteam_fallback_descriptor();
                } else if (const GPUTexture* t = texture_cache_.drawable(sd.spec_path)) {
                    sd.cached_spec_ds = t->descriptor_set;
                }
            }
            sd.cached_tex_epoch = texture_cache_.epoch();
            stored_decals_.push_back(std::move(sd));
        }
        if (!indices.empty())
            decal_indices_ = uploads_.buffer(indices.data(), indices.size() * sizeof(u32),
                                             VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        spdlog::info("Decals: {} lit, over {} of the terrain's indices", stored_decals_.size(),
                     indices.size());
    }
    // Retail's mask, every decal's: the map's and the runtime ones (M212c).
    if (decal_pipeline_) {
        const GPUTexture* mask = texture_cache_.get_blocking("/textures/engine/decalMask.dds");
        decal_mask_ds_ = mask ? mask->descriptor_set : texture_cache_.fallback_descriptor();
    }
}

void Renderer::bind_terrain_strata(const map::Terrain& terrain,
                                   const TerrainNormalMaps& normal_maps) {
    if (!terrain_tex_ds_layout_ || terrain.strata().empty() || !texture_cache_.fallback_view())
        return;
    // Store map dimensions and strata scales
    terrain_map_width_ = static_cast<f32>(terrain.map_width());
    terrain_map_height_ = static_cast<f32>(terrain.map_height());
    auto& strata = terrain.strata();
    // Strata 0-8 blend by the masks; stratum 9 (the upper) lies over
    // them by its own alpha.
    for (size_t i = 0; i < strata.size() && i < 10; i++) {
        spdlog::info("Terrain stratum {}: albedo='{}' ({:.1f}) normal='{}' ({:.1f})", i,
                     strata[i].albedo_path, strata[i].albedo_scale, strata[i].normal_path,
                     strata[i].normal_scale);
    }
    create_terrain_strata_ubo(strata, normal_maps.tile_width, normal_maps.tile_height);

    const TerrainStrataViews strata_views = terrain_strata_views(terrain);
    const auto& views = strata_views.views;
    const bool blend0 = strata_views.blend0;
    const bool blend1 = strata_views.blend1;
    VkImageView zero_view = texture_cache_.zero_fallback_view();

    // Create descriptor pool and set
    std::array<VkDescriptorPoolSize, 2> pool_sizes{};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_sizes[0].descriptorCount = 26;
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    pool_sizes[1].descriptorCount = 1;

    VkDescriptorPoolCreateInfo pool_ci{};
    pool_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_ci.maxSets = 1;
    pool_ci.poolSizeCount = static_cast<u32>(pool_sizes.size());
    pool_ci.pPoolSizes = pool_sizes.data();
    VK_CHECK(vkCreateDescriptorPool(device_, &pool_ci, nullptr, &terrain_tex_ds_pool_));

    VkDescriptorSetAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc_info.descriptorPool = terrain_tex_ds_pool_;
    alloc_info.descriptorSetCount = 1;
    alloc_info.pSetLayouts = &terrain_tex_ds_layout_;
    VK_CHECK(vkAllocateDescriptorSets(device_, &alloc_info, &terrain_tex_ds_));

    // Write all 20 image descriptors
    terrain_tex_views_ = views;
    std::array<VkDescriptorImageInfo, 20> img_infos{};
    std::array<VkWriteDescriptorSet, 20> writes{};
    for (u32 i = 0; i < 20; i++) {
        // terrain.fx's UtilitySamplerA and B: the blend masks clamp
        img_infos[i].sampler = i < 2 ? lookup_sampler_ : texture_sampler_;
        img_infos[i].imageView = views[i];
        img_infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = terrain_tex_ds_;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &img_infos[i];
    }
    vkc::update_descriptor_sets(device_, 20, writes.data(), 0, nullptr);

    // The upper stratum (binding 22); without one, a transparent texel
    // leaves the strata below as they are.
    {
        const GPUTexture* upper = strata.size() > 9 && !strata[9].albedo_path.empty()
                                      ? texture_cache_.get_blocking(strata[9].albedo_path)
                                      : nullptr;
        terrain_upper_view_ = upper ? upper->image.view : zero_view;
        VkDescriptorImageInfo upper_info{};
        upper_info.sampler = texture_sampler_;
        upper_info.imageView = terrain_upper_view_;
        upper_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorBufferInfo strata_info{};
        strata_info.buffer = terrain_strata_ubo_.buffer;
        strata_info.offset = 0;
        strata_info.range = sizeof(TerrainStrataData);

        // Under the water, the map's water ramp by the water map's depth
        // (ApplyWaterColor; M213a); a map without water has neither.
        const bool wet = water_renderer_.has_water();
        VkDescriptorImageInfo ramp_info{};
        ramp_info.sampler = water_renderer_.clamp_sampler();
        ramp_info.imageView = wet ? water_renderer_.ramp_view() : zero_view;
        ramp_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorImageInfo depth_info = ramp_info;
        depth_info.imageView = wet ? water_renderer_.water_map_view() : zero_view;

        std::array<VkWriteDescriptorSet, 4> more{};
        more[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        more[2].dstSet = terrain_tex_ds_;
        more[2].dstBinding = 24;
        more[2].descriptorCount = 1;
        more[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        more[2].pImageInfo = &ramp_info;
        more[3] = more[2];
        more[3].dstBinding = 25;
        more[3].pImageInfo = &depth_info;
        more[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        more[0].dstSet = terrain_tex_ds_;
        more[0].dstBinding = 22;
        more[0].descriptorCount = 1;
        more[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        more[0].pImageInfo = &upper_info;
        more[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        more[1].dstSet = terrain_tex_ds_;
        more[1].dstBinding = kTerrainStrataBinding;
        more[1].descriptorCount = 1;
        more[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        more[1].pBufferInfo = &strata_info;
        vkc::update_descriptor_sets(device_, static_cast<u32>(more.size()), more.data(), 0,
                                    nullptr);
    }

    spdlog::info("Terrain textures: {} strata loaded, blend0={}, blend1={}", strata.size(),
                 blend0 ? "OK" : "fallback", blend1 ? "OK" : "fallback");
}

Renderer::TerrainStrataViews Renderer::terrain_strata_views(const map::Terrain& terrain) {
    TerrainStrataViews out;
    auto& strata = terrain.strata();
    // Collect 20 image views:
    // [blend0, blend1, stratum0..8 albedo, stratum0..8 normal]
    std::array<VkImageView, 20> views{};

    // Blend maps from embedded DDS
    VkImageView white_view = texture_cache_.fallback_view();
    VkImageView zero_view = texture_cache_.zero_fallback_view();
    VkImageView normal_fb_view = texture_cache_.normal_fallback_view();

    // A stratum with no albedo texture must have no influence. FA ignores
    // such strata, and maps rely on it: SCMP_009 stores a copy of blend0
    // as blend1 while strata 5-8 are empty, which painted most of the
    // terrain in the black placeholder. Zero those weight channels.
    auto masked_blend = [&](const std::vector<char>& dds, size_t first_stratum) {
        std::vector<char> copy = dds;
        bool unused[4];
        for (size_t c = 0; c < 4; ++c) {
            const size_t s = first_stratum + c;
            unused[c] = s >= strata.size() || strata[s].albedo_path.empty();
        }
        zero_dds_channels(copy, unused);
        return copy;
    };
    auto* blend0 =
        terrain.blend_dds_0().empty()
            ? nullptr
            : texture_cache_.get_raw("__terrain_blend0", masked_blend(terrain.blend_dds_0(), 1));
    auto* blend1 =
        terrain.blend_dds_1().empty()
            ? nullptr
            : texture_cache_.get_raw("__terrain_blend1", masked_blend(terrain.blend_dds_1(), 5));

    views[0] = blend0 ? blend0->image.view : zero_view; // black = no blending
    views[1] = blend1 ? blend1->image.view : zero_view;

    spdlog::info("Terrain blend maps: blend0={} ({}B), blend1={} ({}B), map={}x{}",
                 blend0 ? "OK" : "NONE", terrain.blend_dds_0().size(), blend1 ? "OK" : "NONE",
                 terrain.blend_dds_1().size(), terrain.map_width(), terrain.map_height());

    // Stratum albedo textures (0-8) at bindings 2-10
    // Empty strata use black (zero) so blend weights don't add white.
    // The set is written once, so the textures must be loaded now: an
    // async get() of a first load returned nothing, and the terrain kept
    // the white fallback all game.
    for (size_t i = 0; i < 9; i++) {
        if (i < strata.size() && !strata[i].albedo_path.empty()) {
            auto* tex = texture_cache_.get_blocking(strata[i].albedo_path);
            views[2 + i] = tex ? tex->image.view : white_view;
        } else {
            views[2 + i] = zero_view; // black = no color contribution
        }
    }

    // Stratum normal map textures (0-8) at bindings 11-19
    for (size_t i = 0; i < 9; i++) {
        if (i < strata.size() && !strata[i].normal_path.empty()) {
            auto* tex = texture_cache_.get_blocking(strata[i].normal_path);
            views[11 + i] = tex ? tex->image.view : normal_fb_view;
        } else {
            views[11 + i] = normal_fb_view;
        }
    }
    out.views = views;
    out.blend0 = blend0 != nullptr;
    out.blend1 = blend1 != nullptr;
    return out;
}

void Renderer::render(const sim::FrameView& view, sim::WorldEvents& events, const BuildGhost* ghost,
                      lua_State* L, ui::UIControlRegistry* ui_registry,
                      const std::unordered_set<sim::EntityId>* selected_ids) {
    prepare_live_and_ui(view, events, ghost, L, ui_registry, selected_ids);
    render_snapshot(view, ghost, L, ui_registry, selected_ids);
}

void Renderer::prepare_live_and_ui(const sim::FrameView& view, sim::WorldEvents& events,
                                   const BuildGhost* ghost, lua_State* L,
                                   ui::UIControlRegistry* ui_registry,
                                   const std::unordered_set<sim::EntityId>* selected_ids) {
    (void)selected_ids;
    PROFILE_ZONE("Render::prepare_live_ui");
    const RenderScriptScope scripts(scripts_suspended_ ? RenderScriptMode::Suspended
                                                       : RenderScriptMode::AllAllowed);
    if (!scripts_suspended_ && terrain_source_ && terrain_snapshot_ &&
        (terrain_source_->flattenings_resets() != terrain_->flattenings_resets() ||
         terrain_source_->flattenings().size() != terrain_->flattenings().size())) {
        terrain_snapshot_->copy_deformations_from(*terrain_source_);
    }

    prepared_views_ = drawn_views();
    split_ = prepared_views_.size() > 1;
    for (const SceneView& v : prepared_views_) {
        v.camera->set_viewport(v.w, v.h);
    }
    camera_view_ = view;
    for (const auto& follow : events.camera_follows) {
        camera_.camera_follow(follow.source, follow.projectile, follow.timeout);
    }
    events.camera_follows.clear();
    camera_game_time_ = view.cur() ? view.time() * 0.1 : 0.0;

    // Apply camera shakes strictly BEFORE OnRenderWorld / build_outlines so world
    // shapes and camera matrices agree on the post-shake view.
    if (!events.shakes.empty()) {
        for (const SceneView& v : prepared_views_) {
            f32 total_intensity = 0;
            for (const auto& ev : events.shakes) {
                f32 dx = v.camera->target_x() - ev.x;
                f32 dz = v.camera->target_z() - ev.z;
                f32 dist = std::sqrt(dx * dx + dz * dz);
                if (dist < ev.radius) {
                    f32 t = 1.0f - dist / ev.radius;
                    total_intensity += ev.min_shake + t * (ev.max_shake - ev.min_shake);
                }
            }
            v.camera->apply_shake(total_intensity);
        }
        events.shakes.clear();
    }

    // Drain remaining render-consumed events (deaths, intel flushes) into our
    // frame-local buffer so Phase B is isolated from WorldHistory::events().
    frame_events_.append_render_from(events);

    // FA's own game interface replaces the C++ HUD placeholders.
    {
        bool world_ui = false;
        main_world_view_resources_ = true;
        if (L) {
            lua_pushstring(L, core::kWorldUiActiveKey);
            lua_rawget(L, LUA_REGISTRYINDEX);
            world_ui = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);

            lua_pushstring(L, "__osc_world_view");
            lua_rawget(L, LUA_REGISTRYINDEX);
            if (const auto* wv = static_cast<const ui::WorldView*>(lua_touserdata(L, -1))) {
                main_world_view_resources_ = wv->resource_rendering();
            }
            lua_pop(L, 1);
        }
        legacy_hud_active_ = legacy_hud_ || !world_ui;

        // The C++ HUD's intel rings; FA's UI draws its range overlays
        overlay_renderer_.set_intel_ring_types(
            legacy_hud_active_ ? kAllIntelRingTypes : std::unordered_set<std::string>{});
    }

    // The frame's step, which UI updates, particles and overlays run on, with or
    // without a UI (an offscreen test has none).
    frame_dt_ = take_frame_dt();
    wave_clock_ += static_cast<f64>(frame_dt_);
    // The order marks, aged by the frame (Moho's UpdateCommandFeedbackBlips)
    feedback_blips_.update(frame_dt_);

    ui_collected_this_frame_ = false;
    if (!scripts_suspended_) {
        world_meshes_ =
            ui_registry ? shown_world_meshes(*ui_registry) : std::vector<WorldMeshDraw>{};
        border_meshes_ = map_border_meshes(L);

        // Pre-warm newly seen effect blueprints while the sim is idle.
        // Gate on snapshot serial so repeated-tick frames skip the scan.
        if (L && view.cur()) {
            const sim::WorldSnapshot& snap = *view.cur();
            if (snap.serial == 0 || snap.serial != last_prewarmed_effect_serial_) {
                last_prewarmed_effect_serial_ = snap.serial;
                snap.for_each_emitter_effect([&](const sim::EffectRecord& fx) {
                    if (fx.blueprint_path.empty()) return;
                    if (fx.type == sim::EffectType::EMITTER_AT_ENTITY ||
                        fx.type == sim::EffectType::EMITTER_AT_BONE ||
                        fx.type == sim::EffectType::ATTACHED_EMITTER) {
                        (void)emitter_bp_cache_.get(fx.blueprint_path, L);
                    }
                });
                snap.for_each_beam_effect([&](const sim::EffectRecord& fx) {
                    if (fx.blueprint_path.empty()) return;
                    if (fx.type == sim::EffectType::BEAM_EMITTER ||
                        fx.type == sim::EffectType::ATTACHED_BEAM ||
                        fx.type == sim::EffectType::BEAM_ENTITY_TO_ENTITY) {
                        (void)beam_bp_cache_.get(fx.blueprint_path, L);
                    }
                });
                snap.for_each_trail_effect([&](const sim::EffectRecord& fx) {
                    if (!fx.blueprint_path.empty()) (void)trail_bp_cache_.get(fx.blueprint_path, L);
                });
            }
        }

        if (ui_registry) {
            PROFILE_ZONE("Render::ui_update");
            const f32 dt = ui_ran_early_ ? frame_dt_ : consume_ui_dt(frame_dt_);
            total_time_ += dt;
            if (!ui_ran_early_ && L) {
                if (dt > 0.0f) ui_dispatch_.update_controls(L, *ui_registry, static_cast<f64>(dt));
                ui_dispatch_.dispatch_events(L, *ui_registry);
            }
            // Finalize async texture uploads (GpuUploads-only; independent of slot fi)
            // so newly decoded UI bitmaps are ready during CPU UI collection.
            texture_cache_.flush_uploads(TextureCache::kFrameUploadBudget);
            update_system_cursor(L);
            ui_renderer_.set_scale(ui_scale_);
            if (L) {
                PROFILE_ZONE("UI::tree");
                ui_renderer_.collect_ui(L, *ui_registry, texture_cache_, font_cache_, ui_width(),
                                        ui_height(), static_cast<f32>(ui_dispatch_.mouse_x()),
                                        static_cast<f32>(ui_dispatch_.mouse_y()));
                scene_views_ = ui_renderer_.scene_views();
                ui_collected_this_frame_ = true;
            }
        }

        // Collect FAF's OnRenderWorld shapes and build-adjacency outlines (which may
        // call live-sim-reading scripts) post-shake for every drawn view into CPU cache.
        for (const SceneView& v : prepared_views_) {
            use_view(v);
            const auto vp = view_camera_->view_proj(view_aspect());
            const Frustum frustum(vp);
            prepare_world_shapes(L, view, frustum, ghost);
        }
        use_view(prepared_views_.front());
    }
    ui_ran_early_ = false;
    frame_prepared_ = true;
}

void Renderer::render_snapshot(const sim::FrameView& view, const BuildGhost* ghost, lua_State* L,
                               ui::UIControlRegistry* ui_registry,
                               const std::unordered_set<sim::EntityId>* selected_ids) {
    if (!frame_prepared_ || prepared_views_.empty()) {
        scripts_suspended_ = false;
        ui_collected_this_frame_ = false;
        return;
    }
    const bool suspended = scripts_suspended_;
    const bool ui_collected = ui_collected_this_frame_;
    frame_prepared_ = false;
    scripts_suspended_ = false;
    ui_collected_this_frame_ = false;

    const RenderScriptScope scripts(suspended ? RenderScriptMode::Suspended
                                              : RenderScriptMode::SnapshotOnly);

    PROFILE_ZONE("Render::frame");
    sync_dynamic_visual_resources();
    // Select current frame's sync objects
    u32 fi = frame_index_;
    const u32 other = (fi + 1) % FRAMES_IN_FLIGHT;

    // This slot's last GPU work done, and a swapchain image (or the frame
    // is skipped: don't reset the fence, there's no submission)
    u32 image_index = 0;
    {
        PROFILE_ZONE("Render::gpu_wait");
        const auto wait_start = std::chrono::steady_clock::now();
        bool ready = !device_lost_;
        // In split view, wait on the other frame slot BEFORE acquiring a new
        // swapchain image so a timeout never leaves an acquired image unpresented.
        if (ready && (split_ || split_last_frame_)) {
            const VkResult other_res =
                vkWaitForFences(device_, 1, &render_fence_[other], VK_TRUE, 100'000'000);
            if (other_res == VK_ERROR_DEVICE_LOST) note_device_lost("split-view fence wait");
            ready = (other_res == VK_SUCCESS);
        }
        if (ready) {
            ready = begin_frame_slot(fi, image_index);
        }
        last_gpu_wait_ms_ =
            std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - wait_start)
                .count();
        if (!ready) {
            return;
        }
    }
    split_last_frame_ = split_;

    vkResetFences(device_, 1, &render_fence_[fi]);

    // Publish this frame's index to every sub-renderer BEFORE any of them
    // writes its per-frame buffers: fence[fi] was just waited on, so only
    // slot fi is free. (Setting it after the updates made them write into
    // the other slot while the GPU could still be reading it, and the draws
    // then showed data one frame old.)
    set_frame_slot(fi);
    minimap_renderer_.begin_frame();

    // Finalize any async texture loads that completed since Phase A
    texture_cache_.flush_uploads(TextureCache::kFrameUploadBudget);

    // View-projection matrix (computed early for frustum culling)
    use_view(prepared_views_.front());
    auto vp = view_camera_->view_proj(view_aspect());
    Frustum frustum(vp);

    cartographic_view_.reset(); // until a minimap view draws it
    minimap_zoom_ratio_ = 1.0f;
    minimap_views_.clear();
    minimap_record_slot_.reset();
    // Temporarily expose Phase A's collection flag to update_frame_scene.
    ui_collected_this_frame_ = ui_collected;
    update_frame_scene(fi, vp, frustum, view, frame_events_, ghost, L, ui_registry, selected_ids);
    ui_collected_this_frame_ = false;

    if (record_dispatch_) clear_dispatch();
    // Record command buffer
    begin_commands(fi);
    gpu_queries_.begin(cmd_, fi, frame_sequence_ + 1);
    mesh_draws_.fill(0); // this frame's, for tests (M211k)
    cartographic_mesh_draws_.fill(0);

    // Shared single 1024x1024 fog-of-war mask recorded ONCE per dirty slot
    // before any cartographic minimap, cartographic main view, or scene pass.
    if (fog_on_) {
        vision_renderer_.record_mask(cmd_, fi);
        minimap_vision_.use_shared_mask(vision_renderer_, fi);
    }

    // The movies' new frames and newly discovered strategic icon atlas tiles
    // (barriers / offscreen blit passes, before any scene render pass)
    movie_textures_.record(cmd_);
    strategic_icon_renderer_.record_atlas_updates(cmd_);
    record_terrain_sync(cmd_);
    // The cartographic frame the minimap's quad samples (its own passes),
    // its range rings and fog drawn into it — skipped on clean frames where
    // the active double-buffered minimap slot is reused.
    if (cartographic_view_ && minimap_record_slot_) {
        const u32 slot = *minimap_record_slot_;
        cartographic_.record(
            cmd_, slot, *cartographic_view_,
            [&](VkCommandBuffer cmd, const f32* view_proj, const VkRect2D& area) {
                draw_minimap_overlays(cmd, view_proj, area, fi);
            },
            [&](VkCommandBuffer cmd, const f32* view_proj) {
                draw_minimap_meshes(cmd, fi, view_proj);
            });
        active_carto_slot_ = slot;
        has_active_carto_ = true;
        active_carto_key_ = std::move(pending_carto_key_);
        ++minimap_renders_recorded_;
    }

    const f32 ticks = static_cast<f32>(view.time());
    record_view(fi, vp, frustum, ticks, false);
    capture_view_dispatch(0);
    std::vector<ScreenLayers> layers{{view_area_, overlay_renderer_.drawn()}};

    // Each view draws through its own camera (CUIWorldView::GetCamera)
    if (split_) {
        use_view(prepared_views_[1]);
        const auto vp2 = view_camera_->view_proj(view_aspect());
        const Frustum frustum2(vp2);
        set_frame_slot(other);
        update_view_units(other, frustum2, view, ghost, L, selected_ids);
        update_view_effects(other, vp2, frustum2, view, frame_events_, ghost, L, selected_ids,
                            false);
        strategic_icon_renderer_.record_atlas_updates(cmd_);
        if (fog_on_) {
            vision_renderer_.record_mask(cmd_, other);
            minimap_vision_.use_shared_mask(vision_renderer_, other);
        }
        record_view(other, vp2, frustum2, ticks, true);
        capture_view_dispatch(1);
        layers.push_back({view_area_, overlay_renderer_.drawn()});
        set_frame_slot(fi);
        use_view(prepared_views_.front());
    }

    // ==================== COMPOSITE + BLOOM ====================
    // Scene always renders offscreen. End scene pass, optionally run
    // bloom bright extract + blur, then composite scene (+bloom) onto swapchain.
    const bool scene_capturing = record_scene_capture(cmd_);

    const bool do_bloom = bloom_enabled_ && bloom_.ready();
    gpu_queries_.mark(cmd_, GpuFrameQueries::Pass::Bloom);
    if (do_bloom) {
        bloom_.record(cmd_, kBloomGlowCopyScale, lighting_.bloom, kBloomBlurKernelScale,
                      kBloomBlurCount);
    }

    // Begin swapchain render pass for composite + UI
    gpu_queries_.mark(cmd_, GpuFrameQueries::Pass::Composite);
    begin_swapchain_pass(fi, image_index);

    // Composite fullscreen triangle — blend scene (+bloom, optional FXAA) onto swapchain
    bloom_.composite(cmd_, do_bloom, video_options_.fxaa);

    record_screen_layers(layers);

    vkCmdEndRenderPass(cmd_);
    gpu_queries_.end(cmd_, fi); // the frame's, not a capture's readback
    const bool capturing = record_capture(cmd_, image_index);
    submit_and_present(fi, image_index, true, capturing, scene_capturing);
}

void Renderer::record_view(u32 fi, const std::array<f32, 16>& vp, const Frustum& frustum, f32 ticks,
                           bool after_another) {
    // A cartographic view's frame, through its camera, in its rect: its
    // range rings (at its zoom) and the fog (reading the shared 2D mask).
    if (cartographic_main_) {
        cartographic_main_ = cartographic_.record_main_frame(
            cmd_, fi, window_width_, window_height_, view_area_, vp.data(),
            [&](VkCommandBuffer cmd, const f32* view_proj, const VkRect2D& area) {
                main_frame_ranges_.render(cmd, area, view_proj, fi);
                minimap_vision_.render(cmd, area, view_proj, fi);
                frame_boundary_.render(cmd, area, view_proj);
            });
    }

    // Cartographic main view never reads shadows, terrain normals, reflection,
    // or lit terrain decals — skip all four dead passes completely.
    if (!cartographic_main_) {
        // ==================== SHADOW PASS ====================
        gpu_queries_.mark(cmd_, GpuFrameQueries::Pass::Shadow);
        record_shadow_pass(fi, vp);

        // ==================== NORMALS ====================
        collect_frame_decals(frustum, ticks);
        gpu_queries_.mark(cmd_, GpuFrameQueries::Pass::Normals);
        record_normal_pass(fi, vp);

        // ==================== REFLECTION ====================
        gpu_queries_.mark(cmd_, GpuFrameQueries::Pass::Reflection);
        record_reflection_pass(fi, vp, frustum);
    } else {
        shadow_camera_valid_ = false;
    }

    // ==================== MAIN PASS ====================
    PROFILE_ZONE("Render::main_pass");
    gpu_queries_.mark(cmd_, GpuFrameQueries::Pass::Main);
    if (after_another) {
        keep_scene_drawn();
    }
    record_main_pass(fi, vp, after_another);
    vkCmdEndRenderPass(cmd_);
    gpu_queries_.mark(cmd_, GpuFrameQueries::Pass::Other);
}

void Renderer::keep_scene_drawn() {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = frame_.scene_color().image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &barrier);
}

std::vector<SceneView> Renderer::drawn_views() const {
    const SceneView whole{
        const_cast<Camera*>(&camera_),    0.0f, 0.0f, static_cast<f32>(window_width_),
        static_cast<f32>(window_height_), true};
    std::vector<SceneView> views =
        placed_views(scene_views_, ui_scale_, whole.w, whole.h, FRAMES_IN_FLIGHT);
    if (views.size() < 2) {
        return {whole};
    }
    return views;
}

SceneView Renderer::view_of(const Camera* camera) const {
    const std::vector<SceneView> views = drawn_views();
    for (const SceneView& v : views) {
        if (v.camera == camera) {
            return v;
        }
    }
    SceneView whole = views.front();
    whole.x = 0.0f;
    whole.y = 0.0f;
    whole.w = static_cast<f32>(window_width_);
    whole.h = static_cast<f32>(window_height_);
    return whole;
}

std::vector<SceneView> Renderer::ui_views() const {
    std::vector<SceneView> views = drawn_views();
    for (SceneView& v : views) {
        v = in_points(v, ui_scale_);
    }
    return views;
}

SceneView Renderer::ui_view_at(f32 x, f32 y) const {
    return view_under(ui_views(), x, y);
}

SceneView Renderer::ui_view_of(const Camera* camera) const {
    return in_points(view_of(camera), ui_scale_);
}

void Renderer::use_view(const SceneView& v) {
    view_camera_ = v.camera;
    view_world_view_ = v.world_view;
    view_area_.offset = {static_cast<i32>(v.x), static_cast<i32>(v.y)};
    view_area_.extent = {static_cast<u32>(v.w), static_cast<u32>(v.h)};
    view_resources_ = v.resources;
    // A cartographic view (its camera ortho) draws the map's frame in place
    // of the world, the strategic icons on at every zoom
    cartographic_main_ = view_camera_->ortho() && cartographic_.ready();
    strategic_icon_renderer_.set_forced(cartographic_main_);
}

std::array<u32, 2> Renderer::view_points() const {
    return core::ui_extent(view_area_.extent.width, view_area_.extent.height, ui_scale_);
}

f32 Renderer::view_aspect() const {
    return view_area_.extent.height > 0 ? static_cast<f32>(view_area_.extent.width) /
                                              static_cast<f32>(view_area_.extent.height)
                                        : 1.0f;
}

void Renderer::set_frame_slot(u32 fi) {
    unit_renderer_.set_frame_index(fi);
    ui_renderer_.set_frame_index(fi);
    overlay_renderer_.set_frame_index(fi);
    minimap_renderer_.set_frame_index(fi);
    strategic_icon_renderer_.set_frame_index(fi);
    economy_overlay_renderer_.set_frame_index(fi);
    hud_renderer_.set_frame_index(fi);
    selection_info_renderer_.set_frame_index(fi);
    profile_overlay_.set_frame_index(fi);
}

Camera& Renderer::add_camera(const std::string& name) {
    bool created = false;
    Camera& camera = cameras_.add(name, created);
    if (created) {
        camera.set_entity_lookup([this](sim::EntityId id, CameraEntityPose& out) {
            const sim::EntityRecord* e = camera_view_.find(id);
            if (!e) {
                return false;
            }
            const sim::Vector3 p = camera_view_.position(*e);
            const sim::Quaternion q = camera_view_.orientation(*e);
            out.pos = {p.x, p.y, p.z};
            out.orient = {q.x, q.y, q.z, q.w};
            return true;
        });
    }
    if (&camera != &camera_) {
        // A view's camera starts afresh, as CameraImpl's constructor resets it
        camera.set_viewport(1.0f, 1.0f);
        camera.copy_options(camera_);
        if (terrain_ && ground_) {
            camera.set_ground(&*ground_, terrain_->has_water(), terrain_->water_elevation());
            camera.init(static_cast<f32>(terrain_->map_width()),
                        static_cast<f32>(terrain_->map_height()));
        }
        const auto& rect = camera_.playable_rect();
        camera.set_playable_rect(rect[0], rect[1], rect[2], rect[3]);
        camera.reset();
    }
    return camera;
}

void Renderer::record_cartographic_main(u32 fi, const std::array<f32, 16>& vp) {
    // Stage 1 over the scene, cleared black as Moho clears the head for it:
    // the map less its contour lines, no glow
    cartographic_.record_main_edge(cmd_, fi, view_area_);
    // RenderMeshes: the meshes in their cartographic techniques
    draw_cartographic_meshes(cmd_, fi, vp);
    // RenderParticles: RenderEffects(camera, renderWaterSurface 0,
    // suppressTLight 1), which draws the light particles alone (no beams,
    // no trails)
    particle_renderer_.render(cmd_, view_area_, vp.data(), false, fi, true);
    // RenUI's selection, then the world view's own drawing: the order lines,
    // the resource, strategic (on at every zoom) and projectile icons, FAF's
    // world drawing
    selection_renderer_.render(cmd_, view_area_, vp.data(), fi);
    command_graph_renderer_.render(cmd_, view_area_, vp.data(), fi);
    record_view_drawing(cmd_, fi, vp);
}

void Renderer::record_terrain_sync(VkCommandBuffer cmd) {
    if (!terrain_ || !ground_ || !height_bounds_) {
        return;
    }
    const map::Heightmap& now = terrain_->heightmap();
    const auto sync = [&](i32 x0, i32 z0, i32 x1, i32 z1) {
        ground_->copy_rect(now, x0, z0, x1, z1);
        height_bounds_->update(*ground_, static_cast<u32>(std::max(x0 - 1, 0)),
                               static_cast<u32>(std::max(z0 - 1, 0)), static_cast<u32>(x1),
                               static_cast<u32>(z1));
        terrain_mesh_.record_update(cmd, *ground_, x0, z0, x1, z1);
    };
    const std::vector<map::Flattening>& done = terrain_->flattenings();
    if (terrain_->flattenings_resets() != ground_resets_ || done.size() < ground_flattenings_) {
        *ground_ = now;
        sync(0, 0, static_cast<i32>(now.grid_width()), static_cast<i32>(now.grid_height()));
    } else {
        for (size_t i = ground_flattenings_; i < done.size(); ++i) {
            sync(done[i].x0, done[i].z0, done[i].x1, done[i].z1);
        }
    }
    ground_flattenings_ = done.size();
    ground_resets_ = terrain_->flattenings_resets();
}

void Renderer::record_normal_pass(u32 fi, const std::array<f32, 16>& vp) {
    if (!frame_.terrain_normal_framebuffer() || !terrain_normal_pipeline_ || !terrain_tex_ds_ ||
        !shadow_ds_[fi] || terrain_mesh_.index_count() == 0)
        return;
    PROFILE_ZONE("Render::normals");
    std::array<VkClearValue, 2> cleared{};
    cleared[0].color = {{0.5f, 0.5f, 0.5f, 0.5f}}; // no terrain: zero normals
    cleared[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = frame_.scene_pass();
    begin.framebuffer = frame_.terrain_normal_framebuffer();
    begin.renderArea = view_area_;
    begin.clearValueCount = static_cast<u32>(cleared.size());
    begin.pClearValues = cleared.data();
    vkCmdBeginRenderPass(cmd_, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkc::set_area(cmd_, view_area_);
    // The low fidelity terrain draws no normals (its DrawTerrainNormal is
    // empty, M212h): the pass only clears the target then, which keeps it
    // readable for what samples it (a fidelity 0 decal's light).
    if (fidelity() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, terrain_normal_pipeline_);
        struct TerrainPC {
            f32 viewProj[16];
            f32 mapWidth;
            f32 mapHeight;
            f32 _pad0, _pad1;
            f32 eyeX, eyeY, eyeZ;
        } tpc{};
        static_assert(sizeof(TerrainPC) == 92, "matches terrain_vert's push block");
        std::memcpy(tpc.viewProj, vp.data(), sizeof(f32) * 16);
        tpc.mapWidth = terrain_map_width_;
        tpc.mapHeight = terrain_map_height_;
        view_camera_->eye_position(tpc.eyeX, tpc.eyeY, tpc.eyeZ);
        vkc::push_constants(cmd_, terrain_normal_layout_,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                            sizeof(tpc), &tpc);
        const std::array<VkDescriptorSet, 2> sets = {terrain_tex_ds_, shadow_ds_[fi]};
        vkc::bind_descriptor_sets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, terrain_normal_layout_, 0,
                                  static_cast<u32>(sets.size()), sets.data(), 0, nullptr);
        VkBuffer vertices = terrain_mesh_.vertex_buffer();
        const VkDeviceSize no_offset = 0;
        vkCmdBindVertexBuffers(cmd_, 0, 1, &vertices, &no_offset);
        vkCmdBindIndexBuffer(cmd_, terrain_mesh_.index_buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkc::draw_indexed(cmd_, terrain_mesh_.index_count(), 1, 0, 0, 0);

        // The normal decals (OverDrawDecals: TDecalsNormals, ...Alpha).
        record_decals(cmd_, fi, DecalTechnique::Normals, decal_normal_pipeline_, vp);
    }
    vkCmdEndRenderPass(cmd_);
    ++normal_passes_recorded_;
}

void Renderer::record_reflection_pass(u32 fi, const std::array<f32, 16>& vp,
                                      const Frustum& frustum) {
    // Moho's RenderReflections (M213b): the units, mirrored in the water's
    // plane, into a target of their own cleared to transparent black, which
    // the water's surface reads. The scene's pass and pipelines draw it; the
    // scene clears the depth it shares again. The pass's incoming dependency
    // (colour output) also waits for the last frame's water to have sampled
    // the target: a source stage takes in the stages before it, and a write
    // after a read needs no more than that.
    // Only the high fidelity water reads it (M213d).
    if (!water_renderer_.has_water() || !frame_.reflection_framebuffer() || fidelity() < 2) return;

    const bool strategic = strategic_icon_renderer_.is_strategic_zoom();
    const bool has_reflected =
        !strategic && !unit_renderer_.stage_groups(MeshStage::Reflection).empty();
    const f32 water_y = water_renderer_.water_elevation();
    const bool water_in_frustum =
        terrain_map_width_ <= 0.0f || terrain_map_height_ <= 0.0f ||
        frustum.is_box_visible({0.0f, water_y, 0.0f},
                               {terrain_map_width_, water_y, terrain_map_height_});
    if (!has_reflected || !water_in_frustum) {
        if (!reflection_layout_ready_ || reflection_dirty_) {
            VkImage img = frame_.reflection().image;
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageMemoryBarrier to_clear{};
            to_clear.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            to_clear.oldLayout = reflection_layout_ready_ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                          : VK_IMAGE_LAYOUT_UNDEFINED;
            to_clear.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            to_clear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_clear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_clear.image = img;
            to_clear.subresourceRange = range;
            to_clear.srcAccessMask = 0; // WAR after last frame's fragment read
            to_clear.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd_,
                                 reflection_layout_ready_ ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                          : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &to_clear);
            const VkClearColorValue clear_zero = {{0.0f, 0.0f, 0.0f, 0.0f}};
            vkCmdClearColorImage(cmd_, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_zero, 1,
                                 &range);
            VkImageMemoryBarrier to_read{};
            to_read.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_read.image = img;
            to_read.subresourceRange = range;
            to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                 1, &to_read);
            reflection_layout_ready_ = true;
            reflection_dirty_ = false;
        }
        return;
    }

    PROFILE_ZONE("Render::reflection");
    std::array<VkClearValue, 2> cleared{};
    cleared[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo mirror{};
    mirror.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    mirror.renderPass = frame_.scene_pass();
    mirror.framebuffer = frame_.reflection_framebuffer();
    mirror.renderArea = view_area_;
    mirror.clearValueCount = static_cast<u32>(cleared.size());
    mirror.pClearValues = cleared.data();
    vkCmdBeginRenderPass(cmd_, &mirror, VK_SUBPASS_CONTENTS_INLINE);
    vkc::set_area(cmd_, view_area_);
    draw_meshes(cmd_, fi, mirrored_view_proj(vp, water_y), MeshPass::Reflection);
    vkCmdEndRenderPass(cmd_);
    reflection_layout_ready_ = true;
    reflection_dirty_ = true;
    ++reflection_passes_recorded_;
}

// --- UI-only rendering (loading screen) ---

Renderer::VramUsage Renderer::vram_usage() const {
    VramUsage usage;
    if (!allocator_) return usage;
    const VkPhysicalDeviceMemoryProperties* props = nullptr;
    vmaGetMemoryProperties(allocator_, &props);
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
    vmaGetHeapBudgets(allocator_, budgets.data());
    for (u32 h = 0; props && h < props->memoryHeapCount; ++h) {
        if ((props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) continue;
        usage.allocated_bytes += budgets[h].statistics.allocationBytes;
        usage.used_bytes += budgets[h].usage;
        usage.budget_bytes += budgets[h].budget;
    }
    return usage;
}

static void clear_group_dispatch(const UnitRenderer& units) {
    for (const auto& group : units.mesh_groups()) group.dump_dispatch.clear();
}

void Renderer::clear_dispatch() {
    dump_views_.clear();
    clear_group_dispatch(unit_renderer_);
    clear_group_dispatch(minimap_units_);
}

void Renderer::set_record_dispatch(bool record) {
    record_dispatch_ = record;
    const bool keep_drawn = offscreen_ || record_dispatch_ || profile_overlay_hidden_;
    beam_renderer_.set_record_drawn(keep_drawn);
    trail_renderer_.set_record_drawn(keep_drawn);
    if (!record) clear_dispatch();
}

void Renderer::set_profile_overlay_hidden(bool hidden) {
    profile_overlay_hidden_ = hidden;
    profile_overlay_.set_hidden(hidden);
    gpu_queries_.set_counting_statistics(hidden);
    // --render-bench hides the profile overlay and reads beam/trail drawn counts
    // (never particle_system_.drawn()), while enabling pipelineStatistics queries.
    particle_system_.set_record_drawn(hidden ? false : offscreen_);
    const bool keep_drawn = offscreen_ || record_dispatch_ || profile_overlay_hidden_;
    beam_renderer_.set_record_drawn(keep_drawn);
    trail_renderer_.set_record_drawn(keep_drawn);
}

void Renderer::capture_view_dispatch(u32 view) {
    if (!record_dispatch_) return;
    // The next view replaces the groups; capture while their buffer slot still agrees.
    std::ostringstream dump;
    unit_renderer_.dump(dump);
    std::istringstream input(dump.str());
    std::string captured;
    for (std::string line; std::getline(input, line);)
        captured += fmt::format("{} | view={}\n", line, view);
    dump_views_.push_back(std::move(captured));
}

void Renderer::dump_frame(std::ostream& out) const {
    auto quad_line = [](const UIInstance& q) {
        return fmt::format("{:.3f} {:.3f} {:.3f} {:.3f} | {:.4f} {:.4f} {:.4f} {:.4f} | "
                           "{:.3f} {:.3f} {:.3f} {:.3f}",
                           q.rect[0], q.rect[1], q.rect[2], q.rect[3], q.uv[0], q.uv[1],
                           q.uv[2], q.uv[3], q.color[0], q.color[1], q.color[2], q.color[3]);
    };
    auto section = [&](const char* name, std::vector<std::string> lines) {
        std::sort(lines.begin(), lines.end());
        out << "[" << name << "] " << lines.size() << '\n';
        for (const auto& l : lines) out << l << '\n';
    };
    auto quads = [&](const std::vector<UIInstance>& qs) {
        std::vector<std::string> lines;
        lines.reserve(qs.size());
        for (const auto& q : qs) lines.push_back(quad_line(q));
        return lines;
    };
    auto ui_quads = [&](const std::vector<UIQuad>& qs) {
        std::vector<std::string> lines;
        lines.reserve(qs.size());
        for (const auto& q : qs) lines.push_back(quad_line(q.inst));
        return lines;
    };

    out << "[units]\n";
    if (record_dispatch_) {
        for (const auto& view : dump_views_) out << view;
    } else unit_renderer_.dump(out);
    if (minimap_meshes_gathered_) {
        out << "[minimap-units]\n";
        std::ostringstream dump;
        minimap_units_.dump(dump);
        std::istringstream input(dump.str());
        for (std::string line; std::getline(input, line);) out << line << " | view=minimap\n";
    }
    section("overlay", quads(overlay_renderer_.quads()));
    {
        // Each icon with its texture, in draw order: the order is Moho's
        // (ground, air, high-priority, selected; a badge over its icon), and
        // the entities' own, so as steady as any sorted section (M215c).
        const auto& qs = strategic_icon_renderer_.quads();
        const auto& textures = strategic_icon_renderer_.quad_textures();
        out << "[icons] " << qs.size() << '\n';
        for (size_t i = 0; i < qs.size(); ++i)
            out << (i < textures.size() ? textures[i] : std::string("?")) << " | "
                << quad_line(qs[i]) << '\n';
    }
    {
        std::vector<std::string> icons;
        for (const ProjectileIcon& p : strategic_icon_renderer_.projectile_icons()) {
            icons.push_back(fmt::format("{} | {:.1f} {:.1f} {:.1f} {:.1f} | {:.4f}", p.path, p.x,
                                        p.y, p.w, p.h, p.glow));
        }
        section("projectile-icons", std::move(icons));
    }
    section("minimap-window", ui_quads(painted_minimap_));
    section("cartographic",
            cartographic_view_
                ? std::vector<std::string>{fmt::format(
                      "{}x{} | {:.3f} {:.3f} {:.3f} {:.3f}", cartographic_view_->width,
                      cartographic_view_->height, cartographic_view_->x0, cartographic_view_->z0,
                      cartographic_view_->x1, cartographic_view_->z1)}
                : std::vector<std::string>{});
    section("minimap-hud", ui_quads(minimap_renderer_.quads()));
    section("hud", quads(hud_renderer_.quads()));
    section("selection-info", quads(selection_info_renderer_.quads()));
    {
        std::vector<std::string> beams;
        for (const auto& b : beam_renderer_.drawn())
            beams.push_back(fmt::format(
                "{} {} | {:.3f} {:.3f} {:.3f} -> {:.3f} {:.3f} {:.3f} | {:.4f} | {:.3f} {:.3f} "
                "{:.3f} "
                "{:.3f} -> {:.3f} {:.3f} {:.3f} {:.3f} | {} | {:.4f} {:.4f} {:.4f}",
                b.effect_id, b.blueprint, b.start.x, b.start.y, b.start.z, b.end.x, b.end.y,
                b.end.z, b.thickness, b.start_color[0], b.start_color[1], b.start_color[2],
                b.start_color[3], b.end_color[0], b.end_color[1], b.end_color[2], b.end_color[3],
                b.blendmode, b.u_offset, b.v_start, b.v_end));
        section("beams", std::move(beams));
    }
    {
        std::vector<std::string> trails;
        for (const auto& t : trail_renderer_.drawn())
            trails.push_back(fmt::format(
                "{} {} | {:.3f} {:.3f} {:.3f} -> {:.3f} {:.3f} {:.3f} | t {:.4f} {:.4f} | u {:.4f} "
                "{:.4f} | {:.4f} | {} | {}",
                t.effect_id, t.blueprint, t.start.x, t.start.y, t.start.z, t.end.x, t.end.y,
                t.end.z, t.t_start, t.t_end, t.u_start, t.u_end, t.size, t.blendmode,
                t.under_water ? "under" : "over"));
        section("trails", std::move(trails));
    }
    std::vector<std::string> emitters;
    for (const auto& e : particle_system_.emitters()) {
        emitters.push_back(fmt::format("{} {} | {:.4f} {:.4f} {:.4f} | clock {:.0f} missed {} {}",
                                       e.effect_id, e.blueprint, e.position.x, e.position.y,
                                       e.position.z, e.clock, e.missed,
                                       e.seen ? "seen" : "unseen"));
    }
    section("emitters", std::move(emitters));
}

const char* Renderer::mesh_pipeline_role(VkPipeline pipeline) const {
    if (pipeline == mesh_pipeline_) return "mesh";
    if (pipeline == mesh_fade_pipeline_) return "fade";
    if (pipeline == mesh_overlay_pipeline_) return "overlay";
    if (pipeline == mesh_cube_pipeline_) return "cube";
    if (pipeline == mesh_outer_cloud_pipeline_) return "outer_cloud";
    if (pipeline == mesh_nuke_emp_pipeline_) {
        return "nuke_emp";
    }
    if (pipeline == mesh_nuke_quantum_pipeline_) {
        return "nuke_quantum";
    }
    if (pipeline == mesh_phalanx_pipeline_) {
        return "phalanx";
    }
    if (pipeline == mesh_quantum_gate_pipeline_) {
        return "quantum_gate";
    }
    if (pipeline == mesh_explosion_pipeline_) {
        return "explosion";
    }
    if (pipeline == mesh_feedback_pipeline_) return "feedback";
    if (pipeline == mesh_glow_pipeline_) return "glow";
    static constexpr std::array<const char*, 6> shields = {
        "shield:Blend",   "shield:BlendUnculled", "shield:AddRGB",
        "shield:AddRGBA", "shield:Fill",          "shield:BlendDepthWrite"};
    for (size_t i = 0; i < shield_pipelines_.size(); ++i)
        if (pipeline == shield_pipelines_[i]) return shields[i];
    return "unknown";
}

void Renderer::draw_meshes(VkCommandBuffer cmd, u32 fi, const std::array<f32, 16>& vp,
                           MeshPass stage) {
    if (!mesh_pipeline_) return;
    const auto& stage_indices = unit_renderer_.stage_groups(stage);
    if (stage_indices.empty()) return;
    // At strategic zoom the icons stand in for the meshes; all but the map's
    // border, whose one LOD shows to 100000 (map-border_*_mesh.bp), which only
    // lives in BeforeWater.
    const bool strategic = strategic_icon_renderer_.is_strategic_zoom();
    if (strategic && (stage != MeshPass::BeforeWater || !unit_renderer_.has_map_imager())) return;

    const bool mirrored = stage == MeshPass::Reflection;
    const f32 surface = water_renderer_.water_elevation();

    // Push viewProj as first 64 bytes (bone offsets per-group below)
    struct MeshPushConstants {
        f32 viewProj[16];
        u32 boneBase;
        u32 bonesPerInst;
        f32 eyeX, eyeY, eyeZ;
        u32 technique; // MeshTechnique (M211b)
        u32 pass;      // a build technique's pass (M211f)
        f32 time;      // FA's time (M211f)
        u32 mirrored;  // drawn into the water's reflection (M213b)
        f32 surface;   // the water's elevation (M213b)
        u32 lane;      // mesh.fx's lane by graphics fidelity (M211m)
        u32 shadow_mode; // 0 none, 1 one tap, 2 five (M211m)
    } mesh_pc{};
    static_assert(sizeof(MeshPushConstants) == 112, "matches mesh_vert/frag's push block");
    std::memcpy(mesh_pc.viewProj, vp.data(), sizeof(f32) * 16);
    view_camera_->eye_position(mesh_pc.eyeX, mesh_pc.eyeY, mesh_pc.eyeZ);
    // (The reflection is seen from the eye mirrored in the water: mesh_frag
    // takes FA's view direction from viewProj, which is mirrored.)
    mesh_pc.mirrored = mirrored ? 1u : 0u;
    mesh_pc.surface = surface;
    mesh_pc.time = unit_renderer_.shader_time();

    VkDescriptorSet fallback_ds = texture_cache_.fallback_descriptor();
    VkDescriptorSet specteam_fallback = texture_cache_.specteam_fallback_descriptor();
    VkDescriptorSet normal_fallback = texture_cache_.normal_fallback_descriptor();

    // Bind frame-invariant sets once: bone SSBO at set=1 and shadow at set=4.
    if (bone_ds_[fi]) {
        vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 1, 1,
                                  &bone_ds_[fi], 0, nullptr);
    }
    if (shadow_ds_[fi]) {
        vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 4, 1,
                                  &shadow_ds_[fi], 0, nullptr);
    }

    VkDescriptorSet bound_s0 = VK_NULL_HANDLE;
    VkDescriptorSet bound_s2 = VK_NULL_HANDLE;
    VkDescriptorSet bound_s3 = VK_NULL_HANDLE;
    VkDescriptorSet bound_s5 = VK_NULL_HANDLE;
    VkDescriptorSet bound_s6 = VK_NULL_HANDLE;
    VkPipeline bound = VK_NULL_HANDLE;
    u32 draw_order = 0;
    const auto& all_groups = unit_renderer_.mesh_groups();
    for (u32 idx : stage_indices) {
        const MeshDrawGroup& group = all_groups[idx];
        const MeshTechnique technique = drawn_technique(group);
        if (strategic && technique != MeshTechnique::MapImager) continue;

        // Elide redundant descriptor set binds and coalesce adjacent {2,3} / {5,6} pairs.
        VkDescriptorSet albedo_ds = group.texture_ds ? group.texture_ds : fallback_ds;
        if (albedo_ds && albedo_ds != bound_s0) {
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 0, 1,
                                      &albedo_ds, 0, nullptr);
            bound_s0 = albedo_ds;
        }
        VkDescriptorSet spec_ds = group.specteam_ds ? group.specteam_ds : specteam_fallback;
        VkDescriptorSet norm_ds = group.normal_ds ? group.normal_ds : normal_fallback;
        const bool bind_s2 = spec_ds && spec_ds != bound_s2;
        const bool bind_s3 = norm_ds && norm_ds != bound_s3;
        if (bind_s2 && bind_s3) {
            const std::array<VkDescriptorSet, 2> s23 = {spec_ds, norm_ds};
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 2, 2,
                                      s23.data(), 0, nullptr);
            bound_s2 = spec_ds;
            bound_s3 = norm_ds;
        } else if (bind_s2) {
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 2, 1,
                                      &spec_ds, 0, nullptr);
            bound_s2 = spec_ds;
        } else if (bind_s3) {
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 3, 1,
                                      &norm_ds, 0, nullptr);
            bound_s3 = norm_ds;
        }
        VkDescriptorSet lookup_ds = group.lookup_ds ? group.lookup_ds : specteam_fallback;
        VkDescriptorSet secondary_ds = group.secondary_ds ? group.secondary_ds : specteam_fallback;
        const bool bind_s5 = lookup_ds && lookup_ds != bound_s5;
        const bool bind_s6 = secondary_ds && secondary_ds != bound_s6;
        if (bind_s5 && bind_s6) {
            const std::array<VkDescriptorSet, 2> s56 = {lookup_ds, secondary_ds};
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 5, 2,
                                      s56.data(), 0, nullptr);
            bound_s5 = lookup_ds;
            bound_s6 = secondary_ds;
        } else if (bind_s5) {
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 5, 1,
                                      &lookup_ds, 0, nullptr);
            bound_s5 = lookup_ds;
        } else if (bind_s6) {
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_layout_, 6, 1,
                                      &secondary_ds, 0, nullptr);
            bound_s6 = secondary_ds;
        }

        VkBuffer vbufs[] = {group.mesh->vertex_buf.buffer, unit_renderer_.mesh_instance_buffer()};
        VkDeviceSize buf_offsets[] = {0, static_cast<VkDeviceSize>(group.instance_offset) *
                                             sizeof(MeshInstance)};
        vkCmdBindVertexBuffers(cmd, 0, 2, vbufs, buf_offsets);
        vkCmdBindIndexBuffer(cmd, group.mesh->index_buf.buffer, 0, VK_INDEX_TYPE_UINT32);

        // The technique's passes, one after the other, as FA draws a
        // batch's (M211f). Fading and build groups come last, with the
        // pipelines that blend them (the layouts are compatible: the
        // sets bound stay bound). A build technique's base pass blends
        // colour only (Aeon's at alpha 1: opaque); UEF's and Cybran's
        // overlays blend alpha too, Aeon's colour only.
        std::array<VkPipeline, 2> passes = {group.fading ? mesh_fade_pipeline_ : mesh_pipeline_,
                                            VK_NULL_HANDLE};
        if (technique == MeshTechnique::UEFBuild || technique == MeshTechnique::CybranBuild)
            passes[1] = mesh_overlay_pipeline_;
        // (At Low, Aeon's build is one blended pass, M211n.)
        else if (technique == MeshTechnique::AeonBuild && fidelity() > 0)
            passes[1] = mesh_fade_pipeline_;
        // The build effects' (M211g): AlphaFade blends colour and alpha,
        // UEF's cube colour only and writes no depth, as OuterCloud does.
        else if (technique == MeshTechnique::AlphaFade) passes[0] = mesh_overlay_pipeline_;
        else if (technique == MeshTechnique::UEFBuildCube) passes[0] = mesh_cube_pipeline_;
        else if (technique == MeshTechnique::OuterCloud) passes[0] = mesh_outer_cloud_pipeline_;
        else if (is_feedback_technique(technique)) passes[0] = mesh_feedback_pipeline_;
        // The shields' (M211k), by mesh.fx's states; Cybran's draws twice,
        // the second time pushed out along its normal.
        else if (is_shield_technique(technique)) {
            const ShieldPasses shield = shield_passes(technique);
            passes[0] = shield_pipelines_[static_cast<u32>(shield.state)];
            // (At Low, Cybran's is one pass, M211n.)
            if (shield.count > 1 && fidelity() > 0) passes[1] = passes[0];
        }
        // A personal shield's (M211l): the unit as its base technique, then
        // the electric shell, blended, its depth written (mesh.fx's P1
        // leaves the depth state at D3D's default).
        else if (is_personal_shield_technique(technique))
            passes[1] = shield_pipelines_[static_cast<u32>(ShieldState::BlendDepthWrite)];
        else if (technique == MeshTechnique::UnitPlace) {
            passes[0] = mesh_overlay_pipeline_;
        }
        // The map's border: lit colour, then its glow alone.
        else if (technique == MeshTechnique::MapImager)
            passes[1] = mesh_glow_pipeline_;
        if (technique == MeshTechnique::NukeEMP) {
            passes[0] = mesh_nuke_emp_pipeline_;
        } else if (technique == MeshTechnique::NukeQuantum) {
            passes[0] = mesh_nuke_quantum_pipeline_;
        } else if (technique == MeshTechnique::PhalanxEffect) {
            passes[0] = mesh_phalanx_pipeline_;
        } else if (technique == MeshTechnique::UEFQuantumGate) {
            passes[0] = mesh_quantum_gate_pipeline_;
        } else if (technique == MeshTechnique::CommandFeedback3) {
            passes[0] = mesh_feedback_pipeline_;
        } else if (technique == MeshTechnique::CommandFeedback4 ||
                   technique == MeshTechnique::GlassAlpha) {
            passes[0] = mesh_cube_pipeline_;
        } else if (technique == MeshTechnique::Explosion) {
            passes[0] = mesh_explosion_pipeline_;
        }
        mesh_pc.boneBase = group.bone_base_offset;
        mesh_pc.bonesPerInst = group.bones_per_instance;
        for (u32 pass = 0; pass < passes.size() && passes[pass]; ++pass) {
            if (passes[pass] != bound) {
                vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, passes[pass]);
                bound = passes[pass];
            }
            // The first pass draws as the base technique (a personal
            // shield's unit), the rest as the technique's own
            MeshTechnique drawn = pass == 0 ? base_technique(technique) : technique;
            // The lane mesh.fx picks by graphics fidelity (M211m). A Seraphim
            // personal shield has no Medium lane: below High it draws its Low
            // one, the unit as LowFiUnitFalloffPS and the shell as
            // PhaseShieldPS.
            int lane = fidelity();
            if (technique == MeshTechnique::SeraphimPersonalShield && lane < 2) {
                lane = 0;
                if (pass == 1) drawn = MeshTechnique::PhaseShield;
            }
            if (technique == MeshTechnique::AeonCZAR && lane < 2) {
                drawn = MeshTechnique::Aeon;
            }
            if (technique == MeshTechnique::GlassAlpha && lane == 2) {
                lane = 1;
            }
            if (technique == MeshTechnique::NormalMappedAlphaNoShadow) {
                drawn = MeshTechnique::NormalMappedAlpha;
            }
            mesh_pc.technique = static_cast<u32>(drawn);
            mesh_pc.pass = pass;
            mesh_pc.lane = static_cast<u32>(lane);
            // Meshes take shadows above shadow fidelity 1, and not on the
            // Low lane: one tap, High's five at 3 with ren_ShadowBlur, or
            // Ultra's 9-tap Gaussian PCF at shadow_Fidelity 4 / >1024 map.
            // With no light camera this frame, none (M210c).
            const int shadows = shadow_fidelity();
            const bool ultra_pcf =
                lane == 2 && video_options_.shadow_blur &&
                (shadows >= 4 || (shadows >= 3 && shadow_map_.size() > kShadowSize));
            mesh_pc.shadow_mode =
                lane == 0 || shadows <= 1 || !shadow_camera_valid_
                    ? 0u
                    : (ultra_pcf
                           ? 3u
                           : (lane == 2 && shadows == 3 && video_options_.shadow_blur ? 2u : 1u));
            vkc::push_constants(cmd, mesh_layout_,
                                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                sizeof(mesh_pc), &mesh_pc);
            vkc::draw_indexed(cmd, group.mesh->index_count, group.instance_count, 0, 0, 0);
            if (record_dispatch_) {
                const char* stage_name = "all";
                switch (stage) {
                case MeshPass::BeforeWater: stage_name = "pre-water"; break;
                case MeshPass::AfterWater: stage_name = "post-water"; break;
                case MeshPass::AfterEffects: stage_name = "post-effect"; break;
                case MeshPass::BeforeWaterAfterEffects: stage_name = "pre-water-post-effect"; break;
                case MeshPass::Reflection: stage_name = "reflection"; break;
                case MeshPass::Count: break;
                }
                group.dump_dispatch.push_back(fmt::format(
                    "technique={} stage={} pass={} pipeline={} drawn={} lane={} shader_id={} "
                    "shadow={} bucket={} order={}",
                    mesh_technique_name(technique), stage_name, mesh_pc.pass,
                    mesh_pipeline_role(passes[pass]), mesh_technique_name(drawn), mesh_pc.lane,
                    mesh_pc.technique, mesh_pc.shadow_mode, group.fading ? "fading" : "opaque",
                    draw_order++));
            }
            if (stage != MeshPass::Reflection && mesh_pc.technique < mesh_draws_.size())
                ++mesh_draws_[mesh_pc.technique];
        }
    }
}

void Renderer::draw_cartographic_meshes(VkCommandBuffer cmd, u32 fi,
                                        const std::array<f32, 16>& vp) {
    // None when strategic zoom replaces the units with icons, as draw_meshes
    if (strategic_icon_renderer_.is_strategic_zoom()) return;
    draw_cartographic_groups(cmd, unit_renderer_, bone_ds_[fi], cartographic_mesh_pipelines_,
                             cartographic_mesh_layouts_[0], vp.data(), cartographic_mesh_draws_);
}

void Renderer::update_minimap_meshes(const sim::FrameView& view, lua_State* L, u32 fi) {
    minimap_meshes_gathered_ = false;
    minimap_lod_metric_ = 0.0f;
    minimap_mesh_draws_.fill(0);
    // FAF's patched game skips RenderMeshes while cam_DefaultMiniLOD is 0
    if (!cartographic_view_ || !minimap_units_.bone_ssbo_buffer(fi) ||
        !minimap_meshes_on(faf_exe_, ui::WorldView::default_mini_lod()))
        return;
    PROFILE_ZONE("Render::minimap_meshes");
    const CartographicRenderer::View& frame = *cartographic_view_;
    minimap_lod_metric_ = renderer::minimap_lod_metric(frame.x1 - frame.x0, minimap_lod_scale_);
    const Frustum frustum(cartographic_.mesh_view_proj(frame));
    minimap_units_.set_frame_index(fi);
    minimap_units_.set_ghost_slots(0);
    minimap_units_.update(view, mesh_cache_, L, &texture_cache_, nullptr, &frustum, true,
                          minimap_lod_metric_);
    if (minimap_bone_ds_[fi] &&
        minimap_bone_ds_generation_[fi] != minimap_units_.bone_ssbo_generation(fi))
        write_minimap_bone_descriptor(fi);
    minimap_meshes_gathered_ = true;
    minimap_fi_ = fi;
}

u32 Renderer::minimap_mesh_instances() const {
    if (!minimap_meshes_gathered_) return 0;
    u32 n = 0;
    for (const MeshDrawGroup& g : minimap_units_.mesh_groups()) n += g.instance_count;
    return n;
}

void Renderer::draw_minimap_meshes(VkCommandBuffer cmd, u32 fi, const f32* view_proj) {
    if (!minimap_meshes_gathered_ || minimap_fi_ != fi) return;
    draw_cartographic_groups(cmd, minimap_units_, minimap_bone_ds_[fi], minimap_mesh_pipelines_,
                             minimap_mesh_layouts_[0], view_proj, minimap_mesh_draws_);
}

void Renderer::draw_cartographic_groups(
    VkCommandBuffer cmd, const UnitRenderer& units, VkDescriptorSet bones,
    const std::array<VkPipeline, kCartographicMeshStates>& pipelines, VkPipelineLayout layout,
    const f32* view_proj, std::array<u32, 7>& draws) {
    VkDescriptorSet ramp = cartographic_.hypsometric_descriptor();
    if (units.mesh_groups().empty() || !pipelines[0] || !ramp || !bones) return;
    struct Push {
        f32 view_proj[16];
        u32 bone_base;
        u32 bones_per_instance;
        f32 surface;
        f32 elev_min;
        f32 elev_max;
        u32 technique;
        u32 pass;
    } push{};
    static_assert(sizeof(Push) == 92, "matches cartographic_mesh_vert/frag's push block");
    std::memcpy(push.view_proj, view_proj, sizeof(push.view_proj));
    // RenderCartographic's surfaceElevation, minimumElevation and
    // maximumElevation: the frame's
    const CartographicParams& params = cartographic_.params();
    push.surface = params.surface;
    push.elev_min = params.elev_min;
    push.elev_max = params.elev_max;
    VkDescriptorSet fallback = texture_cache_.fallback_descriptor();
    if (!fallback) return;
    // All three sets at once: set 0 was the frame's edge pass's, a layout
    // these aren't compatible with, so binding it alone after the others
    // would disturb them. Then each group's albedo at set 0 leaves them be.
    const std::array<VkDescriptorSet, 3> sets = {fallback, bones, ramp};
    vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                              static_cast<u32>(sets.size()), sets.data(), 0, nullptr);
    VkDescriptorSet bound_albedo = fallback;
    VkPipeline bound = VK_NULL_HANDLE;
    u32 draw_order = 0;
    const int lane = std::clamp(fidelity(), 0, 2);
    for (const auto& group : units.mesh_groups()) {
        if (!group.mesh || group.instance_count == 0) continue;
        // A build ghost draws as UnitPlace does, whatever its mesh's shader
        const CartographicTechnique technique =
            group.ghost ? cartographic_technique("UnitPlace", lane)
                        : group.mesh->cartographic[static_cast<size_t>(lane)];
        const CartographicMeshPasses passes = cartographic_mesh_passes(technique);
        static constexpr std::array<const char*, 7> names = {
            "None", "Unit", "Feature", "Feedback", "Place", "Build", "Shield"};
        const char* stage =
            &units == &minimap_units_ ? "cartographic-minimap" : "cartographic-main";
        if (passes.count == 0) {
            if (record_dispatch_)
                group.dump_dispatch.push_back(
                    fmt::format("technique={} stage={} pass=none pipeline=none drawn=None lane={} "
                                "shader_id=none bucket={} order=none",
                                mesh_technique_name(drawn_technique(group)), stage, lane,
                                group.fading ? "fading" : "opaque"));
            continue;
        }
        VkDescriptorSet albedo = group.texture_ds ? group.texture_ds : fallback;
        if (albedo != bound_albedo) {
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &albedo,
                                      0, nullptr);
            bound_albedo = albedo;
        }
        VkBuffer vbufs[] = {group.mesh->vertex_buf.buffer, units.mesh_instance_buffer()};
        VkDeviceSize offsets[] = {0, static_cast<VkDeviceSize>(group.instance_offset) *
                                         sizeof(MeshInstance)};
        vkCmdBindVertexBuffers(cmd, 0, 2, vbufs, offsets);
        vkCmdBindIndexBuffer(cmd, group.mesh->index_buf.buffer, 0, VK_INDEX_TYPE_UINT32);
        push.bone_base = group.bone_base_offset;
        push.bones_per_instance = group.bones_per_instance;
        push.technique = static_cast<u32>(technique);
        for (u32 pass = 0; pass < passes.count; ++pass) {
            VkPipeline pipeline = pipelines[static_cast<u32>(passes.state[pass])];
            if (pipeline != bound) {
                vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                bound = pipeline;
            }
            push.pass = pass;
            vkc::push_constants(cmd, layout,
                                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                sizeof(push), &push);
            vkc::draw_indexed(cmd, group.mesh->index_count, group.instance_count, 0, 0, 0);
            if (record_dispatch_) {
                group.dump_dispatch.push_back(
                    fmt::format("technique={} stage={} pass={} pipeline={} drawn={} lane={} "
                                "shader_id={} bucket={} order={}",
                                mesh_technique_name(drawn_technique(group)), stage, push.pass,
                                cartographic_pipeline_role(pipeline, pipelines),
                                names[static_cast<size_t>(technique)], lane, push.technique,
                                group.fading ? "fading" : "opaque", draw_order++));
            }
            ++draws[static_cast<u32>(technique)];
        }
    }
}

void Renderer::copy_and_continue(VkCommandBuffer cmd, VkRenderPass next) {
    vkCmdEndRenderPass(cmd);
    gpu_queries_.mark(cmd, GpuFrameQueries::Pass::RefractionCopy);
    copy_refraction(cmd);
    gpu_queries_.mark(cmd, GpuFrameQueries::Pass::Main);
    VkRenderPassBeginInfo again{};
    again.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    again.renderPass = next;
    again.framebuffer = frame_.scene_framebuffer();
    again.renderArea = view_area_;
    vkCmdBeginRenderPass(cmd, &again, VK_SUBPASS_CONTENTS_INLINE);
}

void Renderer::copy_refraction(VkCommandBuffer cmd) {
    // The frame, drawn, to be read; the copy's previous contents (read by
    // the last frame's water) discarded.
    VkImageMemoryBarrier to_src{};
    to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    to_src.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.image = frame_.scene_color().image;
    to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);
    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.srcAccessMask = 0;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = frame_.refraction().image;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &to_dst);

    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {window_width_, window_height_, 1};
    vkCmdCopyImage(cmd, frame_.scene_color().image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   frame_.refraction().image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // The copy for the water to read; the frame back to be drawn on.
    std::array<VkImageMemoryBarrier, 2> after{};
    after[0] = to_dst;
    after[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    after[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    after[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    after[1] = to_dst;
    after[1].image = frame_.scene_color().image;
    after[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    after[1].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    after[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    // And the first pass's depth, which the second goes on testing.
    VkMemoryBarrier depth{};
    depth.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    depth.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    depth.dstAccessMask =
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(
        cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        0, 1, &depth, 0, nullptr, static_cast<u32>(after.size()), after.data());
}

void Renderer::render_ui_only(lua_State* L, ui::UIControlRegistry* ui_registry) {
    // (debug removed)
    minimap_renderer_.begin_frame(); // no world, so no minimap this frame
    u32 fi = frame_index_ % FRAMES_IN_FLIGHT;
    u32 image_index = 0;
    if (!begin_frame_slot(fi, image_index)) return;
    vkResetFences(device_, 1, &render_fence_[fi]);

    // Set frame index on UI renderer for correct double-buffering
    ui_renderer_.set_frame_index(fi);

    // Flush pending texture uploads BEFORE starting the command buffer
    texture_cache_.flush_uploads(TextureCache::kFrameUploadBudget);

    // The frame's step, as render() takes it (fixed for scripted runs and
    // captures).
    frame_dt_ = take_frame_dt();

    // The UI, before the command buffer: its frame callbacks (the movies
    // play on there), its events, then its quads, with the movies' new
    // frames staged for the copy below.
    if (ui_registry && L) {
        if (!ui_ran_early_) {
            const f32 ui_dt = consume_ui_dt(frame_dt_);
            if (ui_dt > 0.0f)
                ui_dispatch_.update_controls(L, *ui_registry, static_cast<f64>(ui_dt));
            ui_dispatch_.dispatch_events(L, *ui_registry);
        }
        ui_ran_early_ = false;
        movie_textures_.prepare(*ui_registry, fi);
        update_system_cursor(L);
        ui_renderer_.set_scale(ui_scale_);
        PROFILE_ZONE("UI::tree");
        ui_renderer_.update(L, *ui_registry, texture_cache_, font_cache_, ui_width(), ui_height(),
                            static_cast<f32>(ui_dispatch_.mouse_x()),
                            static_cast<f32>(ui_dispatch_.mouse_y()));
    }

    // Begin command buffer
    begin_commands(fi);

    // The movies' new frames (before the render pass).
    movie_textures_.record(cmd_);

    // Begin swapchain render pass (NOT frame_.scene_pass())
    begin_swapchain_pass(fi, image_index);

    if (ui_registry && L && ui_pipeline_ && ui_renderer_.quad_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        ui_renderer_.render(cmd_, ui_layout_, window_width_, window_height_);
    }

    vkCmdEndRenderPass(cmd_);
    const bool capturing = record_capture(cmd_, image_index);
    submit_and_present(fi, image_index, false, capturing, false);
}

void Renderer::prepare_world_shapes(lua_State* L, const sim::FrameView& frame,
                                    const Frustum& frustum, const BuildGhost* ghost) {
    // Runs strictly in Phase A while live sim is idle.
    if (!RenderScriptScope::live_sim_scripts_allowed()) return;

    // The world's size of one of the UI's points at a spot: the LOD metric
    // (the view's width at its depth) over the view's width in points
    sim::Vector3 eye;
    view_camera_->eye_position(eye.x, eye.y, eye.z);
    sim::Vector3 forward{view_camera_->focus_x() - eye.x, view_camera_->focus_y() - eye.y,
                         view_camera_->focus_z() - eye.z};
    const f32 length =
        std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
    if (length > 0.0f) forward = {forward.x / length, forward.y / length, forward.z / length};
    const f32 fov = view_camera_->fov();
    const f32 width = view_points()[0] > 0 ? static_cast<f32>(view_points()[0]) : 1.0f;
    world_shapes_.begin(
        [eye, forward, fov, width](const sim::Vector3& p) {
            return lod_metric(p, eye, forward, fov) / width;
        },
        eye);

    // The sim's debug drawing: both canvases of the latest beat, a pixel wide, as Moho's
    // WRenViewport::Render draws them in every world view (DrawLine, DrawCircle)
    if (const sim::WorldSnapshot* now = frame.cur()) {
        for (const sim::DebugLine& l : now->debug_lines) world_shapes_.hairline(l.a, l.b, l.color);
    }

    // Placing a structure: its pad and the pads of the focus army's structures
    // standing or under way, outlined on the ground, those in view
    // (build_outlines). As Moho's DrawBuildDragAdjacencyHighlights, only those
    // its camera lists in view, and none at or past the depth of the build's
    // mesh's IconFadeInZoom: one out of view lights nothing.
    if (ghost) {
        const f32 fade = strategic_icon_renderer_.fade_in_zoom(ghost->blueprint_id, L);
        std::vector<StructurePad> pads = structure_pads(frame, player_army_);
        std::erase_if(pads, [&](const StructurePad& pad) {
            const f32 cx = (pad.site.x0 + pad.site.x1) * 0.5f;
            const f32 cz = (pad.site.z0 + pad.site.z1) * 0.5f;
            const f32 reach = std::max(pad.site.x1 - pad.site.x0, pad.site.z1 - pad.site.z0);
            return !frustum.is_sphere_visible(cx, pad.y, cz, reach) ||
                   lod_metric({pad.x, pad.y, pad.z}, eye, forward, fov) >= fade;
        });
        for (const PadOutline& o : build_outlines(pads, *ghost, adjacency_bonus_)) {
            const f32 cx = (o.site.x0 + o.site.x1) * 0.5f;
            const f32 cz = (o.site.z0 + o.site.z1) * 0.5f;
            const f32 reach = std::max(o.site.x1 - o.site.x0, o.site.z1 - o.site.z0);
            if (!frustum.is_sphere_visible(cx, o.y, cz, reach)) continue;
            world_shapes_.box({o.site.x0, o.y, o.site.z0}, o.site.x1 - o.site.x0,
                              o.site.z1 - o.site.z0, o.color, 0.0f);
        }
    }

    const ui::WorldView* view = view_world_view_;
    if (!view && L) {
        lua_pushstring(L, "__osc_world_view");
        lua_rawget(L, LUA_REGISTRYINDEX);
        view = static_cast<const ui::WorldView*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
    }
    if (view && view->custom_render() && view->lua_table_ref() >= 0 && L) {
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, view->lua_table_ref());
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "OnRenderWorld");
            lua_gettable(L, -2);
            if (lua_isfunction(L, -1)) {
                lua_pushvalue(L, -2);
                lua_pushnumber(L, static_cast<lua_Number>(frame_dt_));
                lua_pushstring(L, kWorldShapesKey);
                lua_pushlightuserdata(L, &world_shapes_);
                lua_rawset(L, LUA_REGISTRYINDEX);
                if (lua_pcall(L, 2, 0, 0) != 0) {
                    spdlog::warn("OnRenderWorld: {}",
                                 lua_isstring(L, -1) ? lua_tostring(L, -1) : "(error)");
                }
                lua_pushstring(L, kWorldShapesKey);
                lua_pushnil(L);
                lua_rawset(L, LUA_REGISTRYINDEX);
            }
        }
        lua_settop(L, top);
    }

    cached_world_shapes_[view_world_view_] = world_shapes_.quads();
}

void Renderer::upload_world_shapes(u32 fi) {
    // Each a quad of the batch: white (FromSolidColor 0xFFFFFFFF) times its
    // colour, as two triangles
    world_shapes_quads_.clear();
    const auto it = cached_world_shapes_.find(view_world_view_);
    if (it != cached_world_shapes_.end()) {
        const auto& cached_quads = it->second;
        world_shapes_quads_.reserve(cached_quads.size());
        VkDescriptorSet white = texture_cache_.fallback_descriptor();
        for (const ShapeQuad& s : cached_quads) {
            const std::array<f32, 4> c = {static_cast<f32>((s.color >> 16) & 0xFFu) / 255.0f,
                                          static_cast<f32>((s.color >> 8) & 0xFFu) / 255.0f,
                                          static_cast<f32>(s.color & 0xFFu) / 255.0f,
                                          static_cast<f32>((s.color >> 24) & 0xFFu) / 255.0f};
            const auto vertex = [&](size_t i, f32 u, f32 v) {
                const sim::Vector3& p = s.corners[i];
                return WorldQuadBatch::Vertex{{p.x, p.y, p.z}, {u, v}, {c[0], c[1], c[2], c[3]}};
            };
            WorldQuadBatch::Quad q;
            q.ds = white;
            q.v = {vertex(0, 0, 0), vertex(1, 1, 0), vertex(2, 1, 1),
                   vertex(2, 1, 1), vertex(3, 0, 1), vertex(0, 0, 0)};
            world_shapes_quads_.push_back(q);
        }
    }
    world_shapes_batch_.upload(world_shapes_quads_, fi);
}

f32 Renderer::take_frame_dt() {
    if (ui_ran_early_) return early_dt_;
    const f64 now = glfwGetTime();
    f32 dt = (last_frame_time_ > 0.0) ? static_cast<f32>(now - last_frame_time_) : 0.0f;
    last_frame_time_ = now;
    if (fixed_frame_dt_ > 0.0f) dt = fixed_frame_dt_;
    return dt;
}

f32 Renderer::consume_ui_dt(f32 raw_dt) {
    const f32 step = (raw_dt > 0.0f && raw_dt < 1.0f) ? raw_dt : 0.0f;
    const f32 total = std::min(step + ui_dt_accum_, 0.5f);
    ui_dt_accum_ = 0.0f;
    return total;
}

void Renderer::skip_ui_frame() {
    scripts_suspended_ = true;
    ui_ran_early_ = false;
    early_dt_ = take_frame_dt();
    ui_ran_early_ = true;
    if (early_dt_ > 0.0f && early_dt_ < 1.0f) {
        ui_dt_accum_ = std::min(ui_dt_accum_ + early_dt_, 0.5f);
    }
}

void Renderer::run_ui_frame(lua_State* L, ui::UIControlRegistry* ui_registry) {
    scripts_suspended_ = false;
    ui_ran_early_ = false;
    early_dt_ = take_frame_dt();
    ui_ran_early_ = true;
    const f32 ui_dt = consume_ui_dt(early_dt_);
    if (!ui_registry || !L) return;
    if (ui_dt > 0.0f) ui_dispatch_.update_controls(L, *ui_registry, static_cast<f64>(ui_dt));
    ui_dispatch_.dispatch_events(L, *ui_registry);
}

void Renderer::update_frame_scene(u32 fi, const std::array<f32, 16>& vp, const Frustum& frustum,
                                  const sim::FrameView& view, sim::WorldEvents& events,
                                  const BuildGhost* ghost, lua_State* L,
                                  ui::UIControlRegistry* ui_registry,
                                  const std::unordered_set<sim::EntityId>* selected_ids) {
    frame_ui_registry_ = ui_registry;
    // What the player's army sees this tick (everything, with the fog off)
    recon_.set_focus_army(fog_enabled_ ? player_army_ : -1);
    strategic_icon_renderer_.set_focus_army(player_army_);
    recon_.update(view, events.intel_flushes);
    events.intel_flushes.clear();
    // A playable rect the scripts synced since: what's outside it now hides
    playable_rect_.apply(view);
    // And outside it the world is blacked out (ren_PlayableBoundary, in a
    // game, a playable rect smaller than the map)
    if (playable_boundary_ && terrain_ && view.cur()) {
        const auto w = static_cast<f32>(terrain_->map_width());
        const auto h = static_cast<f32>(terrain_->map_height());
        boundary_renderer_.update(w, h, playable_rect_.rect());
        frame_boundary_.update(w, h, playable_rect_.rect());
    } else {
        boundary_renderer_.set_off();
        frame_boundary_.set_off();
    }

    update_view_units(fi, frustum, view, ghost, L, selected_ids);

    // Post-fence UI upload: prepare movie staging buffers for slot `fi`, paint
    // deferred minimap views (preparing cartographic targets post-fence), and
    // upload UI instances into slot `fi`.
    if (ui_registry && !ui_collected_this_frame_) ui_renderer_.reuse_frame();
    if (ui_registry && ui_collected_this_frame_) {
        PROFILE_ZONE("Render::ui_upload");
        // FA's minimap WorldView shows the minimap, drawn with the UI.
        WorldViewPainter minimap_painter;
        if (!legacy_hud_active_) {
            painted_minimap_.clear();
            minimap_painter = [&](const ui::WorldView& wv, const ui::ControlRect& r,
                                  std::vector<UIQuad>& out) {
                PROFILE_ZONE("UI::minimap");
                const size_t first = out.size();
                std::optional<PlayableRect> resources;
                if (wv.resource_rendering() && terrain_) {
                    resources = playable_rect_.rect().value_or(
                        PlayableRect{0, 0, static_cast<i32>(terrain_->map_width()),
                                     static_cast<i32>(terrain_->map_height())});
                }
                // A cartographic view (retail's minimap sets it) draws the
                // cartographic frame, at the view's whole pixels; one view a
                // frame, the others the terrain texture.
                ui::ControlRect at = r;
                VkDescriptorSet cartographic = VK_NULL_HANDLE;
                std::optional<MinimapWorld> world;
                if (wv.is_cartographic() && !cartographic_view_ && terrain_) {
                    auto m = cartographic_minimap(
                        r.x, r.y, r.w, r.h, static_cast<f32>(terrain_->map_width()),
                        static_cast<f32>(terrain_->map_height()), ui_scale_);
                    if (m) {
                        world = minimap_world(wv, m->rect);
                        m->frame.x0 = world->x0;
                        m->frame.z0 = world->z0;
                        m->frame.x1 = world->x1;
                        m->frame.z1 = world->z1;
                        MinimapCacheKey key = make_minimap_cache_key(view, m->frame, wv.lod_scale(),
                                                                     ghost, selected_ids);
                        const bool can_reuse =
                            has_active_carto_ && !record_dispatch_ && !texture_cache_.loading() &&
                            key.snapshot_serial != 0 && key == active_carto_key_ &&
                            cartographic_.width(active_carto_slot_) == m->frame.width &&
                            cartographic_.height(active_carto_slot_) == m->frame.height &&
                            cartographic_.ui_descriptor(active_carto_slot_) != VK_NULL_HANDLE;
                        if (can_reuse) {
                            // Keep the idle alternate ping-pong slot sized to match after
                            // creation or resize (zero GPU hazard: only active_carto_slot_ can
                            // be in flight from the prior frame) without re-rendering it.
                            const u32 alt_slot = 1u - active_carto_slot_;
                            if (cartographic_.width(alt_slot) != m->frame.width ||
                                cartographic_.height(alt_slot) != m->frame.height) {
                                (void)cartographic_.prepare(alt_slot, m->frame.width,
                                                            m->frame.height);
                            }
                            at = {m->rect.x, m->rect.y, m->rect.w, m->rect.h};
                            cartographic = cartographic_.ui_descriptor(active_carto_slot_);
                            cartographic_view_ = m->frame;
                            minimap_lod_scale_ = wv.lod_scale();
                        } else {
                            // Write into the alternate ping-pong slot so any prior frame in flight
                            // still sampling active_carto_slot_ has zero read/write hazard.
                            const u32 write_slot =
                                has_active_carto_ ? (1u - active_carto_slot_) : 0u;
                            if (cartographic_.prepare(write_slot, m->frame.width,
                                                      m->frame.height)) {
                                at = {m->rect.x, m->rect.y, m->rect.w, m->rect.h};
                                cartographic = cartographic_.ui_descriptor(write_slot);
                                cartographic_view_ = m->frame;
                                minimap_lod_scale_ = wv.lod_scale();
                                minimap_record_slot_ = write_slot;
                                pending_carto_key_ = std::move(key);
                            }
                        }
                    }
                }
                if (!world && terrain_) {
                    world = minimap_world(wv, {at.x, at.y, at.w, at.h});
                }
                std::optional<MapArea> map;
                if (world) {
                    map = map_area(at.x, at.y, at.w, at.h, *world,
                                   static_cast<f32>(terrain_->map_width()),
                                   static_cast<f32>(terrain_->map_height()));
                }
                minimap_renderer_.paint(view, camera_, texture_cache_, at.x, at.y, at.w, at.h,
                                        window_width_, window_height_, selected_ids, L, out,
                                        resources, cartographic, map);
                painted_minimap_.insert(painted_minimap_.end(),
                                        out.begin() + static_cast<std::ptrdiff_t>(first), out.end());
            };
        }
        movie_textures_.prepare(*ui_registry, fi);
        ui_renderer_.finish_and_upload(*ui_registry, minimap_painter);
    }

    // The fog of war, from the focus army's vision circles (Moho's VisionDB),
    // drawn over the world and on the minimap
    update_fog(view, fi);

    // Effects are made at the player's graphics fidelity (graphics_Fidelity).
    beam_renderer_.set_fidelity(fidelity());
    trail_renderer_.set_fidelity(fidelity());
    particle_system_.set_fidelity(fidelity());
    update_view_effects(fi, vp, frustum, view, events, ghost, L, selected_ids, true);
    if (!cartographic_view_) {
        minimap_meshes_gathered_ = false;
        minimap_lod_metric_ = 0.0f;
        minimap_mesh_draws_.fill(0);
    } else if (minimap_record_slot_) {
        update_minimap_meshes(view, L, fi);
    }


    // The terrain's Time (M212f): set when the terrain would re-tessellate,
    // so TTerrainGlow's lava stands still under a still camera, as in FA.
    if (view.cur()) {
        const u64 decals = static_cast<u64>(runtime_decals_.decal_draws().size()) |
                           (static_cast<u64>(runtime_decals_.splat_count()) << 32);
        terrain_time_.update(camera_.view(), decals, static_cast<f32>(view.time()));
    }

    // Update minimap (terrain bg, units' icons, camera frustum box)
    if (legacy_hud_active_) {
        minimap_renderer_.update(view, camera_, texture_cache_, selected_ids, ui_width(),
                                 ui_height(), L);
    }

    if (legacy_hud_active_) {
        // Update economy HUD
        hud_renderer_.update(view, player_army_, font_cache_, texture_cache_, ui_width(),
                             ui_height());

        // Update selection info panel
        selection_info_renderer_.update(view, selected_ids, font_cache_, texture_cache_,
                                        strategic_icon_renderer_.atlas_descriptor(), ui_width(),
                                        ui_height());
    }

    // Update profile overlay
    profile_overlay_.update(font_cache_, texture_cache_, ui_width(), ui_height());
}

void Renderer::update_view_units(u32 fi, const Frustum& frustum, const sim::FrameView& view,
                                 const BuildGhost* ghost, lua_State* L,
                                 const std::unordered_set<sim::EntityId>* selected_ids) {
    // Before the meshes: its planned sites are ghosts among them
    command_graph_renderer_.set_highlight(highlight_command_, hovered_);
    command_graph_renderer_.update(view, *view_camera_, selected_ids, player_army_, texture_cache_,
                                   L, unit_renderer_.shader_time() / 10.0f, view_points()[1],
                                   command_graph_held(), fi);

    // Update unit instances (mesh + cube fallback + texture resolution + frustum culling)
    {
        PROFILE_ZONE("Render::unit_update");
        // Strategic zoom draws icons, not meshes (as StrategicIconRenderer
        // decides it below, from the same camera)
        const bool meshes_drawn =
            view_camera_->eye_distance() < StrategicIconRenderer::ZOOM_THRESHOLD;
        unit_renderer_.set_ghost_slots(
            1 + static_cast<u32>(ghost ? ghost->line.size() : 0) +
            static_cast<u32>(command_graph_renderer_.planned_sites().size()) +
            static_cast<u32>(formation_ghosts_.size()) +
            static_cast<u32>(feedback_blips_.blips().size()) +
            static_cast<u32>(world_meshes_.size()) + static_cast<u32>(border_meshes_.size()));
        unit_renderer_.set_lod_metric_scale(effective_lod_metric_scale());
        unit_renderer_.update(view, mesh_cache_, L, &texture_cache_, view_camera_, &frustum,
                              meshes_drawn);
    }
    // A bone SSBO the update grew is a new buffer for this slot's set.
    if (bone_ds_[fi] && bone_ds_generation_[fi] != unit_renderer_.bone_ssbo_generation(fi)) {
        write_bone_descriptor(fi);
    }

    // Build preview ghost — a semi-transparent mesh where input places it
    if (ghost && !ghost->blueprint_id.empty()) {
        // Green = valid, Red = invalid
        f32 gr = ghost->valid ? 0.2f : 1.0f;
        f32 gg = ghost->valid ? 0.9f : 0.2f;
        f32 gb = ghost->valid ? 0.3f : 0.2f;

        const GPUMesh* ghost_mesh = mesh_cache_.get(ghost->blueprint_id, L);
        if (ghost_mesh) {
            unit_renderer_.inject_ghost(ghost_mesh, ghost->x, ghost->y, ghost->z, gr, gg, gb,
                                        &texture_cache_);
        }
        // A drag's other sites, or a build template's other structures, each
        // its own blueprint's mesh
        for (const BuildGhost& site : ghost->line) {
            const GPUMesh* mesh = site.blueprint_id == ghost->blueprint_id
                                      ? ghost_mesh
                                      : mesh_cache_.get(site.blueprint_id, L);
            if (!mesh) {
                continue;
            }
            unit_renderer_.inject_ghost(mesh, site.x, site.y, site.z, site.valid ? 0.2f : 1.0f,
                                        site.valid ? 0.9f : 0.2f, site.valid ? 0.3f : 0.2f,
                                        &texture_cache_);
        }
    }
    for (const auto& site : command_graph_renderer_.planned_sites()) {
        if (const GPUMesh* mesh = mesh_cache_.get(site.blueprint, L)) {
            unit_renderer_.inject_ghost(mesh, site.position.x, site.position.y, site.position.z,
                                        0.2f, 0.9f, 0.3f, &texture_cache_);
        }
    }
    // Moho's formation preview tint, 0xD8D8D800
    constexpr f32 kFormationTint = 0xD8 / 255.0f;
    for (const FormationGhost& formation : formation_ghosts_) {
        if (const GPUMesh* mesh = mesh_cache_.get(formation.blueprint_id, L)) {
            unit_renderer_.inject_ghost(mesh, formation.position.x, formation.position.y,
                                        formation.position.z, kFormationTint, kFormationTint, 0.0f,
                                        &texture_cache_, formation.heading);
        }
    }

    inject_feedback_blips(L, world_meshes_);
    inject_map_border(L, border_meshes_);
}

void Renderer::update_view_effects(u32 fi, const std::array<f32, 16>& vp, const Frustum& frustum,
                                   const sim::FrameView& view, sim::WorldEvents& events,
                                   const BuildGhost* ghost, lua_State* L,
                                   const std::unordered_set<sim::EntityId>* selected_ids,
                                   bool primary) {
    // Effects emit where any view sees them (Moho's CAM_GetAllCameras)
    const Frustum* emit_frustum = split_ ? nullptr : &frustum;
    const bool strategic = strategic_icon_renderer_.is_strategic_zoom();
    const bool draw_trails = !cartographic_main_ && !strategic;
    const ParticleSystem::DrawMode particle_draw_mode =
        cartographic_main_
            ? ParticleSystem::DrawMode::LightsOnly
            : (strategic ? ParticleSystem::DrawMode::None : ParticleSystem::DrawMode::All);
    const f32 vfx_scale = effective_vfx_lod_scale();
    beam_renderer_.set_lod_cutoff_scale(vfx_scale);
    trail_renderer_.set_lod_cutoff_scale(vfx_scale);
    particle_system_.set_lod_cutoff_scale(vfx_scale);
    // FA's beams (M214a)
    beam_renderer_.update(view, *view_camera_, beam_bp_cache_, texture_cache_, L, &recon_,
                          unit_renderer_.shader_time(), fi);
    // And its trails (M214b)
    trail_renderer_.update(view, *view_camera_, emit_frustum, trail_bp_cache_, texture_cache_, L,
                           &recon_, fi, &frustum, draw_trails);
    // And its particles: a new tick's emission, then this frame's quads (M214c)
    {
        PROFILE_ZONE("Render::particle_update");
        // The waves in view emit on the system clock (M213c)
        if (primary && view.cur()) {
            waves_emitted_.clear();
            wave_system_.update(frustum, frame_dt_, view.cur()->tick, wave_clock_, waves_emitted_);
            for (const WaveParticle& w : waves_emitted_) particle_system_.add_wave(w);
        }
        particle_system_.update(view, *view_camera_, emit_frustum, emitter_bp_cache_, L, terrain_,
                                &frustum, particle_draw_mode);
        particle_renderer_.update(particle_system_, texture_cache_, fi);
    }

    // Moho's func_RenUI runs its blinky boxes on by the smoothed frame time,
    // at each world view it draws.
    selection_renderer_.update(view, *view_camera_, view_points()[1], selected_ids, hovered_,
                               player_army_, recon_, drag_box_, texture_cache_, mesh_cache_, L, fi,
                               frame_dt_);

    upload_world_shapes(fi);
    if (!primary && fog_on_) {
        const u64 serial = view.cur() ? view.cur()->serial : 0;
        vision_renderer_.update(fog_circles_, fi, serial, player_army_);
    }

    // FA's range overlays (Moho's RangeRenderer), for the focus army
    {
        PROFILE_ZONE("Render::range_update");
        const RangeScene scene = collect_range_scene(
            *range_overlays_, view, frustum, player_army_, selected_ids, hovered_,
            ghost ? &ghost->blueprint_id : nullptr, ghost ? ghost->cursor_x : 0.0f,
            ghost ? ghost->cursor_z : 0.0f, range_blueprints_, L);
        const auto& rect = view_camera_->playable_rect();
        const f32 span = std::max(rect[2] - rect[0], rect[3] - rect[1]);
        const auto batches = range_batches(*range_overlays_, scene);
        const f32 zoom = view_camera_->zoom() / view_camera_->max_zoom();
        range_renderer_.update(batches, range_overlays_->settings(), span, zoom, fi);
        // A cartographic view draws them into its frame instead
        if (cartographic_main_) {
            main_frame_ranges_.update(batches, range_overlays_->settings(), span, zoom, fi);
        }
        if (primary && cartographic_view_ && minimap_record_slot_) {
            update_minimap_overlays(view, ghost, L, selected_ids, span, fi);
        }
    }

    // Update game overlays (health bars, selection circles, game over)
    {
        PROFILE_ZONE("Render::overlay_update");
        const i32 game_result = legacy_hud_active_ && view.cur() ? view.cur()->player_result : 0;
        overlay_renderer_.set_hovered(hovered_);
        overlay_renderer_.update(view, events, *view_camera_, vp, selected_ids, texture_cache_,
                                 view_points()[0], view_points()[1], game_result, frame_dt_,
                                 &frustum);
    }

    // FA's water: this frame's camera and time (M213a)
    water_renderer_.update(*view_camera_, vp, unit_renderer_.shader_time(), fi);
    // The sky: its time is the tick and the interpolant, unwrapped (M210b)
    const f64 sky_time = view.cur() ? view.time() : 0.0;
    const f64 sky_tick = std::floor(sky_time);
    sky_renderer_.update(*view_camera_, vp, static_cast<u32>(sky_tick),
                         static_cast<f32>(sky_time - sky_tick), fi);

    // Scripts' decals and splats: this tick's, as the player's army sees
    // them (M212c)
    if (terrain_) {
        PROFILE_ZONE("Render::runtime_decals");
        f32 ex = 0;
        f32 ey = 0;
        f32 ez = 0;
        view_camera_->eye_position(ex, ey, ez);
        const f32 aspect = view_aspect();
        runtime_decals_.update(view.cur(), fog_enabled_ ? player_army_ : -1, *terrain_,
                               terrain_mesh_, view_camera_->view(), {ex, ey, ez},
                               view_camera_->tan_half_fov_y(aspect) * aspect, frustum,
                               texture_cache_, fi, fidelity(),
                               frame_ui_registry_ ? &frame_ui_registry_->user_decals() : nullptr,
                               offscreen_ || record_dispatch_, effective_lod_metric_scale());
    }

    // Update strategic icons (zoom-dependent 2D icons replacing 3D meshes)
    strategic_icon_renderer_.set_sync_textures(offscreen_ || record_dispatch_);
    strategic_icon_renderer_.update(view, *view_camera_, vp, selected_ids, texture_cache_,
                                    view_points()[0], view_points()[1], L, frame_dt_);
    if (primary) {
        economy_overlay_renderer_.update(
            view, camera_, vp, player_army_,
            [&](const std::string& id) { return strategic_icon_renderer_.fade_in_zoom(id, L); },
            texture_cache_, font_cache_, window_width_, window_height_, L);
    }
    projectile_icon_renderer_.update(strategic_icon_renderer_.projectile_icons(), fi);

    {
        bool resources = view_camera_->icons_visible() && view_resources_;
        if (!split_) {
            resources = resources && main_world_view_resources_;
        }
        std::vector<ResourceIcon> icons;
        if (resources && terrain_ && view.cur()) {
            const map::Terrain& terrain = *terrain_;
            const PlayableRect whole{0, 0, static_cast<i32>(terrain.map_width()),
                                     static_cast<i32>(terrain.map_height())};
            icons = renderer::resource_icons(
                view.cur()->deposits, *view_camera_, static_cast<f32>(view_area_.extent.width),
                static_cast<f32>(view_area_.extent.height), playable_rect_.rect().value_or(whole),
                [&](f32 x, f32 z) { return terrain.get_terrain_height(x, z); });
        }
        resource_icon_renderer_.update(icons, texture_cache_, fi);
        resource_icon_time_ = static_cast<f32>(glfwGetTime());
    }
}

void Renderer::begin_commands(u32 fi) {
    cmd_ = cmd_buf_[fi];
    vkResetCommandBuffer(cmd_, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd_buf_[fi], &begin_info);
}

void Renderer::set_window_viewport(VkCommandBuffer cmd) const {
    VkViewport viewport{};
    viewport.width = static_cast<f32>(window_width_);
    viewport.height = static_cast<f32>(window_height_);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D scissor{};
    scissor.extent = {window_width_, window_height_};
    vkCmdSetScissor(cmd, 0, 1, &scissor);
}

void Renderer::begin_swapchain_pass(u32 fi, u32 image_index) {
    // render_pass_ has 2 attachments: color + depth
    std::array<VkClearValue, 2> clear{};
    clear[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clear[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = render_pass_;
    rp.framebuffer = framebuffers_[image_index];
    rp.renderArea.extent = {window_width_, window_height_};
    rp.clearValueCount = static_cast<u32>(clear.size());
    rp.pClearValues = clear.data();
    vkCmdBeginRenderPass(cmd_, &rp, VK_SUBPASS_CONTENTS_INLINE);
    set_window_viewport(cmd_);
}

void Renderer::record_main_pass(u32 fi, const std::array<f32, 16>& vp, bool after_another) {
    // Always render scene to the offscreen image (frame_.scene_pass()).
    // Composite pass copies scene to swapchain, adding bloom when enabled.
    std::array<VkClearValue, 2> clear_values{};
    // Black, and no glow, as Moho clears the head; the sky dome draws over it
    clear_values[0].color = {{clear_color_[0], clear_color_[1], clear_color_[2], clear_color_[3]}};
    clear_values[1].depthStencil = {1.0f, 0};

    // Split around the water on a map with it (M213a), and before the
    // refracting particles on a frame with them (M214d), each for a copy of
    // the frame. Below graphics fidelity 2 there is neither: the low
    // fidelity water refracts nothing, and Moho draws no refracting effects
    // (M213d).
    // A cartographic main view draws neither
    const bool high_water = !cartographic_main_ && water_renderer_.has_water() && fidelity() >= 2;
    const bool depth_fog = !cartographic_main_ && vision_renderer_.drawn() &&
                           vision_renderer_.mask_ready(fi) && vision_renderer_.has_depth_pipeline();
    const bool refracting =
        !cartographic_main_ && fidelity() >= 2 && particle_renderer_.refracting();
    const bool any_split = high_water || depth_fog || refracting;
    VkRenderPassBeginInfo rp_begin{};
    rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    if (after_another) {
        rp_begin.renderPass = any_split ? frame_.next_view_first_pass() : frame_.next_view_pass();
    } else {
        rp_begin.renderPass = any_split ? frame_.first_pass() : frame_.scene_pass();
    }
    rp_begin.framebuffer = frame_.scene_framebuffer();
    // The first view's pass clears the whole frame, as Moho clears the head
    // before its views draw: between split views it stays cleared
    rp_begin.renderArea = view_area_;
    if (split_ && !after_another) {
        rp_begin.renderArea = {{0, 0}, {window_width_, window_height_}};
    }
    rp_begin.clearValueCount = static_cast<u32>(clear_values.size());
    rp_begin.pClearValues = clear_values.data();
    vkCmdBeginRenderPass(cmd_, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

    // Dynamic viewport + scissor
    vkc::set_area(cmd_, view_area_);

    if (cartographic_main_) {
        record_cartographic_main(fi, vp);
        return;
    }

    // 0. The sky dome, before the terrain (WRenViewport::RenderSkyDome; M210b),
    // unless ren_SkyDome is off (the render_skydome option): the clear shows
    if (video_options_.skydome) {
        sky_renderer_.record(cmd_, fi);
    }

    // 1. Draw terrain: at graphics fidelity 0 the low fidelity terrain
    // (LowFidelityTerrain, M212h), else the map's own shader (Medium and
    // High alike)
    const bool low_terrain = fidelity() == 0 && terrain_low_pipeline_;
    if (terrain_mesh_.index_count() > 0 && terrain_pipeline_ && terrain_tex_ds_) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           low_terrain ? terrain_low_pipeline_ : terrain_pipeline_);

        // Push constants: viewProj(64) + mapW(4) + mapH(4) + Time and a
        // pad(8) + eye(12) = 92B
        struct TerrainPC {
            f32 viewProj[16];
            f32 mapWidth;
            f32 mapHeight;
            f32 terrainTime, _pad1;
            f32 eyeX, eyeY, eyeZ;
        } tpc{};
        static_assert(sizeof(TerrainPC) == 92, "matches terrain_vert/frag's push block");
        std::memcpy(tpc.viewProj, vp.data(), sizeof(f32) * 16);
        tpc.mapWidth = terrain_map_width_;
        tpc.mapHeight = terrain_map_height_;
        tpc.terrainTime = terrain_time_.value();
        view_camera_->eye_position(tpc.eyeX, tpc.eyeY, tpc.eyeZ);

        vkc::push_constants(cmd_, terrain_layout_,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                            sizeof(tpc), &tpc);

        // Bind terrain texture descriptor set (set=0)
        vkc::bind_descriptor_sets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, terrain_layout_, 0, 1,
                                  &terrain_tex_ds_, 0, nullptr);
        // Bind shadow descriptor set (set=1)
        if (shadow_ds_[fi]) {
            vkc::bind_descriptor_sets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, terrain_layout_, 1, 1,
                                      &shadow_ds_[fi], 0, nullptr);
        }

        VkBuffer vbufs[] = {terrain_mesh_.vertex_buffer()};
        VkDeviceSize offsets[] = {0};
        vkCmdBindVertexBuffers(cmd_, 0, 1, vbufs, offsets);
        vkCmdBindIndexBuffer(cmd_, terrain_mesh_.index_buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkc::draw_indexed(cmd_, terrain_mesh_.index_count(), 1, 0, 0, 0);
    }

    // 2. The decals, as HighFidelityTerrain's DrawNormals draws them: the
    // glow masks, the Albedo and the AlbedoXP passes (DrawDecalPass), the
    // splats (DrawSplatComposite), then the glowing decals
    // (DrawGlowingDecals). Each pass the map's decals (M212b) and then the
    // scripts' (M212c), faded by their LOD (GetLODAlpha). The normal decals
    // drew in the normal pass (M212e).
    // Medium and Low have no AlbedoXP pass; Low draws the water's albedo
    // decals here, before the water (LowFidelityTerrain::DrawNormals, M212h).
    record_decals(cmd_, fi, DecalTechnique::GlowMask, decal_glow_mask_pipeline_, vp);
    record_decals(cmd_, fi, DecalTechnique::Albedo, decal_pipeline_, vp);
    if (fidelity() >= 2) {
        record_decals(cmd_, fi, DecalTechnique::AlbedoXP, decal_pipeline_, vp);
    }
    if (fidelity() == 0)
        record_decals(cmd_, fi, DecalTechnique::WaterAlbedo, decal_water_pipeline_, vp);
    if (decals_enabled_ && terrain_ && terrain_tex_ds_ && shadow_ds_[fi]) {
        f32 ex = 0;
        f32 ey = 0;
        f32 ez = 0;
        view_camera_->eye_position(ex, ey, ez);
        runtime_decals_.draw_splats(cmd_, fi, vp, {ex, ey, ez},
                                    static_cast<f32>(terrain_->map_width()),
                                    static_cast<f32>(terrain_->map_height()), terrain_tex_ds_,
                                    shadow_ds_[fi], fidelity() == 0);
    }
    record_decals(cmd_, fi, DecalTechnique::Glow, decal_glow_pipeline_, vp);

    // WRenViewport::RenderCompositeTerrain: DrawTerrainSkirt after DrawNormals
    if (video_options_.skirt && terrain_skirt_pipeline_ && terrain_mesh_.skirt_index_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, terrain_skirt_pipeline_);
        vkc::push_constants(cmd_, terrain_skirt_layout_,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                            sizeof(f32) * 16, vp.data());
        VkBuffer vbufs[] = {terrain_mesh_.vertex_buffer()};
        VkDeviceSize offsets[] = {0};
        vkCmdBindVertexBuffers(cmd_, 0, 1, vbufs, offsets);
        vkCmdBindIndexBuffer(cmd_, terrain_mesh_.index_buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkc::draw_indexed(cmd_, terrain_mesh_.skirt_index_count(), 1,
                          terrain_mesh_.skirt_first_index(), 0, 0);
    }

    // 2b. The range overlays, on the terrain before the meshes
    // (WRenViewport::Render's RangeRenderer::Render)
    range_renderer_.render(cmd_, view_area_, vp.data(), fi);

    // 3. The meshes (real SCM models with GPU skinning): on a map with water,
    // those Moho draws before it (M213b)
    draw_meshes(cmd_, fi, vp, MeshPass::BeforeWater);

    // 4. Draw cube fallback units (skip when strategic zoom active)
    if (!strategic_icon_renderer_.is_strategic_zoom() &&
        unit_renderer_.cube_instance_count() > 0 && unit_pipeline_) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, unit_pipeline_);

        // Bind shadow descriptor set at set=0
        if (shadow_ds_[fi]) {
            vkc::bind_descriptor_sets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, unit_layout_, 0, 1,
                                      &shadow_ds_[fi], 0, nullptr);
        }

        struct UnitPC {
            f32 viewProj[16];
            f32 eyeX, eyeY, eyeZ;
        } upc{};
        std::memcpy(upc.viewProj, vp.data(), sizeof(f32) * 16);
        view_camera_->eye_position(upc.eyeX, upc.eyeY, upc.eyeZ);
        vkc::push_constants(cmd_, unit_layout_,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                            sizeof(upc), &upc);

        VkBuffer vbufs[] = {unit_renderer_.cube_vertex_buffer(),
                            unit_renderer_.cube_instance_buffer()};
        VkDeviceSize offsets[] = {0, 0};
        vkCmdBindVertexBuffers(cmd_, 0, 2, vbufs, offsets);
        vkCmdBindIndexBuffer(cmd_, unit_renderer_.cube_index_buffer(), 0, VK_INDEX_TYPE_UINT32);
        vkc::draw_indexed(cmd_, unit_renderer_.cube_index_count(),
                          unit_renderer_.cube_instance_count(), 0, 0, 0);
    }

    // 4b. FA's particles and trails under the water, a negative SortOrder's
    // (M214b-c)
    particle_renderer_.render(cmd_, view_area_, vp.data(), true, fi);
    trail_renderer_.render(cmd_, view_area_, vp.data(), true, fi);
    // 4c. The meshes after the effects under the water, before it
    // (RenderMeshes(0x18)): UnderwaterClutter's
    draw_meshes(cmd_, fi, vp, MeshPass::BeforeWaterAfterEffects);

    // 5. FA's water (M213a), as CWorldView draws it: its alpha mask (alpha 0
    // over open water), a copy of the frame so far, then the surface, which
    // refracts the copy, in a pass that goes on from the first (and, with
    // refracting particles to come, ends as it does).
    // Below graphics fidelity 2, Water_LowFidelity, with no mask and no copy
    // (LowFidelityWater, M213d).
    if (water_renderer_.has_water()) {
        if (high_water) {
            water_renderer_.render_mask(cmd_, view_area_, fi);
            copy_and_continue(cmd_, (depth_fog || refracting) ? frame_.middle_pass()
                                                              : frame_.second_pass());
            water_renderer_.render_surface(cmd_, view_area_, fi);
        } else {
            water_renderer_.render_surface_low(cmd_, view_area_, fi);
        }
        // The water's albedo decals on its surface (M212g), as the terrain
        // draws them once the water is down (Medium and High; Low drew them).
        if (fidelity() > 0) {
            record_decals(cmd_, fi, DecalTechnique::WaterAlbedo, decal_water_pipeline_, vp);
        }
    }
    // The playable area's boundary (RenderPlayableBoundary), after the water
    // and before the meshes Moho draws after it
    boundary_renderer_.render(cmd_, view_area_, vp.data());
    // And RenUI's selection after it
    selection_renderer_.render(cmd_, view_area_, vp.data(), fi);
    // The meshes Moho draws after the water (M213b), which writes no depth:
    // over it, unrefracted (on a dry map, in the same place)
    draw_meshes(cmd_, fi, vp, MeshPass::AfterWater);

    // 5b. FA's beams (M214a), then particles (M214c) and trails (M214b), as
    // Moho's CWorldParticles::RenderEffects draws them
    beam_renderer_.render(cmd_, view_area_, vp.data(), fi);
    particle_renderer_.render(cmd_, view_area_, vp.data(), false, fi);
    trail_renderer_.render(cmd_, view_area_, vp.data(), false, fi);
    // The last of the meshes, after the effects above the water: the
    // shields, their fills and their impacts (M211k; RenderMeshes(0x28)).
    draw_meshes(cmd_, fi, vp, MeshPass::AfterEffects);
    // The fog of war over all of it (WRenViewport::Render: after the meshes
    // and effects, before the refracting effects and the world view's own
    // overlays): what no vision circle holds, darkened to 67%
    if (depth_fog) {
        vkCmdEndRenderPass(cmd_);
        const VkImageAspectFlags depth_aspect =
            VK_IMAGE_ASPECT_DEPTH_BIT |
            (has_stencil() ? static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_STENCIL_BIT) : 0u);
        VkImageMemoryBarrier to_read{};
        to_read.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_read.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        to_read.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        to_read.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_read.image = depth_image_.image;
        to_read.subresourceRange = {depth_aspect, 0, 1, 0, 1};
        vkCmdPipelineBarrier(
            cmd_,
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_read);

        vision_renderer_.render_with_depth(cmd_, frame_.scene_color().view, window_width_,
                                           window_height_, view_area_, vp.data(), fi);

        VkImageMemoryBarrier to_attach = to_read;
        to_attach.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        to_attach.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        to_attach.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        to_attach.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &to_attach);

        VkRenderPassBeginInfo resume{};
        resume.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        resume.renderPass = refracting ? frame_.middle_pass() : frame_.second_pass();
        resume.framebuffer = frame_.scene_framebuffer();
        resume.renderArea = view_area_;
        vkCmdBeginRenderPass(cmd_, &resume, VK_SUBPASS_CONTENTS_INLINE);
        vkc::set_area(cmd_, view_area_);
    } else {
        vision_renderer_.render(cmd_, view_area_, vp.data(), fi);
    }
    // The order lines and waypoints, over the world (TCommand)
    command_graph_renderer_.render(cmd_, view_area_, vp.data(), fi);

    // 5c. FA's refracting particles (M214d), as WRenViewport's
    // RenderRefractingEffects draws them: last, over a copy of the finished
    // frame.
    if (refracting) {
        copy_and_continue(cmd_, frame_.second_pass());
        particle_renderer_.render_refracting(cmd_, view_area_, vp.data(), fi);
    }
    record_view_drawing(cmd_, fi, vp);
}

void Renderer::record_view_drawing(VkCommandBuffer cmd, u32 fi, const std::array<f32, 16>& vp) {
    resource_icon_renderer_.render(cmd, view_area_, resource_icon_time_, fi);
    if (scene_ui_pipeline_ && strategic_icon_renderer_.quad_count() > 0) {
        vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_ui_pipeline_);
        strategic_icon_renderer_.render(cmd, scene_ui_layout_, view_area_, ui_scale_);
    }
    const std::array<u32, 2> points = view_points();
    projectile_icon_renderer_.render(cmd, points[0], points[1], fi);
    // FAF's world drawing, at the end of the world view's own drawing
    // (DrawFunc.cpp's hook at CUIWorldView::Render's end)
    world_shapes_batch_.render(cmd, view_area_, vp.data(), fi);
}

void Renderer::record_screen_layers(const std::vector<ScreenLayers>& views) {
    // 7. Draw game overlays (health bars, selection, command lines)
    const bool drawn = std::any_of(views.begin(), views.end(),
                                   [](const ScreenLayers& v) { return v.overlays.quads > 0; });
    if (ui_pipeline_ && drawn) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        for (const ScreenLayers& v : views) {
            overlay_renderer_.render(cmd_, ui_layout_, v.overlays, v.area, ui_scale_);
        }
        set_window_viewport(cmd_);
    }
    if (ui_pipeline_ && economy_overlay_renderer_.quad_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        economy_overlay_renderer_.render(cmd_, ui_layout_, window_width_, window_height_);
    }

    // 8. Draw minimap (terrain bg + unit icons + camera box)
    if (legacy_hud_active_ && ui_pipeline_ && minimap_renderer_.quad_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        minimap_renderer_.render(cmd_, ui_layout_, window_width_, window_height_, ui_scale_);
    }

    // 9. Draw economy HUD (resource bars + text at top of screen)
    if (legacy_hud_active_ && ui_pipeline_ && hud_renderer_.quad_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        hud_renderer_.render(cmd_, ui_layout_, window_width_, window_height_, ui_scale_);
    }

    // 10. Draw selection info panel (bottom-center unit details)
    if (legacy_hud_active_ && ui_pipeline_ && selection_info_renderer_.quad_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        selection_info_renderer_.render(cmd_, ui_layout_, window_width_, window_height_, ui_scale_);
    }

    // 11. Draw UI (screen-space 2D quads, last — always on top)
    if (ui_pipeline_ && ui_renderer_.quad_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        ui_renderer_.render(cmd_, ui_layout_, window_width_, window_height_);
    }

    // 12. Draw profile overlay (topmost, after all other UI)
    if (ui_pipeline_ && profile_overlay_.quad_count() > 0) {
        vkc::bind_pipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline_);
        profile_overlay_.render(cmd_, ui_layout_, window_width_, window_height_, ui_scale_);
    }
}

void Renderer::submit_and_present(u32 fi, u32 image_index, bool world, bool capturing,
                                  bool scene_capturing) {
    vkEndCommandBuffer(cmd_buf_[fi]);

    // Submit
    PROFILE_ZONE("Render::submit");
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &present_semaphore_[fi];
    submit.pWaitDstStageMask = &wait_stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd_buf_[fi];
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &render_finished_[image_index];
    uploads_.submit();
    const VkResult sub_res = vkQueueSubmit(graphics_queue_, 1, &submit, render_fence_[fi]);
    if (sub_res == VK_ERROR_DEVICE_LOST) {
        note_device_lost("vkQueueSubmit");
        return;
    }
    if (sub_res != VK_SUCCESS) {
        spdlog::error("vkQueueSubmit failed with VkResult {}", static_cast<i32>(sub_res));
        return;
    }
    if (world) {
        last_command_counts_ = take_command_counts();
        ++frame_sequence_;
    } else {
        (void)take_command_counts(); // a UI-only frame's aren't a world frame's
    }

    // Present
    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &render_finished_[image_index];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain_;
    present.pImageIndices = &image_index;
    const VkResult pres_result = vkQueuePresentKHR(graphics_queue_, &present);
    if (capturing) deliver_capture();
    if (scene_capturing) deliver_scene_capture();

    if (pres_result == VK_ERROR_DEVICE_LOST) {
        note_device_lost("vkQueuePresentKHR");
        return;
    }
    if (pres_result == VK_ERROR_OUT_OF_DATE_KHR || pres_result == VK_SUBOPTIMAL_KHR) {
        recreate_swapchain();
    }

    // Advance frame index for next frame
    frame_index_ = (frame_index_ + 1) % FRAMES_IN_FLIGHT;
}

const std::vector<std::string>& Renderer::decal_frames(const std::string& path) {
    auto it = decal_frames_.find(path);
    if (it == decal_frames_.end()) {
        it = decal_frames_
                 .emplace(path, decal_frame_names(path,
                                                  [&](const std::string& name) {
                                                      return texture_cache_.exists(name);
                                                  }))
                 .first;
        // Each frame loads now, so the first round shows them all
        if (it->second.size() > 1)
            for (const std::string& frame : it->second) (void)texture_cache_.get(frame);
    }
    return it->second;
}

const std::string* Renderer::decal_frame(const std::string& path, f32 ticks) {
    if (path.empty()) return &path;
    const std::vector<std::string>& frames = decal_frames(path);
    return &frames[decal_frame_at(ticks, frames.size())];
}

void Renderer::collect_frame_decals(const Frustum& frustum, f32 ticks) {
    for (auto& bucket : frame_decals_) bucket.clear();
    if (!decals_enabled_ || !terrain_) return;
    const f32 aspect = view_aspect();
    const f32 half_width = view_camera_->tan_half_fov_y(aspect) * aspect;
    f32 ex = 0;
    f32 ey = 0;
    f32 ez = 0;
    view_camera_->eye_position(ex, ey, ez);
    const std::array<f32, 3> eye = {ex, ey, ez};
    const std::array<f32, 16> view = view_camera_->view();
    const u64 tex_epoch = texture_cache_.epoch();
    const f32 lod_scale = effective_lod_metric_scale();
    // The map's decals are fidelity 1 (CWldTerrainDecal's load): the low
    // fidelity terrain draws none of them (M212h).
    for (const StoredDecal& sd : stored_decals_) {
        if (fidelity() == 0) break;
        const f32 ground = sd.ground_y;
        if (!frustum.is_sphere_visible(sd.mid_x, ground, sd.mid_z, sd.radius + 64.0f)) continue;
        const f32 alpha = decal_lod_alpha(
            sd.cut_off_lod, sd.near_cut_off_lod,
            decal_lod_metric(view, eye, half_width, sd.mid_x, ground, sd.mid_z) * lod_scale);
        if (alpha < 1.0f / 255.0f) continue;
        const bool static_ds = !sd.animated_albedo && !sd.animated_spec &&
                               sd.cached_tex_epoch == tex_epoch &&
                               sd.cached_albedo_ds != VK_NULL_HANDLE;
        const std::string* albedo_path = static_ds ? nullptr : decal_frame(sd.albedo_path, ticks);
        const std::string* spec_path = static_ds ? nullptr : decal_frame(sd.spec_path, ticks);
        frame_decals_[static_cast<size_t>(sd.technique)].push_back(
            {sd.technique, albedo_path, spec_path, static_ds ? sd.cached_albedo_ds : VK_NULL_HANDLE,
             static_ds ? sd.cached_spec_ds : VK_NULL_HANDLE, sd.u, sd.v, alpha, sd.rotation_y,
             sd.first_index, sd.index_count, false});
    }
    // The scripts' are terrain decals too: their textures animate alike
    for (const auto& d : runtime_decals_.decal_draws()) {
        frame_decals_[static_cast<size_t>(d.technique)].push_back(
            {d.technique, decal_frame(d.decal->info.texture_path, ticks),
             decal_frame(d.decal->info.texture2_path, ticks), VK_NULL_HANDLE, VK_NULL_HANDLE, d.u,
             d.v, d.alpha, d.decal->info.rotation_y, d.first_index, d.index_count, true});
    }
}

void Renderer::record_decals(VkCommandBuffer cmd, u32 fi, DecalTechnique technique,
                             VkPipeline pipeline, const std::array<f32, 16>& view_proj) {
    if (!pipeline || !terrain_ || !decal_mask_ds_ || !terrain_tex_ds_ || !shadow_ds_[fi]) return;
    const auto& bucket = frame_decals_[static_cast<size_t>(technique)];
    if (bucket.empty()) return;
    // Every decal technique's pipeline shares decal_layout_'s sets and push
    // block. Bind shared sets 0, 1, and mask set 4 once per technique pass.
    vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    const std::array<VkDescriptorSet, 2> shared = {terrain_tex_ds_, shadow_ds_[fi]};
    vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, decal_layout_, 0,
                              static_cast<u32>(shared.size()), shared.data(), 0, nullptr);
    vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, decal_layout_, 4, 1,
                              &decal_mask_ds_, 0, nullptr);
    VkBuffer vertices = terrain_mesh_.vertex_buffer();
    const VkDeviceSize no_offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vertices, &no_offset);
    struct DecalPC {
        f32 view_proj[16];
        f32 u[4];
        f32 v[4];
        f32 map_alpha[4]; // the map's size, DecalAlpha, 1 for AlbedoXP
        f32 eye[4];       // the camera; a normal decal's turn (cos, sin)
    } pc{};
    static_assert(sizeof(DecalPC) == 128, "matches decal_lit's push block");
    std::memcpy(pc.view_proj, view_proj.data(), sizeof(pc.view_proj));
    pc.map_alpha[0] = static_cast<f32>(terrain_->map_width());
    pc.map_alpha[1] = static_cast<f32>(terrain_->map_height());
    pc.map_alpha[3] = technique == DecalTechnique::AlbedoXP ? 1.0f : 0.0f;
    view_camera_->eye_position(pc.eye[0], pc.eye[1], pc.eye[2]);
    // The water's albedo decals lie on its surface (DecalsVSWaterAlbedo)
    if (technique == DecalTechnique::WaterAlbedo) pc.eye[3] = water_renderer_.water_elevation();
    VkDescriptorSet no_spec = texture_cache_.specteam_fallback_descriptor();
    std::optional<bool> bound_runtime;
    VkDescriptorSet bound_albedo = VK_NULL_HANDLE;
    VkDescriptorSet bound_spec = VK_NULL_HANDLE;
    for (const FrameDecal& d : bucket) {
        VkBuffer indices = d.runtime ? runtime_decals_.index_buffer(fi) : decal_indices_.buffer;
        if (!indices) continue;
        if (bound_runtime != d.runtime) {
            vkCmdBindIndexBuffer(cmd, indices, 0, VK_INDEX_TYPE_UINT32);
            bound_runtime = d.runtime;
        }
        VkDescriptorSet albedo_ds = d.albedo_ds;
        VkDescriptorSet spec_ds = d.spec_ds;
        if (!albedo_ds) {
            const GPUTexture* albedo = texture_cache_.drawable(*d.albedo);
            if (!albedo) continue; // still loading
            albedo_ds = albedo->descriptor_set;
            const GPUTexture* spec = texture_cache_.drawable(*d.spec);
            if (!spec && texture_cache_.pending(*d.spec)) continue;
            spec_ds = spec ? spec->descriptor_set : no_spec;
        } else if (!spec_ds) {
            spec_ds = no_spec;
        }
        if (albedo_ds != bound_albedo || spec_ds != bound_spec) {
            const std::array<VkDescriptorSet, 2> own = {albedo_ds, spec_ds};
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, decal_layout_, 2,
                                      static_cast<u32>(own.size()), own.data(), 0, nullptr);
            bound_albedo = albedo_ds;
            bound_spec = spec_ds;
        }
        std::memcpy(pc.u, d.u, sizeof(pc.u));
        std::memcpy(pc.v, d.v, sizeof(pc.v));
        pc.map_alpha[2] = d.alpha;
        if (technique == DecalTechnique::Normals) {
            pc.eye[0] = std::cos(d.rotation_y);
            pc.eye[1] = std::sin(d.rotation_y);
        }
        vkc::push_constants(cmd, decal_layout_,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                            sizeof(pc), &pc);
        vkc::draw_indexed(cmd, d.index_count, 1, d.first_index, 0, 0);
    }
}

void Renderer::bind_normal_target() {
    if (!terrain_tex_ds_ || !frame_.terrain_normal().view) return;
    VkDescriptorImageInfo info{};
    info.sampler = water_renderer_.clamp_sampler(); // read with texelFetch
    info.imageView = frame_.terrain_normal().view;
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = terrain_tex_ds_;
    write.dstBinding = 26;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkc::update_descriptor_sets(device_, 1, &write, 0, nullptr);
}

u32 Renderer::mesh_instance_count() const {
    u32 n = 0;
    for (const MeshDrawGroup& g : unit_renderer_.mesh_groups())
        if (g.mesh && g.mesh->technique != MeshTechnique::MapImager) n += g.instance_count;
    return n;
}

void Renderer::init_ui_caches(vfs::VirtualFileSystem* vfs) {
    if (vfs) vfs_ = vfs;
    if (caches_initialized_ || !vfs) return;
    texture_cache_.init(device_, allocator_, uploads_, texture_ds_layout_, texture_sampler_, vfs,
                        ui_sampler_);
    font_cache_.init(device_, allocator_, uploads_, texture_ds_layout_, ui_sampler_, vfs);
    caches_initialized_ = true;
    spdlog::info("UI caches initialized (texture + font)");
}

bool Renderer::should_close() const {
    return window_ && glfwWindowShouldClose(window_.get());
}

bool Renderer::iconified() const {
    return window_ && glfwGetWindowAttrib(window_.get(), GLFW_ICONIFIED) != 0;
}

void Renderer::keep_open() {
    if (window_) {
        glfwSetWindowShouldClose(window_.get(), GLFW_FALSE);
    }
}

bool Renderer::command_graph_held() const {
    return (!ui_keys_blocked_ &&
            (is_key_pressed(GLFW_KEY_LEFT_SHIFT) || is_key_pressed(GLFW_KEY_RIGHT_SHIFT))) ||
           command_drag_held_;
}

bool Renderer::is_key_pressed(int glfw_key) const {
    if (scripted_pointer_) {
        switch (glfw_key) {
        case GLFW_KEY_LEFT_SHIFT:
        case GLFW_KEY_RIGHT_SHIFT: return (scripted_pointer_->mods & GLFW_MOD_SHIFT) != 0;
        case GLFW_KEY_LEFT_CONTROL:
        case GLFW_KEY_RIGHT_CONTROL: return (scripted_pointer_->mods & GLFW_MOD_CONTROL) != 0;
        case GLFW_KEY_LEFT_ALT:
        case GLFW_KEY_RIGHT_ALT: return (scripted_pointer_->mods & GLFW_MOD_ALT) != 0;
        default: break;
        }
    }
    return window_ && glfwGetKey(window_.get(), glfw_key) == GLFW_PRESS;
}

void Renderer::set_window_title(const char* title) {
    if (window_) glfwSetWindowTitle(window_.get(), title);
}

bool Renderer::copy_to_clipboard(const std::string& text) {
    if (!window_ || offscreen_) return false;
    glfwSetClipboardString(window_.get(), text.c_str());
    return true;
}

void Renderer::ui_mouse_position(f64& x, f64& y) const {
    if (scripted_pointer_) {
        x = scripted_pointer_->x;
        y = scripted_pointer_->y;
        return;
    }
    x = 0;
    y = 0;
    if (window_) {
        glfwGetCursorPos(window_.get(), &x, &y);
    }
}

void Renderer::mouse_position(f64& x, f64& y) const {
    ui_mouse_position(x, y);
    const auto p = core::ui_to_pixels(x, y, ui_scale_);
    x = p[0];
    y = p[1];
}

void Renderer::refresh_ui_scale() {
    if (offscreen_ || !window_) {
        ui_scale_ = offscreen_scale_;
        return;
    }
    int ww = 0;
    int wh = 0;
    int fw = 0;
    int fh = 0;
    glfwGetWindowSize(window_.get(), &ww, &wh);
    glfwGetFramebufferSize(window_.get(), &fw, &fh);
    ui_scale_ = core::content_scale(ww, fw);
}

void Renderer::set_fullscreen(u32 width, u32 height, u32 rate) {
    if (!window_) return;
    if constexpr (core::kNativeFullscreen) {
        native_fullscreen_request_ = true;
        windowed_pending_.reset();
        settle_native_fullscreen();
        return;
    }
    GLFWmonitor* monitor = glfwGetPrimaryMonitor();
    if (!monitor) return;
    glfwSetWindowMonitor(window_.get(), monitor, 0, 0, static_cast<int>(width),
                         static_cast<int>(height),
                         rate > 0 ? static_cast<int>(rate) : GLFW_DONT_CARE);
}

void Renderer::set_windowed(u32 width, u32 height, std::optional<std::array<i32, 2>> position,
                            bool maximized) {
    if (!window_) return;
    const WindowedPlace place{width, height, position, maximized};
    if constexpr (core::kNativeFullscreen) {
        native_fullscreen_request_ = false;
        windowed_pending_ = place;
        settle_native_fullscreen();
        return;
    }
    apply_windowed(place);
}

void Renderer::settle_native_fullscreen() {
#ifdef __APPLE__
    const auto step = core::native_fullscreen_step(
        native_fullscreen_request_, platform::native_fullscreen(window_.get()),
        platform::native_fullscreen_moving(window_.get()), windowed_pending_.has_value());
    if (step.toggle) {
        platform::toggle_native_fullscreen(window_.get());
    }
    if (step.settled) {
        native_fullscreen_request_.reset();
    }
    if (step.apply_windowed) {
        const WindowedPlace place = *windowed_pending_;
        windowed_pending_.reset();
        apply_windowed(place);
    }
#endif
}

void Renderer::apply_windowed(const WindowedPlace& place) {
    const u32 width = place.width;
    const u32 height = place.height;
    int x = 0;
    int y = 0;
    if (place.position) {
        x = (*place.position)[0];
        y = (*place.position)[1];
    } else if (glfwGetWindowMonitor(window_.get())) {
        // Out of full screen with no place: the middle of the display
        if (const GLFWvidmode* mode = glfwGetVideoMode(glfwGetPrimaryMonitor())) {
            x = std::max(0, (mode->width - static_cast<int>(width)) / 2);
            y = std::max(0, (mode->height - static_cast<int>(height)) / 2);
        }
    } else {
        glfwGetWindowPos(window_.get(), &x, &y);
    }
    if (glfwGetWindowAttrib(window_.get(), GLFW_MAXIMIZED)) glfwRestoreWindow(window_.get());
    glfwSetWindowMonitor(window_.get(), nullptr, x, y, static_cast<int>(width),
                         static_cast<int>(height), GLFW_DONT_CARE);
    glfwSetWindowAttrib(window_.get(), GLFW_DECORATED, GLFW_TRUE);
    if (place.maximized) glfwMaximizeWindow(window_.get());
}

bool Renderer::fullscreen() const {
#ifdef __APPLE__
    return window_ && (windowed_pending_ || native_fullscreen_request_.value_or(
                                                platform::native_fullscreen(window_.get())));
#else
    return window_ && glfwGetWindowMonitor(window_.get()) != nullptr;
#endif
}

std::vector<std::array<u32, 3>> Renderer::display_modes() const {
    std::vector<std::array<u32, 3>> out;
    GLFWmonitor* monitor = glfwGetPrimaryMonitor();
    if (!monitor) return out;
    int count = 0;
    const GLFWvidmode* modes = glfwGetVideoModes(monitor, &count);
    for (int i = 0; modes && i < count; ++i) {
        out.push_back({static_cast<u32>(modes[i].width), static_cast<u32>(modes[i].height),
                       static_cast<u32>(modes[i].refreshRate)});
    }
    return out;
}

std::optional<Renderer::WindowGeometry> Renderer::windowed_geometry() const {
    if (!window_ || fullscreen()) return std::nullopt;
    WindowGeometry g;
    int w = 0;
    int h = 0;
    glfwGetWindowPos(window_.get(), &g.x, &g.y);
    glfwGetWindowSize(window_.get(), &w, &h);
    g.width = static_cast<u32>(std::max(w, 0));
    g.height = static_cast<u32>(std::max(h, 0));
    g.maximized = glfwGetWindowAttrib(window_.get(), GLFW_MAXIMIZED) != 0;
    return g;
}

void Renderer::set_cursor_clip(bool on) {
    // Moho clips only a windowed head (ClipCursor to its rect): GLFW's
    // captured cursor, which shows; the system's stays hidden while the
    // engine draws FA's
    cursor_clipped_ = on && window_ && !fullscreen();
    if (window_)
        glfwSetInputMode(window_.get(), GLFW_CURSOR,
                         cursor_clipped_      ? GLFW_CURSOR_CAPTURED
                         : system_cursor_set_ ? GLFW_CURSOR_NORMAL
                                              : GLFW_CURSOR_HIDDEN);
}

void Renderer::update_system_cursor(lua_State* L) {
    // Moho's cursor is the system's: drawn by the OS, it keeps up with the
    // mouse and the desktop's own effects (KDE's shake-to-find enlarged a
    // hidden one, black). A capture has no OS cursor to show it.
    if (offscreen_ || !window_ || !L) return;
    std::string path;
    f32 hot_x = 0;
    f32 hot_y = 0;
    lua_pushstring(L, "__osc_active_cursor");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        const auto* cursor = static_cast<const ui::UIControl*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        if (cursor && cursor->cursor_visible()) {
            path = cursor->cursor_texture();
            hot_x = cursor->cursor_hotspot_x();
            hot_y = cursor->cursor_hotspot_y();
        }
    }
    lua_pop(L, 1);
    const std::string key =
        path.empty() ? std::string() : fmt::format("{}|{}|{}", path, hot_x, hot_y);
    if (key == system_cursor_key_ && (key.empty() || system_cursor_set_)) return;
    system_cursor_key_ = key;
    GLFWcursor* made = nullptr;
    if (!key.empty()) {
        if (auto it = system_cursors_.find(key); it != system_cursors_.end()) {
            made = it->second;
        } else if (vfs_) {
            if (const auto file = vfs_->read_file(path)) {
                u32 w = 0;
                u32 h = 0;
                if (auto rgba = dds_to_rgba(*file, w, h)) {
                    GLFWimage image{static_cast<int>(w), static_cast<int>(h), rgba->data()};
                    made =
                        glfwCreateCursor(&image, static_cast<int>(hot_x), static_cast<int>(hot_y));
                }
            }
            system_cursors_[key] = made; // a failure too: drawn by the engine
        }
    }
    system_cursor_set_ = made != nullptr;
    // Without one (none set, or its image not to be made), the engine draws it
    ui_renderer_.set_draw_cursor(!system_cursor_set_);
    if (made) glfwSetCursor(window_.get(), made);
    set_cursor_clip(cursor_clipped_);
}

bool Renderer::system_cursor_shown() const {
    return window_ && glfwGetInputMode(window_.get(), GLFW_CURSOR) == GLFW_CURSOR_NORMAL;
}

void Renderer::set_vsync(bool on) {
    if (vsync_ == on) return;
    vsync_ = on;
    swapchain_stale_ = true;
}

bool Renderer::is_mouse_pressed(int glfw_button) const {
    if (scripted_pointer_) {
        return glfw_button >= 0 && glfw_button < 32 &&
               (scripted_pointer_->buttons & (1u << glfw_button)) != 0;
    }
    return window_ && glfwGetMouseButton(window_.get(), glfw_button) == GLFW_PRESS;
}

void Renderer::flush_events() {
    if (window_) {
        glfwPollEvents();
    }
    ui_dispatch_.drop_pending_events();
}

void Renderer::poll_events(f64 dt) {
    if (!window_) return;
    glfwPollEvents();
    settle_native_fullscreen();

    // The world view's camera, before input picks this frame: its moves,
    // then its basis (a pan has moved the target)
    const std::vector<SceneView> views = drawn_views();
    if (views.size() < 2) {
        camera_.set_viewport(static_cast<f32>(window_width_), static_cast<f32>(window_height_));
        // Its clocks: the system's, and the game's
        camera_.set_clocks(glfwGetTime(), camera_game_time_);
        CameraInput in = camera_input();
        if (over_minimap(in)) {
            camera_.set_mouse_enabled(false);
        }
        camera_.apply(in, dt);
        drive_minimap_cameras(in, dt);
        settle_scrub(with_minimaps(views));
        return;
    }
    // Each view's camera takes the mouse over it; only the one that GetsGlobalCameraCommands
    // takes the keys' and the screen edges' pans and spins (CUIWorldView::Frame)
    CameraInput in = camera_input();
    const bool minimap = over_minimap(in);
    for (const SceneView& v : views) {
        Camera& c = *v.camera;
        if (&c != &camera_) {
            c.copy_options(camera_);
            const auto& rect = camera_.playable_rect();
            c.set_playable_rect(rect[0], rect[1], rect[2], rect[3]);
        }
        c.set_viewport(v.w, v.h);
        c.set_clocks(glfwGetTime(), camera_game_time_);
        c.set_mouse_enabled(!mouse_over_ui_ && !minimap && v.contains(in.mouse_x, in.mouse_y));
        if (!c.input_enabled()) {
            c.frame(dt);
            continue;
        }
        CameraInput own = in;
        own.mouse_x -= v.x;
        own.mouse_y -= v.y;
        if (!v.global_camera_commands) {
            own.up = own.down = own.left = own.right = false;
            own.insert = own.del = false;
            own.at_left = own.at_right = own.at_top = own.at_bottom = false;
        }
        c.apply(own, dt);
    }
    drive_minimap_cameras(in, dt);
    settle_scrub(with_minimaps(views));
}

CameraInput Renderer::camera_input() {
    CameraInput in = camera_.read_input(window_.get());
    in.nis = nis_mode_;
    if (scripted_pointer_) {
        const auto at = core::ui_to_pixels(scripted_pointer_->x, scripted_pointer_->y, ui_scale_);
        in.mouse_x = static_cast<f32>(at[0]);
        in.mouse_y = static_cast<f32>(at[1]);
        in.middle = (scripted_pointer_->buttons & (1u << GLFW_MOUSE_BUTTON_MIDDLE)) != 0;
    }
    take_scrub(in);
    return in;
}

bool Renderer::over_minimap(const CameraInput& in) const {
    return !mouse_over_ui_ &&
           std::any_of(minimap_views_.begin(), minimap_views_.end(),
                       [&](const SceneView& v) { return v.contains(in.mouse_x, in.mouse_y); });
}

void Renderer::drive_minimap_cameras(const CameraInput& in, f64 dt) {
    for (const SceneView& v : minimap_views_) {
        Camera& c = *v.camera;
        c.copy_options(camera_);
        const auto& rect = camera_.playable_rect();
        c.set_playable_rect(rect[0], rect[1], rect[2], rect[3]);
        c.set_viewport(v.w, v.h);
        c.set_clocks(glfwGetTime(), camera_game_time_);
        c.set_mouse_enabled(!mouse_over_ui_ && v.contains(in.mouse_x, in.mouse_y));
        CameraInput own = in;
        own.mouse_x -= v.x;
        own.mouse_y -= v.y;
        own.up = own.down = own.left = own.right = false;
        own.insert = own.del = own.space = false;
        own.at_left = own.at_right = own.at_top = own.at_bottom = false;
        c.apply(own, dt);
    }
}

std::vector<SceneView> Renderer::with_minimaps(std::vector<SceneView> views) const {
    views.insert(views.end(), minimap_views_.begin(), minimap_views_.end());
    return views;
}

void Renderer::take_scrub(CameraInput& in) {
    if (!scrub_ || !window_) return;
    int ww = 0;
    int wh = 0;
    int fw = 0;
    int fh = 0;
    glfwGetWindowSize(window_.get(), &ww, &wh);
    glfwGetFramebufferSize(window_.get(), &fw, &fh);
    // Its motion from where it landed is the drag's, and it goes back to the
    // pin; read again, it is where it landed (a platform that can't move it
    // leaves it free, and the motion is still its own)
    f64 x = 0;
    f64 y = 0;
    glfwGetCursorPos(window_.get(), &x, &y);
    const auto motion =
        core::to_framebuffer(x - scrub_->landed_x, y - scrub_->landed_y, ww, wh, fw, fh);
    glfwSetCursorPos(window_.get(), scrub_->anchor_x, scrub_->anchor_y);
    glfwGetCursorPos(window_.get(), &scrub_->landed_x, &scrub_->landed_y);
    const auto at = core::to_framebuffer(scrub_->landed_x, scrub_->landed_y, ww, wh, fw, fh);
    in.pinned = true;
    in.scrub_x = static_cast<f32>(motion[0]);
    in.scrub_y = static_cast<f32>(motion[1]);
    in.mouse_x = static_cast<f32>(at[0]);
    in.mouse_y = static_cast<f32>(at[1]);
    // Pinned, it is on none of the screen's edges
    in.at_left = in.at_right = in.at_top = in.at_bottom = false;
}

void Renderer::settle_scrub(const std::vector<SceneView>& views) {
    if (!window_) return;
    const auto scrubbing = std::find_if(views.begin(), views.end(),
                                        [](const SceneView& v) { return v.camera->scrubs(); });
    if (scrubbing != views.end() && !scrub_) {
        // func_StartMouseScrubbing(true): where the pointer is, kept, and the
        // pointer to the view's centre
        int ww = 0;
        int wh = 0;
        int fw = 0;
        int fh = 0;
        glfwGetWindowSize(window_.get(), &ww, &wh);
        glfwGetFramebufferSize(window_.get(), &fw, &fh);
        const f64 sx = fw > 0 ? static_cast<f64>(ww) / fw : 1.0;
        const f64 sy = fh > 0 ? static_cast<f64>(wh) / fh : 1.0;
        MouseScrub pin;
        glfwGetCursorPos(window_.get(), &pin.start_x, &pin.start_y);
        pin.anchor_x = (scrubbing->x + scrubbing->w * 0.5) * sx;
        pin.anchor_y = (scrubbing->y + scrubbing->h * 0.5) * sy;
        glfwSetCursorPos(window_.get(), pin.anchor_x, pin.anchor_y);
        glfwGetCursorPos(window_.get(), &pin.landed_x, &pin.landed_y);
        scrub_ = pin;
        scrub_change_ = true;
    } else if (scrubbing == views.end() && scrub_) {
        // func_StartMouseScrubbing(false): the pointer back where it was
        glfwSetCursorPos(window_.get(), scrub_->start_x, scrub_->start_y);
        scrub_.reset();
        scrub_change_ = false;
    }
}

void Renderer::write_bone_descriptor(u32 fi) {
    VkDescriptorBufferInfo buf_info{};
    buf_info.buffer = unit_renderer_.bone_ssbo_buffer(fi);
    buf_info.offset = 0;
    buf_info.range = VK_WHOLE_SIZE;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = bone_ds_[fi];
    write.dstBinding = 0;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.descriptorCount = 1;
    write.pBufferInfo = &buf_info;
    vkc::update_descriptor_sets(device_, 1, &write, 0, nullptr);
    bone_ds_generation_[fi] = unit_renderer_.bone_ssbo_generation(fi);
}

void Renderer::write_minimap_bone_descriptor(u32 fi) {
    VkDescriptorBufferInfo buf_info{};
    buf_info.buffer = minimap_units_.bone_ssbo_buffer(fi);
    buf_info.offset = 0;
    buf_info.range = VK_WHOLE_SIZE;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = minimap_bone_ds_[fi];
    write.dstBinding = 0;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.descriptorCount = 1;
    write.pBufferInfo = &buf_info;
    vkc::update_descriptor_sets(device_, 1, &write, 0, nullptr);
    minimap_bone_ds_generation_[fi] = minimap_units_.bone_ssbo_generation(fi);
}

void Renderer::bind_mesh_environment(const map::ScmapEnvironment& environment) {
    // Each technique reflects the map's cube named by its "environment"
    // annotation -- "<default>", "<aeon>", "<seraphim>" -- falling back to the
    // map's "<default>", as Moho's GetEnvLookup does; Moho's own default cube
    // without one, and black if that fails too.
    const auto find = [&](const char* key) -> std::string {
        for (const auto& [name, file] : environment.cubemaps)
            if (name == key && !file.empty()) return file;
        return {};
    };
    std::string fallback = find("<default>");
    if (fallback.empty()) fallback = "/textures/environment/defaultenvcube.dds";
    const auto cube = [&](const char* key) {
        std::string path = find(key);
        if (path.empty()) path = fallback;
        VkImageView view = texture_cache_.get_cube_blocking(path);
        if (!view) view = texture_cache_.cube_fallback_view();
        spdlog::info("Environment cubemap {}: {}", key, path);
        return view;
    };
    const std::array<VkImageView, 3> cubes = {cube("<default>"), cube("<aeon>"),
                                              cube("<seraphim>")};
    // FA's fixed lookups (Moho binds them for every mesh).
    const auto lookup = [&](const char* path) {
        const GPUTexture* tex = texture_cache_.get_blocking(path);
        return tex ? tex->image.view : texture_cache_.fallback_view();
    };
    const std::array<VkImageView, 2> lookups = {lookup("/textures/engine/anisotropiclookup.dds"),
                                                lookup("/textures/engine/insectlookup.dds")};
    // And its dissolve noise (MeshRenderer::LoadGlobalTextures), which only
    // ClutterPS reads, through a linear, wrapping sampler
    VkImageView dissolve = lookup("/textures/environment/dissolve.dds");
    for (VkImageView v : cubes)
        if (!v) return;
    for (u32 f = 0; f < FRAMES_IN_FLIGHT; ++f) {
        if (!shadow_ds_[f]) continue;
        std::array<VkDescriptorImageInfo, 6> infos{};
        std::array<VkWriteDescriptorSet, 6> writes{};
        for (u32 i = 0; i < 6; ++i) {
            const bool noise = i == 5; // binding 9; the others 2-6
            infos[i].sampler = (i < 3 || noise) ? ui_sampler_ : lookup_sampler_;
            infos[i].imageView = i < 3 ? cubes[i] : (noise ? dissolve : lookups[i - 3]);
            infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = shadow_ds_[f];
            writes[i].dstBinding = noise ? 9 : 2 + i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &infos[i];
        }
        vkc::update_descriptor_sets(device_, static_cast<u32>(writes.size()), writes.data(), 0,
                                    nullptr);
    }
}

MeshTechnique Renderer::mesh_technique(const std::string& blueprint_id, lua_State* L) {
    const GPUMesh* mesh = mesh_cache_.get(blueprint_id, L);
    return mesh ? mesh->technique : MeshTechnique::Unit;
}

// --- Vulkan validation messages ---

std::atomic<u32> Renderer::validation_errors_{0};

VkBool32 VKAPI_CALL Renderer::vulkan_debug_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void* /*user*/) {
    const char* msg = data && data->pMessage ? data->pMessage : "(no message)";
    const char* id = data && data->pMessageIdName ? data->pMessageIdName : "-";
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        ++validation_errors_;
        spdlog::error("Vulkan validation [{}]: {}", id, msg);
    } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        spdlog::warn("Vulkan validation [{}]: {}", id, msg);
    }
    return VK_FALSE; // never abort the call
}

// --- Frame capture (screenshots / golden images) ---

bool Renderer::request_capture(CaptureCallback on_captured) {
    if (!capture_supported_) return false;
    pending_capture_ = std::move(on_captured);
    return true;
}

bool Renderer::record_capture(VkCommandBuffer cmd, u32 image_index) {
    if (!pending_capture_ || !capture_supported_ ||
        image_index >= swapchain_images_.size()) {
        return false;
    }

    const VkDeviceSize size =
        static_cast<VkDeviceSize>(window_width_) * window_height_ * 4;
    if (capture_buf_size_ != size) {
        if (capture_buf_.buffer) {
            vmaDestroyBuffer(allocator_, capture_buf_.buffer, capture_buf_.allocation);
            capture_buf_ = {};
        }
        VkBufferCreateInfo buf_ci{};
        buf_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buf_ci.size = size;
        buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo alloc_ci{};
        alloc_ci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
        if (vmaCreateBuffer(allocator_, &buf_ci, &alloc_ci, &capture_buf_.buffer,
                            &capture_buf_.allocation, nullptr) != VK_SUCCESS) {
            spdlog::error("Frame capture: failed to create readback buffer");
            capture_buf_ = {};
            capture_buf_size_ = 0;
            pending_capture_ = nullptr;
            return false;
        }
        capture_buf_size_ = size;
    }

    VkImage image = swapchain_images_[image_index];
    VkImageMemoryBarrier to_transfer{};
    to_transfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_transfer.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    to_transfer.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; // final pass layout
    to_transfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_transfer.image = image;
    to_transfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_transfer);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {window_width_, window_height_, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           capture_buf_.buffer, 1, &region);

    VkImageMemoryBarrier to_present = to_transfer;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    to_present.dstAccessMask = 0;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_present);
    return true;
}

void Renderer::deliver_capture() {
    // Capture is a test/debug path; stalling the queue keeps it simple.
    vkQueueWaitIdle(graphics_queue_);

    ImageRGBA8 image;
    image.width = window_width_;
    image.height = window_height_;
    image.pixels.resize(static_cast<size_t>(capture_buf_size_));

    void* mapped = nullptr;
    if (vmaMapMemory(allocator_, capture_buf_.allocation, &mapped) != VK_SUCCESS) {
        spdlog::error("Frame capture: failed to map readback buffer");
        pending_capture_ = nullptr;
        return;
    }
    vmaInvalidateAllocation(allocator_, capture_buf_.allocation, 0, VK_WHOLE_SIZE);
    std::memcpy(image.pixels.data(), mapped, image.pixels.size());
    vmaUnmapMemory(allocator_, capture_buf_.allocation);

    const bool bgra = swapchain_format_ == VK_FORMAT_B8G8R8A8_UNORM ||
                      swapchain_format_ == VK_FORMAT_B8G8R8A8_SRGB;
    for (size_t i = 0; i < image.pixels.size(); i += 4) {
        if (bgra) std::swap(image.pixels[i], image.pixels[i + 2]);
        image.pixels[i + 3] = 255; // swapchain alpha is meaningless
    }

    auto callback = std::move(pending_capture_);
    pending_capture_ = nullptr;
    callback(std::move(image));
}

bool Renderer::record_scene_capture(VkCommandBuffer cmd) {
    if (!pending_scene_capture_ || !frame_.scene_color().image) return false;
    const VkDeviceSize size = static_cast<VkDeviceSize>(window_width_) * window_height_ * 4;
    if (scene_capture_buf_size_ != size) {
        if (scene_capture_buf_.buffer)
            vmaDestroyBuffer(allocator_, scene_capture_buf_.buffer, scene_capture_buf_.allocation);
        scene_capture_buf_ = {};
        scene_capture_buf_size_ = 0;
        VkBufferCreateInfo buf_ci{};
        buf_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buf_ci.size = size;
        buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo alloc_ci{};
        alloc_ci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
        if (vmaCreateBuffer(allocator_, &buf_ci, &alloc_ci, &scene_capture_buf_.buffer,
                            &scene_capture_buf_.allocation, nullptr) != VK_SUCCESS) {
            spdlog::error("Scene capture: failed to create readback buffer");
            pending_scene_capture_ = nullptr;
            return false;
        }
        scene_capture_buf_size_ = size;
    }
    // The finished scene (SHADER_READ_ONLY, as the bloom and the composite
    // read it) copied out, and back for them.
    VkImageMemoryBarrier to_src{};
    to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    to_src.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.image = frame_.scene_color().image;
    to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {window_width_, window_height_, 1};
    vkCmdCopyImageToBuffer(cmd, frame_.scene_color().image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           scene_capture_buf_.buffer, 1, &region);
    VkImageMemoryBarrier back = to_src;
    back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    back.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &back);
    return true;
}

void Renderer::set_volume_heights(const map::Heightmap& h) {
    f32 lowest = h.max_height();
    for (u32 gz = 0; gz < h.grid_height(); ++gz)
        for (u32 gx = 0; gx < h.grid_width(); ++gx)
            lowest = std::min(lowest, h.get_height_at_grid(gx, gz));
    range_renderer_.set_heights(lowest, h.max_height());
    minimap_ranges_.set_heights(lowest, h.max_height());
    minimap_vision_.set_heights(lowest, h.max_height());
    main_frame_ranges_.set_heights(lowest, h.max_height());
    vision_renderer_.set_heights(lowest, h.max_height());
    const auto map_w = static_cast<f32>(h.map_width());
    const auto map_h = static_cast<f32>(h.map_height());
    minimap_vision_.set_extent(map_w, map_h);
    vision_renderer_.set_extent(map_w, map_h);
    cartographic_.set_volume_heights(lowest - 5.0f, h.max_height());
}

Renderer::MinimapCacheKey Renderer::make_minimap_cache_key(
    const sim::FrameView& view, const CartographicRenderer::View& frame, f32 lod_scale,
    const BuildGhost* ghost, const std::unordered_set<sim::EntityId>* selected_ids) const {
    MinimapCacheKey key;
    if (const sim::WorldSnapshot* cur = view.cur()) {
        key.snapshot_serial = cur->serial;
        key.tick = cur->tick;
        key.fog_on = fog_enabled_ && player_army_ >= 0 && cur->sight.army == player_army_ &&
                     !cur->sight.everywhere;
    }
    key.view_width = frame.width;
    key.view_height = frame.height;
    key.x0 = frame.x0;
    key.z0 = frame.z0;
    key.x1 = frame.x1;
    key.z1 = frame.z1;
    key.lod_scale = lod_scale;
    key.default_mini_lod = ui::WorldView::default_mini_lod();
    const auto& cam_rect = view_camera_->playable_rect();
    key.ring_span = std::max(cam_rect[2] - cam_rect[0], cam_rect[3] - cam_rect[1]);
    key.faf_exe = faf_exe_;
    key.player_army = player_army_;
    key.fidelity = fidelity();
    key.playable_boundary = playable_boundary_;
    if (const auto& pr = playable_rect_.rect()) {
        key.has_playable_rect = true;
        key.pr_x0 = pr->x0;
        key.pr_z0 = pr->z0;
        key.pr_x1 = pr->x1;
        key.pr_z1 = pr->z1;
    }
    if (terrain_) {
        key.ground_flattenings = terrain_->flattenings().size();
        key.ground_resets = terrain_->flattenings_resets();
    }
    key.hovered = hovered_;
    if (selected_ids && !selected_ids->empty()) {
        key.selection_count = selected_ids->size();
        u64 x = 0;
        u64 s = 0;
        for (sim::EntityId id : *selected_ids) {
            u64 h = id.key();
            h ^= h >> 30u;
            h *= 0xBF58476D1CE4E5B9ULL;
            h ^= h >> 27u;
            h *= 0x94D049BB133111EBULL;
            x ^= h;
            s += h;
        }
        key.selection_xor = x;
        key.selection_sum = s;
    }
    if (ghost) {
        key.has_ghost = true;
        key.ghost_bp = ghost->blueprint_id;
        key.ghost_x = ghost->cursor_x;
        key.ghost_z = ghost->cursor_z;
    }
    if (range_overlays_) {
        u64 h = 1469598103934665603ULL;
        const auto mix_bytes = [&h](const void* p, size_t n) {
            const auto* b = static_cast<const unsigned char*>(p);
            for (size_t i = 0; i < n; ++i) {
                h ^= b[i];
                h *= 1099511628211ULL;
            }
        };
        const auto mix_val = [&](const auto& v) { mix_bytes(&v, sizeof(v)); };
        const auto& st = range_overlays_->settings();
        mix_val(st.render_selected);
        mix_val(st.render_highlighted);
        mix_val(st.render_build);
        mix_val(st.fill);
        mix_val(st.inner_thickness_coeff);
        mix_val(st.outer_thickness_coeff);
        mix_val(st.enabled);
        for (const std::string& f : range_overlays_->filters()) {
            const size_t len = f.size();
            mix_val(len);
            mix_bytes(f.data(), len);
        }
        for (const auto& [name, prof] : range_overlays_->profiles()) {
            const size_t len = name.size();
            mix_val(len);
            mix_bytes(name.data(), len);
            mix_val(prof.normal);
            mix_val(prof.selected);
            mix_val(prof.rollover);
            mix_val(prof.inner);
            mix_val(prof.outer);
        }
        key.range_digest = h;
    }
    return key;
}

void Renderer::update_minimap_overlays(const sim::FrameView& view, const BuildGhost* ghost,
                                       lua_State* L,
                                       const std::unordered_set<sim::EntityId>* selected_ids,
                                       f32 span, u32 fi) {
    const Frustum frustum(cartographic_.view_proj(*cartographic_view_));
    const RangeScene scene =
        collect_range_scene(*range_overlays_, view, frustum, player_army_, selected_ids, hovered_,
                            ghost ? &ghost->blueprint_id : nullptr, ghost ? ghost->cursor_x : 0.0f,
                            ghost ? ghost->cursor_z : 0.0f, range_blueprints_, L);
    minimap_ranges_.update(range_batches(*range_overlays_, scene), range_overlays_->settings(),
                           span, minimap_zoom_ratio_, fi);
}

MinimapWorld Renderer::minimap_world(const ui::WorldView& wv, const MapArea& shown) {
    const auto map_w = static_cast<f32>(terrain_->map_width());
    const auto map_h = static_cast<f32>(terrain_->map_height());
    Camera* own = wv.own_camera();
    if (!own) {
        return whole_map_world(shown.w, shown.h, map_w, map_h);
    }
    // CUIWorldView::DoRender.
    own->set_viewport(shown.w * ui_scale_, shown.h * ui_scale_);
    minimap_views_.push_back({own, shown.x * ui_scale_, shown.y * ui_scale_, shown.w * ui_scale_,
                              shown.h * ui_scale_, false, true, &wv});
    minimap_zoom_ratio_ = own->zoom() / own->max_zoom();
    return camera_world(*own);
}

void Renderer::update_fog(const sim::FrameView& view, u32 fi) {
    // None for an observer (no focus army: RenderFogOfWar isn't given the
    // vision renderer) or with no fog of war
    const sim::WorldSnapshot* cur = view.cur();
    fog_on_ = fog_enabled_ && player_army_ >= 0 && cur && cur->sight.army == player_army_ &&
              !cur->sight.everywhere;
    // The world's, and the cartographic frames' (the minimap's, a main
    // view's): share the single 1024x1024 mask recorded on vision_renderer_.
    if (fog_on_) {
        const u64 serial = cur->serial;
        if (serial == 0 || serial != fog_circles_serial_ || player_army_ != fog_circles_army_) {
            fog_circles_ = vision_circles(view, player_army_);
            fog_circles_serial_ = serial;
            fog_circles_army_ = player_army_;
        }
        vision_renderer_.update(fog_circles_, fi, serial, player_army_);
    } else {
        fog_circles_.clear();
        fog_circles_serial_ = 0;
        fog_circles_army_ = -2;
        vision_renderer_.set_off();
        minimap_vision_.set_off();
    }
}

void Renderer::draw_minimap_overlays(VkCommandBuffer cmd, const f32* view_proj,
                                     const VkRect2D& area, u32 fi) const {
    // Cartographic::Render's order: the range rings, then the fog
    minimap_ranges_.render(cmd, area, view_proj, fi);
    minimap_vision_.render(cmd, area, view_proj, fi);
    frame_boundary_.render(cmd, area, view_proj);
}

std::optional<Renderer::CartographicImages>
Renderer::capture_cartographic(const map::Terrain& terrain, const CartographicRenderer::View& view,
                               const CartographicOverlayInput* overlays, bool with_meshes) {
    if (!device_ || view.width == 0 || view.height == 0) return std::nullopt;
    vkQueueWaitIdle(graphics_queue_);
    cartographic_.build(terrain, texture_cache_);
    has_active_carto_ = false;
    minimap_record_slot_.reset();
    if (!cartographic_.ready()) return std::nullopt;
    if (overlays) {
        set_volume_heights(terrain.heightmap());
        minimap_ranges_.update(overlays->rings, range_overlays_->settings(), overlays->ring_span,
                               1.0f, 0);
        if (overlays->fog) minimap_vision_.update(*overlays->fog, 0);
        else minimap_vision_.set_off();
    }

    const VkDeviceSize image_bytes = static_cast<VkDeviceSize>(view.width) * view.height * 4;
    VkBufferCreateInfo buf_ci{};
    buf_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_ci.size = image_bytes * 2;
    buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo alloc_ci{};
    alloc_ci.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
    AllocatedBuffer readback{};
    if (vmaCreateBuffer(allocator_, &buf_ci, &alloc_ci, &readback.buffer, &readback.allocation,
                        nullptr) != VK_SUCCESS)
        return std::nullopt;

    VkCommandBufferAllocateInfo cmd_ai{};
    cmd_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmd_ai.commandPool = cmd_pool_;
    cmd_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd_ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(device_, &cmd_ai, &cmd);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    CartographicRenderer::Overlays draw_overlays;
    if (overlays) {
        draw_overlays = [&](VkCommandBuffer c, const f32* vp, const VkRect2D& area) {
            draw_minimap_overlays(c, vp, area, 0);
        };
    }
    CartographicRenderer::Meshes draw_meshes_into;
    if (with_meshes) {
        if (record_dispatch_) clear_group_dispatch(minimap_units_);
        // The last frame's gather, from its slot's instances and bones
        draw_meshes_into = [&](VkCommandBuffer c, const f32* vp) {
            draw_minimap_meshes(c, minimap_fi_, vp);
        };
    }
    if (overlays && overlays->fog) {
        minimap_vision_.record_mask(cmd, 0);
    }
    cartographic_.record(cmd, 0, view, draw_overlays, draw_meshes_into);
    // Both stages (shader-readable) copied out
    const std::array<VkImage, 2> images = {cartographic_.frame(0).image,
                                           cartographic_.output(0).image};
    for (size_t i = 0; i < images.size(); ++i) {
        VkImageMemoryBarrier to_src{};
        to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        to_src.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.image = images[i];
        to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);
        VkBufferImageCopy region{};
        region.bufferOffset = image_bytes * i;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {view.width, view.height, 1};
        vkCmdCopyImageToBuffer(cmd, images[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.buffer, 1, &region);
        VkImageMemoryBarrier back = to_src;
        back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        back.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &back);
    }
    vkEndCommandBuffer(cmd);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    uploads_.submit();
    vkQueueSubmit(graphics_queue_, 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(graphics_queue_);
    vkFreeCommandBuffers(device_, cmd_pool_, 1, &cmd);

    CartographicImages out;
    out.width = view.width;
    out.height = view.height;
    void* mapped = nullptr;
    if (vmaMapMemory(allocator_, readback.allocation, &mapped) == VK_SUCCESS) {
        vmaInvalidateAllocation(allocator_, readback.allocation, 0, VK_WHOLE_SIZE);
        const auto* bytes = static_cast<const u8*>(mapped);
        out.frame.assign(bytes, bytes + image_bytes);
        out.output.assign(bytes + image_bytes, bytes + 2 * image_bytes);
        vmaUnmapMemory(allocator_, readback.allocation);
    }
    vmaDestroyBuffer(allocator_, readback.buffer, readback.allocation);
    if (out.frame.empty()) return std::nullopt;
    return out;
}

void Renderer::deliver_scene_capture() {
    // A test path: stalling the queue keeps it simple.
    vkQueueWaitIdle(graphics_queue_);
    SceneImage image;
    image.width = window_width_;
    image.height = window_height_;
    const size_t count = static_cast<size_t>(window_width_) * window_height_ * 4;
    image.rgba.resize(count);
    void* mapped = nullptr;
    if (vmaMapMemory(allocator_, scene_capture_buf_.allocation, &mapped) != VK_SUCCESS) {
        spdlog::error("Scene capture: failed to map readback buffer");
        pending_scene_capture_ = nullptr;
        return;
    }
    vmaInvalidateAllocation(allocator_, scene_capture_buf_.allocation, 0, VK_WHOLE_SIZE);
    // R8G8B8A8_UNORM: each byte over 255.
    const auto* bytes = static_cast<const u8*>(mapped);
    for (size_t i = 0; i < count; ++i) image.rgba[i] = static_cast<f32>(bytes[i]) / 255.0f;
    vmaUnmapMemory(allocator_, scene_capture_buf_.allocation);
    auto callback = std::move(pending_scene_capture_);
    pending_scene_capture_ = nullptr;
    callback(std::move(image));
}

void Renderer::note_device_lost(const char* where) {
    if (device_lost_) return;
    device_lost_ = true;
    spdlog::error("Vulkan device lost (VK_ERROR_DEVICE_LOST) during {}; halting rendering", where);
}

bool Renderer::begin_frame_slot(u32 fi, u32& image_index) {
    if (device_lost_) return false;
    // Never an endless wait: a window the compositor isn't showing (alt-tabbed
    // away on NVIDIA's Wayland driver, where FIFO presentation waits on the
    // compositor) can get no image back, nor its last frame's semaphore
    // signalled, for as long as it stays hidden. Waiting forever froze the
    // game's loop with it -- its input, its sim and a network game's
    // lockstep. A frame that can't start is skipped instead.
    constexpr u64 kWaitNs = 100'000'000; // 0.1 s
    const VkResult fence_res = vkWaitForFences(device_, 1, &render_fence_[fi], VK_TRUE, kWaitNs);
    if (fence_res == VK_ERROR_DEVICE_LOST) {
        note_device_lost("vkWaitForFences");
        return false;
    }
    if (fence_res != VK_SUCCESS) {
        return false;
    }
    // The GPU's figures for the frame that last used this slot (M223b)
    gpu_queries_.collect(device_, fi);

    // A resized window, a vsync change, or a previously failed swapchain rebuild
    if (swapchain_stale_ || swapchain_ == VK_NULL_HANDLE) recreate_swapchain();
    if (device_lost_ || swapchain_stale_ || swapchain_ == VK_NULL_HANDLE) return false;

    const VkResult acquired = vkAcquireNextImageKHR(
        device_, swapchain_, kWaitNs, present_semaphore_[fi], VK_NULL_HANDLE, &image_index);
    if (acquired == VK_ERROR_DEVICE_LOST) {
        note_device_lost("vkAcquireNextImageKHR");
        return false;
    }
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        return false;
    }
    return acquired == VK_SUCCESS || acquired == VK_SUBOPTIMAL_KHR;
}

void Renderer::recreate_swapchain() {
    if (device_lost_) return;
    swapchain_stale_ = false;
    // A minimized window (a zero-sized framebuffer, on X11) has nothing to
    // draw to: keep the old swapchain and try again on a later frame,
    // without waiting here -- the game runs on while minimized.
    int w = 0, h = 0;
    glfwGetFramebufferSize(window_.get(), &w, &h);
    if (w == 0 || h == 0) {
        swapchain_stale_ = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return;
    }

    if (vkDeviceWaitIdle(device_) == VK_ERROR_DEVICE_LOST) {
        note_device_lost("vkDeviceWaitIdle");
        return;
    }

    // Destroy the frame's targets (they depend on window size)
    vision_renderer_.set_depth_target(VK_FORMAT_UNDEFINED, VK_NULL_HANDLE);
    destroy_frame_targets();

    // Destroy old framebuffers and depth image (null handles immediately to
    // avoid double-free if swapchain recreation fails before rebuilding them)
    for (auto fb : framebuffers_)
        vkDestroyFramebuffer(device_, fb, nullptr);
    framebuffers_.clear();

    if (depth_only_view_) {
        vkDestroyImageView(device_, depth_only_view_, nullptr);
        depth_only_view_ = VK_NULL_HANDLE;
    }
    if (depth_image_.view) {
        vkDestroyImageView(device_, depth_image_.view, nullptr);
        depth_image_.view = VK_NULL_HANDLE;
    }
    if (depth_image_.image) {
        vmaDestroyImage(allocator_, depth_image_.image, depth_image_.allocation);
        depth_image_.image = VK_NULL_HANDLE;
        depth_image_.allocation = VK_NULL_HANDLE;
    }

    for (auto iv : swapchain_image_views_)
        vkDestroyImageView(device_, iv, nullptr);
    swapchain_image_views_.clear();

    // Save old swapchain handle (create_swapchain overwrites swapchain_)
    VkSwapchainKHR old_sc = swapchain_;

    // Recreate
    if (!create_swapchain(static_cast<u32>(w), static_cast<u32>(h))) {
        spdlog::error("recreate_swapchain: create_swapchain failed");
        if (old_sc != VK_NULL_HANDLE) vkDestroySwapchainKHR(device_, old_sc, nullptr);
        swapchain_ = VK_NULL_HANDLE;
        swapchain_stale_ = true;
        return;
    }

    // Destroy retired swapchain (spec requires explicit destroy after recreation)
    if (old_sc != VK_NULL_HANDLE)
        vkDestroySwapchainKHR(device_, old_sc, nullptr);
    create_depth_image();
    create_framebuffers();

    // Recreate the frame's targets at new resolution
    create_frame_targets();
    if (depth_only_view_) {
        vision_renderer_.set_depth_target(VK_FORMAT_R8G8B8A8_UNORM, depth_only_view_);
    }
    bloom_.create_pipelines(render_pass_, texture_ds_layout_);
}

void Renderer::shutdown() {
    if (!initialized_) return;

    uploads_.finish();
    vkDeviceWaitIdle(device_);

    // Terrain texture pool first (references image views owned by texture_cache_)
    if (terrain_tex_ds_pool_)
        vkDestroyDescriptorPool(device_, terrain_tex_ds_pool_, nullptr);
    destroy_terrain_strata_ubo();
    if (terrain_tex_ds_layout_)
        vkDestroyDescriptorSetLayout(device_, terrain_tex_ds_layout_, nullptr);

    // Sub-renderers
    terrain_mesh_.destroy(device_, allocator_);
    unit_renderer_.destroy(device_, allocator_);
    minimap_units_.destroy(device_, allocator_);
    water_renderer_.destroy(device_, allocator_);
    sky_renderer_.destroy(device_, allocator_);
    cartographic_.destroy();
    vision_renderer_.destroy(device_, allocator_);
    movie_textures_.destroy();
    ui_renderer_.destroy(device_, allocator_);
    overlay_renderer_.destroy(device_, allocator_);
    particle_renderer_.destroy(device_, allocator_);
    runtime_decals_.destroy(device_, allocator_);
    beam_renderer_.destroy(device_, allocator_);
    command_graph_renderer_.destroy(device_, allocator_);
    world_shapes_batch_.destroy(device_, allocator_);
    selection_renderer_.destroy(device_, allocator_);
    range_renderer_.destroy(device_, allocator_);
    minimap_ranges_.destroy(device_, allocator_);
    minimap_vision_.destroy(device_, allocator_);
    main_frame_ranges_.destroy(device_, allocator_);
    boundary_renderer_.destroy(device_);
    frame_boundary_.destroy(device_);
    resource_icon_renderer_.destroy(device_, allocator_);
    projectile_icon_renderer_.destroy(device_, allocator_);
    gpu_queries_.destroy(device_);
    trail_renderer_.destroy(device_, allocator_);
    minimap_renderer_.destroy(device_, allocator_);
    strategic_icon_renderer_.destroy(device_, allocator_);
    economy_overlay_renderer_.destroy(device_, allocator_);
    hud_renderer_.destroy(device_, allocator_);
    selection_info_renderer_.destroy(device_, allocator_);
    profile_overlay_.destroy(device_, allocator_);
    font_cache_.destroy(device_, allocator_);
    mesh_cache_.destroy(device_, allocator_);
    texture_cache_.destroy(device_, allocator_);
    uploads_.destroy();

    // Bone SSBO infrastructure
    if (bone_ds_pool_)
        vkDestroyDescriptorPool(device_, bone_ds_pool_, nullptr);
    if (bone_ds_layout_)
        vkDestroyDescriptorSetLayout(device_, bone_ds_layout_, nullptr);

    // Texture infrastructure
    if (texture_sampler_) vkDestroySampler(device_, texture_sampler_, nullptr);
    if (ui_sampler_) vkDestroySampler(device_, ui_sampler_, nullptr);
    if (lookup_sampler_) vkDestroySampler(device_, lookup_sampler_, nullptr);
    if (texture_ds_layout_)
        vkDestroyDescriptorSetLayout(device_, texture_ds_layout_, nullptr);

    destroy_decal_buffers();

    // Shadow infrastructure
    if (shadow_ds_pool_)
        vkDestroyDescriptorPool(device_, shadow_ds_pool_, nullptr);
    if (shadow_ds_layout_)
        vkDestroyDescriptorSetLayout(device_, shadow_ds_layout_, nullptr);
    shadow_casters_.destroy();
    shadow_map_.destroy();
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        if (light_ubo_[i].buffer)
            vmaDestroyBuffer(allocator_, light_ubo_[i].buffer, light_ubo_[i].allocation);
    }

    // The frame's targets
    destroy_frame_targets();

    // Pipelines
    vkDestroyPipeline(device_, terrain_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, terrain_layout_, nullptr);
    if (terrain_low_pipeline_) vkDestroyPipeline(device_, terrain_low_pipeline_, nullptr);
    if (terrain_low_layout_) vkDestroyPipelineLayout(device_, terrain_low_layout_, nullptr);
    if (terrain_skirt_pipeline_) {
        vkDestroyPipeline(device_, terrain_skirt_pipeline_, nullptr);
    }
    if (terrain_skirt_layout_) {
        vkDestroyPipelineLayout(device_, terrain_skirt_layout_, nullptr);
    }
    vkDestroyPipeline(device_, unit_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, unit_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_fade_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_fade_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_overlay_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_overlay_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_cube_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_cube_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_feedback_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_feedback_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_glow_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_glow_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_outer_cloud_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_outer_cloud_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_nuke_emp_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_nuke_emp_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_nuke_quantum_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_nuke_quantum_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_phalanx_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_phalanx_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_quantum_gate_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_quantum_gate_layout_, nullptr);
    vkDestroyPipeline(device_, mesh_explosion_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, mesh_explosion_layout_, nullptr);
    for (u32 i = 0; i < kShieldStates; ++i) {
        vkDestroyPipeline(device_, shield_pipelines_[i], nullptr);
        vkDestroyPipelineLayout(device_, shield_layouts_[i], nullptr);
    }
    for (u32 i = 0; i < kCartographicMeshStates; ++i) {
        vkDestroyPipeline(device_, cartographic_mesh_pipelines_[i], nullptr);
        vkDestroyPipelineLayout(device_, cartographic_mesh_layouts_[i], nullptr);
        vkDestroyPipeline(device_, minimap_mesh_pipelines_[i], nullptr);
        vkDestroyPipelineLayout(device_, minimap_mesh_layouts_[i], nullptr);
    }
    vkDestroyPipeline(device_, decal_pipeline_, nullptr);
    vkDestroyPipelineLayout(device_, decal_layout_, nullptr);
    for (VkPipeline pipeline :
         {decal_glow_pipeline_, decal_glow_mask_pipeline_, decal_normal_pipeline_,
          terrain_normal_pipeline_, decal_water_pipeline_})
        if (pipeline) vkDestroyPipeline(device_, pipeline, nullptr);
    for (VkPipelineLayout layout :
         {decal_glow_layout_, decal_glow_mask_layout_, decal_normal_layout_, terrain_normal_layout_,
          decal_water_layout_})
        if (layout) vkDestroyPipelineLayout(device_, layout, nullptr);
    for (VkPipeline pipeline : {ui_pipeline_, scene_ui_pipeline_}) {
        if (pipeline) {
            vkDestroyPipeline(device_, pipeline, nullptr);
        }
    }
    for (VkPipelineLayout layout : {ui_layout_, scene_ui_layout_}) {
        if (layout) {
            vkDestroyPipelineLayout(device_, layout, nullptr);
        }
    }

    // Sync (per-frame)
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        vkDestroyFence(device_, render_fence_[i], nullptr);
        vkDestroySemaphore(device_, present_semaphore_[i], nullptr);
    }
    for (auto sem : render_finished_) vkDestroySemaphore(device_, sem, nullptr);
    render_finished_.clear();

    // Command pool
    vkDestroyCommandPool(device_, cmd_pool_, nullptr);

    // Framebuffers
    for (auto fb : framebuffers_)
        vkDestroyFramebuffer(device_, fb, nullptr);

    // Render pass
    vkDestroyRenderPass(device_, render_pass_, nullptr);

    // Depth image
    if (depth_only_view_) {
        vkDestroyImageView(device_, depth_only_view_, nullptr);
        depth_only_view_ = VK_NULL_HANDLE;
    }
    if (depth_image_.view) {
        vkDestroyImageView(device_, depth_image_.view, nullptr);
        depth_image_.view = VK_NULL_HANDLE;
    }
    if (depth_image_.image) {
        vmaDestroyImage(allocator_, depth_image_.image, depth_image_.allocation);
        depth_image_.image = VK_NULL_HANDLE;
        depth_image_.allocation = VK_NULL_HANDLE;
    }

    // Swapchain image views
    for (auto iv : swapchain_image_views_)
        vkDestroyImageView(device_, iv, nullptr);
    swapchain_image_views_.clear();

    // Swapchain
    if (swapchain_) {
        vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
    }

    if (scene_capture_buf_.buffer) {
        vmaDestroyBuffer(allocator_, scene_capture_buf_.buffer, scene_capture_buf_.allocation);
        scene_capture_buf_ = {};
    }
    if (capture_buf_.buffer) {
        vmaDestroyBuffer(allocator_, capture_buf_.buffer, capture_buf_.allocation);
        capture_buf_ = {};
    }

    // VMA
    vmaDestroyAllocator(allocator_);

    // Device & instance
    vkDestroyDevice(device_, nullptr);
    vkDestroySurfaceKHR(instance_, surface_, nullptr);

    vkb::destroy_debug_utils_messenger(instance_, debug_messenger_);
    vkDestroyInstance(instance_, nullptr);

    // GLFW
    for (auto& [key, cursor] : system_cursors_)
        if (cursor) glfwDestroyCursor(cursor);
    system_cursors_.clear();
    window_.reset();

    initialized_ = false;
    spdlog::info("Renderer shut down");
}

} // namespace osc::renderer
