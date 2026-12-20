/* Stereoscopic Side-by-Side (SBS) 3D for XR glasses (XREAL Air 2 / One).
 * Supports three live-switchable 3D engines, each with Oculus/VR-grade optimizations:
 *   0 = Depth Reprojection: 16/32/48-step heightfield raymarch + 3-tap edge smooth +
 *       bilateral disocclusion fill + un-warped HUD.
 *   1 = Dual-Camera AFR: real L/R stereo cameras on alternating frames + Oculus Asynchronous
 *       Timewarp (ATW) rotational reprojection (eliminates pan swim) + 30Hz shadow reuse.
 *   2 = Same-Tick Dual-Pass: Single-Submission True 3D (renders Left & Right eyes from the exact
 *       same frozen tick inside ONE Vulkan submission) + Oculus Shadow Reuse + UI-Once.
 * Plus Hardware Fixed Foveated Rendering (VK_KHR_fragment_shading_rate on Adreno 830) and
 * multi-level Unreal-style Far-Distance 2D cutoff across ALL 3 engines.
 *
 * Bitfield layout in `flags`:
 *   bits 0..2 (0..4): Hardware VRS Foveation (0=Off, 1=Low, 2=Med/Quest, 3=High, 4=Ultra)
 *   bits 3..5 (0..4): Far-Distance 2D Cutoff (0=Off, 1=Sky>150m, 2=Far>75m, 3=Mid>35m, 4=Near>18m)
 *   bits 6..7 (0..2): Per-Engine Oculus Opts:
 *                     Depth Reproj: 0=Balanced (32-step), 1=Ultra (48-step+Fill), 2=Fast (16-step)
 *                     Dual-Cam AFR: 0=ATW + 30Hz Shadows, 1=ATW Only, 2=Off (Raw AFR)
 *                     Dual-Pass:    0=Full (Shadow+UI),   1=UI-Once,  2=Off (Double)
 */
#pragma once
#include "vk_int.h"
#include <stdint.h>

enum {
    VK_SBS3D_OFF  = 0,
    VK_SBS3D_HALF = 1,
    VK_SBS3D_FULL = 2,
    VK_SBS3D_AUTO = 3
};

enum {
    VK_SBS3D_ENGINE_DEPTH    = 0,
    VK_SBS3D_ENGINE_DUALCAM  = 1,
    VK_SBS3D_ENGINE_DUALPASS = 2
};

enum {
    VK_SBS3D_FOV_SHIFT   = 0,
    VK_SBS3D_FOV_MASK    = 0x07, /* 0=Off, 1=Low, 2=Med, 3=High, 4=Ultra */
    VK_SBS3D_FAR2D_SHIFT = 3,
    VK_SBS3D_FAR2D_MASK  = 0x38, /* 0=Off, 1=Sky(>150m), 2=Far(>75m), 3=Mid(>35m), 4=Near(>18m) */
    VK_SBS3D_DPOPT_SHIFT = 6,
    VK_SBS3D_DPOPT_MASK  = 0xC0, /* Per-engine Oculus optimization tier (0..2) */
    VK_SBS3D_FLAGS_VALID = 0xFF
};

void vk_sbs3d_init(void);
int  vk_sbs3d_mode(void);
int  vk_sbs3d_active(void);
int  vk_sbs3d_engine(void);
int  vk_sbs3d_flags(void);
int  vk_sbs3d_vrs_texel_size(void);
int  vk_sbs3d_dualcam_active(void);
int  vk_sbs3d_dualpass_active(void);
int  vk_sbs3d_is_full(uint32_t win_w, uint32_t win_h);
void vk_sbs3d_set(int mode, float depth_pct, float conv_pct, int engine, int flags);
void vk_sbs3d_get(int *mode, float *depth_pct, float *conv_pct, int *engine, int *flags);

/* Same-Tick Dual-Pass & AFR Oculus optimization hooks. */
void vk_sbs3d_dualpass_begin_eye(int eye);
int  vk_sbs3d_dualpass_need_right(void);
int  vk_sbs3d_dualpass_skip_ui(void);
int  vk_sbs3d_dualpass_skip_shadow(int ncolor, uint32_t depth_w, uint32_t depth_h);
int  vk_sbs3d_dualpass_skip_draw(int ncolor, uint32_t depth_w, uint32_t depth_h);

/* Hardware Fixed Foveated Rendering (VK_KHR_fragment_shading_rate) attachment hook for vk_draw.c. */
int  vk_sbs3d_vrs_attachment(VkCommandBuffer cb, uint32_t pass_w, uint32_t pass_h,
                             VkRenderingFragmentShadingRateAttachmentInfoKHR *out);

/* Called per frame from vk_draw.c while recording (only when vk_sbs3d_active() != 0). */
void vk_sbs3d_begin_frame(void);
void vk_sbs3d_note_depth(VkImage image, VkFormat format, uint32_t w, uint32_t h,
                         uint32_t vp_w, uint32_t vp_h,
                         unsigned level, unsigned layer, VkImageAspectFlags aspect);
void vk_sbs3d_capture_pre_ui(VkCommandBuffer cb, VkImage color_img, VkFormat color_fmt,
                             uint32_t color_w, uint32_t color_h, unsigned color_level, unsigned color_layer);

/* Dual-Camera (AFR & Dual-Pass) UBO interceptor called from vk_draw.c uniform binding. */
int vk_sbs3d_dualcam_ubo(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out, int is_record);

/* Runs the SBS 3D compositor (Depth Reprojection, Dual-Camera AFR + ATW, or Same-Tick Dual-Pass). */
int vk_sbs3d_run(VkCommandBuffer cb, unsigned slot,
                 VkImageView final_view, uint32_t final_w, uint32_t final_h,
                 int32_t cx, int32_t cy, uint32_t cw, uint32_t ch,
                 uint32_t output_w, uint32_t output_h, int srgb, int input_is_srgb, vk_post_output *out);
