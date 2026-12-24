#version 450
// Smooth when the picture is larger than the window too: every window pixel is the average of all that it covers.
layout(push_constant) uniform Push { vec4 rect; vec4 texel; } push;
layout(set = 0, binding = 0) uniform sampler2D image;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() {
    const ivec2 n = ivec2(clamp(ceil(push.texel.xy - 0.01), vec2(1.0), vec2(8.0)));
    vec4 sum = vec4(0.0);
    for (int y = 0; y < n.y; y++)
        for (int x = 0; x < n.x; x++)
            sum += textureLod(image, uv + ((vec2(x, y) + 0.5) / vec2(n) - 0.5) * push.texel.xy * push.texel.zw, 0.0);
    color = sum / float(n.x * n.y);
}
