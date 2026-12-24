#version 450
// A rectangle of the window: the game's picture, or an image over it.
layout(push_constant) uniform Push { vec4 rect; vec4 texel; } push;  // left, top, right, bottom in clip space; source texels per window pixel, 1 / size
layout(location = 0) out vec2 uv;
void main() {
    uv = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    gl_Position = vec4(mix(push.rect.xy, push.rect.zw, uv), 0.0, 1.0);
}
