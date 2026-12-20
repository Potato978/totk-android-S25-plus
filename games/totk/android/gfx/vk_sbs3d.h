/* Stereoscopic Side-by-Side (SBS) 3D for XR glasses (XREAL Air 2 / One).
 * Supports three live-switchable 3D engines:
 *   0 = Depth Reprojection (single-pass heightfield raymarch + un-warped HUD)
 *   1 = Dual-Camera AFR (real L/R stereo cameras on alternating frames + un-warped HUD)
 *   2 = Same-Tick Dual-Pass (renders the exact same frozen game tick twice: Left eye, then Right eye)
 * Plus live-toggleable optimization flags:
 *   VK_SBS3D_FLAG_FOVEATION (bit 0): peripheral foveated raymarch / edge resolution & comfort taper
 *   VK_SBS3D_FLAG_FAR2D     (bit 1): Unreal-style distant-horizon 2D cutoff (> ~80m flat mono + sky early-out)
 * Zero GPU/CPU overhead when disabled; supports live runtime toggling and tuning via JNI. */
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
    VK_SBS3D_FLAG_FOVEATION = 1 << 0,
    VK_SBS3D_FLAG_FAR2D     = 1 << 1
};

void vk_sbs3d_init(void);
int  vk_sbs3d_mode(void);
int  vk_sbs3d_active(void);
int  vk_sbs3d_engine(void);
int  vk_sbs3d_flags(void);
int  vk_sbs3d_dualcam_active(void);
int  vk_sbs3d_dualpass_active(void);
int  vk_sbs3d_is_full(uint32_t win_w, uint32_t win_h);
void vk_sbs3d_set(int mode, float depth_pct, float conv_pct, int engine, int flags);
void vk_sbs3d_get(int *mode, float *depth_pct, float *conv_pct, int *engine, int *flags);

/* Same-Tick Dual-Pass hooks called from hle_nvn.c submit_exec (only when dualpass is active). */
void vk_sbs3d_dualpass_begin_eye(int eye);
int  vk_sbs3d_dualpass_need_right(void);

/* Called per frame from vk_draw.c while recording (only when vk_sbs3d_active() != 0). */
void vk_sbs3d_begin_frame(void);
void vk_sbs3d_note_depth(VkImage image, VkFormat format, uint32_t w, uint32_t h,
                         uint32_t vp_w, uint32_t vp_h,
                         unsigned level, unsigned layer, VkImageAspectFlags aspect);
void vk_sbs3d_capture_pre_ui(VkCommandBuffer cb, VkImage color_img, VkFormat color_fmt,
                             uint32_t color_w, uint32_t color_h, unsigned color_level, unsigned color_layer);

/* Dual-Camera (AFR & Dual-Pass) UBO interceptor called from vk_draw.c uniform binding.
 * Returns 1 and populates *out with a transient stereo-patched camera UBO if addr is a valid 3D camera. */
int vk_sbs3d_dualcam_ubo(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out, int is_record);

/* Runs the SBS 3D compositor (Depth Reprojection, Dual-Camera AFR, or Same-Tick Dual-Pass) + un-warped HUD.
 * Returns 1 and fills *out on success; returns 0 if SBS 3D is off or unavailable. */
int vk_sbs3d_run(VkCommandBuffer cb, unsigned slot,
                 VkImageView final_view, uint32_t final_w, uint32_t final_h,
                 int32_t cx, int32_t cy, uint32_t cw, uint32_t ch,
                 uint32_t output_w, uint32_t output_h, int srgb, int input_is_srgb, vk_post_output *out);
