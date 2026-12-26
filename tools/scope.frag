#version 450
/*
 * scope.frag - VR optical scope lens shader (sniper rifle, crossbow, ACOG).
 *
 * Renders the magnified PiP scene texture inside a circular ocular lens with:
 *  - Subtle convex barrel lens distortion + chromatic rim aberration
 *  - Eye-relief / off-axis scope shadow parallax (per-eye!)
 *  - Procedural anti-aliased reticles:
 *      0: Sniper Rifle mil-dot duplex crosshair (OpFor green glow when zoomed)
 *      1: Crossbow rangefinder reticle with ballistic drop stadia (HEV amber glow)
 *      2: Tactical ACOG chevron + range ticks (illuminated red/green)
 *  - Anti-reflective glass coating tint, specular glint, and machined metal rim
 */
layout(set = 0, binding = 0) uniform sampler2D u_scope;

layout(push_constant) uniform ScopePC {
    mat4 mvp;
    vec4 params0; /* xy: eye parallax offset, z: reticle type, w: zoomed (0..1) */
    vec4 params1; /* x: barrel k, y: chroma, z: shadow strength, w: glow */
} pc;

layout(location = 0) in vec2 v_lp;
layout(location = 0) out vec4 out_color;

float line_mask(float dist, float half_w) {
    float aa = max(fwidth(dist), 0.0025);
    return 1.0 - smoothstep(half_w - aa, half_w + aa, abs(dist));
}

void main() {
    vec2 lp = v_lp;
    float r = length(lp);
    if (r > 1.0)
        discard;

    float outer_aa = 1.0 - smoothstep(0.965, 1.0, r);

    /* Machined dark scope bezel ring near the outer rim */
    float rim_inner = 0.89;
    if (r >= rim_inner) {
        float t = (r - rim_inner) / (1.0 - rim_inner);
        float sheen = 0.06 + 0.08 * max(0.0, dot(normalize(lp), vec2(-0.55, 0.83)));
        float bevel = sin(t * 3.14159265) * 0.05;
        vec3 metal = vec3(0.05, 0.055, 0.06) + vec3(sheen + bevel);
        out_color = vec4(metal, outer_aa);
        return;
    }

    /* Normalize radius inside the glass aperture [0..1] */
    vec2 gp = lp / rim_inner;
    float gr = length(gp);

    /* Subtle convex optical distortion */
    float k = pc.params1.x;
    vec2 dp = gp * (1.0 + k * gr * gr) / (1.0 + k);

    /* Vulkan render-target coordinates: +X right, -Y up (v=0 at top) */
    vec2 uv = vec2(0.5 + 0.5 * dp.x, 0.5 - 0.5 * dp.y);

    /* Subtle edge chromatic aberration */
    float ca = pc.params1.y * gr * gr;
    vec2 ca_dir = gr > 0.001 ? (gp / gr) * ca : vec2(0.0);
    vec2 uv_r = clamp(uv + vec2(ca_dir.x, -ca_dir.y), 0.002, 0.998);
    vec2 uv_g = clamp(uv, 0.002, 0.998);
    vec2 uv_b = clamp(uv - vec2(ca_dir.x, -ca_dir.y), 0.002, 0.998);

    vec3 col;
    col.r = texture(u_scope, uv_r).r;
    col.g = texture(u_scope, uv_g).g;
    col.b = texture(u_scope, uv_b).b;

    /* Subtle optical glass tint + crisp contrast boost when zoomed */
    float zoomed = clamp(pc.params0.w, 0.0, 1.0);
    vec3 tint = mix(vec3(0.95, 0.99, 1.02), vec3(0.97, 1.02, 0.99), zoomed);
    col *= tint;

    /* Eye-relief / off-axis scope shadow parallax (per eye!) */
    vec2 eye_off = pc.params0.xy;
    float shadow_r = length(gp + eye_off);
    float shadow_str = pc.params1.z;
    float eye_box = 1.0 - shadow_str * smoothstep(0.68, 1.12, shadow_r);
    float edge_vig = 1.0 - 0.34 * smoothstep(0.55, 1.0, gr);
    col *= clamp(eye_box, 0.03, 1.0) * edge_vig;

    /* Procedural reticle (etched dark lines + illuminated center) */
    float rtype = pc.params0.z;
    float glow = pc.params1.w;
    float dark_ret = 0.0;
    float lit_ret = 0.0;
    vec3 lit_col = vec3(0.15, 1.0, 0.35);

    if (rtype < 0.5) {
        /* 0: Sniper Rifle Mil-Dot Duplex Crosshair (M40A1 / AWP / Scout) */
        float fine_x = line_mask(gp.x, 0.0055) * step(abs(gp.y), 0.96);
        float fine_y = line_mask(gp.y, 0.0055) * step(abs(gp.x), 0.96);
        float post_x = line_mask(gp.x, 0.022) * step(0.46, abs(gp.y));
        float post_y = line_mask(gp.y, 0.022) * step(0.46, abs(gp.x));
        dark_ret = max(max(fine_x, fine_y), max(post_x, post_y));

        /* Mil-dot stadia marks at 0.14, 0.28, 0.42 */
        float ax = abs(gp.x);
        float ay = abs(gp.y);
        for (int i = 1; i <= 3; i++) {
            float d = float(i) * 0.14;
            float dot_h = 1.0 - smoothstep(0.011, 0.018, length(vec2(ax - d, gp.y)));
            float dot_v = 1.0 - smoothstep(0.011, 0.018, length(vec2(gp.x, ay - d)));
            dark_ret = max(dark_ret, max(dot_h, dot_v));
        }

        /* Illuminated center aiming dot (bright OpFor green when zoomed) */
        float cdot = 1.0 - smoothstep(0.010, 0.019, gr);
        lit_ret = cdot * (0.35 + 0.65 * zoomed) * glow;
        lit_col = vec3(0.18, 1.0, 0.32);
    } else if (rtype < 1.5) {
        /* 1: Crossbow Tactical Rangefinder (HL1 crossbow + ballistic drop ticks) */
        float hbar = line_mask(gp.y, 0.0065) * step(0.055, abs(gp.x)) * step(abs(gp.x), 0.88);
        float vtop = line_mask(gp.x, 0.0065) * step(0.055, gp.y) * step(gp.y, 0.55);
        float vbot = line_mask(gp.x, 0.0065) * step(0.055, -gp.y) * step(-gp.y, 0.78);
        float hpost = line_mask(gp.y, 0.020) * step(0.52, abs(gp.x));
        dark_ret = max(max(hbar, hpost), max(vtop, vbot));

        /* Ballistic bolt-drop horizontal stadia ticks below center */
        float tick1 = line_mask(gp.y + 0.18, 0.0065) * step(abs(gp.x), 0.13);
        float tick2 = line_mask(gp.y + 0.36, 0.0065) * step(abs(gp.x), 0.095);
        float tick3 = line_mask(gp.y + 0.54, 0.0065) * step(abs(gp.x), 0.065);
        /* Horizontal windage ticks */
        float wtick = line_mask(abs(gp.x) - 0.25, 0.0065) * step(abs(gp.y), 0.055);
        dark_ret = max(dark_ret, max(max(tick1, tick2), max(tick3, wtick)));

        /* HEV-amber center dot + inner ring */
        float cdot = 1.0 - smoothstep(0.011, 0.020, gr);
        float cring = line_mask(gr - 0.055, 0.0055);
        lit_ret = max(cdot, cring * 0.65) * (0.45 + 0.55 * zoomed) * glow;
        lit_col = vec3(1.0, 0.68, 0.12);
    } else {
        /* 2: Tactical ACOG Chevron + Range Stadia (SG552 / AUG / G36) */
        float chev_y = gp.y + abs(gp.x) * 0.95;
        float chev = line_mask(chev_y, 0.009) * step(abs(gp.x), 0.09);
        float post = line_mask(gp.x, 0.0065) * step(0.09, -gp.y) * step(-gp.y, 0.72);
        float t1 = line_mask(gp.y + 0.24, 0.006) * step(abs(gp.x), 0.08);
        float t2 = line_mask(gp.y + 0.42, 0.006) * step(abs(gp.x), 0.055);
        float hbar = line_mask(gp.y, 0.006) * step(0.14, abs(gp.x)) * step(abs(gp.x), 0.75);
        dark_ret = max(max(post, hbar), max(t1, t2));
        lit_ret = chev * (0.55 + 0.45 * zoomed) * glow;
        lit_col = vec3(1.0, 0.16, 0.12);
    }

    /* Apply etched reticle & illuminated glow */
    col = mix(col, vec3(0.015, 0.018, 0.02), dark_ret * 0.88);
    col = mix(col, lit_col, clamp(lit_ret, 0.0, 1.0));

    /* Subtle anti-reflective glass specular glint */
    float glint = smoothstep(0.86, 0.99, dot(gp, normalize(vec2(-0.6, 0.8)))) *
                  (1.0 - smoothstep(0.60, 0.95, gr));
    col += vec3(0.10, 0.16, 0.18) * glint * 0.35;

    /* Crisp dark inner bevel line right against the metal rim */
    float inner_ring = smoothstep(0.95, 1.0, gr);
    col = mix(col, vec3(0.02), inner_ring * 0.7);

    out_color = vec4(col, outer_aa);
}
