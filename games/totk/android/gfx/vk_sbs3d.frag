#version 450
layout(set = 0, binding = 0) uniform sampler2D final_tex;
layout(set = 0, binding = 1) uniform sampler2D scene3d_tex;
layout(set = 0, binding = 2) uniform sampler2D depth_tex;

layout(push_constant) uniform SbsParams {
    vec4 uv_rect;    // xy = crop origin in final_tex, zw = crop size in final_tex
    float sep;       // horizontal stereo separation in UV units (0.0 .. 0.045)
    float conv;      // convergence plane (0.0 .. 1.0)
    float has_depth; // 1.0 when 3D depth snapshot is valid
    float has_hud;   // 1.0 when pre-UI 3D color snapshot is valid
} P;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

// Non-reversed Vulkan depth (0.0 = near, 1.0 = far) -> normalized binocular closeness [0..1]
float depth_closeness(float raw_d) {
    float d = clamp(raw_d, 0.0001, 0.9999);
    const float z_near = 0.1;
    const float z_far  = 400.0;
    float z_lin = (z_near * z_far) / max(z_far - d * (z_far - z_near), z_near);
    float inv_z = 1.0 / z_lin;
    const float inv_far = 1.0 / z_far;
    const float inv_ref = 1.0 / 0.5;
    return clamp((inv_z - inv_far) / (inv_ref - inv_far), 0.0, 1.0);
}

// Signed UV disparity: positive = foreground (pop-out), negative = background (recessed)
float disparity_at(vec2 eye_uv) {
    float raw_d = textureLod(depth_tex, clamp(eye_uv, vec2(0.001), vec2(0.999)), 0.0).r;
    return (depth_closeness(raw_d) - P.conv) * P.sep;
}

void main() {
    // Left eye = left half (-1.0), Right eye = right half (+1.0)
    float eye_sign = (uv.x < 0.5) ? -1.0 : 1.0;
    vec2 eye_uv = vec2(fract(uv.x * 2.0), uv.y);
    vec2 src_uv = P.uv_rect.xy + eye_uv * P.uv_rect.zw;

    vec3 final_rgb = textureLod(final_tex, src_uv, 0.0).rgb;

    // Detect 2D UI/HUD pixels cleanly by diffing post-UI final canvas vs pre-UI 3D snapshot.
    // 2D HUD is NEVER depth-warped: it is composited cleanly onto both eyes at zero parallax.
    float hud_alpha = 0.0;
    if (P.has_hud > 0.5) {
        vec3 pre_ui_rgb = textureLod(scene3d_tex, eye_uv, 0.0).rgb;
        vec3 diff = abs(final_rgb - pre_ui_rgb);
        float delta = max(diff.r, max(diff.g, diff.b));
        hud_alpha = smoothstep(0.015, 0.055, delta);
        if (hud_alpha >= 0.99) {
            colour = vec4(final_rgb, 1.0);
            return;
        }
    }

    // Fallback (menus, loading screens, or depth=0): clean zero-parallax SBS view
    if (P.has_depth < 0.5 || P.sep <= 0.0001) {
        colour = vec4(final_rgb, 1.0);
        return;
    }

    // Reverse-reprojection search along the horizontal epipolar line (SuperDepth3D-style).
    // For output pixel eye_uv.x, a source pixel at x_s projects to x_s - eye_sign * disp(x_s).
    // We search candidate source positions and pick the closest occluder landing near eye_uv.x,
    // while tracking the farthest (background) neighbor for clean disocclusion hole-filling.
    float min_disp = -P.conv * P.sep;
    float max_disp = (1.0 - P.conv) * P.sep;

    float best_closeness = -1.0;
    float best_u = eye_uv.x;
    float best_err = 1e9;

    float bg_closeness = 2.0;
    float bg_u = eye_uv.x;

    const int STEPS = 12;
    for (int i = 0; i <= STEPS; i++) {
        float t = float(i) / float(STEPS);
        float cand_disp = mix(min_disp, max_disp, t);
        float cand_u = clamp(eye_uv.x + eye_sign * cand_disp, 0.001, 0.999);
        float raw_d = textureLod(depth_tex, vec2(cand_u, eye_uv.y), 0.0).r;
        float close = depth_closeness(raw_d);
        float actual_disp = (close - P.conv) * P.sep;
        float proj_u = cand_u - eye_sign * actual_disp;
        float err = abs(proj_u - eye_uv.x);

        // Track farthest valid background sample for disocclusion fill
        if (close < bg_closeness) {
            bg_closeness = close;
            bg_u = cand_u;
        }

        // Accept surface hits within the step tolerance, preferring closest foreground occluder
        float step_tol = (P.sep / float(STEPS)) * 1.65 + 0.0015;
        if (err <= step_tol) {
            if (close > best_closeness + 0.015 || (abs(close - best_closeness) <= 0.015 && err < best_err)) {
                best_closeness = close;
                best_u = cand_u;
                best_err = err;
            }
        }
    }

    // If no foreground surface hit (disocclusion hole behind a foreground edge),
    // fill cleanly from the background-biased sample instead of smearing the foreground.
    float final_u = (best_closeness >= 0.0) ? best_u : bg_u;

    // Gentle edge-clamped parallax refinement to keep smooth continuous surfaces sharp
    float refine_disp = disparity_at(vec2(final_u, eye_uv.y));
    float refined_u = clamp(eye_uv.x + eye_sign * refine_disp, 0.001, 0.999);
    float refined_close = depth_closeness(textureLod(depth_tex, vec2(refined_u, eye_uv.y), 0.0).r);
    if (best_closeness >= 0.0 && abs(refined_close - best_closeness) < 0.06) {
        final_u = refined_u;
    }

    vec2 warped_eye_uv = vec2(final_u, eye_uv.y);
    vec3 scene_rgb;
    if (P.has_hud > 0.5) {
        scene_rgb = textureLod(scene3d_tex, warped_eye_uv, 0.0).rgb;
    } else {
        vec2 warped_src_uv = P.uv_rect.xy + warped_eye_uv * P.uv_rect.zw;
        scene_rgb = textureLod(final_tex, warped_src_uv, 0.0).rgb;
    }

    vec3 out_rgb = mix(scene_rgb, final_rgb, hud_alpha);
    colour = vec4(out_rgb, 1.0);
}
