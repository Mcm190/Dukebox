#version 450
#extension GL_GOOGLE_include_directive : require
// Direct3D 8's fixed vertex pipeline. Every constant_id is known when a pipeline is made, so the driver keeps only
// the parts a material uses. With GENERAL they are read while drawing instead: one shader for every material, slower to
// run, but there from the start.
#include "common.glsl"
#ifdef GENERAL
layout(set = 0, binding = 3, std140) uniform Material { uvec4 word[16]; } material;
#define S(id, name) uint name = material.word[id >> 2][id & 3];
#else
#define S(id, name) layout(constant_id = id) const uint name = 0;
#endif
S(0, SCREEN)      // positions are pixels already (D3DFVF_XYZRHW)
S(1, BLEND)       // D3DVERTEXBLENDFLAGS
S(2, LIGHTING)
S(3, FLAGS)       // 1 specular, 2 local viewer, 4 colour from vertices, 8 normalise, 16 range fog, 32 fog from specular alpha
S(4, SOURCES)     // 2 bits each: diffuse, specular, ambient, emissive
S(5, FOG)         // 0 none, 1 exp, 2 exp2, 3 linear
S(6, TEXGEN)      // 8 bits per stage: coordinate set, generator << 4
S(7, TEXXF)       // 8 bits per stage: component count, 8 projected
S(8, SIZES)       // 4 bits per coordinate set: components in the vertex
S(9, FORCE_W)     // per attribute: the fetched w is not the vertex's

layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_weight;
layout(location = 2) in vec4 a_normal;
layout(location = 3) in vec4 a_diffuse;
layout(location = 4) in vec4 a_specular;
layout(location = 5) in vec4 a_fog;
layout(location = 6) in vec4 a_psize;
layout(location = 9) in vec4 a_tex0;
layout(location = 10) in vec4 a_tex1;
layout(location = 11) in vec4 a_tex2;
layout(location = 12) in vec4 a_tex3;
#ifdef GENERAL
// Every attribute of floats comes as four of them here; the ones that the vertex does not have get their defaults.
S(10, MISSING)                       // 2 bits per attribute: how many
vec4 whole(vec4 v, uint i) {
    const uint n = (MISSING >> (i * 2u)) & 3u;
    return vec4(v.x, n > 2u ? 0.0 : v.y, n > 1u ? 0.0 : v.z, n > 0u ? 1.0 : v.w);
}
#define a_pos whole(a_pos, 0)
#define a_weight whole(a_weight, 1)
#define a_tex0 whole(a_tex0, 9)
#define a_tex1 whole(a_tex1, 10)
#define a_tex2 whole(a_tex2, 11)
#define a_tex3 whole(a_tex3, 12)
#endif

struct Light { vec4 diffuse, specular, ambient, position, direction, atten, spot; };  // atten: range, a0..a2; spot: falloff, cos theta/2, cos phi/2, type
layout(set = 0, binding = 1, std140) uniform Lighting {
    vec4 m_diffuse, m_ambient, m_specular, m_emissive;
    vec4 ambient;
    vec4 params;   // power, light count
    vec4 fog;      // start, end, density
    Light light[8];
} li;

vec4 source(uint shift, vec4 otherwise) {
    const uint s = (FLAGS & 4u) != 0u ? (SOURCES >> shift) & 3u : 0u;
    return s == 1u ? a_diffuse : s == 2u ? a_specular : otherwise;
}
vec4 fix_w(vec4 v, uint i) { return (FORCE_W & (1u << i)) != 0u ? vec4(v.xyz, 1.0) : v; }
mat3 normal_matrix(mat4 m) {
    const mat3 a = mat3(m);
    const mat3 co = mat3(cross(a[1], a[2]), cross(a[2], a[0]), cross(a[0], a[1]));
    const float det = dot(a[0], co[0]);
    return co / (abs(det) > 1e-30 ? det : 1.0);
}

vec4 coordinate(uint i, vec3 eye, vec3 n) {
    const vec4 sets[4] = vec4[4](fix_w(a_tex0, 9), fix_w(a_tex1, 10), fix_w(a_tex2, 11), fix_w(a_tex3, 12));
    const uint g = (TEXGEN >> (i * 8u)) & 0xFFu, set = g & 3u, gen = g >> 4u;
    const uint x = (TEXXF >> (i * 8u)) & 0xFFu, count = x & 7u;
    vec4 c = sets[set];
    if (gen == 1u) c = vec4(n, 1.0);
    else if (gen == 2u) c = vec4(eye, 1.0);
    else if (gen == 3u) c = vec4(reflect(normalize(eye), n), 1.0);
    else if (gen == 4u) c = vec4(a_pos.xyz, 1.0);
    else if (gen == 5u) { const vec3 r = reflect(normalize(eye), n); const float m = 2.0 * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0)); c = vec4(r.xy / m + 0.5, 0.0, 1.0); }
    else if (count != 0u && ((SIZES >> (set * 4u)) & 15u) == 2u) c = vec4(c.xy, 1.0, 0.0);  // two components: the third row translates
    if (count != 0u && SCREEN == 0u) {
        c = xf.texture_matrix[i] * c;
        if ((x & 8u) != 0u) c.w = count == 3u ? c.z : count == 2u ? c.y : c.w;
        else c = count == 4u ? c : vec4(c.xyz, 1.0);
    }
    return c;
}

float fog_factor(float d) {
    if ((FLAGS & 32u) != 0u) return a_specular.a;
    if (FOG == 3u) return clamp((li.fog.y - d) / (li.fog.y - li.fog.x), 0.0, 1.0);
    if (FOG == 1u) return exp(-d * li.fog.z);
    if (FOG == 2u) return exp(-d * d * li.fog.z * li.fog.z);
    return 1.0;
}

void main() {
    Varyings v;
    const vec4 p = fix_w(a_pos, 0);
    if (SCREEN != 0u) {
        v.v0 = a_diffuse; v.v1 = a_specular;
        v.fog = fog_factor(a_specular.a);  // the console passes the specular alpha on as the distance
        v.t0 = coordinate(0, vec3(0), vec3(0)); v.t1 = coordinate(1, vec3(0), vec3(0));
        v.t2 = coordinate(2, vec3(0), vec3(0)); v.t3 = coordinate(3, vec3(0), vec3(0));
        finish(from_screen(p.xyz, a_pos.w == 0.0 ? 1.0 : 1.0 / a_pos.w), v);
        return;
    }
    const vec4 pos = vec4(p.xyz, 1.0);
    vec3 eye, n;
    if (BLEND == 0u) {
        eye = (xf.modelview[0] * pos).xyz;
        n = normal_matrix(xf.modelview[0]) * a_normal.xyz;
    } else {
        // 1, 3, 5: that many weights and one implied (2, 3, 4 matrices); 2, 4, 6: every weight given.
        const uint count = BLEND == 1u ? 2u : BLEND == 2u ? 2u : BLEND == 3u ? 3u : BLEND == 4u ? 3u : 4u;
        vec4 w = a_weight;
        if (BLEND == 1u) w = vec4(w.x, 1.0 - w.x, 0.0, 0.0);
        else if (BLEND == 3u) w = vec4(w.xy, 1.0 - w.x - w.y, 0.0);
        else if (BLEND == 5u) w.w = 1.0 - w.x - w.y - w.z;
        eye = vec3(0); n = vec3(0);
        for (uint i = 0u; i < count; i++) {
            eye += (xf.modelview[i] * pos).xyz * w[i];
            n += normal_matrix(xf.modelview[i]) * a_normal.xyz * w[i];
        }
    }
    if ((FLAGS & 8u) != 0u) n = dot(n, n) > 0.0 ? normalize(n) : n;

    if (LIGHTING != 0u) {
        const vec4 md = source(0u, li.m_diffuse), ms = source(2u, li.m_specular), ma = source(4u, li.m_ambient), me = source(6u, li.m_emissive);
        vec3 diffuse = vec3(0), specular = vec3(0), ambient = li.ambient.rgb;
        const vec3 to_eye = (FLAGS & 2u) != 0u ? -normalize(eye) : vec3(0, 0, -1);
        for (int i = 0; i < int(li.params.y); i++) {
            const Light l = li.light[i];
            vec3 dir;
            float at = 1.0;
            if (l.spot.w == 3.0) dir = -l.direction.xyz;
            else {
                const vec3 d = l.position.xyz - eye;
                const float len = length(d);
                dir = d / max(len, 1e-20);
                at = len > l.atten.x ? 0.0 : 1.0 / max(l.atten.y + len * (l.atten.z + len * l.atten.w), 1e-20);
                if (l.spot.w == 2.0) {
                    const float rho = dot(-dir, l.direction.xyz);
                    at *= rho > l.spot.y ? 1.0 : rho <= l.spot.z ? 0.0 : pow((rho - l.spot.z) / max(l.spot.y - l.spot.z, 1e-6), l.spot.x);
                }
            }
            ambient += l.ambient.rgb * at;
            const float nl = dot(n, dir);
            if (nl > 0.0) {
                diffuse += l.diffuse.rgb * (nl * at);
                if ((FLAGS & 1u) != 0u) {
                    const float nh = dot(n, normalize(dir + to_eye));
                    if (nh > 0.0) specular += l.specular.rgb * (pow(nh, max(li.params.x, 1e-4)) * at);
                }
            }
        }
        v.v0 = vec4(me.rgb + ma.rgb * ambient + md.rgb * diffuse, md.a);
        v.v1 = vec4(ms.rgb * specular, a_specular.a);
    } else {
        v.v0 = a_diffuse;
        v.v1 = a_specular;
    }
    v.fog = fog_factor((FLAGS & 16u) != 0u ? length(eye) : abs(eye.z));
    v.t0 = coordinate(0, eye, n); v.t1 = coordinate(1, eye, n); v.t2 = coordinate(2, eye, n); v.t3 = coordinate(3, eye, n);
    finish(xf.clip * (BLEND == 0u ? pos : vec4(eye, 1.0)), v);
}
