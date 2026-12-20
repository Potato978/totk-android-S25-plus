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

enum { SBS_SLOTS = VK_PRESENT_SLOT_CAPACITY, SBS_CAM_CACHE = 4, SBS_VRS_CACHE = 64 };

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
    int rad_idx;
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
    uint64_t size;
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
    /* Last full-res 3D color target in current pass (fallback capture on UI-less frames) */
    VkImage last_color_img;
    VkFormat last_color_fmt;
    uint32_t last_color_w, last_color_h;
    unsigned last_color_level, last_color_layer;
    /* Auto-discovered secondary camera matrices & camPos inside TotK's camera UBO */
    int inv_mat_scanned;
    uint64_t inv_mat_size;
    int inv_p_count, inv_p_offs[6], inv_p_trans[6];
    int inv_vp_count, inv_vp_offs[6], inv_vp_trans[6];
    int sec_p_count, sec_p_offs[4];
    int sec_vp_count, sec_vp_offs[4];
    int sec_pos_count, sec_pos_offs[8];
    sbs_cam_cache cam_cache[SBS_CAM_CACHE];
    unsigned cam_cache_next;
} S3D;

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int sbs_fov_level(int flags)   { int v = (flags & VK_SBS3D_FOV_MASK) >> VK_SBS3D_FOV_SHIFT; return v > 4 ? 4 : v; }
static int sbs_far2d_level(int flags) { int v = (flags & VK_SBS3D_FAR2D_MASK) >> VK_SBS3D_FAR2D_SHIFT; return v > 4 ? 4 : v; }
static int sbs_fov_rad_idx(int flags) { int v = (flags & VK_SBS3D_FOVRAD_MASK) >> VK_SBS3D_FOVRAD_SHIFT; return v > 6 ? 0 : v; }
static int sbs_qual_mode(int flags)   { int v = (flags & VK_SBS3D_QUAL_MASK) >> VK_SBS3D_QUAL_SHIFT; return v > 2 ? 0 : v; }
static int sbs_hud_depth(int flags)   { int v = (flags & VK_SBS3D_HUDDEPTH_MASK) >> VK_SBS3D_HUDDEPTH_SHIFT; return v > 7 ? 0 : v; }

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
    /* NEVER apply VRS to UI passes (once first_ui has fired, keep UI 100% native 1x1) */
    if (S3D.captured_hud || S3D.dualpass_p1_done) return 0;
    int flags = vk_sbs3d_flags();
    int lvl = sbs_fov_level(flags);
    if (lvl <= 0) return 0;
    int rad_idx = sbs_fov_rad_idx(flags);

    uint32_t vw = (pass_w + V.vrs_texel_w - 1u) / V.vrs_texel_w;
    uint32_t vh = (pass_h + V.vrs_texel_h - 1u) / V.vrs_texel_h;
    if (!vw || !vh || vw > 1024 || vh > 1024) return 0;

    /* Persistent multi-slot cache keyed by (vw, vh, lvl, rad_idx): never destroys VRS views mid-CB. */
    sbs_vrs_image *v = NULL;
    for (unsigned i = 0; i < SBS_VRS_CACHE; i++) {
        sbs_vrs_image *c = &S3D.vrs_cache[i];
        if (c->ready && c->w == vw && c->h == vh && c->level == lvl && c->rad_idx == rad_idx) {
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

        /* Smooth anisotropic multi-ring Hardware VRS gradient (Vulkan spec §27.6: (log2(w)<<2)|log2(h)):
         *   0x00 = 1x1 (100% native center)
         *   0x04 = 2x1 / 0x01 = 1x2 (subtle 2x transition ring — horizontal on sides, vertical top/bottom)
         *   0x05 = 2x2 (4x fragment reduction)
         *   0x09 = 4x2 / 0x06 = 2x4 (8x outer transition ring when 4x4 supported)
         *   0x0A = 4x4 (16x far corners when 4x4 supported) */
        static const float rad_tbl[7] = { 0.50f, 0.25f, 0.35f, 0.45f, 0.55f, 0.65f, 0.75f };
        float r0 = rad_tbl[rad_idx];
        float r1 = r0 + 0.16f;
        float r2 = r1 + 0.22f;
        float r3 = r2 + 0.20f;

        VkBuffer tb; VkDeviceSize to;
        size_t nbytes = (size_t)vw * (size_t)vh;
        uint8_t *dst = vk_transient(nbytes, 16, &tb, &to);
        for (uint32_t y = 0; y < vh; y++) {
            float ny = (((float)y + 0.5f) / (float)vh) * 2.0f - 1.0f;
            for (uint32_t x = 0; x < vw; x++) {
                float nx = (((float)x + 0.5f) / (float)vw) * 2.0f - 1.0f;
                float r = sqrtf(nx * nx + ny * ny);
                int horiz = (fabsf(nx) >= fabsf(ny));
                uint8_t c_half = horiz ? 0x04u : 0x01u; /* 2x1 or 1x2 */
                uint8_t c_oct  = horiz ? 0x09u : 0x06u; /* 4x2 or 2x4 */
                uint8_t code = 0x00u;
                if (r <= r0) {
                    code = 0x00u; /* Full 1x1 native resolution */
                } else if (lvl == 1) {
                    code = c_half;
                } else if (lvl == 2) {
                    code = (r <= r1) ? c_half : 0x05u;
                } else if (lvl == 3) {
                    if (r <= r1) code = c_half;
                    else if (r <= r2) code = 0x05u;
                    else code = V.vrs_has_4x4 ? c_oct : 0x05u;
                } else {
                    if (r <= r1) code = c_half;
                    else if (r <= r2) code = 0x05u;
                    else if (r <= r3) code = V.vrs_has_4x4 ? c_oct : 0x05u;
                    else code = V.vrs_has_4x4 ? 0x0Au : 0x05u;
                }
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
        v->rad_idx = rad_idx;
        v->ready = 1;
        if (S3D.vrs_logged_level != ((lvl << 4) | rad_idx)) {
            S3D.vrs_logged_level = (lvl << 4) | rad_idx;
            LOGV("[sbs3d-vrs] Hardware FFR active: level=%d rad=%.0f%% map=%ux%u (texel=%ux%u 4x4=%d)",
                 lvl, r0 * 100.0f, vw, vh, V.vrs_texel_w, V.vrs_texel_h, V.vrs_has_4x4);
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
    const char *fls = getenv("TOTK_SBS3D_FLAGS");
    if (fls && *fls) {
        flags = (int)(strtol(fls, NULL, 0) & VK_SBS3D_FLAGS_VALID);
    } else {
        const char *dpo = getenv("TOTK_SBS3D_DPOPT");
        if (dpo && *dpo) {
            int fl = atoi(dpo);
            if (fl == 1) flags |= VK_SBS3D_FLAG_NO_SHADOW_REUSE;
            else if (fl >= 2) flags |= VK_SBS3D_FLAG_NO_SHADOW_REUSE | VK_SBS3D_FLAG_NO_UI_ONCE;
        }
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
        LOGV("[sbs3d] enabled at startup: mode=%d engine=%d flags=0x%x (fov=%d far2d=%d) depth=%.1f%% conv=%.1f%%",
             mode, engine, flags, sbs_fov_level(flags), sbs_far2d_level(flags), depth, conv);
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
    LOGV("[sbs3d] live update: mode=%d engine=%d flags=0x%x (fov=%d far2d=%d) depth=%.1f%% conv=%.1f%%",
         mode, engine, flags, sbs_fov_level(flags), sbs_far2d_level(flags), depth_pct, conv_pct);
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
        S3D.last_color_img = VK_NULL_HANDLE;
        S3D.last_color_w = S3D.last_color_h = 0;
        return;
    }
    int p = eye ? 1 : 0;
    S3D.dualpass_in_pass = 1;
    S3D.frame_parity = p;
    S3D.captured_hud = 0;
    S3D.dualpass_p1_done = 0;
    S3D.last_color_img = VK_NULL_HANDLE;
    S3D.last_color_w = S3D.last_color_h = 0;
    if (p == 0) {
        S3D.dualcam_patched = 0;
        S3D.eye_valid[0] = 0;
        S3D.eye_valid[1] = 0;
    }
}

void vk_sbs3d_dualpass_finish_eye(void) {
    /* On UI-less frames (cutscenes, between dialogue prompts), first_ui does not fire.
     * Snapshot the last full-res 3D color target so Dual-Pass stays 100% locked in True 3D
     * instead of snapping to 2D whenever UI elements pop out! */
    if (!S3D.dualpass_in_pass || !S3D.dualcam_patched || S3D.captured_hud) return;
    if (!S3D.last_color_img || !S3D.last_color_w || !S3D.last_color_h) return;
    vk_end_rendering();
    vk_sbs3d_capture_pre_ui(vk_cb(), S3D.last_color_img, S3D.last_color_fmt,
                            S3D.last_color_w, S3D.last_color_h,
                            S3D.last_color_level, S3D.last_color_layer);
}

int vk_sbs3d_dualpass_need_right(void) {
    return S3D.dualcam_patched && S3D.eye_valid[0];
}

int vk_sbs3d_dualpass_skip_ui(void) {
    /* UI-Once: skip 2D UI draws on Pass 1 ONLY when a 3D scene camera was patched (so Pass 2
     * is guaranteed to run and draw the UI cleanly). Menus/map/loading screens have
     * dualcam_patched == 0, so they ALWAYS draw 100% normally on Pass 1! */
    if (!S3D.dualpass_in_pass || S3D.frame_parity != 0 || !S3D.dualpass_p1_done || !S3D.dualcam_patched)
        return 0;
    return !(vk_sbs3d_flags() & VK_SBS3D_FLAG_NO_UI_ONCE);
}

int vk_sbs3d_dualpass_skip_shadow(int ncolor, uint32_t depth_w, uint32_t depth_h) {
    if (ncolor != 0 || depth_w < 256 || depth_w != depth_h) return 0;
    int flags = vk_sbs3d_flags();
    /* Dual-Pass Pass 2: reuse center-camera shadow maps rendered on Pass 1 */
    if (S3D.dualpass_in_pass && S3D.frame_parity == 1 && !(flags & VK_SBS3D_FLAG_NO_SHADOW_REUSE))
        return 1;
    /* Dual-Cam AFR: 30Hz half-rate shadow reuse on odd eye frames when tier 0 */
    if (vk_sbs3d_active() && vk_sbs3d_engine() == VK_SBS3D_ENGINE_DUALCAM &&
        S3D.frame_parity == 1 && S3D.eye_valid[0] && S3D.eye_valid[1] && sbs_qual_mode(flags) == 0)
        return 1;
    return 0;
}

int vk_sbs3d_dualpass_skip_draw(int ncolor, uint32_t depth_w, uint32_t depth_h) {
    return vk_sbs3d_dualpass_skip_ui() || vk_sbs3d_dualpass_skip_shadow(ncolor, depth_w, depth_h);
}

/* 4x4 double-precision Gauss-Jordan matrix inverse (works identically for row- or col-major storage) */
static int sbs_mat4_inv(const double m[16], double inv[16]) {
    double a[4][8];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            a[r][c] = m[r * 4 + c];
            a[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; col++) {
        int piv = col;
        double best = fabs(a[col][col]);
        for (int r = col + 1; r < 4; r++) {
            double v = fabs(a[r][col]);
            if (v > best) { best = v; piv = r; }
        }
        if (best < 1e-12) return 0;
        if (piv != col) {
            for (int c = 0; c < 8; c++) { double t = a[col][c]; a[col][c] = a[piv][c]; a[piv][c] = t; }
        }
        double d = a[col][col];
        for (int c = 0; c < 8; c++) a[col][c] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == col) continue;
            double f = a[r][col];
            if (f != 0.0) {
                for (int c = 0; c < 8; c++) a[r][c] -= f * a[col][c];
            }
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            inv[r * 4 + c] = a[r][c + 4];
    return 1;
}

static int sbs_mat4_is_inv(const float *cand, const double orig[16], int transposed) {
    for (int i = 0; i < 16; i++) if (!isfinite(cand[i])) return 0;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) {
                double cv = transposed ? (double)cand[k * 4 + r] : (double)cand[r * 4 + k];
                s += cv * orig[k * 4 + c];
            }
            double expect = (r == c) ? 1.0 : 0.0;
            if (fabs(s - expect) > 3e-2) return 0;
        }
    }
    return 1;
}

static int sbs_mat4_is_similar_p(const float *cand, const double orig_p[16]) {
    for (int i = 0; i < 16; i++) if (!isfinite(cand[i])) return 0;
    /* Same focal lengths (P0, P5) and perspective W-row (P14), allowing TAA subpixel jitter diff in P2/P6 */
    if (fabs((double)cand[0] - orig_p[0]) > 1e-3 || fabs((double)cand[5] - orig_p[5]) > 1e-3) return 0;
    if (fabs((double)cand[14] - orig_p[14]) > 1e-3) return 0;
    if (fabs(cand[1]) > 1e-4 || fabs(cand[3]) > 1e-4 || fabs(cand[4]) > 1e-4 || fabs(cand[7]) > 1e-4 ||
        fabs(cand[12]) > 1e-4 || fabs(cand[13]) > 1e-4 || fabs(cand[15]) > 1e-4) return 0;
    if (fabs((double)cand[2] - orig_p[2]) > 0.05 || fabs((double)cand[6] - orig_p[6]) > 0.05) return 0;
    return 1;
}

static int sbs_mat4_is_similar_vp(const float *cand, const double orig_vp[16]) {
    for (int i = 0; i < 16; i++) if (!isfinite(cand[i])) return 0;
    for (int i = 0; i < 16; i++) {
        double diff = fabs((double)cand[i] - orig_vp[i]);
        double tol = 0.02 * (1.0 + fabs(orig_vp[i]));
        if (diff > tol) return 0;
    }
    return 1;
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

int vk_sbs3d_dualcam_ubo(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out,
                         int is_record, int is_shadow_pass) {
    if (!vk_sbs3d_dualcam_active() || !addr || size < 336 || size > 4096 || !out) return 0;
    /* Center-Camera Shadow Lock (default ON): let the un-shifted center camera control all
     * depth-only shadow map passes so Left & Right eyes never get divergent shrine/world shadows! */
    if (is_shadow_pass && !(vk_sbs3d_flags() & VK_SBS3D_FLAG_SHADOW_PER_EYE)) return 0;
    VkBuffer resolved_b; uint64_t resolved_off, avail;
    if (!vk_resolve_for(addr, 1, &resolved_b, &resolved_off, &avail, VK_LOOKUP_UBO) || avail < size) return 0;

    uint8_t raw[4096];
    if (is_record) vk_ub_read_record(addr, raw, (size_t)size);
    else vk_ub_read(addr, raw, (size_t)size);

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
        if (e->sub == sub && e->addr == addr && e->size == size && e->hash == h && e->parity == parity) {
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
    slot->size = size;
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
        if (S3D.prev_cam_valid && sbs_qual_mode((int)fbits) < 2) {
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

    uint8_t patched[4096];
    memcpy(patched, raw, (size_t)size);
    float *f = (float *)patched;
    int nfloats = (int)(size / 4u);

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
    double vp_new[16];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) s += pm[r * 4 + k] * v[k * 4 + c];
            vp_new[r * 4 + c] = s;
            f[12 + r * 4 + c] = (float)s;
        }
    }

    /* 5. Sync inv(P'), inv(VP') (row-major & transposed), unjittered P/VP copies, and secondary
     *    camPos copies inside the camera UBO so deferred cel-shading, normal-based toon shadows,
     *    SSAO, screen-space shadows, and volumetric Castle Gloom reconstruct exact per-eye positions! */
    if (!((int)fbits & VK_SBS3D_FLAG_NO_INV_MAT_SYNC) && nfloats > 84) {
        double orig_p[16], orig_vp[16], inv_p_new[16], inv_vp_new[16];
        for (int i = 0; i < 16; i++) {
            orig_p[i]  = (double)cam[28 + i];
            orig_vp[i] = (double)cam[12 + i];
        }
        int have_inv_p  = sbs_mat4_inv(pm, inv_p_new);
        int have_inv_vp = sbs_mat4_inv(vp_new, inv_vp_new);
        double cx = (double)cam[47], cy = (double)cam[51], cz = (double)cam[55];
        int valid_pos = (cx * cx + cy * cy + cz * cz) > 1.0;
        if (!S3D.inv_mat_scanned || size > S3D.inv_mat_size) {
            S3D.inv_mat_scanned = 1;
            S3D.inv_mat_size = size;
            S3D.inv_p_count = S3D.inv_vp_count = S3D.sec_p_count = S3D.sec_vp_count = S3D.sec_pos_count = 0;
            for (int off = 56; off + 16 <= nfloats; off += 4) {
                if (S3D.inv_p_count < 6 && sbs_mat4_is_inv(cam + off, orig_p, 0)) {
                    S3D.inv_p_offs[S3D.inv_p_count] = off; S3D.inv_p_trans[S3D.inv_p_count++] = 0;
                } else if (S3D.inv_p_count < 6 && sbs_mat4_is_inv(cam + off, orig_p, 1)) {
                    S3D.inv_p_offs[S3D.inv_p_count] = off; S3D.inv_p_trans[S3D.inv_p_count++] = 1;
                } else if (S3D.inv_vp_count < 6 && sbs_mat4_is_inv(cam + off, orig_vp, 0)) {
                    S3D.inv_vp_offs[S3D.inv_vp_count] = off; S3D.inv_vp_trans[S3D.inv_vp_count++] = 0;
                } else if (S3D.inv_vp_count < 6 && sbs_mat4_is_inv(cam + off, orig_vp, 1)) {
                    S3D.inv_vp_offs[S3D.inv_vp_count] = off; S3D.inv_vp_trans[S3D.inv_vp_count++] = 1;
                } else if (S3D.sec_p_count < 4 && sbs_mat4_is_similar_p(cam + off, orig_p)) {
                    S3D.sec_p_offs[S3D.sec_p_count++] = off;
                } else if (S3D.sec_vp_count < 4 && sbs_mat4_is_similar_vp(cam + off, orig_vp)) {
                    S3D.sec_vp_offs[S3D.sec_vp_count++] = off;
                }
            }
            if (valid_pos) {
                for (int off = 56; off + 3 <= nfloats; off += 4) {
                    if (S3D.sec_pos_count >= 8) break;
                    if (fabs((double)cam[off] - cx) < 1e-3 &&
                        fabs((double)cam[off + 1] - cy) < 1e-3 &&
                        fabs((double)cam[off + 2] - cz) < 1e-3) {
                        S3D.sec_pos_offs[S3D.sec_pos_count++] = off;
                    }
                }
            }
            LOGV("[sbs3d-dualcam] UBO(%lluB) auto-sync: %d invP, %d invVP, %d P2, %d VP2, %d camPos",
                 (unsigned long long)size, S3D.inv_p_count, S3D.inv_vp_count,
                 S3D.sec_p_count, S3D.sec_vp_count, S3D.sec_pos_count);
        }
        if (have_inv_p) {
            for (int idx = 0; idx < S3D.inv_p_count; idx++) {
                int off = S3D.inv_p_offs[idx], tr = S3D.inv_p_trans[idx];
                if (off + 16 <= nfloats && sbs_mat4_is_inv(cam + off, orig_p, tr)) {
                    for (int r = 0; r < 4; r++)
                        for (int c = 0; c < 4; c++)
                            f[off + r * 4 + c] = (float)(tr ? inv_p_new[c * 4 + r] : inv_p_new[r * 4 + c]);
                }
            }
        }
        if (have_inv_vp) {
            for (int idx = 0; idx < S3D.inv_vp_count; idx++) {
                int off = S3D.inv_vp_offs[idx], tr = S3D.inv_vp_trans[idx];
                if (off + 16 <= nfloats && sbs_mat4_is_inv(cam + off, orig_vp, tr)) {
                    for (int r = 0; r < 4; r++)
                        for (int c = 0; c < 4; c++)
                            f[off + r * 4 + c] = (float)(tr ? inv_vp_new[c * 4 + r] : inv_vp_new[r * 4 + c]);
                }
            }
        }
        for (int idx = 0; idx < S3D.sec_p_count; idx++) {
            int off = S3D.sec_p_offs[idx];
            if (off + 16 <= nfloats && sbs_mat4_is_similar_p(cam + off, orig_p)) {
                f[off + 2] = (float)((double)cam[off + 2] + dp2);
            }
        }
        for (int idx = 0; idx < S3D.sec_vp_count; idx++) {
            int off = S3D.sec_vp_offs[idx];
            if (off + 16 <= nfloats && sbs_mat4_is_similar_vp(cam + off, orig_vp)) {
                for (int i = 0; i < 16; i++) f[off + i] = (float)vp_new[i];
            }
        }
        if (valid_pos) {
            for (int idx = 0; idx < S3D.sec_pos_count; idx++) {
                int off = S3D.sec_pos_offs[idx];
                if (off + 3 <= nfloats &&
                    fabs((double)cam[off] - cx) < 1e-3 &&
                    fabs((double)cam[off + 1] - cy) < 1e-3 &&
                    fabs((double)cam[off + 2] - cz) < 1e-3) {
                    f[off]     = f[47];
                    f[off + 1] = f[51];
                    f[off + 2] = f[55];
                }
            }
        }
    }

    VkBuffer tb; VkDeviceSize to;
    uint8_t *dst = vk_transient((size_t)size, V.props.limits.minUniformBufferOffsetAlignment, &tb, &to);
    memcpy(dst, patched, (size_t)size);
    slot->desc = (VkDescriptorBufferInfo){tb, to, size};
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
    S3D.last_color_img = VK_NULL_HANDLE;
    S3D.last_color_w = S3D.last_color_h = 0;
}

void vk_sbs3d_note_color(VkImage image, VkFormat format, uint32_t w, uint32_t h,
                         unsigned level, unsigned layer) {
    if (!S3D.dualpass_in_pass || S3D.captured_hud || !image || w < 640 || h < 360) return;
    S3D.last_color_img = image;
    S3D.last_color_fmt = format;
    S3D.last_color_w = w;
    S3D.last_color_h = h;
    S3D.last_color_level = level;
    S3D.last_color_layer = layer;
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
        LOGV("[sbs3d-status] eng=%s fov=%d far2d=%d flags=0x%x vrs=%d dual_ready=%d has_depth=%d (vp=%ux%u in %ux%u) has_hud=%d (scene=%ux%u) srgb=%d/%d",
             eng == VK_SBS3D_ENGINE_DUALPASS ? "dualpass" : (eng == VK_SBS3D_ENGINE_DUALCAM ? "afr" : "depth"),
             fov_lvl, far_lvl, flags, V.has_vrs_attach, dual_ready,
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
            (float)((sbs_qual_mode(flags) & 3)
                    | ((flags & VK_SBS3D_FLAG_FLAT_DIALOG_BOX) ? 0 : 4)
                    | ((flags & VK_SBS3D_FLAG_SWAP_EYES) ? 8 : 0)),
            (float)sbs_hud_depth(flags) * 0.0020f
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
