#include "renderer/strategic_icon_renderer.hpp"
#include "renderer/render_scripts.hpp"
#include "renderer/shader_utils.hpp"
#include "blueprints/blueprint_store.hpp"
#include "renderer/vk_cmd.hpp"
#include "renderer/army_colors.hpp"
#include "renderer/camera.hpp"
#include "renderer/minimap_renderer.hpp"
#include "renderer/recon_view.hpp"
#include "renderer/texture_cache.hpp"
#include "sim/world_snapshot.hpp"

#include <lua.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iterator>

namespace osc::renderer {

namespace {

// 1:1 top-mip texel copy from any loaded GPUTexture (BC1/BC2/BC3/BGRA8/RGBA8)
// into a packed slot in the R8G8B8A8_UNORM runtime strategic icon atlas.
const char* const kAtlasBlitVert = R"glsl(
#version 450

layout(location = 0) out vec2 fragUV;

void main() {
    const vec2 corners[6] = vec2[](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
        vec2(0.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0)
    );
    vec2 p = corners[gl_VertexIndex];
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    fragUV = p;
}
)glsl";

const char* const kAtlasBlitFrag = R"glsl(
#version 450

layout(set = 0, binding = 0) uniform sampler2D srcTex;

layout(location = 0) in vec2 fragUV;
layout(location = 0) out vec4 outColor;

void main() {
    ivec2 size = textureSize(srcTex, 0);
    ivec2 tc = clamp(ivec2(fragUV * vec2(size)), ivec2(0), size - 1);
    outColor = texelFetch(srcTex, tc, 0);
}
)glsl";

u32 grow_icon_capacity(u32 current, u32 needed, u32 limit) {
    u32 cap = std::max(current, StrategicIconRenderer::INITIAL_ICON_QUADS);
    const u32 target = std::min(needed, limit);
    while (cap < target) {
        if (cap >= limit / 2) {
            cap = limit;
            break;
        }
        cap *= 2;
    }
    return cap;
}

VkRenderPass make_atlas_pass(VkDevice device, bool clear_first) {
    VkAttachmentDescription att{};
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = clear_first ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout =
        clear_first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    const VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;

    std::array<VkSubpassDependency, 2> deps{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    // The clear and the load pass share the atlas's framebuffer and pipeline: render pass
    // compatibility asks for identical dependencies, so both take the load pass's.
    deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].srcAccessMask = 0;
    deps[0].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo rp_ci{};
    rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_ci.attachmentCount = 1;
    rp_ci.pAttachments = &att;
    rp_ci.subpassCount = 1;
    rp_ci.pSubpasses = &subpass;
    rp_ci.dependencyCount = static_cast<u32>(deps.size());
    rp_ci.pDependencies = deps.data();

    VkRenderPass pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass(device, &rp_ci, nullptr, &pass) != VK_SUCCESS) {
        spdlog::error("StrategicIconRenderer: atlas render pass creation failed");
        return VK_NULL_HANDLE;
    }
    return pass;
}

} // namespace

static void get_army_color(const sim::EntityRecord& entity, const sim::FrameView& view,
                            f32& r, f32& g, f32& b) {
    i32 army = entity.army;
    if (const sim::ArmyRecord* brain = view.cur() ? view.cur()->army(army) : nullptr) {
        if (brain->has_color) {
            r = brain->r / 255.0f;
            g = brain->g / 255.0f;
            b = brain->b / 255.0f;
            return;
        }
        if (army < 8) {
            r = ARMY_COLORS[army][0];
            g = ARMY_COLORS[army][1];
            b = ARMY_COLORS[army][2];
            return;
        }
    }
    r = g = b = 0.7f;
}

void StrategicIconRenderer::init(VkDevice device, VmaAllocator allocator) {
    device_ = device;
    allocator_ = allocator;
    if (!allocator_) return;

    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        instance_cap_[i] = 0;
        (void)ensure_instance_capacity(i, INITIAL_ICON_QUADS);
    }
    ensure_icon_atlas_resources();
}

bool StrategicIconRenderer::ensure_instance_capacity(u32 fi, u32 needed) {
    if (!allocator_ || fi >= FRAMES_IN_FLIGHT) return false;
    const u32 target = std::min(needed, HARD_MAX_ICON_QUADS);
    if (target <= instance_cap_[fi] && instance_buf_[fi].buffer != VK_NULL_HANDLE) {
        return true;
    }
    const u32 new_cap = grow_icon_capacity(instance_cap_[fi], target, HARD_MAX_ICON_QUADS);

    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = static_cast<VkDeviceSize>(new_cap) * sizeof(UIInstance);
    buf_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

    VmaAllocationCreateInfo alloc_info{};
    alloc_info.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    alloc_info.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    alloc_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    AllocatedBuffer next{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator_, &buf_info, &alloc_info, &next.buffer, &next.allocation,
                        &info) != VK_SUCCESS) {
        spdlog::warn("StrategicIconRenderer: failed to grow instance buffer to {} quads", new_cap);
        return false;
    }

    if (instance_buf_[fi].buffer) {
        vmaDestroyBuffer(allocator_, instance_buf_[fi].buffer, instance_buf_[fi].allocation);
    }
    instance_buf_[fi] = next;
    instance_mapped_[fi] = info.pMappedData;
    instance_cap_[fi] = new_cap;
    return true;
}

void StrategicIconRenderer::ensure_icon_atlas_resources() {
    if (!device_ || !allocator_ || icon_atlas_pipeline_) return;

    VkImageCreateInfo img_ci{};
    img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    img_ci.extent = {kIconAtlasSize, kIconAtlasSize, 1};
    img_ci.mipLevels = 1;
    img_ci.arrayLayers = 1;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo img_alloc{};
    img_alloc.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    if (vmaCreateImage(allocator_, &img_ci, &img_alloc, &icon_atlas_image_.image,
                       &icon_atlas_image_.allocation, nullptr) != VK_SUCCESS) {
        spdlog::warn("StrategicIconRenderer: failed to create 2D icon atlas image");
        return;
    }

    VkImageViewCreateInfo view_ci{};
    view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_ci.image = icon_atlas_image_.image;
    view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &view_ci, nullptr, &icon_atlas_image_.view) != VK_SUCCESS) {
        destroy_icon_atlas();
        return;
    }

    icon_atlas_clear_pass_ = make_atlas_pass(device_, true);
    icon_atlas_load_pass_ = make_atlas_pass(device_, false);
    if (!icon_atlas_clear_pass_ || !icon_atlas_load_pass_) {
        destroy_icon_atlas();
        return;
    }

    VkFramebufferCreateInfo fb_ci{};
    fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb_ci.renderPass = icon_atlas_clear_pass_;
    fb_ci.attachmentCount = 1;
    fb_ci.pAttachments = &icon_atlas_image_.view;
    fb_ci.width = kIconAtlasSize;
    fb_ci.height = kIconAtlasSize;
    fb_ci.layers = 1;
    if (vkCreateFramebuffer(device_, &fb_ci, nullptr, &icon_atlas_fb_) != VK_SUCCESS) {
        destroy_icon_atlas();
        return;
    }

    // Structurally identical to TextureCache's texture_ds_layout_ (set 0, binding 0).
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dsl_ci{};
    dsl_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl_ci.bindingCount = 1;
    dsl_ci.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(device_, &dsl_ci, nullptr, &icon_atlas_ds_layout_) !=
        VK_SUCCESS) {
        destroy_icon_atlas();
        return;
    }

    VkPipelineLayoutCreateInfo pl_ci{};
    pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl_ci.setLayoutCount = 1;
    pl_ci.pSetLayouts = &icon_atlas_ds_layout_;
    if (vkCreatePipelineLayout(device_, &pl_ci, nullptr, &icon_atlas_pipeline_layout_) !=
        VK_SUCCESS) {
        destroy_icon_atlas();
        return;
    }

    VkShaderModule vert = compile_glsl(device_, kAtlasBlitVert, "icon_atlas_blit.vert", true);
    VkShaderModule frag = compile_glsl(device_, kAtlasBlitFrag, "icon_atlas_blit.frag", false);
    if (!vert || !frag) {
        if (vert) vkDestroyShaderModule(device_, vert, nullptr);
        if (frag) vkDestroyShaderModule(device_, frag, nullptr);
        destroy_icon_atlas();
        return;
    }

    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    const std::array<VkDynamicState, 2> dyn_states = {VK_DYNAMIC_STATE_VIEWPORT,
                                                      VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = static_cast<u32>(dyn_states.size());
    dyn.pDynamicStates = dyn_states.data();
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState att{};
    att.blendEnable = VK_FALSE;
    att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &att;

    VkGraphicsPipelineCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.stageCount = static_cast<u32>(stages.size());
    ci.pStages = stages.data();
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &raster;
    ci.pMultisampleState = &ms;
    ci.pColorBlendState = &blend;
    ci.pDynamicState = &dyn;
    ci.layout = icon_atlas_pipeline_layout_;
    ci.renderPass = icon_atlas_clear_pass_;

    if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr,
                                  &icon_atlas_pipeline_) != VK_SUCCESS) {
        spdlog::warn("StrategicIconRenderer: atlas blit pipeline creation failed");
        icon_atlas_pipeline_ = VK_NULL_HANDLE;
    }

    vkDestroyShaderModule(device_, vert, nullptr);
    vkDestroyShaderModule(device_, frag, nullptr);
    if (!icon_atlas_pipeline_) {
        destroy_icon_atlas();
    }
}

void StrategicIconRenderer::reset_atlas_tracking() {
    atlas_slots_.clear();
    pending_atlas_bakes_.clear();
    atlas_cursor_x_ = kIconAtlasGutter;
    atlas_cursor_y_ = kIconAtlasGutter;
    atlas_shelf_h_ = 0;
    packed_atlas_icons_ = 0;
    icon_atlas_initialized_ = false;
    clear_texture_pointers();
}

void StrategicIconRenderer::clear_texture_pointers() {
    for (auto& [k, bp] : icon_blueprints_) {
        bp.rest_tex = nullptr;
        bp.selected_tex = nullptr;
    }
    for (auto& [k, entry] : underlay_textures_) {
        entry.tex = nullptr;
    }
    generic_structure_tex_ = nullptr;
    generic_land_tex_ = nullptr;
    generic_naval_tex_ = nullptr;
    generic_air_tex_ = nullptr;
    pause_tex_ = nullptr;
    stunned_tex_ = nullptr;
}

void StrategicIconRenderer::ensure_icon_atlas_descriptor(TextureCache& tex_cache) {
    if (tex_cache_owner_ != &tex_cache) {
        if (tex_cache_owner_ != nullptr) {
            reset_atlas_tracking();
        }
        tex_cache_owner_ = &tex_cache;
        icon_atlas_ds_ = VK_NULL_HANDLE;
    }
    if (icon_atlas_image_.view && icon_atlas_pipeline_ && icon_atlas_ds_ == VK_NULL_HANDLE) {
        icon_atlas_ds_ = tex_cache.make_descriptor(icon_atlas_image_.view);
    }
}

void StrategicIconRenderer::destroy_icon_atlas() {
    if (device_) {
        if (icon_atlas_pipeline_) vkDestroyPipeline(device_, icon_atlas_pipeline_, nullptr);
        if (icon_atlas_pipeline_layout_)
            vkDestroyPipelineLayout(device_, icon_atlas_pipeline_layout_, nullptr);
        if (icon_atlas_ds_layout_)
            vkDestroyDescriptorSetLayout(device_, icon_atlas_ds_layout_, nullptr);
        if (icon_atlas_fb_) vkDestroyFramebuffer(device_, icon_atlas_fb_, nullptr);
        if (icon_atlas_clear_pass_) vkDestroyRenderPass(device_, icon_atlas_clear_pass_, nullptr);
        if (icon_atlas_load_pass_) vkDestroyRenderPass(device_, icon_atlas_load_pass_, nullptr);
        if (icon_atlas_image_.view) vkDestroyImageView(device_, icon_atlas_image_.view, nullptr);
    }
    if (allocator_ && icon_atlas_image_.image) {
        vmaDestroyImage(allocator_, icon_atlas_image_.image, icon_atlas_image_.allocation);
    }
    icon_atlas_pipeline_ = VK_NULL_HANDLE;
    icon_atlas_pipeline_layout_ = VK_NULL_HANDLE;
    icon_atlas_ds_layout_ = VK_NULL_HANDLE;
    icon_atlas_fb_ = VK_NULL_HANDLE;
    icon_atlas_clear_pass_ = VK_NULL_HANDLE;
    icon_atlas_load_pass_ = VK_NULL_HANDLE;
    icon_atlas_image_ = {};
    icon_atlas_ds_ = VK_NULL_HANDLE;
    tex_cache_owner_ = nullptr;
    reset_atlas_tracking();
}

void StrategicIconRenderer::destroy(VkDevice device, VmaAllocator allocator) {
    if (device) device_ = device;
    if (allocator) allocator_ = allocator;
    destroy_icon_atlas();
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        if (instance_buf_[i].buffer && allocator_) {
            vmaDestroyBuffer(allocator_, instance_buf_[i].buffer, instance_buf_[i].allocation);
        }
        instance_buf_[i] = {};
        instance_mapped_[i] = nullptr;
        instance_cap_[i] = 0;
    }
    device_ = VK_NULL_HANDLE;
    allocator_ = VK_NULL_HANDLE;
}

// --- Procedural icon atlas generation ---

// Draw a filled circle centered in cell
static void draw_circle(u8* pixels, u32 atlas_w, u32 atlas_h,
                         u32 cx, u32 cy, u32 radius) {
    i32 r2 = static_cast<i32>(radius * radius);
    i32 icx = static_cast<i32>(cx);
    i32 icy = static_cast<i32>(cy);
    for (i32 dy = -static_cast<i32>(radius); dy <= static_cast<i32>(radius); dy++) {
        for (i32 dx = -static_cast<i32>(radius); dx <= static_cast<i32>(radius); dx++) {
            if (dx * dx + dy * dy <= r2) {
                i32 ipx = icx + dx;
                i32 ipy = icy + dy;
                if (ipx < 0 || ipy < 0 ||
                    static_cast<u32>(ipx) >= atlas_w ||
                    static_cast<u32>(ipy) >= atlas_h)
                    continue;
                u32 idx = (static_cast<u32>(ipy) * atlas_w + static_cast<u32>(ipx)) * 4;
                pixels[idx + 0] = 255;
                pixels[idx + 1] = 255;
                pixels[idx + 2] = 255;
                pixels[idx + 3] = 255;
            }
        }
    }
}

// Draw a filled convex polygon (scanline fill) - up to 8 vertices
static void draw_polygon(u8* pixels, u32 atlas_w, u32 atlas_h,
                          const f32 verts[][2], u32 vert_count) {
    // Find Y bounds
    f32 min_y = verts[0][1], max_y = verts[0][1];
    for (u32 i = 1; i < vert_count; i++) {
        if (verts[i][1] < min_y) min_y = verts[i][1];
        if (verts[i][1] > max_y) max_y = verts[i][1];
    }

    i32 iy_min = std::max(0, static_cast<i32>(min_y));
    i32 iy_max = std::min(static_cast<i32>(atlas_h) - 1,
                           static_cast<i32>(max_y));

    for (i32 y = iy_min; y <= iy_max; y++) {
        f32 fy = static_cast<f32>(y) + 0.5f;
        f32 x_min = 1e6f, x_max = -1e6f;

        for (u32 i = 0; i < vert_count; i++) {
            u32 j = (i + 1) % vert_count;
            f32 y0 = verts[i][1], y1 = verts[j][1];
            if ((y0 <= fy && y1 > fy) || (y1 <= fy && y0 > fy)) {
                f32 t = (fy - y0) / (y1 - y0);
                f32 x = verts[i][0] + t * (verts[j][0] - verts[i][0]);
                if (x < x_min) x_min = x;
                if (x > x_max) x_max = x;
            }
        }

        i32 ix_min = std::max(0, static_cast<i32>(x_min));
        i32 ix_max = std::min(static_cast<i32>(atlas_w) - 1,
                               static_cast<i32>(x_max));
        for (i32 x = ix_min; x <= ix_max; x++) {
            u32 idx = (static_cast<u32>(y) * atlas_w + static_cast<u32>(x)) * 4;
            pixels[idx + 0] = 255;
            pixels[idx + 1] = 255;
            pixels[idx + 2] = 255;
            pixels[idx + 3] = 255;
        }
    }
}

void StrategicIconRenderer::draw_icon_shape(u8* pixels, u32 atlas_w,
                                             u32 cell_x, u32 cell_y,
                                             u32 cell_size,
                                             StrategicIconType type) {
    f32 cx = static_cast<f32>(cell_x) + static_cast<f32>(cell_size) * 0.5f;
    f32 cy = static_cast<f32>(cell_y) + static_cast<f32>(cell_size) * 0.5f;
    f32 hs = static_cast<f32>(cell_size) * 0.4f; // half-size

    switch (type) {
    case StrategicIconType::Land: {
        // Diamond
        f32 verts[4][2] = {
            {cx, cy - hs}, {cx + hs, cy},
            {cx, cy + hs}, {cx - hs, cy}
        };
        draw_polygon(pixels, atlas_w, ATLAS_H, verts, 4);
        break;
    }
    case StrategicIconType::Air: {
        // Upward-pointing triangle (arrow)
        f32 verts[3][2] = {
            {cx, cy - hs},
            {cx + hs * 0.8f, cy + hs * 0.7f},
            {cx - hs * 0.8f, cy + hs * 0.7f}
        };
        draw_polygon(pixels, atlas_w, ATLAS_H, verts, 3);
        break;
    }
    case StrategicIconType::Naval: {
        // Downward chevron (boat-like)
        f32 verts[5][2] = {
            {cx - hs, cy - hs * 0.5f},
            {cx + hs, cy - hs * 0.5f},
            {cx + hs * 0.7f, cy + hs * 0.5f},
            {cx, cy + hs},
            {cx - hs * 0.7f, cy + hs * 0.5f}
        };
        draw_polygon(pixels, atlas_w, ATLAS_H, verts, 5);
        break;
    }
    case StrategicIconType::Engineer: {
        // Small diamond with circle (wrench-like composite)
        draw_circle(pixels, atlas_w, ATLAS_H,
                     static_cast<u32>(cx), static_cast<u32>(cy),
                     static_cast<u32>(hs * 0.45f));
        // Outer ring via larger circle minus inner
        // Just use a slightly larger filled circle for simplicity
        draw_circle(pixels, atlas_w, ATLAS_H,
                     static_cast<u32>(cx), static_cast<u32>(cy),
                     static_cast<u32>(hs * 0.8f));
        // Cut inner to make ring effect — draw inner as black
        // Actually, simpler: just draw a gear-like shape with small diamond + dots
        f32 verts[4][2] = {
            {cx, cy - hs * 0.5f}, {cx + hs * 0.5f, cy},
            {cx, cy + hs * 0.5f}, {cx - hs * 0.5f, cy}
        };
        draw_polygon(pixels, atlas_w, ATLAS_H, verts, 4);
        break;
    }
    case StrategicIconType::Commander: {
        // Star (8-pointed via two overlapping squares/diamonds)
        // Outer diamond
        f32 verts1[4][2] = {
            {cx, cy - hs}, {cx + hs, cy},
            {cx, cy + hs}, {cx - hs, cy}
        };
        draw_polygon(pixels, atlas_w, ATLAS_H, verts1, 4);
        // Rotated square overlay
        f32 s = hs * 0.65f;
        f32 verts2[4][2] = {
            {cx - s, cy - s}, {cx + s, cy - s},
            {cx + s, cy + s}, {cx - s, cy + s}
        };
        draw_polygon(pixels, atlas_w, ATLAS_H, verts2, 4);
        break;
    }
    case StrategicIconType::Structure: {
        // Square
        f32 s = hs * 0.8f;
        f32 verts[4][2] = {
            {cx - s, cy - s}, {cx + s, cy - s},
            {cx + s, cy + s}, {cx - s, cy + s}
        };
        draw_polygon(pixels, atlas_w, ATLAS_H, verts, 4);
        break;
    }
    case StrategicIconType::Generic:
    default: {
        // Circle
        draw_circle(pixels, atlas_w, ATLAS_H,
                     static_cast<u32>(cx), static_cast<u32>(cy),
                     static_cast<u32>(hs * 0.7f));
        break;
    }
    }
}

void StrategicIconRenderer::build_atlas(TextureCache& tex_cache) {
    std::vector<u8> pixels(ATLAS_W * ATLAS_H * 4, 0); // transparent black

    for (u32 i = 0; i < static_cast<u32>(StrategicIconType::COUNT); i++) {
        draw_icon_shape(pixels.data(), ATLAS_W,
                         i * ICON_CELL_SIZE, 0, ICON_CELL_SIZE,
                         static_cast<StrategicIconType>(i));
    }

    auto* tex = tex_cache.upload_rgba("__strategic_icon_atlas",
                                       pixels.data(), ATLAS_W, ATLAS_H);
    if (tex)
        atlas_ds_ = tex->descriptor_set;
}

// --- Unit classification ---

StrategicIconType StrategicIconRenderer::classify_unit(const sim::EntityRecord& unit) {
    switch (unit.icon) {
    case sim::IconClass::Commander: return StrategicIconType::Commander;
    case sim::IconClass::Engineer:  return StrategicIconType::Engineer;
    case sim::IconClass::Structure: return StrategicIconType::Structure;
    case sim::IconClass::Air:       return StrategicIconType::Air;
    case sim::IconClass::Naval:     return StrategicIconType::Naval;
    case sim::IconClass::Land:      return StrategicIconType::Land;
    case sim::IconClass::Generic:   break;
    }
    return StrategicIconType::Generic;
}

StrategicIconType StrategicIconRenderer::classify_blip(const sim::EntityRecord& unit) {
    if (!unit.is_mobile || unit.icon == sim::IconClass::Structure)
        return StrategicIconType::Structure;
    if (unit.icon == sim::IconClass::Air) return StrategicIconType::Air;
    if (unit.icon == sim::IconClass::Naval) return StrategicIconType::Naval;
    return StrategicIconType::Land;
}

// --- Rendering ---

bool StrategicIconRenderer::world_to_screen(f32 wx, f32 wy, f32 wz,
                                              const std::array<f32, 16>& vp,
                                              f32 sw, f32 sh,
                                              f32& out_x, f32& out_y) {
    f32 cx = vp[0]*wx + vp[4]*wy + vp[8]*wz  + vp[12];
    f32 cy = vp[1]*wx + vp[5]*wy + vp[9]*wz  + vp[13];
    f32 cw = vp[3]*wx + vp[7]*wy + vp[11]*wz + vp[15];

    if (cw <= 0.001f) return false;

    f32 ndc_x = cx / cw;
    f32 ndc_y = cy / cw;

    out_x = (ndc_x + 1.0f) * 0.5f * sw;
    out_y = (ndc_y + 1.0f) * 0.5f * sh;
    return true;
}

UIInstance StrategicIconRenderer::icon_quad(f32 x, f32 y, const GPUTexture& tex, f32 r, f32 g,
                                            f32 b, f32 scale) {
    // Centred at its own size (DrawStrategicIconQuad: the texture's width
    // and height, halved to radii), times FAF's ui_StrategicIconScale.
    const f32 half_w = static_cast<f32>(tex.width >> 1) * scale;
    const f32 half_h = static_cast<f32>(tex.height >> 1) * scale;
    UIInstance inst{};
    inst.rect[0] = x - half_w;
    inst.rect[1] = y - half_h;
    inst.rect[2] = half_w * 2.0f;
    inst.rect[3] = half_h * 2.0f;
    inst.uv[0] = 0.0f;
    inst.uv[1] = 0.0f;
    inst.uv[2] = 1.0f;
    inst.uv[3] = 1.0f;
    inst.color[0] = r;
    inst.color[1] = g;
    inst.color[2] = b;
    inst.color[3] = -1.0f; // the UI shader's StrategicIconPS
    return inst;
}

StrategicIconRenderer::ResolvedIcon
StrategicIconRenderer::resolve_icon_texture(const GPUTexture& tex, TextureCache& tex_cache) {
    ResolvedIcon fallback{tex.descriptor_set, {0.0f, 0.0f, 1.0f, 1.0f}};
    ensure_icon_atlas_descriptor(tex_cache);
    if (!icon_atlas_ds_ || !tex.descriptor_set || tex.width == 0 || tex.height == 0) {
        return fallback;
    }

    auto it = atlas_slots_.find(tex.descriptor_set);
    if (it != atlas_slots_.end()) {
        if (it->second.baked) {
            return {icon_atlas_ds_, it->second.uv};
        }
        return fallback;
    }

    AtlasSlot slot{};
    const u32 w = tex.width;
    const u32 h = tex.height;
    if (w > kMaxAtlasIconDim || h > kMaxAtlasIconDim) {
        slot.ineligible = true;
        atlas_slots_.emplace(tex.descriptor_set, slot);
        return fallback;
    }

    if (atlas_cursor_x_ + w + kIconAtlasGutter > kIconAtlasSize) {
        atlas_cursor_y_ += atlas_shelf_h_ + kIconAtlasGutter;
        atlas_cursor_x_ = kIconAtlasGutter;
        atlas_shelf_h_ = 0;
    }
    if (atlas_cursor_y_ + h + kIconAtlasGutter > kIconAtlasSize) {
        slot.ineligible = true;
        atlas_slots_.emplace(tex.descriptor_set, slot);
        return fallback;
    }

    const u32 ox = atlas_cursor_x_;
    const u32 oy = atlas_cursor_y_;
    atlas_cursor_x_ += w + kIconAtlasGutter;
    atlas_shelf_h_ = std::max(atlas_shelf_h_, h);

    constexpr f32 kInvAtlas = 1.0f / static_cast<f32>(kIconAtlasSize);
    slot.uv = {static_cast<f32>(ox) * kInvAtlas, static_cast<f32>(oy) * kInvAtlas,
               static_cast<f32>(ox + w) * kInvAtlas, static_cast<f32>(oy + h) * kInvAtlas};
    slot.baked = false;
    atlas_slots_.emplace(tex.descriptor_set, slot);
    pending_atlas_bakes_.push_back({tex.descriptor_set, ox, oy, w, h});
    return fallback;
}

void StrategicIconRenderer::queue_for_atlas(const GPUTexture* tex, TextureCache& tex_cache) {
    if (tex && tex->width > 0 && tex->height > 0) {
        (void)resolve_icon_texture(*tex, tex_cache);
    }
}

void StrategicIconRenderer::record_atlas_updates(VkCommandBuffer cmd) {
    if (pending_atlas_bakes_.empty() || !icon_atlas_pipeline_ || !icon_atlas_fb_) {
        return;
    }
    VkRenderPassBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = icon_atlas_initialized_ ? icon_atlas_load_pass_ : icon_atlas_clear_pass_;
    begin.framebuffer = icon_atlas_fb_;
    begin.renderArea = {{0, 0}, {kIconAtlasSize, kIconAtlasSize}};
    VkClearValue clear{};
    clear.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    if (!icon_atlas_initialized_) {
        begin.clearValueCount = 1;
        begin.pClearValues = &clear;
    }
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, icon_atlas_pipeline_);

    for (const PendingAtlasBake& bake : pending_atlas_bakes_) {
        const VkRect2D rect{{static_cast<i32>(bake.x), static_cast<i32>(bake.y)}, {bake.w, bake.h}};
        vkc::set_area(cmd, rect);
        vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, icon_atlas_pipeline_layout_,
                                  0, 1, &bake.src_ds, 0, nullptr);
        vkc::draw(cmd, 6, 1, 0, 0);
        if (auto it = atlas_slots_.find(bake.src_ds);
            it != atlas_slots_.end() && !it->second.baked) {
            it->second.baked = true;
            ++packed_atlas_icons_;
        }
    }

    vkCmdEndRenderPass(cmd);
    icon_atlas_initialized_ = true;
    pending_atlas_bakes_.clear();
}

bool StrategicIconRenderer::quad_matches_texture(const UIQuad& q, VkDescriptorSet src_ds,
                                                 bool flipped_v) const {
    if (!src_ds) return false;
    if (q.texture_ds == src_ds) {
        return flipped_v ? (q.inst.uv[1] == 1.0f && q.inst.uv[3] == 0.0f)
                         : (q.inst.uv[1] == 0.0f && q.inst.uv[3] == 1.0f);
    }
    if (icon_atlas_ds_ && q.texture_ds == icon_atlas_ds_) {
        const auto it = atlas_slots_.find(src_ds);
        if (it == atlas_slots_.end() || !it->second.baked) return false;
        const auto& uv = it->second.uv;
        constexpr f32 kEps = 1e-6f;
        const f32 exp_v0 = flipped_v ? uv[3] : uv[1];
        const f32 exp_v1 = flipped_v ? uv[1] : uv[3];
        return std::abs(q.inst.uv[0] - uv[0]) < kEps && std::abs(q.inst.uv[1] - exp_v0) < kEps &&
               std::abs(q.inst.uv[2] - uv[2]) < kEps && std::abs(q.inst.uv[3] - exp_v1) < kEps;
    }
    return false;
}

void StrategicIconRenderer::forget_blueprints() {
    quad_texture_ptrs_.clear();
    quad_textures_cache_.clear();
    quad_textures_dirty_ = false;
    interned_blueprints_.clear();
    icon_blueprints_.clear();
    interned_underlays_.clear();
    underlay_textures_.clear();
    generic_loaded_ = false;
    generic_structure_tex_ = nullptr;
    generic_land_tex_ = nullptr;
    generic_naval_tex_ = nullptr;
    generic_air_tex_ = nullptr;
    pause_tex_ = nullptr;
    stunned_tex_ = nullptr;
}

const std::vector<std::string>& StrategicIconRenderer::quad_textures() const {
    if (quad_textures_dirty_) {
        quad_textures_cache_.clear();
        quad_textures_cache_.reserve(quad_texture_ptrs_.size());
        for (const std::string* p : quad_texture_ptrs_) {
            if (p) {
                quad_textures_cache_.push_back(*p);
            } else {
                quad_textures_cache_.emplace_back();
            }
        }
        quad_textures_dirty_ = false;
    }
    return quad_textures_cache_;
}

void StrategicIconRenderer::emit_icon(f32 x, f32 y, const std::string& path, const GPUTexture& tex,
                                      TextureCache& tex_cache, f32 r, f32 g, f32 b) {
    if (quad_count_ >= HARD_MAX_ICON_QUADS) return;
    UIInstance inst = icon_quad(x, y, tex, r, g, b, icon_scale_);
    const ResolvedIcon resolved = resolve_icon_texture(tex, tex_cache);
    std::copy(resolved.uv.begin(), resolved.uv.end(), inst.uv);
    quads_.push_back(inst);
    quad_texture_ptrs_.push_back(&path);
    if (groups_.empty() || groups_.back().ds != resolved.ds)
        groups_.push_back({resolved.ds, quad_count_, 0});
    ++groups_.back().count;
    ++quad_count_;
}

namespace {

/// Lowercase ASCII (FA's paths are lowercase).
std::string lowered(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/// t[key] of the table at `idx`, pushed (nil when `idx` isn't a table).
void push_field(lua_State* L, int idx, const char* key) {
    if (!lua_istable(L, idx)) {
        lua_pushnil(L);
        return;
    }
    lua_pushstring(L, key);
    lua_rawget(L, idx < 0 && idx > LUA_REGISTRYINDEX ? idx - 1 : idx);
}

std::string string_field(lua_State* L, int idx, const char* key) {
    push_field(L, idx, key);
    std::string out = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return out;
}

/// faf-re CWldSession::RenderStrategicIcons: the shield's toggle is off with
/// its bit clear; the weapon's and special's never count.
bool paused_or_off(const sim::EntityRecord& e) {
    constexpr u16 kShield = 1u << 0;
    constexpr u16 kOffWhenSet = 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6 | 1u << 8;
    return e.paused || (e.toggle_caps & kShield & ~e.script_bits) != 0 ||
           (e.toggle_caps & kOffWhenSet & e.script_bits) != 0;
}

} // namespace

const StrategicIconRenderer::IconBlueprint&
StrategicIconRenderer::icon_blueprint(const std::string& id, lua_State* L) {
    static const IconBlueprint kNone;
    if (!L) return kNone; // nothing to read, and nothing to remember
    const std::string key = lowered(id);
    if (auto it = icon_blueprints_.find(key); it != icon_blueprints_.end()) return it->second;
    IconBlueprint& out = icon_blueprints_[key];

    const int top = lua_gettop(L);
    if (blueprints::push_blueprint(L, key)) {
        const int bp = lua_gettop(L);
        // StrategicIconName names the four textures under the icon
        // directory (an absolute one is its own base).
        const std::string name = lowered(string_field(L, bp, "StrategicIconName"));
        out.projectile_icon = name;
        if (!name.empty()) {
            const std::string base = name.front() == '/' ? name : kIconDirectory + name;
            out.rest = base + "_rest.dds";
            out.selected = base + "_selected.dds";
        }
        // Moho keeps the sort priority in a byte.
        push_field(L, bp, "StrategicIconSortPriority");
        if (lua_isnumber(L, -1))
            out.sort_priority = static_cast<u8>(static_cast<i64>(lua_tonumber(L, -1)) & 0xFF);
        lua_pop(L, 1);
        push_field(L, bp, "Air");
        push_field(L, -1, "CanFly");
        out.can_fly = lua_toboolean(L, -1) != 0;
        lua_pop(L, 2);
        // Its mesh blueprint's IconFadeInZoom (0 when it says none).
        push_field(L, bp, "Categories");
        if (lua_istable(L, -1)) {
            for (int i = 1;; ++i) {
                lua_rawgeti(L, -1, i);
                if (!lua_isstring(L, -1)) {
                    lua_pop(L, 1);
                    break;
                }
                out.projectile =
                    out.projectile || std::strcmp(lua_tostring(L, -1), "PROJECTILE") == 0;
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
        push_field(L, bp, "Display");
        const int display = lua_gettop(L);
        push_field(L, display, "StrategicIconSize");
        if (lua_isnumber(L, -1)) {
            out.icon_size = static_cast<f32>(lua_tonumber(L, -1));
        }
        lua_pop(L, 1);
        const std::string mesh = string_field(L, display, "MeshBlueprint");
        if (mesh.empty()) push_field(L, display, "Mesh");
        else if (!blueprints::push_blueprint(L, mesh)) lua_pushnil(L);
        push_field(L, -1, "IconFadeInZoom");
        if (lua_isnumber(L, -1)) out.fade_in_zoom = static_cast<f32>(lua_tonumber(L, -1));
    }
    lua_settop(L, top);
    return out;
}

const StrategicIconRenderer::IconBlueprint& StrategicIconRenderer::icon_blueprint(InternedString id,
                                                                                  lua_State* L) {
    static const IconBlueprint kNone;
    if (!L) return kNone;
    const std::string* key = &id.str();
    if (auto it = interned_blueprints_.find(key); it != interned_blueprints_.end()) {
        return *it->second;
    }
    const IconBlueprint& bp = icon_blueprint(*key, L);
    interned_blueprints_.emplace(key, &bp);
    return bp;
}

StrategicIconRenderer::UnderlayEntry& StrategicIconRenderer::underlay_entry(InternedString name) {
    const std::string* key = &name.str();
    if (auto it = interned_underlays_.find(key); it != interned_underlays_.end()) {
        return *it->second;
    }
    auto [it, made] = underlay_textures_.try_emplace(*key);
    if (made) {
        it->second.path =
            (key->front() == '/' ? *key : std::string(kIconDirectory) + *key) + "_rest.dds";
    }
    interned_underlays_.emplace(key, &it->second);
    return it->second;
}

const GPUTexture* StrategicIconRenderer::cached_texture(const std::string& path,
                                                        const GPUTexture*& slot,
                                                        TextureCache& tex_cache) {
    if (slot) return slot;
    if (path.empty()) return nullptr;
    const GPUTexture* tex = tex_cache.get(path);
    if (tex && tex->width > 0) {
        slot = tex;
        return tex;
    }
    return nullptr;
}

void StrategicIconRenderer::load_generic_icons(lua_State* L) {
    if (generic_loaded_ || !RenderScriptScope::allowed()) return;
    generic_loaded_ = true;
    // strategicIcons.lua's own paths, should the import fail.
    generic_structure_ = std::string(kIconDirectory) + "icon_structure_generic_rest.dds";
    generic_land_ = std::string(kIconDirectory) + "icon_land_generic_rest.dds";
    generic_naval_ = std::string(kIconDirectory) + "icon_ship_generic_rest.dds";
    generic_air_ = std::string(kIconDirectory) + "icon_fighter_generic_rest.dds";
    pause_ = std::string(kIconDirectory) + "pause_rest.dds";
    stunned_ = std::string(kIconDirectory) + "stunned_rest.dds";
    if (!L) return;
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, "/lua/ui/game/strategicIcons.lua");
    if (lua_isfunction(L, -2) && lua_pcall(L, 1, 1, 0) == 0 && lua_istable(L, -1)) {
        const int module = lua_gettop(L);
        push_field(L, module, "GenericIcons");
        const int generic = lua_gettop(L);
        const auto take = [&](const char* key, std::string& into) {
            const std::string path = lowered(string_field(L, generic, key));
            if (!path.empty()) into = path;
        };
        take("Structure", generic_structure_);
        take("Land", generic_land_);
        take("Naval", generic_naval_);
        take("Air", generic_air_);
        push_field(L, module, "PauseIcons");
        const std::string pause = lowered(string_field(L, lua_gettop(L), "PauseRest"));
        if (!pause.empty()) {
            pause_ = pause;
        }
        push_field(L, module, "StunnedIcons");
        const std::string stunned = lowered(string_field(L, lua_gettop(L), "StunnedRest"));
        if (!stunned.empty()) stunned_ = stunned;
    }
    lua_settop(L, top);
}

void StrategicIconRenderer::preload(const std::vector<std::string>& blueprint_ids,
                                    TextureCache& tex_cache, lua_State* L) {
    load_generic_icons(L);
    ensure_icon_atlas_descriptor(tex_cache);
    const auto warm = [&](const std::string& path, const GPUTexture*& slot) {
        if (path.empty()) return;
        const GPUTexture* tex = tex_cache.get_blocking(path);
        if (tex && tex->width > 0) {
            slot = tex;
            queue_for_atlas(tex, tex_cache);
        }
    };
    warm(generic_structure_, generic_structure_tex_);
    warm(generic_land_, generic_land_tex_);
    warm(generic_naval_, generic_naval_tex_);
    warm(generic_air_, generic_air_tex_);
    warm(pause_, pause_tex_);
    warm(stunned_, stunned_tex_);
    for (const std::string& id : blueprint_ids) {
        const IconBlueprint& bp = icon_blueprint(id, L);
        if (bp.rest.empty()) continue;
        warm(bp.rest, bp.rest_tex);
        warm(bp.selected, bp.selected_tex);
    }
}

std::optional<u32> StrategicIconRenderer::team_color(const sim::FrameView& view, i32 army) const {
    const i32 focus = focus_army_;
    const sim::ArmyRecord* me = view.cur() && focus >= 0 ? view.cur()->army(focus) : nullptr;
    if (!team_color_mode_ || !me || !me->valid || army < 0) {
        return std::nullopt;
    }
    if (static_cast<size_t>(army) < team_palette_.size()) {
        return team_palette_[static_cast<size_t>(army)];
    }
    if (army == focus) {
        return team_colors_.self;
    }
    if (army < 32 && (me->allies >> army & 1u) != 0) {
        return team_colors_.ally;
    }
    if (army < 32 && (me->enemies >> army & 1u) != 0) {
        return team_colors_.enemy;
    }
    return team_colors_.neutral;
}

template <class Place>
void StrategicIconRenderer::collect(const sim::FrameView& view,
                                    const std::unordered_set<sim::EntityId>* selected_ids,
                                    TextureCache& tex_cache, lua_State* L, bool fade, f32 cam_dist,
                                    f32 fade_cap, Place&& place, Runs& runs) {
    ensure_icon_atlas_descriptor(tex_cache);
    for (auto& run : runs) run.clear();

    // Precompute per-army RGB (normal + team-color mode) once per collect call.
    army_rgb_lut_.clear();
    if (const sim::WorldSnapshot* cur = view.cur()) {
        const size_t n = cur->armies.size();
        army_rgb_lut_.resize(n);
        for (size_t i = 0; i < n; ++i) {
            ArmyRgb& rgb = army_rgb_lut_[i];
            const sim::ArmyRecord& brain = cur->armies[i];
            if (brain.valid) {
                if (brain.has_color) {
                    rgb.r = brain.r / 255.0f;
                    rgb.g = brain.g / 255.0f;
                    rgb.b = brain.b / 255.0f;
                } else if (i < 8) {
                    rgb.r = ARMY_COLORS[i][0];
                    rgb.g = ARMY_COLORS[i][1];
                    rgb.b = ARMY_COLORS[i][2];
                }
            }
            if (const auto team = team_color(view, static_cast<i32>(i))) {
                rgb.team_r = static_cast<f32>(*team >> 16 & 0xFFu) / 255.0f;
                rgb.team_g = static_cast<f32>(*team >> 8 & 0xFFu) / 255.0f;
                rgb.team_b = static_cast<f32>(*team & 0xFFu) / 255.0f;
            } else {
                rgb.team_r = rgb.r;
                rgb.team_g = rgb.g;
                rgb.team_b = rgb.b;
            }
        }
    }
    const std::array<f32, 3> unid_rgb =
        recon_ ? recon_->unidentified_rgb() : std::array<f32, 3>{1.0f, 1.0f, 1.0f};

    // One unit's icon, into its run: the world's units, then the
    // player's remembered structures gone from it unseen (M215d).
    const auto one = [&](const sim::EntityRecord& entity) {
        if (!entity.is_unit || entity.is_being_built || entity.is_dying) return;
        if (held_unmarked(entity, !recon_ || recon_->friendly(entity.army))) {
            return;
        }
        const Sight sight = recon_ ? recon_->sight(entity) : Sight::Seen;
        if (!shows_icon(sight)) return;

        const IconBlueprint& bp = icon_blueprint(entity.blueprint_id, L);
        // A blip never seen has a generic icon; anything identified, its own.
        const bool identified = sight != Sight::Blip;
        if (identified && bp.rest.empty()) return;
        const bool paused = (!recon_ || recon_->friendly(entity.army)) && paused_or_off(entity);
        // A drawn mesh keeps its icon until the camera is out past the
        // mesh's IconFadeInZoom; a blip, having none, shows its icon at
        // any zoom.
        bool base = true;
        if (fade && shows_mesh(sight) && cam_dist < std::min(bp.fade_in_zoom, fade_cap)) {
            if (!paused) {
                return;
            }
            base = false;
        }

        f32 sx = 0;
        f32 sy = 0;
        if (!place(view.position(entity), sx, sy)) return;

        const bool selected = selected_ids && selected_ids->count(entity.id) > 0;
        const std::string* path = &bp.rest;
        const GPUTexture* tex = nullptr;
        if (!identified) {
            switch (classify_blip(entity)) {
            case StrategicIconType::Structure:
                path = &generic_structure_;
                tex = cached_texture(*path, generic_structure_tex_, tex_cache);
                break;
            case StrategicIconType::Air:
                path = &generic_air_;
                tex = cached_texture(*path, generic_air_tex_, tex_cache);
                break;
            case StrategicIconType::Naval:
                path = &generic_naval_;
                tex = cached_texture(*path, generic_naval_tex_, tex_cache);
                break;
            default:
                path = &generic_land_;
                tex = cached_texture(*path, generic_land_tex_, tex_cache);
                break;
            }
        } else if (selected) {
            path = &bp.selected;
            tex = cached_texture(*path, bp.selected_tex, tex_cache);
        } else {
            tex = cached_texture(*path, bp.rest_tex, tex_cache);
        }
        if (!tex || tex->width == 0) return; // loading, or not there

        Icon icon;
        icon.x = std::floor(sx);
        icon.y = std::floor(sy);
        icon.path = path;
        icon.tex = tex;
        icon.stunned = entity.stunned;
        icon.paused = paused;
        icon.base = base;
        // An identified unit's underlay (the objectives' rings), beneath it
        if (identified && !entity.strategic_underlay.empty()) {
            UnderlayEntry& entry = underlay_entry(entity.strategic_underlay);
            icon.underlay_path = &entry.path;
            icon.underlay = cached_texture(entry.path, entry.tex, tex_cache);
        }
        if (identified) {
            if (entity.army >= 0 && static_cast<size_t>(entity.army) < army_rgb_lut_.size()) {
                const ArmyRgb& rgb = army_rgb_lut_[static_cast<size_t>(entity.army)];
                icon.r = rgb.team_r;
                icon.g = rgb.team_g;
                icon.b = rgb.team_b;
            } else if (const auto team = team_color(view, entity.army)) {
                icon.r = static_cast<f32>(*team >> 16 & 0xFFu) / 255.0f;
                icon.g = static_cast<f32>(*team >> 8 & 0xFFu) / 255.0f;
                icon.b = static_cast<f32>(*team & 0xFFu) / 255.0f;
            } else {
                get_army_color(entity, view, icon.r, icon.g, icon.b);
            }
        } else if (recon_) {
            icon.r = unid_rgb[0];
            icon.g = unid_rgb[1];
            icon.b = unid_rgb[2];
        }
        const size_t run = selected                                  ? 3
                           : bp.sort_priority < static_cast<u8>('A') ? 2
                           : bp.can_fly                              ? 1
                                                                     : 0;
        // A remembered structure maybe dead: its tint halved
        // (DarkenRgbPreserveAlpha, for intel's MaybeDead; M215d).
        // Only Sight::Remembered entities can be ghosts (maybe_dead).
        if (recon_ && sight == Sight::Remembered && recon_->maybe_dead(entity.id)) {
            icon.r *= 0.5f;
            icon.g *= 0.5f;
            icon.b *= 0.5f;
        }
        runs[run].push_back(icon);
    };
    view.for_each_unit(one);
    if (recon_) {
        for (const sim::EntityRecord& ghost : recon_->ghosts()) one(ghost);
        for (const sim::EntityRecord& fake : recon_->fakes()) one(fake); // jammers' (M215e)
    }
}

UIInstance StrategicIconRenderer::square_quad(f32 x, f32 y, f32 size, f32 r, f32 g, f32 b) {
    const f32 half = size * 0.5f;
    UIInstance inst{};
    inst.rect[0] = x - half;
    inst.rect[1] = y - half;
    inst.rect[2] = half * 2.0f;
    inst.rect[3] = half * 2.0f;
    inst.uv[2] = 1.0f;
    inst.uv[3] = 1.0f;
    inst.color[0] = r;
    inst.color[1] = g;
    inst.color[2] = b;
    inst.color[3] = 1.0f;
    return inst;
}

namespace {

std::array<f32, 4> projectile_icon_rect(f32 x, f32 y, const GPUTexture& tex, f32 scale) {
    const auto half_w = static_cast<f32>(tex.width >> 1) * scale;
    const auto half_h = static_cast<f32>(tex.height >> 1) * scale;
    return {x - half_w, y - half_h, 2.0f * half_w, 2.0f * half_h};
}

} // namespace

f32 projectile_icon_glow(f32 time) {
    constexpr f32 half = kProjectileGlowPeriod * 0.5f;
    if (time > half) {
        return (kProjectileGlowMin - kProjectileGlowMax) / half * (time - half) +
               kProjectileGlowMax;
    }
    return (kProjectileGlowMax - kProjectileGlowMin) / half * time + kProjectileGlowMin;
}

template <class Place, class SquareFn, class IconFn>
void StrategicIconRenderer::projectile_marks(const sim::FrameView& view, lua_State* L,
                                             TextureCache& tex_cache, Place&& place,
                                             SquareFn&& square, IconFn&& icon) {
    view.for_each_projectile([&](const sim::EntityRecord& entity) {
        if (!entity.is_projectile || entity.army < 0) {
            return;
        }
        if (recon_ && !shows_icon(recon_->sight(entity))) {
            return;
        }
        const IconBlueprint& bp = icon_blueprint(entity.blueprint_id, L);
        if (!bp.projectile) {
            return;
        }
        const GPUTexture* tex = nullptr;
        if (!bp.projectile_icon.empty()) {
            if (!projectile_icons_on_) {
                return;
            }
            tex = sync_textures_ ? tex_cache.get_blocking(bp.projectile_icon)
                                 : tex_cache.get(bp.projectile_icon);
            if (!tex || tex->width == 0) {
                return;
            }
        }
        f32 sx = 0;
        f32 sy = 0;
        if (!place(view.position(entity), sx, sy)) {
            return;
        }
        sx = std::floor(sx);
        sy = std::floor(sy);
        if (tex) {
            icon(sx, sy, bp.projectile_icon, *tex);
            return;
        }
        f32 r = 1.0f;
        f32 g = 1.0f;
        f32 b = 0.0f;
        if (!weapons_yellow_) {
            get_army_color(entity, view, r, g, b);
        }
        square(square_quad(sx, sy, bp.icon_size * projectile_icon_scale_, r, g, b));
    });
}

template <class Emit>
void StrategicIconRenderer::emit_runs(const Runs& runs, TextureCache& tex_cache, Emit&& emit) {
    // The underlay at its own colour, the base icon tinted over it, the
    // pause and stunned badges over that at their own (Moho's RenderUnitIcon).
    const GPUTexture* pause = cached_texture(pause_, pause_tex_, tex_cache);
    const GPUTexture* stunned = cached_texture(stunned_, stunned_tex_, tex_cache);
    for (const auto& run : runs) {
        for (const Icon& icon : run) {
            if (icon.underlay && icon.underlay->width > 0) {
                emit(icon.x, icon.y, *icon.underlay_path, *icon.underlay, 1.0f, 1.0f, 1.0f);
            }
            if (icon.base) {
                emit(icon.x, icon.y, *icon.path, *icon.tex, icon.r, icon.g, icon.b);
            }
            if (icon.paused && pause && pause->width > 0) {
                emit(icon.x, icon.y, pause_, *pause, 1.0f, 1.0f, 1.0f);
            }
            if (icon.stunned && stunned && stunned->width > 0) {
                emit(icon.x, icon.y, stunned_, *stunned, 1.0f, 1.0f, 1.0f);
            }
        }
    }
}

bool StrategicIconRenderer::update(const sim::FrameView& view, const Camera& camera,
                                   const std::array<f32, 16>& vp_matrix,
                                   const std::unordered_set<sim::EntityId>* selected_ids,
                                   TextureCache& tex_cache, u32 viewport_w, u32 viewport_h,
                                   lua_State* L, f32 frame_seconds) {
    quads_.clear();
    quad_texture_ptrs_.clear();
    quad_textures_dirty_ = true;
    projectile_icons_.clear();
    groups_.clear();
    quad_count_ = 0;
    load_generic_icons(L);
    ensure_icon_atlas_descriptor(tex_cache);

    const f32 cam_dist = camera.eye_distance();
    strategic_zoom_active_ = cam_dist >= ZOOM_THRESHOLD;
    const f32 sw = static_cast<f32>(viewport_w);
    const f32 sh = static_cast<f32>(viewport_h);
    const auto place = [&](const sim::Vector3& pos, f32& sx, f32& sy) {
        return world_to_screen(pos.x, pos.y, pos.z, vp_matrix, sw, sh, sx, sy) && sx >= -32.0f &&
               sx <= sw + 32.0f && sy >= -32.0f && sy <= sh + 32.0f;
    };
    // None while the view spins or is free (CUIWorldView::Render's gate);
    // the projectile icons below draw regardless
    if (nis_icons_ && camera.icons_visible()) {
        // An icon fades in with the camera out past its mesh's IconFadeInZoom
        // (no further than 0.89 of the farthest zoom, as Moho caps it).
        const f32 fade_cap = camera.max_zoom() * 0.89f;
        collect(view, selected_ids, tex_cache, L, !(always_ || forced_), cam_dist, fade_cap, place,
                scratch_runs_);
        emit_runs(scratch_runs_, tex_cache,
                  [&](f32 x, f32 y, const std::string& path, const GPUTexture& tex, f32 r, f32 g,
                      f32 b) { emit_icon(x, y, path, tex, tex_cache, r, g, b); });
    }
    if (camera.zoom() >= kStrategicProjectileLod) {
        VkDescriptorSet white = tex_cache.fallback_descriptor();
        const auto square = [&](const UIInstance& inst) {
            if (quad_count_ >= HARD_MAX_ICON_QUADS) {
                return;
            }
            quads_.push_back(inst);
            quad_texture_ptrs_.push_back(nullptr);
            if (groups_.empty() || groups_.back().ds != white) {
                groups_.push_back({white, quad_count_, 0});
            }
            ++groups_.back().count;
            ++quad_count_;
        };
        bool glow_advanced = false;
        const auto icon = [&](f32 x, f32 y, const std::string& path, const GPUTexture& tex) {
            ProjectileIcon out;
            const auto rect = projectile_icon_rect(x, y, tex, projectile_icon_scale_);
            out.x = rect[0];
            out.y = rect[1];
            out.w = rect[2];
            out.h = rect[3];
            out.path = path;
            out.ds = tex.descriptor_set;
            if (projectile_glow_) {
                if (!glow_advanced) {
                    glow_time_ =
                        glow_time_ <= kProjectileGlowPeriod ? glow_time_ + frame_seconds : 0.0f;
                    glow_advanced = true;
                }
                out.glow = projectile_icon_glow(glow_time_);
            }
            projectile_icons_.push_back(std::move(out));
        };
        projectile_marks(view, L, tex_cache, place, square, icon);
    }

    // Upload to GPU, growing the per-frame instance buffer past INITIAL_ICON_QUADS when needed
    if (!quads_.empty()) {
        (void)ensure_instance_capacity(fi_, quad_count_);
        if (instance_mapped_[fi_] && instance_cap_[fi_] > 0) {
            const u32 count = std::min(quad_count_, instance_cap_[fi_]);
            std::memcpy(instance_mapped_[fi_], quads_.data(), count * sizeof(UIInstance));
        }
    }
    return strategic_zoom_active_;
}

void StrategicIconRenderer::paint_map(const sim::FrameView& view, const MapArea& area, f32 map_w,
                                      f32 map_h,
                                      const std::unordered_set<sim::EntityId>* selected_ids,
                                      TextureCache& tex_cache, lua_State* L,
                                      std::vector<UIQuad>& out, bool icon_pass) {
    load_generic_icons(L);
    ensure_icon_atlas_descriptor(tex_cache);
    if (map_w <= 0.0f || map_h <= 0.0f) {
        return;
    }
    const auto place = [&](const sim::Vector3& pos, f32& sx, f32& sy) {
        const f32 nx = pos.x / map_w;
        const f32 nz = pos.z / map_h;
        sx = area.x + nx * area.w;
        sy = area.y + nz * area.h;
        return nx >= 0.0f && nx <= 1.0f && nz >= 0.0f && nz <= 1.0f;
    };
    if (nis_icons_ && icon_pass) {
        collect(view, selected_ids, tex_cache, L, false, 0.0f, 0.0f, place, scratch_runs_);
        emit_runs(
            scratch_runs_, tex_cache,
            [&](f32 x, f32 y, const std::string&, const GPUTexture& tex, f32 r, f32 g, f32 b) {
                UIQuad q{};
                q.inst = icon_quad(x, y, tex, r, g, b, icon_scale_);
                const ResolvedIcon resolved = resolve_icon_texture(tex, tex_cache);
                std::copy(resolved.uv.begin(), resolved.uv.end(), q.inst.uv);
                q.texture_ds = resolved.ds;
                out.push_back(q);
            });
    }
    projectile_marks(
        view, L, tex_cache, place,
        [&](const UIInstance& inst) { out.push_back({inst, tex_cache.fallback_descriptor()}); },
        [&](f32 x, f32 y, const std::string&, const GPUTexture& tex) {
            UIInstance inst{};
            const auto rect = projectile_icon_rect(x, y, tex, projectile_icon_scale_);
            std::copy(rect.begin(), rect.end(), inst.rect);
            const ResolvedIcon resolved = resolve_icon_texture(tex, tex_cache);
            inst.uv[0] = resolved.uv[0];
            inst.uv[1] = resolved.uv[3];
            inst.uv[2] = resolved.uv[2];
            inst.uv[3] = resolved.uv[1];
            std::fill(std::begin(inst.color), std::end(inst.color), -1.0f);
            out.push_back({inst, resolved.ds});
        });
}

void StrategicIconRenderer::render(VkCommandBuffer cmd, VkPipelineLayout layout,
                                   const VkRect2D& area, f32 scale) const {
    if (quad_count_ == 0 || fi_ >= FRAMES_IN_FLIGHT || !instance_buf_[fi_].buffer) {
        return;
    }

    f32 vp[2] = {static_cast<f32>(area.extent.width) / scale,
                 static_cast<f32>(area.extent.height) / scale};
    vkc::push_constants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(f32) * 2, vp);
    vkc::set_area(cmd, area);

    VkBuffer buf = instance_buf_[fi_].buffer;
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &offset);

    const u32 cap = instance_cap_[fi_];
    // A run of icons per texture, in the order they were collected.
    for (const Group& g : groups_) {
        if (!g.ds || g.first >= cap) {
            continue;
        }
        const u32 count = std::min(g.count, cap - g.first);
        vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &g.ds, 0,
                                  nullptr);
        vkc::draw(cmd, 6, count, 0, g.first);
    }
}

} // namespace osc::renderer
