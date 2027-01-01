#include "renderer/vision_renderer.hpp"

#include "renderer/shader_utils.hpp"
#include "renderer/stencil_volume.hpp"
#include "renderer/vk_cmd.hpp"
#include "sim/world_snapshot.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace osc::renderer {

using stencil_volume::CastPush;

namespace {

// Each vision circle is an instanced quad into the R16F mask, which holds the
// signed distance to the nearest circle's edge (VK_BLEND_OP_MIN), up to the
// band beyond it.
const char* const kMaskVert = R"glsl(
#version 450

layout(push_constant) uniform Push {
    vec2 origin;
    vec2 invSize;
    float band;
    float inner;
} pc;

layout(location = 0) in vec2 inCentre;
layout(location = 1) in float inRadius;

layout(location = 0) out vec2 fragOffset;
layout(location = 1) flat out float fragRadius;
layout(location = 2) flat out float fragBand;

void main() {
    const vec2 corners[6] = vec2[](
        vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
        vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0)
    );
    float r = max(inRadius, 0.0);
    float ext = pc.inner > 0.5 ? (r - pc.band) * 0.70710678 : r + pc.band;
    vec2 offset = corners[gl_VertexIndex] * ext;
    vec2 uv = (inCentre + offset - pc.origin) * pc.invSize;
    gl_Position = r > 0.0 && ext > 0.0
                      ? vec4(uv * 2.0 - 1.0, pc.inner > 0.5 ? 0.0 : 0.5, 1.0)
                      : vec4(-2.0, -2.0, 0.0, 1.0);
    fragOffset = offset;
    fragRadius = r;
    fragBand = pc.band;
}
)glsl";

const char* const kMaskFrag = R"glsl(
#version 450

layout(location = 0) in vec2 fragOffset;
layout(location = 1) flat in float fragRadius;
layout(location = 2) flat in float fragBand;
layout(location = 0) out float outDistance;

void main() {
    outDistance = min(length(fragOffset) - fragRadius, fragBand);
}
)glsl";

// Fullscreen triangle applying the fog mask over an orthographic / flat-plane
// view (e.g. Cartographic minimap or Cartographic main view).
const char* const kOrthoApplyFrag = R"glsl(
#version 450

layout(set = 0, binding = 0) uniform sampler2D fogMask;

layout(push_constant) uniform Push {
    mat4 invViewProj;
    vec4 area;       // offset.x, offset.y, extent.w, extent.h
    vec4 maskBounds; // origin.x, origin.z, invSize.x, invSize.z
    float planeY;
    float fogAlpha;
    uint allFogged;
} pc;

layout(location = 0) out vec4 outColor;

void main() {
    if (pc.allFogged != 0u) {
        outColor = vec4(0.0, 0.0, 0.0, pc.fogAlpha);
        return;
    }
    vec2 ndc = ((gl_FragCoord.xy - pc.area.xy) / pc.area.zw) * 2.0 - 1.0;
    vec4 p0 = pc.invViewProj * vec4(ndc, 0.0, 1.0);
    vec4 p1 = pc.invViewProj * vec4(ndc, 1.0, 1.0);
    p0.xyz /= p0.w;
    p1.xyz /= p1.w;
    float dy = p1.y - p0.y;
    float t = abs(dy) > 1e-5 ? (pc.planeY - p0.y) / dy : 0.0;
    vec2 worldXZ = mix(p0.xz, p1.xz, t);
    vec2 uv = (worldXZ - pc.maskBounds.xy) * pc.maskBounds.zw;
    float d = texture(fogMask, uv).r;
    float texel = 1.0 / (pc.maskBounds.z * float(textureSize(fogMask, 0).x));
    float fw = fwidth(d);
    float w = fw > 0.0 && fw < texel ? fw : texel;
    float lit = clamp(0.5 - d / w, 0.0, 1.0);
    float alpha = (1.0 - lit) * pc.fogAlpha;
    if (alpha <= 0.001) discard;
    outColor = vec4(0.0, 0.0, 0.0, alpha);
}
)glsl";

// Fullscreen triangle applying the fog mask over a 3D perspective scene by
// reconstructing world XZ from the depth buffer.
const char* const kDepthApplyFrag = R"glsl(
#version 450

layout(set = 0, binding = 0) uniform sampler2D fogMask;
layout(set = 0, binding = 1) uniform sampler2D depthTex;
layout(set = 0, binding = 2) uniform sampler2D fineMask;

layout(push_constant) uniform Push {
    mat4 invViewProj;
    vec4 area;       // offset.x, offset.y, extent.w, extent.h
    vec4 maskBounds; // origin.x, origin.z, invSize.x, invSize.z
    vec4 fineBounds;
    float fogAlpha;
    uint allFogged;
    uint fineOn;
} pc;

layout(location = 0) out vec4 outColor;

void main() {
    if (pc.allFogged != 0u) {
        outColor = vec4(0.0, 0.0, 0.0, pc.fogAlpha);
        return;
    }
    float depth = texelFetch(depthTex, ivec2(gl_FragCoord.xy), 0).r;
    vec2 ndc = ((gl_FragCoord.xy - pc.area.xy) / pc.area.zw) * 2.0 - 1.0;
    vec4 world = pc.invViewProj * vec4(ndc, depth, 1.0);
    world.xz /= world.w;
    vec2 uv = (world.xz - pc.maskBounds.xy) * pc.maskBounds.zw;
    vec2 fuv = (world.xz - pc.fineBounds.xy) * pc.fineBounds.zw;
    bool fine = pc.fineOn != 0u && all(greaterThan(fuv, vec2(0.01))) &&
                all(lessThan(fuv, vec2(0.99)));
    float size = float(textureSize(fogMask, 0).x);
    float d = fine ? textureLod(fineMask, fuv, 0.0).r : textureLod(fogMask, uv, 0.0).r;
    float texel = 1.0 / ((fine ? pc.fineBounds.z : pc.maskBounds.z) * size);
    float fw = fwidth(d);
    float w = fw > 0.0 && fw < texel ? fw : texel;
    float lit = depth < 1.0 ? clamp(0.5 - d / w, 0.0, 1.0) : 0.0;
    float alpha = (1.0 - lit) * pc.fogAlpha;
    if (alpha <= 0.001) discard;
    outColor = vec4(0.0, 0.0, 0.0, alpha);
}
)glsl";

struct MaskDrawPush {
    f32 origin[2];
    f32 inv_size[2];
    f32 band;
    f32 inner;
};
static_assert(sizeof(MaskDrawPush) == 24, "matches kMaskVert push constant block");

struct OrthoApplyPush {
    f32 inv_view_proj[16];
    f32 area[4];
    f32 mask_bounds[4];
    f32 plane_y;
    f32 fog_alpha;
    u32 all_fogged;
};
static_assert(sizeof(OrthoApplyPush) == 108, "matches kOrthoApplyFrag push constant block");

struct DepthApplyPush {
    f32 inv_view_proj[16];
    f32 area[4];
    f32 mask_bounds[4];
    f32 fine_bounds[4];
    f32 fog_alpha;
    u32 all_fogged;
    u32 fine_on;
};
static_assert(sizeof(DepthApplyPush) == 124, "matches kDepthApplyFrag push constant block");

/// Double-precision column-major 4x4 matrix inverse (for NDC+depth -> world).
bool mat4_invert(const f32* m, f32* out) {
    f64 a[16];
    for (int i = 0; i < 16; ++i) a[i] = static_cast<f64>(m[i]);

    f64 inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] +
             a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] -
             a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] +
             a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] -
              a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];

    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] -
             a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] +
             a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] -
             a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] +
              a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];

    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
             a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] -
             a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] +
              a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] -
              a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];

    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] -
             a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
             a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
              a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
              a[8] * a[1] * a[6] - a[8] * a[2] * a[5];

    const f64 det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (std::abs(det) < 1e-18) return false;
    const f64 inv_det = 1.0 / det;
    for (int i = 0; i < 16; ++i) out[i] = static_cast<f32>(inv[i] * inv_det);
    return true;
}

u32 grow_circle_capacity(u32 current, u32 needed, u32 limit) {
    u32 cap = std::max(current, VisionRenderer::INITIAL_CIRCLES);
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

VkPipeline make_fullscreen_fog_pipeline(VkDevice device, VkRenderPass render_pass,
                                        VkPipelineLayout layout, VkShaderModule vert,
                                        VkShaderModule frag) {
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
    VkPipelineDepthStencilStateCreateInfo depth{};
    depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth.depthTestEnable = VK_FALSE;
    depth.depthWriteEnable = VK_FALSE;
    depth.stencilTestEnable = VK_FALSE;
    VkPipelineColorBlendAttachmentState att{};
    att.blendEnable = VK_TRUE;
    att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    att.colorBlendOp = VK_BLEND_OP_ADD;
    att.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    att.alphaBlendOp = VK_BLEND_OP_ADD;
    // Write RGB only so scene glow alpha and cartographic contour alpha stay untouched.
    att.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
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
    ci.pDepthStencilState = &depth;
    ci.pColorBlendState = &blend;
    ci.pDynamicState = &dyn;
    ci.layout = layout;
    ci.renderPass = render_pass;

    VkPipeline pipeline = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline) !=
        VK_SUCCESS) {
        spdlog::error("VisionRenderer: fullscreen fog pipeline creation failed");
        return VK_NULL_HANDLE;
    }
    return pipeline;
}

} // namespace

std::vector<RangeRing> vision_circles(const sim::FrameView& view, i32 focus_army) {
    std::vector<RangeRing> circles;
    const sim::WorldSnapshot* snap = view.cur();
    if (!snap || focus_army < 0) return circles;
    const sim::ArmyRecord* focus = snap->army(focus_army);
    const u32 allies = focus ? focus->allies : 0u;
    // UserArmy::IsAlly: its own army, and those it calls allies
    const auto allied = [&](i32 army) {
        return army == focus_army || (army >= 0 && army < 32 && (allies >> army & 1u) != 0);
    };
    const bool fast_kind = snap->has_valid_kind_indices();
    const size_t approx_units = fast_kind ? snap->unit_indices.size() : snap->entities.size() / 2;
    if (approx_units > 16) {
        circles.reserve(std::min<size_t>(approx_units, VisionRenderer::MAX_CIRCLES));
    }
    view.for_each_unit([&](const sim::EntityRecord& e) {
        if (!e.is_unit || e.is_being_built || e.is_dying || !allied(e.army)) return;
        f32 raw_radius = 0.0f;
        if (fast_kind) {
            raw_radius = e.vision_radius;
        } else if (e.vision_radius > 0.0f) {
            raw_radius = e.vision_radius;
        } else {
            for (const sim::IntelRecord& intel : snap->intel_of(e)) {
                if (intel.radius <= 0.0f || intel.type.kind != sim::IntelType::Vision) continue;
                raw_radius = intel.radius;
                break;
            }
        }
        // The intel's range is kept in whole units
        const f32 radius = std::floor(raw_radius);
        if (radius <= 0.0f) return;
        const sim::Vector3 at = view.position(e);
        circles.push_back({at.x, at.z, 0.0f, radius});
    });
    return circles;
}

bool VisionRenderer::ensure_circle_capacity(u32 fi, u32 needed) {
    if (!allocator_ || fi >= FRAMES_IN_FLIGHT) return false;
    const u32 target = std::min(needed, MAX_CIRCLES);
    if (target <= circle_cap_[fi] && circle_buf_[fi].buffer != VK_NULL_HANDLE) return true;
    const u32 new_cap = grow_circle_capacity(circle_cap_[fi], target, MAX_CIRCLES);

    AllocatedBuffer next{};
    void* mapped = stencil_volume::make_buffer(allocator_, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                               sizeof(RangeRing) * new_cap, next);
    if (!mapped || !next.buffer) {
        spdlog::warn("VisionRenderer: failed to grow circle buffer to {}", new_cap);
        return false;
    }
    if (circle_buf_[fi].buffer) {
        vmaDestroyBuffer(allocator_, circle_buf_[fi].buffer, circle_buf_[fi].allocation);
    }
    circle_buf_[fi] = next;
    circle_mapped_[fi] = mapped;
    circle_cap_[fi] = new_cap;
    return true;
}

void VisionRenderer::init_mask_resources(VkRenderPass render_pass) {
    if (!device_ || !allocator_) return;

    // 1. Samplers (linear clamp for the fog mask; nearest clamp for depth)
    {
        VkSamplerCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        ci.magFilter = VK_FILTER_LINEAR;
        ci.minFilter = VK_FILTER_LINEAR;
        ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ci.maxLod = 0.0f;
        vkCreateSampler(device_, &ci, nullptr, &mask_sampler_);

        ci.magFilter = VK_FILTER_NEAREST;
        ci.minFilter = VK_FILTER_NEAREST;
        vkCreateSampler(device_, &ci, nullptr, &depth_sampler_);
    }

    // 2. Render pass for the offscreen mask (cleared to the band -> shader read-only)
    {
        VkAttachmentDescription att{};
        att.format = kMaskFormat;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        std::array<VkAttachmentDescription, 2> atts = {att, att};
        atts[1].format = kMaskDepthFormat;
        atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        const VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        const VkAttachmentReference depth_ref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &color_ref;
        subpass.pDepthStencilAttachment = &depth_ref;

        std::array<VkSubpassDependency, 2> deps{};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        deps[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        VkRenderPassCreateInfo rp_ci{};
        rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rp_ci.attachmentCount = static_cast<u32>(atts.size());
        rp_ci.pAttachments = atts.data();
        rp_ci.subpassCount = 1;
        rp_ci.pSubpasses = &subpass;
        rp_ci.dependencyCount = static_cast<u32>(deps.size());
        rp_ci.pDependencies = deps.data();
        if (vkCreateRenderPass(device_, &rp_ci, nullptr, &mask_pass_) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: 2D fog mask render pass creation failed");
            return;
        }
    }

    // 3. Per-frame-in-flight mask images and framebuffers
    {
        VkImageCreateInfo img_ci{};
        img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_ci.imageType = VK_IMAGE_TYPE_2D;
        img_ci.format = kMaskDepthFormat;
        img_ci.extent = {kMaskSize, kMaskSize, 1};
        img_ci.mipLevels = 1;
        img_ci.arrayLayers = 1;
        img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo alloc_ci{};
        alloc_ci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateImage(allocator_, &img_ci, &alloc_ci, &mask_depth_.image,
                           &mask_depth_.allocation, nullptr) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: failed to allocate the fog mask depth");
            return;
        }
        VkImageViewCreateInfo view_ci{};
        view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_ci.image = mask_depth_.image;
        view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_ci.format = kMaskDepthFormat;
        view_ci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device_, &view_ci, nullptr, &mask_depth_.view) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: failed to create the fog mask depth view");
            return;
        }
    }
    for (u32 n = 0; n < 2 * FRAMES_IN_FLIGHT; ++n) {
        const u32 i = n % FRAMES_IN_FLIGHT;
        AllocatedImage& mask = n < FRAMES_IN_FLIGHT ? mask_image_[i] : fine_image_[i];
        VkFramebuffer& mask_fb = n < FRAMES_IN_FLIGHT ? mask_fb_[i] : fine_fb_[i];
        VkImageCreateInfo img_ci{};
        img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_ci.imageType = VK_IMAGE_TYPE_2D;
        img_ci.format = kMaskFormat;
        img_ci.extent = {kMaskSize, kMaskSize, 1};
        img_ci.mipLevels = 1;
        img_ci.arrayLayers = 1;
        img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VmaAllocationCreateInfo alloc_ci{};
        alloc_ci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateImage(allocator_, &img_ci, &alloc_ci, &mask.image, &mask.allocation,
                           nullptr) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: failed to allocate the fog mask image");
            return;
        }

        VkImageViewCreateInfo view_ci{};
        view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_ci.image = mask.image;
        view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_ci.format = kMaskFormat;
        view_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device_, &view_ci, nullptr, &mask.view) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: failed to create the fog mask view");
            return;
        }

        VkFramebufferCreateInfo fb_ci{};
        fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        const std::array<VkImageView, 2> fb_views = {mask.view, mask_depth_.view};
        fb_ci.renderPass = mask_pass_;
        fb_ci.attachmentCount = static_cast<u32>(fb_views.size());
        fb_ci.pAttachments = fb_views.data();
        fb_ci.width = kMaskSize;
        fb_ci.height = kMaskSize;
        fb_ci.layers = 1;
        if (vkCreateFramebuffer(device_, &fb_ci, nullptr, &mask_fb) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: failed to create the fog mask framebuffer");
            return;
        }
    }

    // 4. Descriptor pool + layouts (1-sampler for ortho apply, 2-sampler for depth apply)
    {
        VkDescriptorSetLayoutBinding b0{};
        b0.binding = 0;
        b0.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b0.descriptorCount = 1;
        b0.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo dsl_ci{};
        dsl_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dsl_ci.bindingCount = 1;
        dsl_ci.pBindings = &b0;
        vkCreateDescriptorSetLayout(device_, &dsl_ci, nullptr, &mask_ds_layout_);

        std::array<VkDescriptorSetLayoutBinding, 3> db{};
        db[0] = b0;
        db[1] = b0;
        db[1].binding = 1;
        db[2] = b0;
        db[2].binding = 2;
        dsl_ci.bindingCount = 3;
        dsl_ci.pBindings = db.data();
        vkCreateDescriptorSetLayout(device_, &dsl_ci, nullptr, &depth_ds_layout_);

        VkDescriptorPoolSize pool_size{};
        pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        pool_size.descriptorCount = FRAMES_IN_FLIGHT * 4;
        VkDescriptorPoolCreateInfo pool_ci{};
        pool_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pool_ci.maxSets = FRAMES_IN_FLIGHT * 2;
        pool_ci.poolSizeCount = 1;
        pool_ci.pPoolSizes = &pool_size;
        if (vkCreateDescriptorPool(device_, &pool_ci, nullptr, &ds_pool_) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: descriptor pool creation failed");
            return;
        }

        const std::array<VkDescriptorSetLayout, FRAMES_IN_FLIGHT> mask_layouts = {mask_ds_layout_,
                                                                                  mask_ds_layout_};
        VkDescriptorSetAllocateInfo alloc_ci{};
        alloc_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        alloc_ci.descriptorPool = ds_pool_;
        alloc_ci.descriptorSetCount = FRAMES_IN_FLIGHT;
        alloc_ci.pSetLayouts = mask_layouts.data();
        vkAllocateDescriptorSets(device_, &alloc_ci, mask_ds_.data());

        const std::array<VkDescriptorSetLayout, FRAMES_IN_FLIGHT> depth_layouts = {
            depth_ds_layout_, depth_ds_layout_};
        alloc_ci.pSetLayouts = depth_layouts.data();
        vkAllocateDescriptorSets(device_, &alloc_ci, depth_ds_.data());

        for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
            VkDescriptorImageInfo img_info{};
            img_info.sampler = mask_sampler_;
            img_info.imageView = mask_image_[i].view;
            img_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = mask_ds_[i];
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &img_info;
            vkc::update_descriptor_sets(device_, 1, &write, 0, nullptr);
        }
    }

    // 5. Mask rasterization pipeline (instanced 2D circle quads with VK_BLEND_OP_MIN)
    mask_draw_layout_ =
        stencil_volume::make_layout(device_, VK_SHADER_STAGE_VERTEX_BIT, sizeof(MaskDrawPush));
    VkShaderModule mask_vert = compile_glsl(device_, kMaskVert, "vision_mask.vert", true);
    VkShaderModule mask_frag = compile_glsl(device_, kMaskFrag, "vision_mask.frag", false);
    if (mask_vert && mask_frag && mask_draw_layout_) {
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = mask_vert;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = mask_frag;
        stages[1].pName = "main";

        VkVertexInputBindingDescription binding{0, sizeof(RangeRing),
                                                VK_VERTEX_INPUT_RATE_INSTANCE};
        const std::array<VkVertexInputAttributeDescription, 2> attrs = {{
            {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(RangeRing, x)},
            {1, 0, VK_FORMAT_R32_SFLOAT, offsetof(RangeRing, outer)},
        }};
        VkPipelineVertexInputStateCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &binding;
        vi.vertexAttributeDescriptionCount = static_cast<u32>(attrs.size());
        vi.pVertexAttributeDescriptions = attrs.data();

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
        att.blendEnable = VK_TRUE;
        att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        att.colorBlendOp = VK_BLEND_OP_MIN;
        att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        att.alphaBlendOp = VK_BLEND_OP_MIN;
        att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
        VkPipelineColorBlendStateCreateInfo blend{};
        blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.attachmentCount = 1;
        blend.pAttachments = &att;
        VkPipelineDepthStencilStateCreateInfo depth{};
        depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depth.depthTestEnable = VK_TRUE;
        depth.depthCompareOp = VK_COMPARE_OP_LESS;

        VkGraphicsPipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        ci.stageCount = static_cast<u32>(stages.size());
        ci.pStages = stages.data();
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &raster;
        ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &depth;
        ci.pColorBlendState = &blend;
        ci.pDynamicState = &dyn;
        ci.layout = mask_draw_layout_;
        ci.renderPass = mask_pass_;
        if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr,
                                      &mask_draw_pipeline_) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: 2D mask draw pipeline creation failed");
        }
        depth.depthWriteEnable = VK_TRUE;
        if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr,
                                      &mask_inner_pipeline_) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: 2D mask inner pipeline creation failed");
        }
    }
    if (mask_vert) vkDestroyShaderModule(device_, mask_vert, nullptr);
    if (mask_frag) vkDestroyShaderModule(device_, mask_frag, nullptr);

    // 6. Orthographic / flat-plane fullscreen mask-apply pipeline (inside render_pass)
    if (render_pass && mask_ds_layout_) {
        VkPushConstantRange push{};
        push.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        push.size = sizeof(OrthoApplyPush);
        VkPipelineLayoutCreateInfo pl_ci{};
        pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl_ci.setLayoutCount = 1;
        pl_ci.pSetLayouts = &mask_ds_layout_;
        pl_ci.pushConstantRangeCount = 1;
        pl_ci.pPushConstantRanges = &push;
        vkCreatePipelineLayout(device_, &pl_ci, nullptr, &mask_ortho_layout_);

        VkShaderModule screen_vert =
            compile_glsl(device_, stencil_volume::kScreenVert, "vision_ortho.vert", true);
        VkShaderModule ortho_frag =
            compile_glsl(device_, kOrthoApplyFrag, "vision_ortho.frag", false);
        if (screen_vert && ortho_frag && mask_ortho_layout_) {
            mask_ortho_pipeline_ = make_fullscreen_fog_pipeline(
                device_, render_pass, mask_ortho_layout_, screen_vert, ortho_frag);
        }
        if (screen_vert) vkDestroyShaderModule(device_, screen_vert, nullptr);
        if (ortho_frag) vkDestroyShaderModule(device_, ortho_frag, nullptr);
    }
}

void VisionRenderer::init_depth_resources(VkFormat color_format) {
    if (!device_ || color_format == VK_FORMAT_UNDEFINED || !depth_ds_layout_) return;
    if (depth_apply_pipeline_ && depth_color_format_ == color_format) return;

    destroy_depth_framebuffer();
    if (depth_apply_pipeline_) {
        vkDestroyPipeline(device_, depth_apply_pipeline_, nullptr);
        depth_apply_pipeline_ = VK_NULL_HANDLE;
    }
    if (depth_apply_layout_) {
        vkDestroyPipelineLayout(device_, depth_apply_layout_, nullptr);
        depth_apply_layout_ = VK_NULL_HANDLE;
    }
    if (depth_apply_pass_) {
        vkDestroyRenderPass(device_, depth_apply_pass_, nullptr);
        depth_apply_pass_ = VK_NULL_HANDLE;
    }

    VkAttachmentDescription att{};
    att.format = color_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    const VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;

    std::array<VkSubpassDependency, 2> deps{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[0].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rp_ci{};
    rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_ci.attachmentCount = 1;
    rp_ci.pAttachments = &att;
    rp_ci.subpassCount = 1;
    rp_ci.pSubpasses = &subpass;
    rp_ci.dependencyCount = static_cast<u32>(deps.size());
    rp_ci.pDependencies = deps.data();
    if (vkCreateRenderPass(device_, &rp_ci, nullptr, &depth_apply_pass_) != VK_SUCCESS) {
        spdlog::error("VisionRenderer: depth fog apply render pass creation failed");
        return;
    }

    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    push.size = sizeof(DepthApplyPush);
    VkPipelineLayoutCreateInfo pl_ci{};
    pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl_ci.setLayoutCount = 1;
    pl_ci.pSetLayouts = &depth_ds_layout_;
    pl_ci.pushConstantRangeCount = 1;
    pl_ci.pPushConstantRanges = &push;
    vkCreatePipelineLayout(device_, &pl_ci, nullptr, &depth_apply_layout_);

    VkShaderModule screen_vert =
        compile_glsl(device_, stencil_volume::kScreenVert, "vision_depth.vert", true);
    VkShaderModule depth_frag = compile_glsl(device_, kDepthApplyFrag, "vision_depth.frag", false);
    if (screen_vert && depth_frag && depth_apply_layout_) {
        depth_apply_pipeline_ = make_fullscreen_fog_pipeline(
            device_, depth_apply_pass_, depth_apply_layout_, screen_vert, depth_frag);
        depth_color_format_ = color_format;
    }
    if (screen_vert) vkDestroyShaderModule(device_, screen_vert, nullptr);
    if (depth_frag) vkDestroyShaderModule(device_, depth_frag, nullptr);
}

void VisionRenderer::update_depth_descriptors() {
    if (!device_ || !depth_only_view_ || !mask_sampler_ || !depth_sampler_) return;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        if (!depth_ds_[i] || !mask_image_[i].view || !fine_image_[i].view) {
            continue;
        }
        std::array<VkDescriptorImageInfo, 3> infos{};
        infos[0].sampler = mask_sampler_;
        infos[0].imageView = mask_image_[i].view;
        infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        infos[1].sampler = depth_sampler_;
        infos[1].imageView = depth_only_view_;
        infos[1].imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        infos[2] = infos[0];
        infos[2].imageView = fine_image_[i].view;

        std::array<VkWriteDescriptorSet, 3> writes{};
        for (u32 b = 0; b < 3; ++b) {
            writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[b].dstSet = depth_ds_[i];
            writes[b].dstBinding = b;
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[b].pImageInfo = &infos[b];
        }
        vkc::update_descriptor_sets(device_, static_cast<u32>(writes.size()), writes.data(), 0,
                                    nullptr);
    }
}

void VisionRenderer::destroy_depth_framebuffer() {
    if (device_ && depth_apply_fb_) {
        vkDestroyFramebuffer(device_, depth_apply_fb_, nullptr);
    }
    depth_apply_fb_ = VK_NULL_HANDLE;
    depth_fb_color_view_ = VK_NULL_HANDLE;
    depth_fb_w_ = 0;
    depth_fb_h_ = 0;
}

void VisionRenderer::set_depth_target(VkFormat color_format, VkImageView depth_only_view) {
    destroy_depth_framebuffer();
    depth_only_view_ = depth_only_view;
    if (!device_ || !depth_only_view_) return;
    init_depth_resources(color_format);
    update_depth_descriptors();
}

void VisionRenderer::init(VkDevice device, VmaAllocator allocator, VkRenderPass render_pass,
                          bool enable_legacy_stencil) {
    using namespace stencil_volume;
    device_ = device;
    allocator_ = allocator;

    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        circle_cap_[i] = 0;
        (void)ensure_circle_capacity(i, INITIAL_CIRCLES);
    }

    init_mask_resources(render_pass);

    if (!enable_legacy_stencil || !render_pass) return;

    // Legacy 3D cylinder stencil fallback (used only when an unmodified caller
    // invokes render() without first calling record_mask()).
    const std::vector<RingVertex> volume = ring_volume_vertices(0.0f, 1.0f);
    const std::vector<u16> indices = ring_volume_indices();
    index_count_ = static_cast<u32>(indices.size());
    make_buffer(allocator, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, sizeof(RingVertex) * volume.size(),
                volume_, volume.data());
    make_buffer(allocator, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, sizeof(u16) * indices.size(), indices_,
                indices.data());

    cast_layout_ = make_layout(device, VK_SHADER_STAGE_VERTEX_BIT, sizeof(CastPush));
    screen_layout_ = make_layout(device, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(f32) * 4);

    VkShaderModule cast_vert = compile_glsl(device, kCastVert, "vision_cast.vert", true);
    VkShaderModule cast_frag = compile_glsl(device, kCastFrag, "vision_cast.frag", false);
    VkShaderModule screen_vert = compile_glsl(device, kScreenVert, "vision_screen.vert", true);
    VkShaderModule screen_frag = compile_glsl(device, kScreenFrag, "vision_screen.frag", false);
    if (cast_vert && cast_frag && screen_vert && screen_frag) {
        constexpr auto keep = VK_STENCIL_OP_KEEP;
        PassState cast{true};
        cast.front = stencil(VK_COMPARE_OP_ALWAYS, 0xFF, 0x00, 0xFF, keep, keep,
                             VK_STENCIL_OP_INCREMENT_AND_WRAP);
        cast.back = cast.front;
        cast.back.depthFailOp = VK_STENCIL_OP_DECREMENT_AND_WRAP;
        cast_ = make_pipeline(device, render_pass, cast_layout_, cast_vert, cast_frag, cast);

        PassState fog;
        fog.front = fog.back = stencil(VK_COMPARE_OP_EQUAL, 0xFF, 0x00, 0x00, keep, keep, keep);
        fog.write = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
        fog.blend = true;
        fog_ = make_pipeline(device, render_pass, screen_layout_, screen_vert, screen_frag, fog);
    } else {
        spdlog::error("VisionRenderer: shader compilation failed");
    }
    for (VkShaderModule m : {cast_vert, cast_frag, screen_vert, screen_frag})
        if (m) vkDestroyShaderModule(device, m, nullptr);
}

std::array<f32, 4> VisionRenderer::fine_window() const {
    const f32 coarse = extent_ / static_cast<f32>(kMaskSize);
    if (view_pixel_ <= 0.0f) {
        return {};
    }
    const f32 fine =
        std::exp2(std::floor(std::log2(std::sqrt(2.0f * kSmallestVision * view_pixel_))));
    if (!(fine < coarse)) {
        return {};
    }
    const f32 half = 0.5f * static_cast<f32>(kMaskSize);
    return {(std::floor(view_x_ / fine) - half) * fine, (std::floor(view_z_ / fine) - half) * fine,
            1.0f / (fine * static_cast<f32>(kMaskSize)), fine};
}

void VisionRenderer::update(const std::vector<RangeRing>& circles, u32 fi, u64 serial, i32 army) {
    shared_source_ = nullptr;
    if (fi < FRAMES_IN_FLIGHT) shared_mask_[fi] = {};
    drawn_ = true;
    // Ping-pong reuse: if the active mask slot already holds this exact mask,
    // both frames in flight safely sample that SHADER_READ_ONLY_OPTIMAL mask image with
    // zero circle re-uploads and zero duplicate 1024x1024 fog mask passes.
    const size_t n = std::min<size_t>(circles.size(), MAX_CIRCLES);
    const std::array<f32, 4> window = fine_window();
    const bool same =
        serial != 0 && active_valid_ && active_serial_ == serial && active_army_ == army &&
        active_window_ == window && circles_.size() == n &&
        (n == 0 || std::memcmp(circles_.data(), circles.data(), sizeof(RangeRing) * n) == 0);
    if (fi < FRAMES_IN_FLIGHT && same && mask_recorded_[active_mask_slot_]) {
        frame_mask_slot_[fi] = active_mask_slot_;
        return;
    }
    if (circles.size() > MAX_CIRCLES && !warned_full_) {
        spdlog::warn("VisionRenderer: over {} vision circles", MAX_CIRCLES);
        warned_full_ = true;
    }
    circles_.assign(circles.begin(), circles.begin() + static_cast<std::ptrdiff_t>(n));
    if (fi >= FRAMES_IN_FLIGHT) return;

    // Flip to the idle mask slot whenever the current active slot has already been
    // recorded (and may still be read by the other in-flight frame).
    const u32 slot = (active_valid_ && mask_recorded_[active_mask_slot_]) ? (active_mask_slot_ ^ 1u)
                                                                          : active_mask_slot_;
    active_mask_slot_ = slot;
    active_serial_ = serial;
    active_army_ = army;
    active_window_ = window;
    active_valid_ = true;
    frame_mask_slot_[fi] = slot;
    mask_recorded_[slot] = false;

    const u32 count = static_cast<u32>(circles_.size());
    if (count > 0) {
        (void)ensure_circle_capacity(fi, count);
    }
    const u32 uploaded = std::min(count, circle_cap_[fi]);
    circle_count_[fi] = uploaded;
    if (circle_mapped_[fi] && uploaded > 0) {
        std::memcpy(circle_mapped_[fi], circles_.data(), sizeof(RangeRing) * uploaded);
        ++circle_uploads_total_;
    }

    const bool any =
        std::any_of(circles_.begin(), circles_.begin() + static_cast<std::ptrdiff_t>(uploaded),
                    [](const RangeRing& c) { return c.outer > 0.0f; });
    mask_all_fogged_[slot] = !any;
    const f32 inv_extent = 1.0f / extent_;
    mask_bounds_[slot] = {0.0f, 0.0f, inv_extent, inv_extent};
    mask_band_[slot] = kBandTexels * extent_ / static_cast<f32>(kMaskSize);
    fine_on_[slot] = window[3] > 0.0f;
    fine_bounds_[slot] = {window[0], window[1], window[2], window[2]};
    fine_band_[slot] = kBandTexels * window[3];
}

VisionRenderer::SharedMask VisionRenderer::shared_mask(u32 fi) const {
    if (fi >= FRAMES_IN_FLIGHT) return {};
    if (shared_mask_[fi].ready) return shared_mask_[fi];
    const u32 slot = frame_mask_slot_[fi];
    return {mask_ds_[slot], mask_bounds_[slot], mask_all_fogged_[slot],
            drawn_ && mask_recorded_[slot] && mask_ds_[slot] != VK_NULL_HANDLE};
}

void VisionRenderer::use_shared_mask(const VisionRenderer& source, u32 fi) {
    shared_source_ = &source;
    drawn_ = source.drawn();
    if (fi < FRAMES_IN_FLIGHT) {
        shared_mask_[fi] = source.shared_mask(fi);
    }
}

void VisionRenderer::record_pass(VkCommandBuffer cmd, u32 fi, VkFramebuffer fb,
                                 const std::array<f32, 4>& bounds, f32 band, bool draw) const {
    std::array<VkClearValue, 2> clear{};
    clear[0].color = {{band, 0.0f, 0.0f, 0.0f}};
    clear[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = mask_pass_;
    begin.framebuffer = fb;
    begin.renderArea = {{0, 0}, {kMaskSize, kMaskSize}};
    begin.clearValueCount = static_cast<u32>(clear.size());
    begin.pClearValues = clear.data();
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);

    if (draw && circle_count_[fi] > 0 && circle_buf_[fi].buffer) {
        const VkRect2D area{{0, 0}, {kMaskSize, kMaskSize}};
        vkc::set_area(cmd, area);
        MaskDrawPush push{};
        push.origin[0] = bounds[0];
        push.origin[1] = bounds[1];
        push.inv_size[0] = bounds[2];
        push.inv_size[1] = bounds[3];
        push.band = band;
        VkBuffer buf = circle_buf_[fi].buffer;
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &offset);
        for (VkPipeline pipeline : {mask_inner_pipeline_, mask_draw_pipeline_}) {
            push.inner = pipeline == mask_inner_pipeline_ ? 1.0f : 0.0f;
            vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkc::push_constants(cmd, mask_draw_layout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push),
                                &push);
            vkc::draw(cmd, 6, circle_count_[fi], 0, 0);
        }
    }

    vkCmdEndRenderPass(cmd);
}

void VisionRenderer::record_mask(VkCommandBuffer cmd, u32 fi) {
    if (!drawn_ || fi >= FRAMES_IN_FLIGHT || !mask_pass_ || !mask_draw_pipeline_) {
        return;
    }
    const u32 slot = frame_mask_slot_[fi];
    if (!mask_fb_[slot]) {
        return;
    }
    if (mask_recorded_[slot]) {
        return;
    }

    record_pass(cmd, fi, mask_fb_[slot], mask_bounds_[slot], mask_band_[slot],
                !mask_all_fogged_[slot]);
    if (fine_fb_[slot]) {
        record_pass(cmd, fi, fine_fb_[slot], fine_bounds_[slot], fine_band_[slot],
                    fine_on_[slot] && !mask_all_fogged_[slot]);
    }
    mask_recorded_[slot] = true;
    ++mask_records_total_;
}

void VisionRenderer::render(VkCommandBuffer cmd, const VkRect2D& area, const f32* view_proj,
                            u32 fi) const {
    if (!drawn_ || fi >= FRAMES_IN_FLIGHT) return;

    // 2D mask path (shared from world VisionRenderer or locally recorded).
    const u32 slot = frame_mask_slot_[fi];
    const bool use_shared = shared_mask_[fi].ready && shared_mask_[fi].ds != VK_NULL_HANDLE;
    VkDescriptorSet active_ds = use_shared ? shared_mask_[fi].ds : mask_ds_[slot];
    const auto& active_bounds = use_shared ? shared_mask_[fi].bounds : mask_bounds_[slot];
    const bool active_all_fogged =
        use_shared ? shared_mask_[fi].all_fogged : mask_all_fogged_[slot];
    if ((use_shared || mask_recorded_[slot]) && mask_ortho_pipeline_ && active_ds) {
        OrthoApplyPush push{};
        if (!active_all_fogged) {
            if (!mat4_invert(view_proj, push.inv_view_proj)) return;
        }
        push.area[0] = static_cast<f32>(area.offset.x);
        push.area[1] = static_cast<f32>(area.offset.y);
        push.area[2] = static_cast<f32>(area.extent.width);
        push.area[3] = static_cast<f32>(area.extent.height);
        std::memcpy(push.mask_bounds, active_bounds.data(), sizeof(push.mask_bounds));
        push.plane_y = plane_y_;
        push.fog_alpha = kFogAlpha;
        push.all_fogged = active_all_fogged ? 1u : 0u;

        vkc::set_area(cmd, area);
        vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mask_ortho_pipeline_);
        vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mask_ortho_layout_, 0, 1,
                                  &active_ds, 0, nullptr);
        vkc::push_constants(cmd, mask_ortho_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push),
                            &push);
        vkc::draw(cmd, 3, 1, 0, 0);
        return;
    }

    // Legacy 3D stencil fallback when caller has not invoked record_mask()
    if (!cast_ || !fog_ || !circle_buf_[fi].buffer) return;
    vkc::set_area(cmd, area);

    VkClearAttachment clear{};
    clear.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    clear.clearValue.depthStencil = {1.0f, 0};
    VkClearRect rect{};
    rect.rect = area;
    rect.layerCount = 1;
    vkCmdClearAttachments(cmd, 1, &clear, 1, &rect);

    if (circle_count_[fi] > 0) {
        CastPush push{};
        std::memcpy(push.view_proj, view_proj, sizeof(push.view_proj));
        push.heights[0] = bottom_;
        push.heights[1] = top_;
        vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cast_);
        vkc::push_constants(cmd, cast_layout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), &push);
        const std::array<VkBuffer, 2> buffers = {volume_.buffer, circle_buf_[fi].buffer};
        const std::array<VkDeviceSize, 2> offsets = {0, 0};
        vkCmdBindVertexBuffers(cmd, 0, 2, buffers.data(), offsets.data());
        vkCmdBindIndexBuffer(cmd, indices_.buffer, 0, VK_INDEX_TYPE_UINT16);
        vkc::draw_indexed(cmd, index_count_, circle_count_[fi], 0, 0, 0);
    }
    constexpr std::array<f32, 4> kFog = {0.0f, 0.0f, 0.0f, kFogAlpha};
    vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fog_);
    vkc::push_constants(cmd, screen_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(kFog),
                        kFog.data());
    vkc::draw(cmd, 3, 1, 0, 0);
}

void VisionRenderer::render_with_depth(VkCommandBuffer cmd, VkImageView scene_color_view,
                                       u32 target_w, u32 target_h, const VkRect2D& area,
                                       const f32* view_proj, u32 fi) {
    if (!drawn_ || fi >= FRAMES_IN_FLIGHT) return;
    const u32 slot = frame_mask_slot_[fi];
    if (!mask_recorded_[slot] || !depth_apply_pipeline_ || !depth_apply_pass_ || !depth_ds_[slot] ||
        !scene_color_view || target_w == 0 || target_h == 0) {
        return;
    }

    if (depth_apply_fb_ == VK_NULL_HANDLE || depth_fb_color_view_ != scene_color_view ||
        depth_fb_w_ != target_w || depth_fb_h_ != target_h) {
        destroy_depth_framebuffer();
        VkFramebufferCreateInfo fb_ci{};
        fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb_ci.renderPass = depth_apply_pass_;
        fb_ci.attachmentCount = 1;
        fb_ci.pAttachments = &scene_color_view;
        fb_ci.width = target_w;
        fb_ci.height = target_h;
        fb_ci.layers = 1;
        if (vkCreateFramebuffer(device_, &fb_ci, nullptr, &depth_apply_fb_) != VK_SUCCESS) {
            spdlog::error("VisionRenderer: failed to create depth fog apply framebuffer");
            return;
        }
        depth_fb_color_view_ = scene_color_view;
        depth_fb_w_ = target_w;
        depth_fb_h_ = target_h;
    }

    DepthApplyPush push{};
    if (!mask_all_fogged_[slot]) {
        if (!mat4_invert(view_proj, push.inv_view_proj)) return;
    }
    push.area[0] = static_cast<f32>(area.offset.x);
    push.area[1] = static_cast<f32>(area.offset.y);
    push.area[2] = static_cast<f32>(area.extent.width);
    push.area[3] = static_cast<f32>(area.extent.height);
    std::memcpy(push.mask_bounds, mask_bounds_[slot].data(), sizeof(push.mask_bounds));
    std::memcpy(push.fine_bounds, fine_bounds_[slot].data(), sizeof(push.fine_bounds));
    push.fog_alpha = kFogAlpha;
    push.all_fogged = mask_all_fogged_[slot] ? 1u : 0u;
    push.fine_on = fine_on_[slot] ? 1u : 0u;

    VkRenderPassBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = depth_apply_pass_;
    begin.framebuffer = depth_apply_fb_;
    begin.renderArea = area;
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);

    vkc::set_area(cmd, area);
    vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depth_apply_pipeline_);
    vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depth_apply_layout_, 0, 1,
                              &depth_ds_[slot], 0, nullptr);
    vkc::push_constants(cmd, depth_apply_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push),
                        &push);
    vkc::draw(cmd, 3, 1, 0, 0);

    vkCmdEndRenderPass(cmd);
}

void VisionRenderer::destroy(VkDevice device, VmaAllocator allocator) {
    if (device) device_ = device;
    if (allocator) allocator_ = allocator;

    destroy_depth_framebuffer();
    if (device_) {
        for (VkPipeline* p : {&cast_, &fog_, &mask_draw_pipeline_, &mask_inner_pipeline_,
                              &mask_ortho_pipeline_, &depth_apply_pipeline_}) {
            if (*p) vkDestroyPipeline(device_, *p, nullptr);
            *p = VK_NULL_HANDLE;
        }
        for (VkPipelineLayout* l : {&cast_layout_, &screen_layout_, &mask_draw_layout_,
                                    &mask_ortho_layout_, &depth_apply_layout_}) {
            if (*l) vkDestroyPipelineLayout(device_, *l, nullptr);
            *l = VK_NULL_HANDLE;
        }
        for (VkRenderPass* rp : {&mask_pass_, &depth_apply_pass_}) {
            if (*rp) vkDestroyRenderPass(device_, *rp, nullptr);
            *rp = VK_NULL_HANDLE;
        }
        for (auto* fbs : {&mask_fb_, &fine_fb_}) {
            for (VkFramebuffer& fb : *fbs) {
                if (fb) {
                    vkDestroyFramebuffer(device_, fb, nullptr);
                }
                fb = VK_NULL_HANDLE;
            }
        }
        for (auto* images : {&mask_image_, &fine_image_}) {
            for (AllocatedImage& img : *images) {
                if (img.view) {
                    vkDestroyImageView(device_, img.view, nullptr);
                }
                if (img.image && allocator_) {
                    vmaDestroyImage(allocator_, img.image, img.allocation);
                }
                img = {};
            }
        }
        if (mask_depth_.view) {
            vkDestroyImageView(device_, mask_depth_.view, nullptr);
        }
        if (mask_depth_.image && allocator_) {
            vmaDestroyImage(allocator_, mask_depth_.image, mask_depth_.allocation);
        }
        mask_depth_ = {};
        if (ds_pool_) vkDestroyDescriptorPool(device_, ds_pool_, nullptr);
        ds_pool_ = VK_NULL_HANDLE;
        mask_ds_.fill(VK_NULL_HANDLE);
        depth_ds_.fill(VK_NULL_HANDLE);
        if (mask_ds_layout_) vkDestroyDescriptorSetLayout(device_, mask_ds_layout_, nullptr);
        mask_ds_layout_ = VK_NULL_HANDLE;
        if (depth_ds_layout_) vkDestroyDescriptorSetLayout(device_, depth_ds_layout_, nullptr);
        depth_ds_layout_ = VK_NULL_HANDLE;
        if (mask_sampler_) vkDestroySampler(device_, mask_sampler_, nullptr);
        mask_sampler_ = VK_NULL_HANDLE;
        if (depth_sampler_) vkDestroySampler(device_, depth_sampler_, nullptr);
        depth_sampler_ = VK_NULL_HANDLE;
    }

    const auto free_buf = [&](AllocatedBuffer& b) {
        if (b.buffer && allocator_) vmaDestroyBuffer(allocator_, b.buffer, b.allocation);
        b = {};
    };
    free_buf(volume_);
    free_buf(indices_);
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        free_buf(circle_buf_[i]);
        circle_mapped_[i] = nullptr;
        circle_cap_[i] = 0;
    }
    circle_count_.fill(0);
    mask_recorded_.fill(false);
    mask_all_fogged_.fill(false);
    frame_mask_slot_.fill(0);
    active_mask_slot_ = 0;
    active_serial_ = 0;
    active_army_ = -2;
    active_valid_ = false;
    shared_mask_.fill({});
    shared_source_ = nullptr;
    active_window_ = {};
    depth_only_view_ = VK_NULL_HANDLE;
    depth_color_format_ = VK_FORMAT_UNDEFINED;
    circles_.clear();
    drawn_ = false;
    device_ = VK_NULL_HANDLE;
    allocator_ = VK_NULL_HANDLE;
}

} // namespace osc::renderer
