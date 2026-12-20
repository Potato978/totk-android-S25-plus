#version 450
layout(set = 0, binding = 0) uniform sampler2D final_tex;
layout(set = 0, binding = 1) uniform sampler2D scene3d_tex;
layout(set = 0, binding = 2) uniform sampler2D depth_tex;
layout(set = 0, binding = 3) uniform sampler2D other_eye_tex;

layout(push_constant) uniform SbsParams {
    vec4 uv_rect;      // xy = crop origin in final_tex, zw = crop size in final_tex
    vec4 depth_rect;   // xy = active DRS depth UV scale (vp_w/tex_w, vp_h/tex_h), zw = scene3d texel size
    float sep;         // horizontal stereo separation in UV units (0.0 .. 0.022)
    float conv;        // convergence plane (0.0 .. 1.0)
    float has_depth;   // 1.0 when 3D depth snapshot is valid
    float has_hud;     // 1.0 when pre-UI 3D color snapshot is valid
    float dual_cam;    // 1.0 when Dual-Camera (AFR or Same-Tick Dual-Pass) stereo pair is ready
    float dual_parity; // 0.0 = current frame is Left eye, 1.0 = current frame is Right eye
    float foveation;   // 1.0 when Foveated peripheral optimization is enabled
    float far_2d;      // 1.0 when Unreal-style Far-Distance 2D cutoff (> ~80m) is enabled
} P;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

// Linearize non-reversed Vulkan depth (0.0 = near, 1.0 = far) to meters (Hyrule scale: 0.15m..2000m)
float depth_linear_m(float raw_d) {
    float d = clamp(raw_d, 0.0001, 0.9999);
    const float z_near = 0.15;
    const float z_far  = 2000.0;
    return (z_near * z_far) / max(z_far - d * (z_far - z_near), z_near);
}

// Non-reversed Vulkan depth -> normalized binocular closeness [0..1]
float depth_closeness(float raw_d) {
    float z_lin = depth_linear_m(raw_d);
    float inv_z = 1.0 / z_lin;
    const float inv_far = 1.0 / 2000.0;
    const float inv_ref = 1.0 / 1.8;
    float norm = clamp((inv_z - inv_far) / (inv_ref - inv_far), 0.0, 1.0);
    return pow(norm, 0.75);
}

float sample_depth(vec2 eye_uv) {
    vec2 duv = clamp(eye_uv, vec2(0.001), vec2(0.999)) * P.depth_rect.xy;
    return textureLod(depth_tex, duv, 0.0).r;
}

// Signed UV disparity: positive = foreground (pop-out), negative = background (recessed)
// When far_2d is enabled, smoothly tapers disparity to 0.0 (flat mono) beyond ~55m..110m.
float disparity_at(vec2 eye_uv, float eff_sep) {
    float raw_d = sample_depth(eye_uv);
    float disp = (depth_closeness(raw_d) - P.conv) * eff_sep;
    if (P.far_2d > 0.5) {
        float z_m = depth_linear_m(raw_d);
        float far_keep = 1.0 - smoothstep(55.0, 110.0, z_m);
        disp *= far_keep;
    }
    return disp;
}

// Foveated peripheral sample: keeps the central focal zone razor-sharp and softly
// reduces peripheral detail / edge aliasing in the outer ring of each eye.
vec3 sample_foveated(sampler2D tex, vec2 sample_uv, float periph) {
    vec3 c = textureLod(tex, sample_uv, 0.0).rgb;
    if (periph <= 0.01) return c;
    vec2 step_uv = max(P.depth_rect.zw, vec2(1.0 / 1280.0, 1.0 / 720.0)) * (1.25 + 1.75 * periph);
    vec3 avg = 0.25 * (
        textureLod(tex, clamp(sample_uv + vec2(-step_uv.x, -step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb +
        textureLod(tex, clamp(sample_uv + vec2( step_uv.x, -step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb +
        textureLod(tex, clamp(sample_uv + vec2(-step_uv.x,  step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb +
        textureLod(tex, clamp(sample_uv + vec2( step_uv.x,  step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb
    );
    return mix(c, avg, periph * 0.65);
}

void main() {
    // Left eye = left half (-1.0), Right eye = right half (+1.0)
    float eye_sign = (uv.x < 0.5) ? -1.0 : 1.0;
    vec2 eye_uv = vec2(fract(uv.x * 2.0), uv.y);
    vec2 src_uv = P.uv_rect.xy + eye_uv * P.uv_rect.zw;

    vec3 final_rgb = textureLod(final_tex, src_uv, 0.0).rgb;

    // Radial eccentricity from eye center (0.0 at center, ~1.0 at corners)
    vec2 centered = (eye_uv - vec2(0.5)) * 2.0;
    float radial = length(centered);
    float periph = (P.foveation > 0.5) ? smoothstep(0.52, 0.96, radial) : 0.0;

    // Detect 2D UI/HUD (including semi-transparent grey dialogue boxes) by comparing final_rgb
    // against the 5-tap color neighborhood of the pre-UI 3D snapshot.
    float hud_alpha = 0.0;
    if (P.has_hud > 0.5) {
        vec2 tx = P.depth_rect.zw;
        vec3 c0 = textureLod(scene3d_tex, eye_uv, 0.0).rgb;
        vec3 s1 = textureLod(scene3d_tex, clamp(eye_uv + vec2(-tx.x, 0.0), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 s2 = textureLod(scene3d_tex, clamp(eye_uv + vec2( tx.x, 0.0), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 s3 = textureLod(scene3d_tex, clamp(eye_uv + vec2(0.0, -tx.y), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 s4 = textureLod(scene3d_tex, clamp(eye_uv + vec2(0.0,  tx.y), vec2(0.0), vec2(1.0)), 0.0).rgb;
        vec3 mn = min(c0, min(min(s1, s2), min(s3, s4))) - vec3(0.012);
        vec3 mx = max(c0, max(max(s1, s2), max(s3, s4))) + vec3(0.012);
        vec3 clamped = clamp(final_rgb, mn, mx);
        vec3 diff = abs(final_rgb - clamped);
        float delta = max(diff.r, max(diff.g, diff.b));
        hud_alpha = smoothstep(0.018, 0.055, delta);
        if (hud_alpha >= 0.99) {
            colour = vec4(final_rgb, 1.0);
            return;
        }
    }

    // Dual-Camera (AFR or Same-Tick Dual-Pass) stereo mode:
    // Compose genuine Left & Right camera eye buffers with un-warped 2D HUD on top.
    if (P.dual_cam > 0.5) {
        bool is_right_half = (uv.x >= 0.5);
        bool current_is_right = (P.dual_parity > 0.5);
        vec3 scene_rgb;
        if (is_right_half == current_is_right) {
            scene_rgb = (P.has_hud > 0.5)
                ? sample_foveated(scene3d_tex, eye_uv, periph)
                : final_rgb;
        } else {
            scene_rgb = sample_foveated(other_eye_tex, eye_uv, periph);
        }
        colour = vec4(mix(scene_rgb, final_rgb, hud_alpha), 1.0);
        return;
    }

    // Fallback (menus, loading screens, or depth=0): clean zero-parallax SBS view
    if (P.has_depth < 0.5 || P.sep <= 0.0001) {
        colour = vec4(final_rgb, 1.0);
        return;
    }

    // Foveation edge-taper: gently reduces horizontal separation near extreme screen edges
    // to eliminate window-edge stereo clipping, and drops peripheral raymarch steps (24 -> 8).
    float edge_taper = (P.foveation > 0.5)
        ? (1.0 - 0.35 * smoothstep(0.75, 0.99, max(abs(centered.x), abs(centered.y))))
        : 1.0;
    float eff_sep = P.sep * edge_taper;

    // Unreal-style Far-Distance 2D early-out: if center pixel is sky/far horizon (> 120m)
    // and immediate horizontal neighbors are also far, skip the raymarch entirely!
    if (P.far_2d > 0.5) {
        float d_center = sample_depth(eye_uv);
        if (depth_linear_m(d_center) > 120.0) {
            float d_l = sample_depth(vec2(clamp(eye_uv.x - eff_sep, 0.001, 0.999), eye_uv.y));
            float d_r = sample_depth(vec2(clamp(eye_uv.x + eff_sep, 0.001, 0.999), eye_uv.y));
            if (depth_linear_m(d_l) > 110.0 && depth_linear_m(d_r) > 110.0) {
                vec3 sky_rgb = (P.has_hud > 0.5) ? textureLod(scene3d_tex, eye_uv, 0.0).rgb : final_rgb;
                colour = vec4(mix(sky_rgb, final_rgb, hud_alpha), 1.0);
                return;
            }
        }
    }

    // Continuous foreground-to-background heightfield raymarch along the epipolar line.
    // Foveation drops peripheral ring (r > 0.52) from 24 steps to 8 steps (~3x faster in periphery).
    float max_disp = (1.0 - P.conv) * eff_sep;
    float min_disp = (P.far_2d > 0.5) ? (-P.conv * eff_sep * 0.5) : (-P.conv * eff_sep);
    int steps = (P.foveation > 0.5 && radial > 0.52) ? 8 : 24;
    float step_d = (max_disp - min_disp) / float(steps);

    bool found_hit = false;
    float hit_d = 0.0;

    float bg_disp = 1e9;
    float bg_u = eye_uv.x;

    float d_prev = max_disp;
    float u_prev = clamp(eye_uv.x + eye_sign * d_prev, 0.001, 0.999);
    float disp_prev = disparity_at(vec2(u_prev, eye_uv.y), eff_sep);
    float f_prev = disp_prev - d_prev;

    bg_disp = disp_prev;
    bg_u = u_prev;

    if (f_prev >= 0.0 && f_prev <= step_d * 1.65) {
        found_hit = true;
        hit_d = d_prev;
    }

    for (int i = 1; i <= 24; i++) {
        if (i > steps) break;
        float d_curr = max_disp - step_d * float(i);
        float u_curr = clamp(eye_uv.x + eye_sign * d_curr, 0.001, 0.999);
        float disp_curr = disparity_at(vec2(u_curr, eye_uv.y), eff_sep);
        float f_curr = disp_curr - d_curr;

        // Track farthest valid background sample for clean disocclusion fill
        if (disp_curr < bg_disp) {
            bg_disp = disp_curr;
            bg_u = u_curr;
        }

        // Accept first genuine foreground-to-background zero-crossing (rejecting steep back-side jumps)
        if (!found_hit && f_prev <= 0.0 && f_curr >= 0.0 && f_curr <= step_d * 1.65) {
            float alpha = clamp(-f_prev / max(f_curr - f_prev, 1e-6), 0.0, 1.0);
            hit_d = mix(d_prev, d_curr, alpha);
            found_hit = true;
            break;
        }

        d_prev = d_curr;
        f_prev = f_curr;
    }

    float final_u = found_hit ? clamp(eye_uv.x + eye_sign * hit_d, 0.001, 0.999) : bg_u;
    vec2 warped_eye_uv = vec2(final_u, eye_uv.y);

    vec3 scene_rgb;
    if (P.has_hud > 0.5) {
        scene_rgb = sample_foveated(scene3d_tex, warped_eye_uv, periph);
    } else {
        vec2 warped_src_uv = P.uv_rect.xy + warped_eye_uv * P.uv_rect.zw;
        scene_rgb = textureLod(final_tex, warped_src_uv, 0.0).rgb;
    }

    vec3 out_rgb = mix(scene_rgb, final_rgb, hud_alpha);
    colour = vec4(out_rgb, 1.0);
}
