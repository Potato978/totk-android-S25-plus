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
    float foveation;   // 0..4 (0=Off, 1=Low, 2=Med, 3=High, 4=Ultra)
    float far_2d;      // 0..4 (0=Off, 1=Sky>150m, 2=Far>75m, 3=Mid>35m, 4=Near>18m)
    vec4 extra;        // xy = Oculus ATW rotational UV delta for AFR other_eye_tex, z = depth quality (0=Bal, 1=Ultra, 2=Fast), w = reserved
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

float sample_depth_raw(vec2 eye_uv) {
    vec2 duv = clamp(eye_uv, vec2(0.001), vec2(0.999)) * P.depth_rect.xy;
    return textureLod(depth_tex, duv, 0.0).r;
}

// 3-tap edge-preserving horizontal depth filter: removes sub-pixel silhouette jitter/snapping
// while panning the camera across fences, grass, and Link's outline.
float sample_depth_smooth(vec2 eye_uv) {
    float tx = max(P.depth_rect.z, 1.0 / 1280.0);
    float dc = sample_depth_raw(eye_uv);
    if (P.extra.z > 1.5) return dc; // Fast mode: single tap
    float dl = sample_depth_raw(vec2(eye_uv.x - tx, eye_uv.y));
    float dr = sample_depth_raw(vec2(eye_uv.x + tx, eye_uv.y));
    float span = abs(dl - dr);
    return (span < 0.04) ? (0.5 * dc + 0.25 * (dl + dr)) : min(dc, 0.5 * (dl + dr));
}

// Far-distance 2D cutoff range [start_m, end_m] for levels 1..4
vec2 far2d_range(float lvl) {
    if (lvl < 1.5) return vec2(120.0, 180.0); // 1 = Sky (>150m)
    if (lvl < 2.5) return vec2(55.0, 100.0);  // 2 = Far (>75m)
    if (lvl < 3.5) return vec2(24.0, 48.0);   // 3 = Mid (>35m)
    return vec2(12.0, 24.0);                  // 4 = Near (>18m)
}

// Signed UV disparity: positive = foreground (pop-out), negative = background (recessed)
float disparity_at(vec2 eye_uv, float eff_sep) {
    float raw_d = sample_depth_smooth(eye_uv);
    float disp = (depth_closeness(raw_d) - P.conv) * eff_sep;
    if (P.far_2d > 0.5) {
        vec2 rng = far2d_range(P.far_2d);
        float z_m = depth_linear_m(raw_d);
        float far_keep = 1.0 - smoothstep(rng.x, rng.y, z_m);
        disp *= far_keep;
    }
    return disp;
}

// Foveated peripheral sample: keeps the central focal zone razor-sharp and softly
// reduces peripheral aliasing in the outer ring (complements hardware VRS on Adreno 830).
vec3 sample_foveated(sampler2D tex, vec2 sample_uv, float periph) {
    vec3 c = textureLod(tex, sample_uv, 0.0).rgb;
    if (periph <= 0.01) return c;
    vec2 step_uv = max(P.depth_rect.zw, vec2(1.0 / 1280.0, 1.0 / 720.0)) * (1.1 + 1.4 * periph);
    vec3 avg = 0.25 * (
        textureLod(tex, clamp(sample_uv + vec2(-step_uv.x, -step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb +
        textureLod(tex, clamp(sample_uv + vec2( step_uv.x, -step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb +
        textureLod(tex, clamp(sample_uv + vec2(-step_uv.x,  step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb +
        textureLod(tex, clamp(sample_uv + vec2( step_uv.x,  step_uv.y), vec2(0.001), vec2(0.999)), 0.0).rgb
    );
    return mix(c, avg, periph * 0.45);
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
    float fov_inner = (P.foveation < 1.5) ? 0.68 :
                      (P.foveation < 2.5) ? 0.54 :
                      (P.foveation < 3.5) ? 0.42 : 0.30;
    float periph = (P.foveation > 0.5) ? smoothstep(fov_inner, 0.98, radial) : 0.0;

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

    // Dual-Camera (AFR + Oculus ATW Rotational Reprojection, or Same-Tick Dual-Pass) stereo mode:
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
            // Oculus Asynchronous Timewarp (ATW): shifts previous AFR eye by exact frame-to-frame
            // camera yaw/pitch delta (P.extra.xy = 0 in Dual-Pass or when ATW is Off).
            vec2 atw_uv = clamp(eye_uv + P.extra.xy, vec2(0.001), vec2(0.999));
            scene_rgb = sample_foveated(other_eye_tex, atw_uv, periph);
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
    float edge_taper = (P.foveation > 0.5)
        ? (1.0 - (0.15 + 0.08 * P.foveation) * smoothstep(0.75, 0.99, max(abs(centered.x), abs(centered.y))))
        : 1.0;
    float eff_sep = P.sep * edge_taper;

    // Unreal-style Far-Distance 2D early-out: skips the raymarch completely for far/sky pixels
    if (P.far_2d > 0.5) {
        vec2 rng = far2d_range(P.far_2d);
        float cut_m = rng.y;
        float d_center = sample_depth_raw(eye_uv);
        if (depth_linear_m(d_center) > cut_m) {
            float d_l = sample_depth_raw(vec2(clamp(eye_uv.x - eff_sep, 0.001, 0.999), eye_uv.y));
            float d_r = sample_depth_raw(vec2(clamp(eye_uv.x + eff_sep, 0.001, 0.999), eye_uv.y));
            if (depth_linear_m(d_l) > rng.x && depth_linear_m(d_r) > rng.x) {
                vec3 sky_rgb = (P.has_hud > 0.5) ? textureLod(scene3d_tex, eye_uv, 0.0).rgb : final_rgb;
                colour = vec4(mix(sky_rgb, final_rgb, hud_alpha), 1.0);
                return;
            }
        }
    }

    // Continuous heightfield raymarch along the epipolar line.
    // Quality tier (P.extra.z): 0 = Balanced (32 steps), 1 = Ultra (48 steps + bilateral fill), 2 = Fast (16 steps)
    float max_disp = (1.0 - P.conv) * eff_sep;
    float min_disp = (P.far_2d > 0.5) ? (-P.conv * eff_sep * 0.45) : (-P.conv * eff_sep);
    int base_steps = (P.extra.z > 1.5) ? 16 : ((P.extra.z > 0.5) ? 48 : 32);
    int periph_steps = (P.foveation < 1.5) ? min(base_steps, 16) :
                       (P.foveation < 2.5) ? min(base_steps, 12) :
                       (P.foveation < 3.5) ? min(base_steps, 8)  : min(base_steps, 6);
    int steps = (P.foveation > 0.5 && radial > fov_inner) ? periph_steps : base_steps;
    float step_d = (max_disp - min_disp) / float(steps);

    bool found_hit = false;
    float hit_d = 0.0;

    float bg_disp = 1e9;
    float bg_u = eye_uv.x;
    float bg_u2 = eye_uv.x;

    float d_prev = max_disp;
    float u_prev = clamp(eye_uv.x + eye_sign * d_prev, 0.001, 0.999);
    float disp_prev = disparity_at(vec2(u_prev, eye_uv.y), eff_sep);
    float f_prev = disp_prev - d_prev;

    bg_disp = disp_prev;
    bg_u = u_prev;
    bg_u2 = u_prev;

    if (f_prev >= 0.0 && f_prev <= step_d * 1.75) {
        found_hit = true;
        hit_d = d_prev;
    }

    for (int i = 1; i <= 48; i++) {
        if (i > steps) break;
        float d_curr = max_disp - step_d * float(i);
        float u_curr = clamp(eye_uv.x + eye_sign * d_curr, 0.001, 0.999);
        float disp_curr = disparity_at(vec2(u_curr, eye_uv.y), eff_sep);
        float f_curr = disp_curr - d_curr;

        if (disp_curr < bg_disp) {
            bg_u2 = bg_u;
            bg_disp = disp_curr;
            bg_u = u_curr;
        }

        if (!found_hit && f_prev <= 0.0 && f_curr >= 0.0 && f_curr <= step_d * 1.75) {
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
        // Ultra mode bilateral disocclusion fill: blends two valid background samples across occluded
        // edges (fences, Link's silhouette) to soften harsh single-texel stretch blur.
        if (!found_hit && P.extra.z > 0.5 && P.extra.z < 1.5) {
            vec3 bg2 = textureLod(scene3d_tex, vec2(bg_u2, eye_uv.y), 0.0).rgb;
            vec3 bg_v = textureLod(scene3d_tex, vec2(final_u, clamp(eye_uv.y + P.depth_rect.w * 1.5, 0.001, 0.999)), 0.0).rgb;
            scene_rgb = 0.5 * scene_rgb + 0.3 * bg2 + 0.2 * bg_v;
        }
    } else {
        vec2 warped_src_uv = P.uv_rect.xy + warped_eye_uv * P.uv_rect.zw;
        scene_rgb = textureLod(final_tex, warped_src_uv, 0.0).rgb;
    }

    vec3 out_rgb = mix(scene_rgb, final_rgb, hud_alpha);
    colour = vec4(out_rgb, 1.0);
}
