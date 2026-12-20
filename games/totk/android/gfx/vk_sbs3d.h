/* Stereoscopic Side-by-Side (SBS) 3D for XR glasses (XREAL Air 2 / One).
 * Supports three live-switchable 3D engines:
 *   0 = Depth Reprojection: 16/32/48-step heightfield raymarch + 3-tap edge smooth +
 *       bilateral disocclusion fill + un-warped HUD.
 *   1 = Dual-Camera AFR: real L/R stereo cameras on alternating frames + rotational
 *       reprojection (ATW) + 30Hz shadow reuse.
 *   2 = Same-Tick Dual-Pass (Recommended): Single-Submission True 3D (renders Left & Right
 *       eyes from the exact same frozen tick inside ONE Vulkan submission), with:
 *         - Center-Camera Shadow Lock (one camera controls all shadows — fixes shrines)
 *         - Full invP / invVP matrix sync (fixes Castle Gloom, volumetric fog & deferred effects)
 *         - Independent Shadow-Map Reuse & menu-safe UI-Once toggles
 *         - True 3D behind translucent dialogue boxes (stops depth jump when UI pops in/out)
 *         - Continuous UI-less frame capture (never drops to 2D between dialogue/cutscenes)
 * Plus true multi-ring Hardware Fixed Foveated Rendering (VK_KHR_fragment_shading_rate:
 * 1x1 -> 1x2/2x1 -> 2x2 -> 2x4/4x2 -> 4x4, 3D-only, never over UI, zero vignette) and
 * multi-level Far-Distance 2D cutoff.
 *
 * 20-bit bitfield layout in `flags` (0x00000..0xFFFFF — exact in IEEE-754 float):
 *   bits  0..2  (0x00007): Hardware VRS Foveation (0=Off, 1=Subtle 1x2, 2=Balanced 2x2, 3=Strong 2x4, 4=Ultra 4x4)
 *   bits  3..5  (0x00038): Far-Distance 2D Cutoff (0=Off, 1=Sky>150m, 2=Far>75m, 3=Mid>35m, 4=Near>18m)
 *   bit   6     (0x00040): FLAG_NO_SHADOW_REUSE   (0=Reuse shadows on Pass 2 [default], 1=Render twice)
 *   bit   7     (0x00080): FLAG_NO_UI_ONCE        (0=UI-Once in 3D gameplay [default], 1=Render UI twice)
 *   bit   8     (0x00100): FLAG_SHADOW_PER_EYE    (0=Center-Camera Shadow Lock [default], 1=Per-Eye shadows)
 *   bit   9     (0x00200): FLAG_NO_INV_MAT_SYNC   (0=Sync invP & invVP for Gloom/Fog [default], 1=Off)
 *   bit  10     (0x00400): FLAG_FLAT_DIALOG_BOX   (0=True 3D behind translucent UI [default], 1=Flat 2D box)
 *   bit  11     (0x00800): FLAG_SWAP_EYES         (0=Normal L/R, 1=Swap L/R)
 *   bits 12..14 (0x07000): FOV_RADIUS index       (0=50% [default], 1=25%, 2=35%, 3=45%, 4=55%, 5=65%, 6=75%)
 *   bits 15..16 (0x18000): DEPTH_QUAL / AFR_ATW   (0=Balanced/ATW+30Hz, 1=Ultra/ATW Only, 2=Fast/Raw)
 *   bits 17..19 (0xE0000): HUD_DEPTH              (0=0% flat [default], 1..7=subtle HUD depth offset)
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
    VK_SBS3D_FOV_SHIFT         = 0,
    VK_SBS3D_FOV_MASK          = 0x00007,
    VK_SBS3D_FAR2D_SHIFT       = 3,
    VK_SBS3D_FAR2D_MASK        = 0x00038,
    VK_SBS3D_FLAG_NO_SHADOW_REUSE = 0x00040,
    VK_SBS3D_FLAG_NO_UI_ONCE      = 0x00080,
    VK_SBS3D_FLAG_SHADOW_PER_EYE  = 0x00100,
    VK_SBS3D_FLAG_NO_INV_MAT_SYNC = 0x00200,
    VK_SBS3D_FLAG_FLAT_DIALOG_BOX = 0x00400,
    VK_SBS3D_FLAG_SWAP_EYES       = 0x00800,
    VK_SBS3D_FOVRAD_SHIFT      = 12,
    VK_SBS3D_FOVRAD_MASK       = 0x07000,
    VK_SBS3D_QUAL_SHIFT        = 15,
    VK_SBS3D_QUAL_MASK         = 0x18000,
    VK_SBS3D_HUDDEPTH_SHIFT    = 17,
    VK_SBS3D_HUDDEPTH_MASK     = 0xE0000,
    VK_SBS3D_FLAGS_VALID       = 0xFFFFF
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

/* Same-Tick Dual-Pass & AFR hooks. */
void vk_sbs3d_dualpass_begin_eye(int eye);
void vk_sbs3d_dualpass_finish_eye(void);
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
void vk_sbs3d_note_color(VkImage image, VkFormat format, uint32_t w, uint32_t h,
                         unsigned level, unsigned layer);
void vk_sbs3d_capture_pre_ui(VkCommandBuffer cb, VkImage color_img, VkFormat color_fmt,
                             uint32_t color_w, uint32_t color_h, unsigned color_level, unsigned color_layer);

/* Dual-Camera (AFR & Dual-Pass) UBO interceptor called from vk_draw.c uniform binding. */
int vk_sbs3d_dualcam_ubo(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out,
                         int is_record, int is_shadow_pass);

/* Runs the SBS 3D compositor (Depth Reprojection, Dual-Camera AFR + ATW, or Same-Tick Dual-Pass). */
int vk_sbs3d_run(VkCommandBuffer cb, unsigned slot,
                 VkImageView final_view, uint32_t final_w, uint32_t final_h,
                 int32_t cx, int32_t cy, uint32_t cw, uint32_t ch,
                 uint32_t output_w, uint32_t output_h, int srgb, int input_is_srgb, vk_post_output *out);
