#version 450
layout(set = 0, binding = 0) uniform sampler2D final_tex;
layout(set = 0, binding = 1) uniform sampler2D scene3d_tex;
layout(set = 0, binding = 2) uniform sampler2D depth_tex;

layout(push_constant) uniform SbsParams {
    vec4 uv_rect;    // xy = crop origin in final_tex, zw = crop size in final_tex
    vec4 depth_rect; // xy = active DRS depth UV scale (vp_w/tex_w, vp_h/tex_h), zw = scene3d texel size
    float sep;       // horizontal stereo separation in UV units (0.0 .. 0.045)
    float conv;      // convergence plane (0.0 .. 1.0)
    float has_depth; // 1.0 when 3D depth snapshot is valid
    float has_hud;   // 1.0 when pre-UI 3D color snapshot is valid
} P;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

// Non-reversed Vulkan depth (0.0 = near, 1.0 = far) -> normalized binocular closeness [0..1]
// Tuned for TotK's third-person Hyrule world scale (~1.8m foreground reference to 2000m horizon).
float depth_closeness(float raw_d) {
    float d = clamp(raw_d, 0.0001, 0.9999);
    const float z_near = 0.15;
    const float z_far  = 2000.0;
    float z_lin = (z_near * z_far) / max(z_far - d * (z_far - z_near), z_near);
    float inv_z = 1.0 / z_lin;
    const float inv_far = 1.0 / z_far;
    const float inv_ref = 1.0 / 1.8;
    float norm = clamp((inv_z - inv_far) / (inv_ref - inv_far), 0.0, 1.0);
    return pow(norm, 0.75);
}

float sample_depth(vec2 eye_uv) {
    vec2 duv = clamp(eye_uv, vec2(0.001), vec2(0.999)) * P.depth_rect.xy;
    return textureLod(depth_tex, duv, 0.0).r;
}

// Signed UV disparity: positive = foreground (pop-out), negative = background (recessed)
float disparity_at(vec2 eye_uv) {
    return (depth_closeness(sample_depth(eye_uv)) - P.conv) * P.sep;
}

void main() {
    // Left eye = left half (-1.0), Right eye = right half (+1.0)
    float eye_sign = (uv.x < 0.5) ? -1.0 : 1.0;
    vec2 eye_uv = vec2(fract(uv.x * 2.0), uv.y);
    vec2 src_uv = P.uv_rect.xy + eye_uv * P.uv_rect.zw;

    vec3 final_rgb = textureLod(final_tex, src_uv, 0.0).rgb;

    // Detect 2D UI/HUD pixels cleanly by checking if final_rgb falls outside the 5-tap
    // color neighborhood of the pre-UI 3D snapshot (both sampled in identical sRGB/UNORM space).
    // Neighborhood clamping prevents SGSR1/FSR1 edge sharpening from falsely triggering HUD detection.
    float hud_alpha = 0.0;
    if (P.has_hud > 0.5) {
        vec2 tx = P.depth_rect.zw;
        vec3 c0 = textureLod(scene3d_tex, eye_uv, 0.0).rgb;
        vec3 s1 = textureLod(scene3d_tex, clamp(eye_uv + vec2(-tx.x, 0.0), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 s2 = textureLod(scene3d_tex, clamp(eye_uv + vec2( tx.x, 0.0), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 s3 = textureLod(scene3d_tex, clamp(eye_uv + vec2(0.0, -tx.y), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 s4 = textureLod(scene3d_tex, clamp(eye_uv + vec2(0.0,  tx.y), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 mn = min(c0, min(min(s1, s2), min(s3, s4)));
        vec3 mx = max(c0, max(max(s1, s2), max(s3, s4)));
        vec3 clamped = clamp(final_rgb, mn, mx);
        vec3 diff = abs(final_rgb - clamped);
        float delta = max(diff.r, max(diff.g, diff.b));
        hud_alpha = smoothstep(0.08, 0.20, delta);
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
        float raw_d = sample_depth(vec2(cand_u, eye_uv.y));
        float close = depth_closeness(raw_d);
        float actual_disp = (close - P.conv) * P.sep;
        float proj_u = cand_u - eye_sign * actual_disp;
        float err = abs(proj_u - eye_uv.x);

        if (close < bg_closeness) {
            bg_closeness = close;
            bg_u = cand_u;
        }

        float step_tol = (P.sep / float(STEPS)) * 1.65 + 0.0015;
        if (err <= step_tol) {
            if (close > best_closeness + 0.015 || (abs(close - best_closeness) <= 0.015 && err < best_err)) {
                best_closeness = close;
                best_u = cand_u;
                best_err = err;
            }
        }
    }

    float final_u = (best_closeness >= 0.0) ? best_u : bg_u;

    float refine_disp = disparity_at(vec2(final_u, eye_uv.y));
    float refined_u = clamp(eye_uv.x + eye_sign * refine_disp, 0.001, 0.999);
    float refined_close = depth_closeness(sample_depth(vec2(refined_u, eye_uv.y)));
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
