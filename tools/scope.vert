#version 450
/*
 * scope.vert - Full-disc quad for VR Picture-in-Picture optical scopes.
 * Uses gl_VertexIndex (6 vertices, no vertex buffer binding needed) to emit
 * a [-1, 1]^2 quad transformed into the current eye's Vulkan clip space.
 */
layout(push_constant) uniform ScopePC {
    mat4 mvp;
    vec4 params0; /* xy: eye parallax offset, z: reticle type, w: zoomed (0/1) */
    vec4 params1; /* x: barrel k, y: chroma, z: shadow strength, w: glow */
} pc;

layout(location = 0) out vec2 v_lp;

void main() {
    const vec2 corners[6] = vec2[6](
        vec2(-1.0, -1.0),
        vec2( 1.0, -1.0),
        vec2( 1.0,  1.0),
        vec2(-1.0, -1.0),
        vec2( 1.0,  1.0),
        vec2(-1.0,  1.0)
    );
    vec2 p = corners[gl_VertexIndex];
    v_lp = p;
    gl_Position = pc.mvp * vec4(p, 0.0, 1.0);
}
