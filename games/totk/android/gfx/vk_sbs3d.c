/* Stereoscopic Side-by-Side (SBS) 3D for XR glasses (XREAL Air 2 / One).
 * Supports three live-switchable 3D engines:
 *   0 = Depth Reprojection: 32-step continuous heightfield raymarch + 3-tap edge smooth + un-warped HUD.
 *   1 = Dual-Camera (AFR): alternates genuine Left/Right 3D perspective camera matrices on even/odd
 *       frames in TotK's 2368-byte camera UBO, caches both real eye buffers, and composites them
 *       side-by-side with the current frame's 2D HUD cleanly on top at zero parallax.
 *   2 = Same-Tick Dual-Pass (Single-Submission True 3D): renders both Left & Right eyes from the exact
 *       same frozen tick inside ONE Vulkan submission (zero double snapshot-arena stalls), with Oculus-style
 *       Shadow-Map Reuse on Pass 2 + UI-Once on Pass 1.
 * Plus Hardware Fixed Foveated Rendering (VK_KHR_fragment_shading_rate on Adreno 830) and multi-level
 * Unreal-style Far-Distance 2D cutoff. */
#include "vk_sbs3d.h"
#include "vk_present_slots.h"
#include "vk_sbs3d_spv.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { SBS_SLOTS = VK_PRESENT_SLOT_CAPACITY, SBS_CAM_CACHE = 4, SBS_VRS_CACHE = 32 };

typedef struct {
    VkImage image;
    VkImageView raw, display;
    vk_alloc memory;
    uint32_t w, h;
    VkFormat format;
    int is_depth;
} sbs_image;

typedef struct {
    VkImage image;
    VkImageView view;
    vk_alloc memory;
    uint32_t w, h;
    int level;
    int ready;
} sbs_vrs_image;

typedef struct {
    float uv_rect[4];
    float depth_rect[4];
    float sep;
    float conv;
    float has_depth;
    float has_hud;
    float dual_cam;
    float dual_parity;
    float foveation;
    float far_2d;
    float extra[4];
} sbs_push;

typedef struct {
    uint64_t sub;
    uint64_t addr;
    uint64_t hash;
    int parity;
    int is_cam;
    VkDescriptorBufferInfo desc;
} sbs_cam_cache;

static struct {
    _Atomic int inited;
    _Atomic int mode;
    _Atomic int engine;
    _Atomic int flags;
    _Atomic uint32_t depth_bits; /* float 0..100 stored as u32 bits */
    _Atomic uint32_t conv_bits;  /* float 0..100 stored as u32 bits */

    int ready, failed;
    VkSampler linear_sampler, nearest_sampler;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipeline_unorm, pipeline_srgb;

    sbs_image scene3d;
    sbs_image eye_buf[2];
    int eye_valid[2];
    sbs_image depth_copy;
    sbs_image out_slot[SBS_SLOTS];
    sbs_vrs_image vrs_cache[SBS_VRS_CACHE];

    /* Per-frame candidate main 3D depth buffer (reset each frame, owned by recording thread) */
    VkImage cand_depth_img;
    VkFormat cand_depth_fmt;
    uint32_t cand_depth_w, cand_depth_h;
    uint32_t cand_depth_vp_w, cand_depth_vp_h;
    unsigned cand_depth_level, cand_depth_layer;
    VkImageAspectFlags cand_depth_aspect;

    uint32_t captured_vp_w, captured_vp_h;
    int captured_hud;
    int captured_depth;

    /* Dual-Camera (AFR & Same-Tick Dual-Pass) per-frame state (owned by walking/recording thread) */
    int frame_parity;
    int dualcam_patched;
    int dualpass_in_pass;   /* 1 while inside submit_exec Dual-Pass loop */
    int dualpass_p1_done;   /* 1 on Pass 1 after first_ui captured eye_buf[0] (enables UI-Once skip) */
    int last_engine;
    int dualcam_logged;
    int vrs_logged_level;
    /* Oculus Asynchronous Timewarp (ATW) camera rotation tracker for Dual-Cam AFR */
    int prev_cam_valid;
    float prev_cam_r[3], prev_cam_u[3], prev_cam_b[3];
    int cur_cam_recorded;
    float cur_cam_r[3], cur_cam_u[3], cur_cam_b[3];
    float atw_du, atw_dv;
    sbs_cam_cache cam_cache[SBS_CAM_CACHE];
    unsigned cam_cache_next;
} S3D;

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int sbs_fov_level(int flags)   { int v = (flags & VK_SBS3D_FOV_MASK) >> VK_SBS3D_FOV_SHIFT; return v > 4 ? 4 : v; }
static int sbs_far2d_level(int flags) { int v = (flags & VK_SBS3D_FAR2D_MASK) >> VK_SBS3D_FAR2D_SHIFT; return v > 4 ? 4 : v; }
static int sbs_dpopt_mode(int flags)  { int v = (flags & VK_SBS3D_DPOPT_MASK) >> VK_SBS3D_DPOPT_SHIFT; return v > 2 ? 0 : v; }

static uint64_t fnv1a_bytes(const uint8_t *p, size_t n, uint64_t seed) {
    uint64_t h = seed ? seed : 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void sbs_image_free(sbs_image *im) {
    if (im->display && im->display != im->raw) vkDestroyImageView(V.dev, im->display, NULL);
    if (im->raw) vkDestroyImageView(V.dev, im->raw, NULL);
    if (im->image) vkDestroyImage(V.dev, im->image, NULL);
    vk_mem_free(&im->memory);
    memset(im, 0, sizeof *im);
}

static void sbs_vrs_free(sbs_vrs_image *v) {
    if (v->view) vkDestroyImageView(V.dev, v->view, NULL);
    if (v->image) vkDestroyImage(V.dev, v->image, NULL);
    vk_mem_free(&v->memory);
    memset(v, 0, sizeof *v);
}

static int sbs_image_make(sbs_image *im, uint32_t w, uint32_t h, VkFormat format, int is_depth, int color_attach) {
    if (!w || !h || w > V.props.limits.maxImageDimension2D || h > V.props.limits.maxImageDimension2D) return 0;
    if (im->image && im->w == w && im->h == h && im->format == format && im->is_depth == is_depth) return 1;
    if (im->image) vkDeviceWaitIdle(V.dev);
    sbs_image_free(im);

    VkFormat raw = (!is_depth && format == VK_FORMAT_R8G8B8A8_SRGB) ? VK_FORMAT_R8G8B8A8_UNORM : format;
    VkFormat formats[2] = {raw, format};
    VkImageFormatListCreateInfo list = {
        VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .viewFormatCount = 2,
        .pViewFormats = formats
    };
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!is_depth) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (color_attach) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    VkImageCreateInfo ci = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        raw != format ? &list : NULL,
        .flags = raw != format ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage
    };
    if (vkCreateImage(V.dev, &ci, NULL, &im->image) != VK_SUCCESS) {
        memset(im, 0, sizeof *im);
        return 0;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(V.dev, im->image, &req);
    if (!vk_mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &im->memory)) {
        vkDestroyImage(V.dev, im->image, NULL);
        memset(im, 0, sizeof *im);
        return 0;
    }
    VKCHECK(vkBindImageMemory(V.dev, im->image, im->memory.mem, im->memory.off));
    VkImageAspectFlags aspect = is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi = {
        VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = im->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = raw,
        .subresourceRange = {aspect, 0, 1, 0, 1}
    };
    if (vkCreateImageView(V.dev, &vi, NULL, &im->raw) != VK_SUCCESS) {
        sbs_image_free(im);
        return 0;
    }
    im->display = im->raw;
    if (raw != format) {
        vi.format = format;
        if (vkCreateImageView(V.dev, &vi, NULL, &im->display) != VK_SUCCESS) {
            im->display = im->raw;
            sbs_image_free(im);
            return 0;
        }
    }
    im->w = w; im->h = h; im->format = format; im->is_depth = is_depth;
    return 1;
}

static void sbs_transition(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect,
                           VkImageLayout old_l, VkImageLayout new_l,
                           VkPipelineStageFlags2 src_s, VkAccessFlags2 src_a,
                           VkPipelineStageFlags2 dst_s, VkAccessFlags2 dst_a) {
    VkImageMemoryBarrier2 b = {
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src_s, .srcAccessMask = src_a,
        .dstStageMask = dst_s, .dstAccessMask = dst_a,
        .oldLayout = old_l, .newLayout = new_l,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {aspect, 0, 1, 0, 1}
    };
    VkDependencyInfo d = {
        VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &b
    };
    vkCmdPipelineBarrier2(cb, &d);
}

/* Hardware Fixed Foveated Rendering (VK_KHR_fragment_shading_rate):
 * Generates a tiny R8_UINT shading-rate map (e.g. 80x45 = 3.6 KB) where:
 *   0x00 = 1x1 (full native center), 0x05 = 2x2 (4x fewer fragments), 0x0A = 4x4 (16x fewer fragments).
 * Uploaded ONLY when pass resolution or foveation level changes — zero per-frame CPU/DMA overhead. */
int vk_sbs3d_vrs_attachment(VkCommandBuffer cb, uint32_t pass_w, uint32_t pass_h,
                            VkRenderingFragmentShadingRateAttachmentInfoKHR *out) {
    if (!V.has_vrs_attach || !V.vrs_texel_w || !V.vrs_texel_h || !out || !cb) return 0;
    if (!vk_sbs3d_active() || pass_w < 640 || pass_h < 360) return 0;
    int lvl = sbs_fov_level(vk_sbs3d_flags());
    if (lvl <= 0) return 0;

    uint32_t vw = (pass_w + V.vrs_texel_w - 1u) / V.vrs_texel_w;
    uint32_t vh = (pass_h + V.vrs_texel_h - 1u) / V.vrs_texel_h;
    if (!vw || !vh || vw > 1024 || vh > 1024) return 0;

    /* Persistent multi-slot cache keyed by (vw, vh, lvl): TotK renders multiple target sizes
     * (720x720, 800x448, 1440x1440, 1600x896) inside the SAME command buffer, so we MUST NEVER
     * destroy a VRS VkImage/VkImageView mid-frame while earlier passes in cb still reference it. */
    sbs_vrs_image *v = NULL;
    for (unsigned i = 0; i < SBS_VRS_CACHE; i++) {
        sbs_vrs_image *c = &S3D.vrs_cache[i];
        if (c->ready && c->w == vw && c->h == vh && c->level == lvl) {
            v = c;
            break;
        }
        if (!v && !c->image) v = c;
    }
    if (!v) return 0;

    if (!v->ready) {
        VkImageCreateInfo ci = {
            VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8_UINT,
            .extent = {vw, vh, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT
        };
        if (vkCreateImage(V.dev, &ci, NULL, &v->image) != VK_SUCCESS) {
            memset(v, 0, sizeof *v);
            return 0;
        }
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(V.dev, v->image, &req);
        if (!vk_mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &v->memory)) {
            vkDestroyImage(V.dev, v->image, NULL);
            memset(v, 0, sizeof *v);
            return 0;
        }
        VKCHECK(vkBindImageMemory(V.dev, v->image, v->memory.mem, v->memory.off));
        VkImageViewCreateInfo vi = {
            VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = v->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8_UINT,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}
        };
        if (vkCreateImageView(V.dev, &vi, NULL, &v->view) != VK_SUCCESS) {
            sbs_vrs_free(v);
            return 0;
        }
        v->w = vw;
        v->h = vh;

        /* Build radial foveation shading-rate map (Vulkan spec §27.6: (log2(w)<<2)|log2(h)) */
        float r_1x1, r_2x2;
        switch (lvl) {
            case 1:  r_1x1 = 0.65f; r_2x2 = 1.15f; break; /* Low: wide 1x1 center, 2x2 outer edges */
            case 2:  r_1x1 = 0.50f; r_2x2 = 0.78f; break; /* Med (Quest): 1x1 center, 2x2 mid, 4x4 outer */
            case 3:  r_1x1 = 0.38f; r_2x2 = 0.64f; break; /* High: aggressive 2x2/4x4 for 60 FPS Dual-Pass */
            default: r_1x1 = 0.28f; r_2x2 = 0.52f; break; /* Ultra: tight 1x1 focal spot, max GPU savings */
        }
        uint8_t rate_4x4 = V.vrs_has_4x4 ? 0x0Au : 0x05u; /* 4x4 if supported, else 2x2 */

        VkBuffer tb; VkDeviceSize to;
        size_t nbytes = (size_t)vw * (size_t)vh;
        uint8_t *dst = vk_transient(nbytes, 16, &tb, &to);
        for (uint32_t y = 0; y < vh; y++) {
            float ny = (((float)y + 0.5f) / (float)vh) * 2.0f - 1.0f;
            for (uint32_t x = 0; x < vw; x++) {
                float nx = (((float)x + 0.5f) / (float)vw) * 2.0f - 1.0f;
                float r = sqrtf(nx * nx + ny * ny);
                uint8_t code = (r <= r_1x1) ? 0x00u : ((r <= r_2x2) ? 0x05u : rate_4x4);
                dst[y * vw + x] = code;
            }
        }

        sbs_transition(cb, v->image, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy reg = {
            .bufferOffset = to,
            .bufferRowLength = vw,
            .bufferImageHeight = vh,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {vw, vh, 1}
        };
        vkCmdCopyBufferToImage(cb, tb, v->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        sbs_transition(cb, v->image, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR,
                       VK_ACCESS_2_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR);
        v->level = lvl;
        v->ready = 1;
        if (S3D.vrs_logged_level != lvl) {
            S3D.vrs_logged_level = lvl;
            LOGV("[sbs3d-vrs] Hardware FFR active: level=%d map=%ux%u (texel=%ux%u 4x4=%d)",
                 lvl, vw, vh, V.vrs_texel_w, V.vrs_texel_h, V.vrs_has_4x4);
        }
    }

    *out = (VkRenderingFragmentShadingRateAttachmentInfoKHR){
        VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
        .pNext = NULL,
        .imageView = v->view,
        .imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
        .shadingRateAttachmentTexelSize = {V.vrs_texel_w, V.vrs_texel_h}
    };
    return 1;
}

static int sbs_ensure_ready(void) {
    if (S3D.ready) return 1;
    if (S3D.failed || !V.dev) return 0;

    VkSamplerCreateInfo lsi = {
        VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
    };
    VkSamplerCreateInfo nsi = lsi;
    nsi.magFilter = VK_FILTER_NEAREST;
    nsi.minFilter = VK_FILTER_NEAREST;
    if (vkCreateSampler(V.dev, &lsi, NULL, &S3D.linear_sampler) != VK_SUCCESS ||
        vkCreateSampler(V.dev, &nsi, NULL, &S3D.nearest_sampler) != VK_SUCCESS) {
        S3D.failed = 1;
        return 0;
    }

    VkDescriptorSetLayoutBinding bindings[4] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .pImmutableSamplers = &S3D.linear_sampler},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .pImmutableSamplers = &S3D.linear_sampler},
        {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .pImmutableSamplers = &S3D.nearest_sampler},
        {.binding = 3, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .pImmutableSamplers = &S3D.linear_sampler}
    };
    VkDescriptorSetLayoutCreateInfo dsl_ci = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4, .pBindings = bindings
    };
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(sbs_push)};
    if (vkCreateDescriptorSetLayout(V.dev, &dsl_ci, NULL, &S3D.dsl) != VK_SUCCESS) {
        S3D.failed = 1; return 0;
    }
    VkPipelineLayoutCreateInfo pl_ci = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &S3D.dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr
    };
    if (vkCreatePipelineLayout(V.dev, &pl_ci, NULL, &S3D.layout) != VK_SUCCESS) {
        S3D.failed = 1; return 0;
    }

    VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vmi = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof vk_sbs3d_vert_spv, .pCode = vk_sbs3d_vert_spv
    };
    VkShaderModuleCreateInfo fmi = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof vk_sbs3d_frag_spv, .pCode = vk_sbs3d_frag_spv
    };
    if (vkCreateShaderModule(V.dev, &vmi, NULL, &vert) != VK_SUCCESS ||
        vkCreateShaderModule(V.dev, &fmi, NULL, &frag) != VK_SUCCESS) {
        if (vert) vkDestroyShaderModule(V.dev, vert, NULL);
        if (frag) vkDestroyShaderModule(V.dev, frag, NULL);
        S3D.failed = 1; return 0;
    }

    VkFormat out_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState att = {.colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &att};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rend = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &out_fmt};
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main"}
    };
    VkGraphicsPipelineCreateInfo pi = {
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rend,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &blend,
        .pDynamicState = &dy, .layout = S3D.layout
    };
    VkResult res = vk_pcache_graphics(&pi, &S3D.pipeline_unorm);
    if (res == VK_SUCCESS) {
        out_fmt = VK_FORMAT_R8G8B8A8_SRGB;
        res = vk_pcache_graphics(&pi, &S3D.pipeline_srgb);
    }
    vkDestroyShaderModule(V.dev, vert, NULL);
    vkDestroyShaderModule(V.dev, frag, NULL);
    if (res != VK_SUCCESS) {
        S3D.failed = 1; return 0;
    }
    S3D.ready = 1;
    LOGV("[sbs3d] Vulkan SBS 3D pipeline initialized (Depth Reproj + Dual-Cam AFR + Oculus Dual-Pass + HW VRS=%d)", V.has_vrs_attach);
    return 1;
}

void vk_sbs3d_init(void) {
    if (atomic_exchange_explicit(&S3D.inited, 1, memory_order_acq_rel)) return;
    int mode = VK_SBS3D_OFF;
    int engine = VK_SBS3D_ENGINE_DEPTH;
    int flags = 0;
    float depth = 40.0f;
    float conv = 35.0f;

    const char *m = getenv("TOTK_SBS3D");
    if (m && *m) {
        if (!strcmp(m, "half") || !strcmp(m, "1")) mode = VK_SBS3D_HALF;
        else if (!strcmp(m, "full") || !strcmp(m, "2")) mode = VK_SBS3D_FULL;
        else if (!strcmp(m, "auto") || !strcmp(m, "3")) mode = VK_SBS3D_AUTO;
        else mode = VK_SBS3D_OFF;
    }
    const char *e = getenv("TOTK_SBS3D_ENGINE");
    if (e && *e) {
        if (!strcmp(e, "dualcam") || !strcmp(e, "afr") || !strcmp(e, "1")) engine = VK_SBS3D_ENGINE_DUALCAM;
        else if (!strcmp(e, "dualpass") || !strcmp(e, "2")) engine = VK_SBS3D_ENGINE_DUALPASS;
        else engine = VK_SBS3D_ENGINE_DEPTH;
    }
    const char *fov = getenv("TOTK_SBS3D_FOVEATION");
    if (fov && *fov) {
        int fl = atoi(fov);
        if (!strcmp(fov, "on") || !strcmp(fov, "true")) fl = 2;
        if (fl < 0) fl = 0; else if (fl > 4) fl = 4;
        flags |= (fl << VK_SBS3D_FOV_SHIFT);
    }
    const char *f2d = getenv("TOTK_SBS3D_FAR2D");
    if (f2d && *f2d) {
        int fl = atoi(f2d);
        if (!strcmp(f2d, "on") || !strcmp(f2d, "true")) fl = 2;
        if (fl < 0) fl = 0; else if (fl > 4) fl = 4;
        flags |= (fl << VK_SBS3D_FAR2D_SHIFT);
    }
    const char *dpo = getenv("TOTK_SBS3D_DPOPT");
    if (dpo && *dpo) {
        int fl = atoi(dpo);
        if (fl < 0) fl = 0; else if (fl > 2) fl = 0;
        flags |= (fl << VK_SBS3D_DPOPT_SHIFT);
    }

    const char *d = getenv("TOTK_SBS3D_DEPTH");
    if (d && *d) {
        char *end = NULL; float v = strtof(d, &end);
        if (end != d && isfinite(v)) depth = clampf(v, 0.0f, 100.0f);
    }
    const char *c = getenv("TOTK_SBS3D_CONVERGENCE");
    if (c && *c) {
        char *end = NULL; float v = strtof(c, &end);
        if (end != c && isfinite(v)) conv = clampf(v, 0.0f, 100.0f);
    }

    atomic_store_explicit(&S3D.mode, mode, memory_order_relaxed);
    atomic_store_explicit(&S3D.engine, engine, memory_order_relaxed);
    atomic_store_explicit(&S3D.flags, flags, memory_order_relaxed);
    atomic_store_explicit(&S3D.depth_bits, f2u(depth), memory_order_relaxed);
    atomic_store_explicit(&S3D.conv_bits, f2u(conv), memory_order_relaxed);
    if (mode != VK_SBS3D_OFF)
        LOGV("[sbs3d] enabled at startup: mode=%d engine=%d flags=0x%x (fov=%d far2d=%d dpopt=%d) depth=%.1f%% conv=%.1f%%",
             mode, engine, flags, sbs_fov_level(flags), sbs_far2d_level(flags), sbs_dpopt_mode(flags), depth, conv);
}

int vk_sbs3d_mode(void) {
    return atomic_load_explicit(&S3D.mode, memory_order_acquire);
}

int vk_sbs3d_active(void) {
    return atomic_load_explicit(&S3D.mode, memory_order_acquire) != VK_SBS3D_OFF;
}

int vk_sbs3d_engine(void) {
    return atomic_load_explicit(&S3D.engine, memory_order_acquire);
}

int vk_sbs3d_flags(void) {
    return atomic_load_explicit(&S3D.flags, memory_order_acquire);
}

int vk_sbs3d_vrs_texel_size(void) {
    return V.has_vrs_attach ? (int)V.vrs_texel_w : 0;
}

int vk_sbs3d_dualcam_active(void) {
    if (atomic_load_explicit(&S3D.mode, memory_order_acquire) == VK_SBS3D_OFF) return 0;
    int eng = atomic_load_explicit(&S3D.engine, memory_order_acquire);
    return eng == VK_SBS3D_ENGINE_DUALCAM || eng == VK_SBS3D_ENGINE_DUALPASS;
}

int vk_sbs3d_dualpass_active(void) {
    return atomic_load_explicit(&S3D.mode, memory_order_acquire) != VK_SBS3D_OFF &&
           atomic_load_explicit(&S3D.engine, memory_order_acquire) == VK_SBS3D_ENGINE_DUALPASS;
}

int vk_sbs3d_is_full(uint32_t win_w, uint32_t win_h) {
    int m = vk_sbs3d_mode();
    if (m == VK_SBS3D_FULL) return 1;
    if (m == VK_SBS3D_AUTO) return win_h > 0 && win_w >= win_h * 3u;
    return 0;
}

void vk_sbs3d_set(int mode, float depth_pct, float conv_pct, int engine, int flags) {
    atomic_store_explicit(&S3D.inited, 1, memory_order_release);
    if (mode < VK_SBS3D_OFF || mode > VK_SBS3D_AUTO) mode = VK_SBS3D_OFF;
    if (engine < VK_SBS3D_ENGINE_DEPTH || engine > VK_SBS3D_ENGINE_DUALPASS) engine = VK_SBS3D_ENGINE_DEPTH;
    flags &= VK_SBS3D_FLAGS_VALID;
    depth_pct = clampf(isfinite(depth_pct) ? depth_pct : 40.0f, 0.0f, 100.0f);
    conv_pct  = clampf(isfinite(conv_pct)  ? conv_pct  : 35.0f, 0.0f, 100.0f);
    atomic_store_explicit(&S3D.depth_bits, f2u(depth_pct), memory_order_relaxed);
    atomic_store_explicit(&S3D.conv_bits, f2u(conv_pct), memory_order_relaxed);
    atomic_store_explicit(&S3D.engine, engine, memory_order_relaxed);
    atomic_store_explicit(&S3D.flags, flags, memory_order_relaxed);
    atomic_store_explicit(&S3D.mode, mode, memory_order_release);
    LOGV("[sbs3d] live update: mode=%d engine=%d flags=0x%x (fov=%d far2d=%d dpopt=%d) depth=%.1f%% conv=%.1f%%",
         mode, engine, flags, sbs_fov_level(flags), sbs_far2d_level(flags), sbs_dpopt_mode(flags), depth_pct, conv_pct);
}

void vk_sbs3d_get(int *mode, float *depth_pct, float *conv_pct, int *engine, int *flags) {
    if (!atomic_load_explicit(&S3D.inited, memory_order_acquire)) vk_sbs3d_init();
    if (mode) *mode = atomic_load_explicit(&S3D.mode, memory_order_acquire);
    if (depth_pct) *depth_pct = u2f(atomic_load_explicit(&S3D.depth_bits, memory_order_relaxed));
    if (conv_pct) *conv_pct = u2f(atomic_load_explicit(&S3D.conv_bits, memory_order_relaxed));
    if (engine) *engine = atomic_load_explicit(&S3D.engine, memory_order_acquire);
    if (flags) *flags = atomic_load_explicit(&S3D.flags, memory_order_acquire);
}

void vk_sbs3d_dualpass_begin_eye(int eye) {
    if (eye < 0) {
        S3D.dualpass_in_pass = 0;
        S3D.dualpass_p1_done = 0;
        return;
    }
    int p = eye ? 1 : 0;
    S3D.dualpass_in_pass = 1;
    S3D.frame_parity = p;
    S3D.captured_hud = 0;
    S3D.dualpass_p1_done = 0;
    if (p == 0) {
        S3D.dualcam_patched = 0;
        S3D.eye_valid[0] = 0;
        S3D.eye_valid[1] = 0;
    }
}

int vk_sbs3d_dualpass_need_right(void) {
    return S3D.dualcam_patched && S3D.eye_valid[0];
}

/* Oculus UI-Once: on Pass 1, once eye_buf[0] is snapshotted at first_ui, skip all remaining 2D UI draws. */
int vk_sbs3d_dualpass_skip_ui(void) {
    if (!S3D.dualpass_in_pass || S3D.frame_parity != 0 || !S3D.dualpass_p1_done) return 0;
    int dpopt = sbs_dpopt_mode(vk_sbs3d_flags());
    return (dpopt == 0 || dpopt == 1); /* Full or UI-Once */
}

/* Oculus Shadow-Map Reuse: on Pass 2, skip square depth-only light-space shadow cascades (>= 256x256)
 * because Pass 1 already rendered those exact shadow maps on the exact same frozen tick. */
int vk_sbs3d_dualpass_skip_shadow(int ncolor, uint32_t depth_w, uint32_t depth_h) {
    if (ncolor != 0 || depth_w < 256 || depth_w != depth_h) return 0;
    if (sbs_dpopt_mode(vk_sbs3d_flags()) != 0) return 0; /* Only when tier 0 (Full / ATW+30Hz Shadows) */
    if (S3D.dualpass_in_pass && S3D.frame_parity == 1) return 1;
    /* Oculus Half-Rate Shadow Reuse for Dual-Cam AFR (30Hz shadow updates at 60 FPS) */
    if (vk_sbs3d_active() && vk_sbs3d_engine() == VK_SBS3D_ENGINE_DUALCAM &&
        S3D.frame_parity == 1 && S3D.eye_valid[0] && S3D.eye_valid[1]) return 1;
    return 0;
}

int vk_sbs3d_dualpass_skip_draw(int ncolor, uint32_t depth_w, uint32_t depth_h) {
    return vk_sbs3d_dualpass_skip_ui() || vk_sbs3d_dualpass_skip_shadow(ncolor, depth_w, depth_h);
}

/* Validate TotK's 2368-byte VS/FS UBO1 3D perspective scene camera (84 floats at front).
 * Rejects orthographic shadow cameras, 2D UI blocks, and non-camera data buffers. */
static int sbs_is_scene_camera(const float cam[84]) {
    for (int i = 0; i < 84; i++) {
        if (!isfinite(cam[i])) return 0;
    }
    double near = cam[56], far = cam[57], aspect = cam[62], fov = cam[70];
    if (!(near >= 0.001 && near <= 10.0 && far > near && far <= 1e10 &&
          aspect >= 0.5 && aspect <= 4.0 && fov >= 0.15 && fov <= 2.8)) return 0;
    if (cam[72] < 320.0f || cam[73] < 180.0f || cam[72] > 16384.0f || cam[73] > 16384.0f) return 0;

    const float *p = cam + 28;
    if (fabs(p[1]) > 1e-4 || fabs(p[3]) > 1e-4 || fabs(p[4]) > 1e-4 || fabs(p[7]) > 1e-4 ||
        fabs(p[12]) > 1e-4 || fabs(p[13]) > 1e-4 || fabs(p[15]) > 1e-4) return 0;
    if (fabs(fabs((double)p[14]) - 1.0) > 1e-4) return 0;
    if (fabs((double)p[0]) < 0.1 || fabs((double)p[5]) < 0.1) return 0;

    double r0 = (double)cam[0] * cam[0] + (double)cam[1] * cam[1] + (double)cam[2] * cam[2];
    double r1 = (double)cam[4] * cam[4] + (double)cam[5] * cam[5] + (double)cam[6] * cam[6];
    double d01 = (double)cam[0] * cam[4] + (double)cam[1] * cam[5] + (double)cam[2] * cam[6];
    if (fabs(r0 - 1.0) > 0.01 || fabs(r1 - 1.0) > 0.01 || fabs(d01) > 0.01) return 0;

    /* Verify VP == P * V */
    double v[16] = {0}, pm[16];
    for (int i = 0; i < 12; i++) v[i] = cam[i];
    v[15] = 1.0;
    for (int i = 0; i < 16; i++) pm[i] = p[i];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) s += pm[r * 4 + k] * v[k * 4 + c];
            double vp_ref = cam[12 + r * 4 + c];
            if (fabs(s - vp_ref) > 5e-3 * (1.0 + fabs(vp_ref))) return 0;
        }
    }
    return 1;
}

int vk_sbs3d_dualcam_ubo(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out, int is_record) {
    if (!vk_sbs3d_dualcam_active() || !addr || size != 2368 || !out) return 0;
    VkBuffer resolved_b; uint64_t resolved_off, avail;
    if (!vk_resolve_for(addr, 1, &resolved_b, &resolved_off, &avail, VK_LOOKUP_UBO) || avail < 2368) return 0;

    uint8_t raw[2368];
    if (is_record) vk_ub_read_record(addr, raw, 2368);
    else vk_ub_read(addr, raw, 2368);

    uint32_t dbits = atomic_load_explicit(&S3D.depth_bits, memory_order_relaxed);
    uint32_t cbits = atomic_load_explicit(&S3D.conv_bits, memory_order_relaxed);
    uint32_t fbits = (uint32_t)atomic_load_explicit(&S3D.flags, memory_order_relaxed);
    uint64_t sub = vk_submit_serial();
    int parity = S3D.frame_parity & 1;

    uint64_t h = fnv1a_bytes(raw, 84 * sizeof(float), 14695981039346656037ull);
    h = fnv1a_bytes((const uint8_t *)&dbits, 4, h);
    h = fnv1a_bytes((const uint8_t *)&cbits, 4, h);
    h = fnv1a_bytes((const uint8_t *)&fbits, 4, h);

    for (unsigned i = 0; i < SBS_CAM_CACHE; i++) {
        sbs_cam_cache *e = &S3D.cam_cache[i];
        if (e->sub == sub && e->addr == addr && e->hash == h && e->parity == parity) {
            if (!e->is_cam) return 0;
            *out = e->desc;
            S3D.dualcam_patched = 1;
            return 1;
        }
    }

    const float *cam = (const float *)raw;
    int is_cam = sbs_is_scene_camera(cam);
    sbs_cam_cache *slot = &S3D.cam_cache[S3D.cam_cache_next++ % SBS_CAM_CACHE];
    slot->sub = sub;
    slot->addr = addr;
    slot->hash = h;
    slot->parity = parity;
    slot->is_cam = is_cam;
    if (!is_cam) return 0;

    /* Track camera orientation for Oculus Asynchronous Timewarp (ATW) in Dual-Cam AFR */
    if (!S3D.cur_cam_recorded && vk_sbs3d_engine() == VK_SBS3D_ENGINE_DUALCAM) {
        S3D.cur_cam_recorded = 1;
        S3D.cur_cam_r[0] = cam[0]; S3D.cur_cam_r[1] = cam[1]; S3D.cur_cam_r[2] = cam[2];
        S3D.cur_cam_u[0] = cam[4]; S3D.cur_cam_u[1] = cam[5]; S3D.cur_cam_u[2] = cam[6];
        S3D.cur_cam_b[0] = cam[8]; S3D.cur_cam_b[1] = cam[9]; S3D.cur_cam_b[2] = cam[10];
        if (S3D.prev_cam_valid && sbs_dpopt_mode((int)fbits) < 2) {
            double z_dot = (double)S3D.prev_cam_b[0] * cam[8] + (double)S3D.prev_cam_b[1] * cam[9] + (double)S3D.prev_cam_b[2] * cam[10];
            if (z_dot > 0.85) {
                double x_prev = -((double)S3D.prev_cam_r[0] * cam[8] + (double)S3D.prev_cam_r[1] * cam[9] + (double)S3D.prev_cam_r[2] * cam[10]);
                double y_prev = -((double)S3D.prev_cam_u[0] * cam[8] + (double)S3D.prev_cam_u[1] * cam[9] + (double)S3D.prev_cam_u[2] * cam[10]);
                double du = 0.5 * ((double)cam[28] * x_prev / z_dot);
                double dv = 0.5 * ((double)cam[33] * y_prev / z_dot);
                S3D.atw_du = clampf((float)du, -0.08f, 0.08f);
                S3D.atw_dv = clampf((float)dv, -0.08f, 0.08f);
            } else {
                S3D.atw_du = S3D.atw_dv = 0.0f;
            }
        } else {
            S3D.atw_du = S3D.atw_dv = 0.0f;
        }
    }

    float depth_pct = u2f(dbits);
    float conv_pct = u2f(cbits);
    double half_ipd = (double)(depth_pct / 100.0f) * 0.12;
    double conv_dist = 12.0 * pow(1.2 / 12.0, (double)(conv_pct / 100.0f));
    double eye_sign = (parity == 0) ? -1.0 : 1.0;

    double p0 = (double)cam[28];
    double p14 = (double)cam[42];
    double sx = (p0 >= 0.0) ? 1.0 : -1.0;
    double delta = eye_sign * half_ipd * sx;

    uint8_t patched[2368];
    memcpy(patched, raw, 2368);
    float *f = (float *)patched;

    /* 1. Shift view matrix horizontally in camera space: V'[0][3] = V[0][3] - delta */
    double v[16] = {0};
    for (int i = 0; i < 12; i++) v[i] = cam[i];
    v[15] = 1.0;
    v[3] -= delta;
    f[3] = (float)v[3];

    /* 2. Shift inverse-view camera world position along camera Right vector */
    f[47] = (float)((double)cam[47] + delta * (double)cam[0]);
    f[51] = (float)((double)cam[51] + delta * (double)cam[1]);
    f[55] = (float)((double)cam[55] + delta * (double)cam[2]);

    /* 3. Off-axis asymmetric frustum convergence shift in P[0][2] (preserves TAA jitter).
     *    When Far-2D cutoff is enabled, clamp infinity divergence based on the chosen distance tier. */
    double pm[16];
    for (int i = 0; i < 16; i++) pm[i] = cam[28 + i];
    double dp2 = (p0 * delta * p14) / conv_dist;
    int far_lvl = sbs_far2d_level((int)fbits);
    if (far_lvl > 0) {
        static const double max_dp2_tbl[5] = { 1.0, 0.020, 0.014, 0.010, 0.006 };
        double max_dp2 = max_dp2_tbl[far_lvl];
        if (dp2 > max_dp2) dp2 = max_dp2;
        else if (dp2 < -max_dp2) dp2 = -max_dp2;
    }
    pm[2] += dp2;
    f[30] = (float)pm[2];

    /* 4. Recompute VP' = P' * V' */
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) s += pm[r * 4 + k] * v[k * 4 + c];
            f[12 + r * 4 + c] = (float)s;
        }
    }

    VkBuffer tb; VkDeviceSize to;
    uint8_t *dst = vk_transient(2368, V.props.limits.minUniformBufferOffsetAlignment, &tb, &to);
    memcpy(dst, patched, 2368);
    slot->desc = (VkDescriptorBufferInfo){tb, to, 2368};
    *out = slot->desc;
    S3D.dualcam_patched = 1;

    if (!S3D.dualcam_logged) {
        S3D.dualcam_logged = 1;
        LOGV("[sbs3d-dualcam] active (%s): patched 3D camera UBO (half_ipd=%.4fm conv=%.2fm parity=%d)",
             vk_sbs3d_engine() == VK_SBS3D_ENGINE_DUALPASS ? "dualpass" : "afr",
             half_ipd, conv_dist, parity);
    }
    return 1;
}

void vk_sbs3d_begin_frame(void) {
    int eng = vk_sbs3d_engine();
    if (eng != S3D.last_engine) {
        S3D.eye_valid[0] = S3D.eye_valid[1] = 0;
        S3D.dualcam_logged = 0;
        S3D.last_engine = eng;
    }
    if (eng == VK_SBS3D_ENGINE_DUALCAM) {
        if (S3D.cur_cam_recorded) {
            memcpy(S3D.prev_cam_r, S3D.cur_cam_r, sizeof S3D.prev_cam_r);
            memcpy(S3D.prev_cam_u, S3D.cur_cam_u, sizeof S3D.prev_cam_u);
            memcpy(S3D.prev_cam_b, S3D.cur_cam_b, sizeof S3D.prev_cam_b);
            S3D.prev_cam_valid = 1;
        } else {
            S3D.prev_cam_valid = 0;
        }
        S3D.frame_parity ^= 1;
    } else {
        S3D.prev_cam_valid = 0;
        if (eng == VK_SBS3D_ENGINE_DUALPASS) S3D.frame_parity = 0;
    }
    S3D.cur_cam_recorded = 0;
    S3D.atw_du = S3D.atw_dv = 0.0f;
    S3D.dualcam_patched = 0;
    S3D.dualpass_in_pass = 0;
    S3D.dualpass_p1_done = 0;

    S3D.cand_depth_img = VK_NULL_HANDLE;
    S3D.cand_depth_fmt = VK_FORMAT_UNDEFINED;
    S3D.cand_depth_w = S3D.cand_depth_h = 0;
    S3D.cand_depth_vp_w = S3D.cand_depth_vp_h = 0;
    S3D.cand_depth_level = S3D.cand_depth_layer = 0;
    S3D.cand_depth_aspect = 0;
    S3D.captured_vp_w = S3D.captured_vp_h = 0;
    S3D.captured_hud = 0;
    S3D.captured_depth = 0;
}

void vk_sbs3d_note_depth(VkImage image, VkFormat format, uint32_t w, uint32_t h,
                         uint32_t vp_w, uint32_t vp_h,
                         unsigned level, unsigned layer, VkImageAspectFlags aspect) {
    if (!vk_sbs3d_active() || !image || !(aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    if (vk_sbs3d_engine() != VK_SBS3D_ENGINE_DEPTH) return;
    uint32_t vw = (vp_w > 0 && vp_w <= w) ? vp_w : w;
    uint32_t vh = (vp_h > 0 && vp_h <= h) ? vp_h : h;
    if ((uint64_t)vw * vh > (uint64_t)S3D.cand_depth_vp_w * S3D.cand_depth_vp_h) {
        S3D.cand_depth_img = image;
        S3D.cand_depth_fmt = format;
        S3D.cand_depth_w = w;
        S3D.cand_depth_h = h;
        S3D.cand_depth_vp_w = vw;
        S3D.cand_depth_vp_h = vh;
        S3D.cand_depth_level = level;
        S3D.cand_depth_layer = layer;
        S3D.cand_depth_aspect = aspect;
    }
}

static void sbs_copy_depth_now(VkCommandBuffer cb) {
    if (S3D.captured_depth || !S3D.cand_depth_img || !S3D.cand_depth_w || !S3D.cand_depth_h) return;
    if (!sbs_image_make(&S3D.depth_copy, S3D.cand_depth_w, S3D.cand_depth_h, S3D.cand_depth_fmt, 1, 0)) return;
    sbs_transition(cb, S3D.depth_copy.image, S3D.cand_depth_aspect,
                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    uint32_t copy_w = (S3D.cand_depth_vp_w > 0 && S3D.cand_depth_vp_w <= S3D.cand_depth_w) ? S3D.cand_depth_vp_w : S3D.cand_depth_w;
    uint32_t copy_h = (S3D.cand_depth_vp_h > 0 && S3D.cand_depth_vp_h <= S3D.cand_depth_h) ? S3D.cand_depth_vp_h : S3D.cand_depth_h;
    VkImageCopy region = {
        .srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, S3D.cand_depth_level, S3D.cand_depth_layer, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
        .extent = {copy_w, copy_h, 1}
    };
    vkCmdCopyImage(cb, S3D.cand_depth_img, VK_IMAGE_LAYOUT_GENERAL,
                   S3D.depth_copy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    sbs_transition(cb, S3D.depth_copy.image, S3D.cand_depth_aspect,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    S3D.captured_vp_w = copy_w;
    S3D.captured_vp_h = copy_h;
    S3D.captured_depth = 1;
}

void vk_sbs3d_capture_pre_ui(VkCommandBuffer cb, VkImage color_img, VkFormat color_fmt,
                             uint32_t color_w, uint32_t color_h, unsigned color_level, unsigned color_layer) {
    if (!vk_sbs3d_active() || S3D.captured_hud || !color_img || !color_w || !color_h) return;
    if (!sbs_ensure_ready()) return;

    int eng = vk_sbs3d_engine();
    int dual = (eng == VK_SBS3D_ENGINE_DUALCAM || eng == VK_SBS3D_ENGINE_DUALPASS);
    int p = S3D.frame_parity & 1;
    sbs_image *target = dual ? &S3D.eye_buf[p] : &S3D.scene3d;

    /* Copy pre-UI 3D color canvas into persistent sRGB-capable RGBA8 image */
    if (sbs_image_make(target, color_w, color_h, VK_FORMAT_R8G8B8A8_SRGB, 0, 0)) {
        sbs_transition(cb, target->image, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit bl = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, color_level, color_layer, 1},
            .srcOffsets = {{0, 0, 0}, {(int32_t)color_w, (int32_t)color_h, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets = {{0, 0, 0}, {(int32_t)color_w, (int32_t)color_h, 1}}
        };
        vkCmdBlitImage(cb, color_img, VK_IMAGE_LAYOUT_GENERAL,
                       target->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
        sbs_transition(cb, target->image, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        S3D.captured_hud = 1;
        if (dual) S3D.eye_valid[p] = 1;
        if (S3D.dualpass_in_pass && p == 0) S3D.dualpass_p1_done = 1;
    }

    if (!dual) {
        /* Also snapshot the main 3D depth buffer right before UI/inventory can overwrite it */
        sbs_copy_depth_now(cb);
    }
    (void)color_fmt;
}

int vk_sbs3d_run(VkCommandBuffer cb, unsigned slot,
                 VkImageView final_view, uint32_t final_w, uint32_t final_h,
                 int32_t cx, int32_t cy, uint32_t cw, uint32_t ch,
                 uint32_t output_w, uint32_t output_h, int srgb, int input_is_srgb, vk_post_output *out) {
    if (!vk_sbs3d_active() || slot >= SBS_SLOTS || !final_view || !final_w || !final_h || !cw || !ch || !output_w || !output_h)
        return 0;
    if (!sbs_ensure_ready()) return 0;

    int eng = vk_sbs3d_engine();
    int flags = vk_sbs3d_flags();
    int fov_lvl = sbs_fov_level(flags);
    int far_lvl = sbs_far2d_level(flags);
    int dual = (eng == VK_SBS3D_ENGINE_DUALCAM || eng == VK_SBS3D_ENGINE_DUALPASS);
    int p = S3D.frame_parity & 1;
    int op = 1 - p;

    /* If no UI pass ran this frame in Depth Reprojection mode (e.g. cutscenes), still snapshot depth */
    if (!dual && !S3D.captured_depth && S3D.cand_depth_img) {
        sbs_copy_depth_now(cb);
    }

    VkFormat dst_fmt = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    sbs_image *dst = &S3D.out_slot[slot];
    if (!sbs_image_make(dst, output_w, output_h, dst_fmt, 0, 1)) return 0;

    sbs_transition(cb, dst->image, VK_IMAGE_ASPECT_COLOR_BIT,
                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    sbs_image *cur_scene = dual ? &S3D.eye_buf[p] : &S3D.scene3d;
    sbs_image *oth_scene = &S3D.eye_buf[op];

    int has_hud = S3D.captured_hud && cur_scene->raw != VK_NULL_HANDLE;
    int has_depth = !dual && S3D.captured_depth && S3D.depth_copy.raw != VK_NULL_HANDLE;
    int dual_ready = dual && S3D.dualcam_patched && has_hud && S3D.eye_valid[p] && S3D.eye_valid[op] && oth_scene->raw != VK_NULL_HANDLE;

    VkImageView scene3d_view = input_is_srgb ? cur_scene->display : cur_scene->raw;
    VkImageView other_view   = input_is_srgb ? oth_scene->display : oth_scene->raw;

    VkDescriptorSet set = vk_alloc_set(S3D.dsl);
    VkDescriptorImageInfo infos[4] = {
        {S3D.linear_sampler, final_view, VK_IMAGE_LAYOUT_GENERAL},
        {S3D.linear_sampler, has_hud ? scene3d_view : final_view,
         has_hud ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL},
        {S3D.nearest_sampler, has_depth ? S3D.depth_copy.raw : final_view,
         has_depth ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL},
        {S3D.linear_sampler, dual_ready ? other_view : final_view,
         dual_ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL}
    };
    VkWriteDescriptorSet writes[4];
    for (unsigned i = 0; i < 4; i++) {
        writes[i] = (VkWriteDescriptorSet){
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set,
            .dstBinding = i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &infos[i]
        };
    }
    vkUpdateDescriptorSets(V.dev, 4, writes, 0, NULL);

    float depth_pct = u2f(atomic_load_explicit(&S3D.depth_bits, memory_order_relaxed));
    float conv_pct  = u2f(atomic_load_explicit(&S3D.conv_bits, memory_order_relaxed));

    float d_sx = (has_depth && S3D.depth_copy.w > 0) ? ((float)S3D.captured_vp_w / (float)S3D.depth_copy.w) : 1.0f;
    float d_sy = (has_depth && S3D.depth_copy.h > 0) ? ((float)S3D.captured_vp_h / (float)S3D.depth_copy.h) : 1.0f;
    float tx_w = (has_hud && cur_scene->w > 0) ? (1.0f / (float)cur_scene->w) : 0.0f;
    float tx_h = (has_hud && cur_scene->h > 0) ? (1.0f / (float)cur_scene->h) : 0.0f;

    static int last_hd = -1, last_hh = -1, last_isrgb = -1, last_eng = -1, last_dr = -1, last_flags = -1;
    static uint32_t last_vpw = 0, last_vph = 0;
    if (has_depth != last_hd || has_hud != last_hh || input_is_srgb != last_isrgb ||
        eng != last_eng || dual_ready != last_dr || flags != last_flags ||
        S3D.captured_vp_w != last_vpw || S3D.captured_vp_h != last_vph) {
        LOGV("[sbs3d-status] eng=%s fov=%d far2d=%d dpopt=%d vrs=%d dual_ready=%d has_depth=%d (vp=%ux%u in %ux%u) has_hud=%d (scene=%ux%u) srgb=%d/%d",
             eng == VK_SBS3D_ENGINE_DUALPASS ? "dualpass" : (eng == VK_SBS3D_ENGINE_DUALCAM ? "afr" : "depth"),
             fov_lvl, far_lvl, sbs_dpopt_mode(flags), V.has_vrs_attach, dual_ready,
             has_depth, S3D.captured_vp_w, S3D.captured_vp_h, S3D.depth_copy.w, S3D.depth_copy.h,
             has_hud, cur_scene->w, cur_scene->h, srgb, input_is_srgb);
        last_hd = has_depth; last_hh = has_hud; last_isrgb = input_is_srgb;
        last_eng = eng; last_dr = dual_ready; last_flags = flags;
        last_vpw = S3D.captured_vp_w; last_vph = S3D.captured_vp_h;
    }

    sbs_push push = {
        .uv_rect = {
            (float)cx / (float)final_w,
            (float)cy / (float)final_h,
            (float)cw / (float)final_w,
            (float)ch / (float)final_h
        },
        .depth_rect = { d_sx, d_sy, tx_w, tx_h },
        .sep = (depth_pct / 100.0f) * 0.022f,
        .conv = conv_pct / 100.0f,
        .has_depth = has_depth ? 1.0f : 0.0f,
        .has_hud = has_hud ? 1.0f : 0.0f,
        .dual_cam = dual_ready ? 1.0f : 0.0f,
        .dual_parity = (float)p,
        .foveation = (float)fov_lvl,
        .far_2d = (float)far_lvl,
        .extra = {
            (eng == VK_SBS3D_ENGINE_DUALCAM) ? S3D.atw_du : 0.0f,
            (eng == VK_SBS3D_ENGINE_DUALCAM) ? S3D.atw_dv : 0.0f,
            (float)sbs_dpopt_mode(flags),
            0.0f
        }
    };

    VkRenderingAttachmentInfo att = {
        VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = (srgb && input_is_srgb) ? dst->display : dst->raw,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE
    };
    VkRenderingInfo ri = {
        VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {dst->w, dst->h}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &att
    };

    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (srgb && input_is_srgb) ? S3D.pipeline_srgb : S3D.pipeline_unorm);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, S3D.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, S3D.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
    VkViewport vp = {0, 0, (float)dst->w, (float)dst->h, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {dst->w, dst->h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);

    sbs_transition(cb, dst->image, VK_IMAGE_ASPECT_COLOR_BIT,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);

    if (out) *out = (vk_post_output){dst->image, dst->display, dst->w, dst->h, dst->format};
    return 1;
}
