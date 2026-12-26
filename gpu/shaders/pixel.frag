#version 450
// Direct3D 8's pixel pipeline: texture stage states, or a pixel shader definition (register combiners). The
// definition's words are specialization constants: the driver folds them, and what is left is just the arithmetic.
// With GENERAL they are read while drawing instead, after the vertex shader's: see fixed.vert.
#ifdef GENERAL
layout(set = 0, binding = 3, std140) uniform Material { uvec4 word[16]; } material;
#define S(id, name) uint name = material.word[(id + 12) >> 2][(id + 12) & 3];
#else
#define S(id, name) layout(constant_id = id) const uint name = 0;
#endif
S(0, COMBINERS)                      // 0: texture stage states, 1: a pixel shader definition
S(1, TEXMODES)                       // 5 bits per stage
S(2, ALPHA_FUNC)                     // 0 always, else GL's comparison number - 0x1FF (1 never .. 8 always)
S(3, FLAGS)                          // 1 fog, 2 add specular, 4 flat, 8 depth from w, 16 smooth art
S(4, ALPHA_KILL)                     // per stage
// Texture stage states: op, arg0 << 5, arg1 << 11, arg2 << 17, result is TEMP << 23
S(5, C0) S(6, C1) S(7, C2) S(8, C3) S(9, A0) S(10, A1) S(11, A2) S(12, A3)
// Pixel shader definitions
S(13, RI0) S(14, RI1) S(15, RI2) S(16, RI3) S(17, RI4) S(18, RI5) S(19, RI6) S(20, RI7)
S(21, RO0) S(22, RO1) S(23, RO2) S(24, RO3) S(25, RO4) S(26, RO5) S(27, RO6) S(28, RO7)
S(29, AI0) S(30, AI1) S(31, AI2) S(32, AI3) S(33, AI4) S(34, AI5) S(35, AI6) S(36, AI7)
S(37, AO0) S(38, AO1) S(39, AO2) S(40, AO3) S(41, AO4) S(42, AO5) S(43, AO6) S(44, AO7)
S(45, FINAL0) S(46, FINAL1) S(47, COUNT) S(48, COMPARE) S(49, DOTMAP) S(50, INPUTS)

layout(location = 0) in vec4 i_v0;
layout(location = 1) in vec4 i_v1;
layout(location = 2) in vec4 i_t0;
layout(location = 3) in vec4 i_t1;
layout(location = 4) in vec4 i_t2;
layout(location = 5) in vec4 i_t3;
layout(location = 6) in float i_fog;
layout(location = 7) in flat vec4 i_f0;
layout(location = 8) in flat vec4 i_f1;
layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 2, std140) uniform Pixel {
    vec4 c0[8], c1[8];
    vec4 final0, final1;
    vec4 factor, fog_color;
    vec4 scale[4];       // texel coordinates to 0..1, for linear textures
    vec4 bump[4];        // 2x2 matrix
    vec4 luminance[4];   // scale, offset
    vec4 misc;           // alpha reference, 1 / far for w depth
    vec4 art;            // smooth art: the first and last texel that show
    vec4 art_size;       // the texture's size, how much larger than on the console it is drawn
} px;
layout(set = 1, binding = 0) uniform sampler2D tex2d[4];
layout(set = 1, binding = 4) uniform sampler3D tex3d[4];
layout(set = 1, binding = 8) uniform samplerCube texcube[4];

vec4 r[16];  // 0 zero, 1 C0, 2 C1, 3 fog, 4 V0, 5 V1, 8-11 T0-T3, 12 R0, 13 R1, 14 V1+R0, 15 E*F

// Flat pictures and letters were made for one pixel of the console's screen per texel. Enlarged, a wide filter rounds
// their steps off, and stretching the result back to what lies around each pixel makes the edges sharp again.
vec4 smooth_art(vec2 uv) {
    const vec2 size = vec2(textureSize(tex2d[0], 0));
    if (size.x > px.art_size.x) {  // a finer one from a texture pack
        const vec2 half_texel = 0.5 / size;
        return texture(tex2d[0], clamp(uv, px.art.xy / px.art_size.xy + half_texel, (px.art.zw + 1.0) / px.art_size.xy - half_texel));
    }
    const vec2 at = uv * size;
    const ivec2 first = ivec2(px.art.xy), last = ivec2(px.art.zw), i = clamp(ivec2(floor(at)), first, last);
    const vec2 f = clamp(at - vec2(i) - 0.5, -0.5, 0.5);
    const vec2 w[3] = vec2[3](0.5 * (0.5 - f) * (0.5 - f), 0.75 - f * f, 0.5 * (0.5 + f) * (0.5 + f));
    vec4 sum = vec4(0), low = vec4(1), high = vec4(0);
    for (int y = 0; y < 3; y++) for (int x = 0; x < 3; x++) {
        vec4 c = texelFetch(tex2d[0], clamp(i + ivec2(x - 1, y - 1), first, last), 0);
        c.rgb *= c.a;
        sum += c * w[x].x * w[y].y;
        low = min(low, c);
        high = max(high, c);
    }
    const vec4 range = max(high - low, 1.0 / 1024.0);
    vec4 c = low + range * clamp(((sum - low) / range - 0.5) * px.art_size.z + 0.5, 0.0, 1.0);
    if (c.a > 0.0) c.rgb = min(c.rgb / c.a, 1.0);
    return c;
}

vec4 fetch(uint mode, int i, vec4 t, vec4 from, vec3 dots) {
    vec4 c = vec4(0, 0, 0, 1);
    if (mode == 0u) return c;
    const float q = t.w;
    if (mode == 1u) c = i == 0 && (FLAGS & 16u) != 0u ? smooth_art(t.xy / q * px.scale[0].xy) : texture(tex2d[i], t.xy / q * px.scale[i].xy);
    else if (mode == 2u) c = texture(tex3d[i], t.xyz / q);
    else if (mode == 3u) c = texture(texcube[i], t.xyz);
    else if (mode == 4u) return clamp(t, 0.0, 1.0);
    else if (mode == 5u) {
        const uint k = (COMPARE >> (uint(i) * 4u)) & 15u;
        for (int n = 0; n < 4; n++) if ((k & (1u << n)) != 0u ? t[n] >= 0.0 : t[n] < 0.0) discard;
        return vec4(0);
    } else if (mode == 6u || mode == 7u) {
        const vec2 d = from.bg;
        const vec2 at = t.xy / q * px.scale[i].xy + vec2(dot(d, px.bump[i].xz), dot(d, px.bump[i].yw));
        c = texture(tex2d[i], at);
        if (mode == 7u) c.rgb *= from.r * px.luminance[i].x + px.luminance[i].y;
    } else if (mode == 9u) c = texture(tex2d[i], dots.xy * px.scale[i].xy);
    else if (mode == 14u) c = texture(texcube[i], dots);
    else if (mode == 15u) c = texture(tex2d[i], from.ar * px.scale[i].xy);
    else if (mode == 16u) c = texture(tex2d[i], from.gb * px.scale[i].xy);
    else return vec4(0);
    if ((ALPHA_KILL & (1u << i)) != 0u && c.a == 0.0) discard;
    return c;
}
float dot_of(int i, vec4 t, vec4 from) {
    const uint m = (DOTMAP >> uint((i - 1) * 4)) & 7u;
    vec3 f = from.rgb;
    if (m == 1u) f = f * 2.0 - 1.0;
    else if (m >= 2u) f = f - vec3(greaterThanEqual(f, vec3(0.502))) * 2.0;
    return dot(t.xyz, f);
}
uint input_of(int i) { return i == 2 ? (INPUTS >> 16u) & 1u : i == 3 ? (INPUTS >> 20u) & 3u : 0u; }

vec3 map3(vec3 v, uint m) {
    return m == 0u ? max(v, 0.0) : m == 1u ? 1.0 - clamp(v, 0.0, 1.0) : m == 2u ? 2.0 * max(v, 0.0) - 1.0 : m == 3u ? 1.0 - 2.0 * max(v, 0.0)
         : m == 4u ? max(v, 0.0) - 0.5 : m == 5u ? 0.5 - max(v, 0.0) : m == 6u ? v : -v;
}
vec3 in3(uint b) { const vec4 v = r[b & 15u]; return map3((b & 16u) != 0u ? v.aaa : v.rgb, (b >> 5u) & 7u); }
float in1(uint b) { const vec4 v = r[b & 15u]; return map3(vec3((b & 16u) != 0u ? v.a : v.b), (b >> 5u) & 7u).x; }
vec3 scale3(vec3 v, uint op) {
    return op == 0u ? v : op == 1u ? v - 0.5 : op == 2u ? v * 2.0 : op == 3u ? (v - 0.5) * 2.0 : op == 4u ? v * 4.0 : v * 0.5;
}
void combine(uint i, uint ri, uint ro, uint ai, uint ao) {
    if (i >= (COUNT & 15u)) return;
    r[1] = px.c0[(COUNT & 0x1000u) != 0u ? i : 0u];
    r[2] = px.c1[(COUNT & 0x10000u) != 0u ? i : 0u];
    const bool mux = (COUNT & 0x100u) != 0u ? r[12].a >= 0.5 : (uint(clamp(r[12].a, 0.0, 1.0) * 255.0) & 1u) == 1u;
    const vec3 a = in3(ri >> 24u), b = in3((ri >> 16u) & 255u), c = in3((ri >> 8u) & 255u), d = in3(ri & 255u);
    const vec3 ab = (ro & 0x2000u) != 0u ? vec3(dot(a, b)) : a * b, cd = (ro & 0x1000u) != 0u ? vec3(dot(c, d)) : c * d;
    const vec3 sum = (ro & 0x4000u) != 0u ? (mux ? cd : ab) : ab + cd;
    const float aa = in1(ai >> 24u) * in1((ai >> 16u) & 255u), ac = in1((ai >> 8u) & 255u) * in1(ai & 255u);
    const float asum = (ao & 0x4000u) != 0u ? (mux ? ac : aa) : aa + ac;
    const uint op = (ro >> 15u) & 7u, aop = (ao >> 15u) & 7u;
    const vec3 rab = clamp(scale3(ab, op), -1.0, 1.0), rcd = clamp(scale3(cd, op), -1.0, 1.0), rs = clamp(scale3(sum, op), -1.0, 1.0);
    const vec3 al = clamp(scale3(vec3(ac, aa, asum), aop), -1.0, 1.0);
    const uint dcd = ro & 15u, dab = (ro >> 4u) & 15u, ds = (ro >> 8u) & 15u;
    if (dcd != 0u) { r[dcd].rgb = rcd; if ((ro & 0x40000u) != 0u) r[dcd].a = rcd.b; }
    if (dab != 0u) { r[dab].rgb = rab; if ((ro & 0x80000u) != 0u) r[dab].a = rab.b; }
    if (ds != 0u) r[ds].rgb = rs;
    if ((ao & 15u) != 0u) r[ao & 15u].a = al.x;
    if (((ao >> 4u) & 15u) != 0u) r[(ao >> 4u) & 15u].a = al.y;
    if (((ao >> 8u) & 15u) != 0u) r[(ao >> 8u) & 15u].a = al.z;
}

vec4 argument(uint a, vec4 tex, vec4 current, vec4 temp) {
    const uint s = a & 15u;
    vec4 v = s == 0u ? r[4] : s == 1u ? current : s == 2u ? tex : s == 3u ? px.factor : s == 4u ? r[5] : temp;
    if ((a & 32u) != 0u) v = v.aaaa;
    if ((a & 16u) != 0u) v = 1.0 - v;
    return v;
}
vec4 operate(uint op, vec4 a0, vec4 a1, vec4 a2, vec4 tex, vec4 current) {
    if (op == 2u) return a1;
    if (op == 3u) return a2;
    if (op == 4u || op == 17u) return a1 * a2;
    if (op == 5u) return a1 * a2 * 2.0;
    if (op == 6u) return a1 * a2 * 4.0;
    if (op == 7u) return a1 + a2;
    if (op == 8u) return a1 + a2 - 0.5;
    if (op == 9u) return (a1 + a2 - 0.5) * 2.0;
    if (op == 10u) return a1 - a2;
    if (op == 11u) return a1 + a2 * (1.0 - a1);
    if (op == 12u) return mix(a2, a1, r[4].a);
    if (op == 13u) return mix(a2, a1, current.a);
    if (op == 14u) return mix(a2, a1, tex.a);
    if (op == 15u) return mix(a2, a1, px.factor.a);
    if (op == 16u) return a1 + a2 * (1.0 - tex.a);
    if (op == 18u) return a1 + a1.a * a2;
    if (op == 19u) return a1 * a2 + a1.a;
    if (op == 20u) return a1 + (1.0 - a1.a) * a2;
    if (op == 21u) return (1.0 - a1) * a2 + a1.a;
    if (op == 22u) return vec4(clamp(dot(a1.rgb * 2.0 - 1.0, a2.rgb * 2.0 - 1.0), 0.0, 1.0));
    if (op == 23u) return a0 + a1 * a2;
    if (op == 24u) return mix(a2, a1, a0);
    return current;
}
void stage(uint c, uint a, vec4 tex, inout vec4 current, inout vec4 temp, inout bool on) {
    if ((c & 31u) <= 1u) on = false;
    if (!on) return;
    vec4 v;
    v.rgb = operate(c & 31u, argument(c >> 5u, tex, current, temp), argument(c >> 11u, tex, current, temp), argument(c >> 17u, tex, current, temp), tex, current).rgb;
    if ((c & 31u) == 22u) v.a = v.r;
    else v.a = (a & 31u) <= 1u ? current.a : operate(a & 31u, argument(a >> 5u, tex, current, temp), argument(a >> 11u, tex, current, temp), argument(a >> 17u, tex, current, temp), tex, current).a;
    v = clamp(v, 0.0, 1.0);
    if ((c & (1u << 23u)) != 0u) temp = v; else current = v;
}

void main() {
    const uint m0 = TEXMODES & 31u, m1 = (TEXMODES >> 5u) & 31u, m2 = (TEXMODES >> 10u) & 31u, m3 = (TEXMODES >> 15u) & 31u;
    vec3 dots = vec3(0);
    r[0] = vec4(0);
    r[3] = vec4(px.fog_color.rgb, clamp(i_fog, 0.0, 1.0));
    r[4] = (FLAGS & 4u) != 0u ? i_f0 : i_v0;
    r[5] = (FLAGS & 4u) != 0u ? i_f1 : i_v1;
    r[6] = r[7] = r[13] = r[14] = r[15] = vec4(0);
    r[8] = fetch(m0, 0, i_t0, vec4(0), dots);
    if (m1 == 17u) dots.x = dot_of(1, i_t1, r[8]);
    r[9] = fetch(m1, 1, i_t1, r[8], dots);
    if (m2 == 17u || m2 == 9u) { const float d = dot_of(2, i_t2, r[8 + input_of(2)]); if (m1 == 17u) dots.y = d; else dots.x = d; }
    r[10] = fetch(m2, 2, i_t2, r[8 + input_of(2)], dots);
    if (m3 == 9u) dots.y = dot_of(3, i_t3, r[8 + input_of(3)]);
    else if (m3 == 14u) dots.z = dot_of(3, i_t3, r[8 + input_of(3)]);
    r[11] = fetch(m3, 3, i_t3, r[8 + input_of(3)], dots);
    vec4 color;
    if (COMBINERS == 0u) {
        vec4 current = r[4], temp = vec4(0);
        bool on = true;
        stage(C0, A0, r[8], current, temp, on);
        stage(C1, A1, r[9], current, temp, on);
        stage(C2, A2, r[10], current, temp, on);
        stage(C3, A3, r[11], current, temp, on);
        color = current;
        if ((FLAGS & 2u) != 0u) color.rgb = min(color.rgb + r[5].rgb, 1.0);
        if ((FLAGS & 1u) != 0u) color.rgb = mix(px.fog_color.rgb, color.rgb, r[3].a);
    } else {
        r[12] = vec4(0, 0, 0, m0 != 0u ? r[8].a : 1.0);
        combine(0u, RI0, RO0, AI0, AO0); combine(1u, RI1, RO1, AI1, AO1); combine(2u, RI2, RO2, AI2, AO2); combine(3u, RI3, RO3, AI3, AO3);
        combine(4u, RI4, RO4, AI4, AO4); combine(5u, RI5, RO5, AI5, AO5); combine(6u, RI6, RO6, AI6, AO6); combine(7u, RI7, RO7, AI7, AO7);
        if (FINAL0 != 0u || FINAL1 != 0u) {
            r[1] = px.final0; r[2] = px.final1;
            const vec3 v1 = (FINAL1 & 0x40u) != 0u ? 1.0 - r[5].rgb : r[5].rgb, r0 = (FINAL1 & 0x20u) != 0u ? 1.0 - r[12].rgb : r[12].rgb;
            r[14] = vec4(v1 + r0, 0.0);
            if ((FINAL1 & 0x80u) != 0u) r[14] = clamp(r[14], 0.0, 1.0);
            r[15] = vec4(in3(FINAL1 >> 24u) * in3((FINAL1 >> 16u) & 255u), 0.0);
            const vec3 a = in3(FINAL0 >> 24u);
            color.rgb = in3(FINAL0 & 255u) + a * in3((FINAL0 >> 16u) & 255u) + (1.0 - a) * in3((FINAL0 >> 8u) & 255u);
            color.a = in1((FINAL1 >> 8u) & 255u);
        } else color = r[12];
    }
    color = clamp(color, 0.0, 1.0);
    if (ALPHA_FUNC != 0u && ALPHA_FUNC != 8u) {
        const int a = int(color.a * 255.0 + 0.5), ref = int(px.misc.x);
        const bool ok = ALPHA_FUNC == 1u ? false : ALPHA_FUNC == 2u ? a < ref : ALPHA_FUNC == 3u ? a == ref : ALPHA_FUNC == 4u ? a <= ref : ALPHA_FUNC == 5u ? a > ref
                      : ALPHA_FUNC == 6u ? a != ref : a >= ref;
        if (!ok) discard;
    }
    o_color = color;
}
