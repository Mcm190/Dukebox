// Shared between the fixed vertex shader and the vertex programs translated from a game.
layout(set = 0, binding = 0, std140) uniform Transform {
    mat4 modelview[4];   // up to four, weighted by the vertex
    mat4 clip;           // object space (or eye space, when blending) to clip space
    mat4 texture_matrix[4];
    vec4 screen;         // screen space to clip space: xy scale, zw offset
    vec4 view;           // x scale, x offset (widescreen), depth scale, point size
} xf;
struct Varyings { vec4 v0, v1; float fog; vec4 t0, t1, t2, t3; };
layout(location = 0) out vec4 o_v0;
layout(location = 1) out vec4 o_v1;
layout(location = 2) out vec4 o_t0;
layout(location = 3) out vec4 o_t1;
layout(location = 4) out vec4 o_t2;
layout(location = 5) out vec4 o_t3;
layout(location = 6) out float o_fog;
layout(location = 7) out flat vec4 o_f0;
layout(location = 8) out flat vec4 o_f1;
out gl_PerVertex { vec4 gl_Position; float gl_PointSize; };

void finish(vec4 pos, Varyings v) {
    pos.x = pos.x * xf.view.x + pos.w * xf.view.y;
    gl_Position = pos;
    gl_PointSize = xf.view.w;
    o_v0 = o_f0 = clamp(v.v0, 0.0, 1.0);
    o_v1 = o_f1 = clamp(v.v1, 0.0, 1.0);
    o_t0 = v.t0; o_t1 = v.t1; o_t2 = v.t2; o_t3 = v.t3;
    o_fog = v.fog;
}
// A position in the pixels of the render target, as pre-transformed vertices and vertex programs give it.
vec4 from_screen(vec3 p, float w) { return vec4((p.xy * xf.screen.xy + xf.screen.zw) * w, p.z * xf.view.z * w, w); }
