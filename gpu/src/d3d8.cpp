// The Xbox's Direct3D 8 library, replaced. Each function the game calls runs here instead: state is kept, draws are
// copied into a frame, and the frame goes to the render thread when the game shows it.
//
// What stays the game's own: functions that only fill in resource headers in memory (textures, surfaces, vertex
// buffers, shader declarations). The state arrays the library exports are used in place, because games write many
// render states straight into them.
#define XXH_INLINE_ALL
#include <xxhash.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <mutex>
#include <unordered_map>

#include "dukebox/gpu.h"
#include "frame.h"

namespace duke::gpu {

std::function<void(DukeCtx*, u64)> on_frame;

namespace {

// Direct3D's states that games write inline, by position in the library's arrays.
enum Deferred { dFogEnable, dFogTableMode, dFogStart, dFogEnd, dFogDensity, dRangeFog, dWrap0, dWrap1, dWrap2, dWrap3, dLighting, dSpecularEnable, dLocalViewer, dColorVertex,
                dBackSpecularSource, dBackDiffuseSource, dBackAmbientSource, dBackEmissiveSource, dSpecularSource, dDiffuseSource, dAmbientSource, dEmissiveSource,
                dBackAmbient, dAmbient, dPointSize, dPointSizeMin, dPointSprite, dPointScale, dPointA, dPointB, dPointC, dPointSizeMax, dDeferredCount };
enum Complex { xPSTextureModes, xVertexBlend, xFogColor, xFillMode, xBackFillMode, xTwoSided, xNormalize, xZEnable, xStencilEnable, xStencilFail, xFrontFace, xCullMode, xTextureFactor, xZBias,
               xLogicOp, xEdgeAA, xMultiSample, xMultiSampleMask, xMultiSampleMode, xMultiSampleTargetMode, xShadowFunc, xLineWidth, xComplexCount };
enum Stage { tAddressU, tAddressV, tAddressW, tMagFilter, tMinFilter, tMipFilter, tMipBias, tMaxMip, tMaxAniso, tColorKeyOp, tColorSign, tAlphaKill, tColorOp, tColorArg0, tColorArg1, tColorArg2,
             tAlphaOp, tAlphaArg0, tAlphaArg1, tAlphaArg2, tResultArg, tTransformFlags, tBump00, tBump01, tBump11, tBump10, tBumpScale, tBumpOffset, tTexCoordIndex, tBorderColor, tColorKey };
// "Simple" states travel as the number of the hardware method they set; the numbers serve as names here.
enum Simple { sAlphaTest = 0x300, sBlend = 0x304, sOffsetPoint = 0x330, sOffsetLine = 0x334, sOffsetFill = 0x338, sAlphaFunc = 0x33C, sAlphaRef = 0x340, sSrcBlend = 0x344, sDstBlend = 0x348,
              sBlendColor = 0x34C, sBlendOp = 0x350, sZFunc = 0x354, sColorMask = 0x358, sZWrite = 0x35C, sStencilWriteMask = 0x360, sStencilFunc = 0x364, sStencilRef = 0x368, sStencilMask = 0x36C,
              sStencilFail = 0x370, sStencilZFail = 0x374, sStencilPass = 0x378, sShadeMode = 0x37C, sOffsetScale = 0x384, sOffsetBias = 0x388 };
constexpr u16 kSimpleOfState[] = {0x354, 0x33C, 0x304, 0x300, 0x340, 0x344, 0x348, 0x35C, 0x310, 0x37C, 0x358, 0x374, 0x378, 0x364, 0x368, 0x36C, 0x360, 0x350, 0x34C, 0x9F8, 0x384, 0x388, 0x330, 0x334, 0x338};

constexpr u32 kInternalRef = 0x80000, kAnyRef = 0x78FFFF;
struct Viewport { u32 x, y, w, h; float zmin, zmax; };
struct Light { u32 type; float diffuse[4], specular[4], ambient[4], position[3], direction[3], range, falloff, a0, a1, a2, theta, phi; };
static_assert(sizeof(Light) == 104);
struct Material { float diffuse[4], ambient[4], specular[4], emissive[4], power; };
struct Layout {
    struct Attr { u32 stream = 0, offset = 0, type = 2, size = 0; } a[16];
    bool program = false;
};
struct Target { TargetDesc desc; u64 signature = 0; u64 checked = ~0ull; };
struct CachedTexture { u32 id = 0; u64 hash = 0, checked = 0, used = 0; u32 wait = 0; u64 content = 0; };

struct Device {
    u32 at = 0, scratch = 0, scratch_size = 0;
    u32 deferred = 0, stage = 0, complex = 0;  // guest addresses of the state arrays
    u32 simple[0x400] = {};                    // by method / 4
    Mat4 world[4], view, projection, texture[4];
    bool direct = false;                       // SetModelView in force: the game multiplies matrices itself
    Mat4 mv[4], composite;
    Viewport vp{0, 0, 640, 480, 0, 1};
    float off_x = 0, off_y = 0;
    s32 scissor[4] = {}; bool scissored = false, scissor_exclusive = false;
    Material material{};
    std::vector<Light> lights;
    std::vector<u32> lights_on;
    u32 texture_res[4] = {}, palette[4] = {};
    u32 switched[4][2] = {}; bool is_switched[4] = {};
    u32 vs = 0, input = 0, ps = 0;
    u32 streams[16][3] = {};                   // SetStreamSource: buffer, stride
    u32 inputs[16][3] = {}; u32 input_count = 0;
    u32 indices = 0, base_vertex = 0;
    u32 ps_c0[8] = {}, ps_c1[8] = {}, ps_final[2] = {};
    u32 back[2] = {}, depth = 0;               // surfaces made with the device
    u32 rt = 0, ds = 0;
    u32 fence = 1;
    u64 frames = 0;
    std::vector<float> constants = std::vector<float>(192 * 4);
} d;

Frame* frame;
std::unordered_map<u32, Target> targets;
std::unordered_map<u64, CachedTexture> textures;
std::vector<u32> dead_ids;
u32 next_texture = 1;
struct CopiedStream { u32 stride, first, last; BufferRef ref; };
std::unordered_map<u32, CopiedStream> copied;
std::unordered_map<u64, u32> pipeline_index;
bool target_dirty = true;
SetTarget current_target;

void once(const char* what) {
    static std::unordered_map<std::string, bool> said;
    if (!said[what]) { said[what] = true; log("graphics: %s", what); }
}

u32 rs(Deferred i) { return r32(d.deferred + 4 * i); }
float rsf(Deferred i) { return rd<float>(d.deferred + 4 * i); }
u32 rx(Complex i) { return r32(d.complex + 4 * i); }
u32 ts(int s, Stage i) { return r32(d.stage + s * 0x80 + 4 * i); }
u32 simple(Simple s) { return d.simple[s / 4]; }
void color4(float* o, u32 c) { o[0] = float(c >> 16 & 255) / 255; o[1] = float(c >> 8 & 255) / 255; o[2] = float(c & 255) / 255; o[3] = float(c >> 24) / 255; }
u32 physical(u32 a) { return a & (kRam - 1); }

// ---- resources ----
void destroy(DukeCtx* c, u32 res) { if (const u32 f = symbol("D3D_DestroyResource")) guest_call(c, f, {res}); }
void hold(u32 res) {
    if (!res) return;
    const u32 common = r32(res);
    if (!(common & 0x780000) && (common & 0x70000) == 0x50000)
        if (const u32 parent = r32(res + 0x14)) w32(parent, r32(parent) + kInternalRef);
    w32(res, common + kInternalRef);
}
void let_go(DukeCtx* c, u32 res) {
    if (!res) return;
    const u32 common = r32(res) - kInternalRef;
    w32(res, common);
    if (!(common & 0x780000) && (common & 0x70000) == 0x50000)
        if (const u32 parent = r32(res + 0x14)) let_go(c, parent);
    if (!(common & kAnyRef)) destroy(c, res);
}

TargetDesc describe(u32 surface) {
    TargetDesc t;
    if (!surface) return t;
    TextureInfo i;
    if (!texture_info(r32(surface + 4), r32(surface + 12), r32(surface + 16), &i)) { once("a render target in an unknown format"); return t; }
    t.addr = physical(i.data);
    t.width = u16(i.width);
    t.height = u16(i.height);
    t.format = u8(i.color);
    return t;
}
// Cheap look at memory behind a render target: changes when the game itself writes there.
u64 signature(const TargetDesc& t) {
    const u32 bytes = u32(t.width) * t.height * format_bits(t.format) / 8;
    u64 h = 0;
    for (u32 o = 0; o + 16 <= bytes; o += 4096 - 64) h = XXH3_64bits_withSeed(phys(t.addr + o), 16, h);
    return h;
}
void target_written(const TargetDesc& t) {
    if (!t.addr) return;
    Target& g = targets[t.addr];
    if (memcmp(&g.desc, &t, sizeof t)) { g = {}; g.desc = t; g.signature = signature(t); }
    else if (g.checked != d.frames) { g.signature = signature(t); g.checked = d.frames; }
}
const Target* target_at(u32 addr) {
    auto i = targets.find(addr);
    if (i == targets.end()) return nullptr;
    if (i->second.checked != d.frames) {
        i->second.checked = d.frames;
        if (signature(i->second.desc) != i->second.signature) { targets.erase(i); return nullptr; }
    }
    return &i->second;
}

float rd_float(const u8* p) { float v; memcpy(&v, p, 4); return v; }

// ---- matrices ----
float z_scale() {
    const u32 f = d.ds ? r32(d.ds + 12) >> 8 & 0xFF : 0x2E;
    return f == 0x2C || f == 0x30 ? 65535.0f : f == 0x2D || f == 0x31 ? 511.9375f : f == 0x2B || f == 0x2F ? 1.0e30f : 16777215.0f;
}
// Clip space to the viewport's pixels, its centre at half its size (the viewport's corner is added later).
Mat4 viewport_matrix() {
    const float zs = z_scale();
    return {{d.vp.w * 0.5f, 0, 0, 0, 0, d.vp.h * -0.5f, 0, 0, 0, 0, (d.vp.zmax - d.vp.zmin) * zs, 0, d.vp.w * 0.5f, d.vp.h * 0.5f, d.vp.zmin * zs, 1}};
}
// Pixels to Vulkan's clip space, for the whole render target.
Mat4 screen_to_clip(float ox, float oy) {
    const float w = current_target.color.width ? current_target.color.width : 640, h = current_target.color.height ? current_target.color.height : 480;
    return {{2 / w, 0, 0, 0, 0, 2 / h, 0, 0, 0, 0, 1 / z_scale(), 0, ox * 2 / w - 1, oy * 2 / h - 1, 0, 1}};
}
// Direct3D 8 puts pixel centres on whole numbers, Vulkan between them. On a finer picture the half pixel would be a
// visible strip at the top and left that nothing covers.
float pixel_centre() { return settings.render_scale > 1 ? 0.0f : 0.5f; }

// ---- vertex layouts ----
Layout decode_fvf(u32 fvf) {
    Layout l;
    u32 at = 0;
    auto add = [&](int slot, u32 type, u32 size, u32 bytes) { l.a[slot].type = type; l.a[slot].size = size; l.a[slot].offset = at; at += bytes; };
    const u32 pos = fvf & 0xE;
    if (pos == 4) add(0, 2, 4, 16);
    else if (pos) {
        add(0, 2, 3, 12);
        if (pos >= 6) { const u32 n = (pos - 6) / 2 + 1; add(1, 2, n, n * 4); }
    }
    if (fvf & 0x10) add(2, 2, 3, 12);
    if (fvf & 0x40) add(3, 0, 4, 4);
    if (fvf & 0x80) add(4, 0, 4, 4);
    static constexpr u32 sizes[4] = {2, 3, 4, 1};
    for (u32 i = 0; i < (fvf >> 8 & 15) && i < 4; i++) { const u32 n = sizes[fvf >> (16 + i * 2) & 3]; add(int(9 + i), 2, n, n * 4); }
    return l;
}
// A vertex shader object, as the library's own CreateVertexShader lays it out.
Layout decode_shader(u32 handle) {
    if (!(handle & 1)) return decode_fvf(handle);
    Layout l;
    const u32 o = handle - 1;
    l.program = r32(o + 4) & 0x10;
    for (int i = 0; i < 16; i++) {
        const u32 s = o + 0x14 + 16 * i, f = r32(s + 8);
        l.a[i] = {r32(s), r32(s + 4), f & 15, f >> 4 & 15};
    }
    return l;
}
u32 attr_bytes(const Layout::Attr& a) {
    switch (a.type) { case 0: case 4: return 4; case 1: case 5: return a.size * 2; case 6: return 4; default: return (a.size == 7 ? 3 : a.size) * 4; }
}

// ---- textures ----
u8 address_mode(u32 m) { return m >= 1 && m <= 5 ? u8(m == 5 ? 3 : m) : 1; }

// What a texture is called in a texture pack: the same wherever in memory it is.
u64 content_name(const TextureInfo& t, u64 bytes, u64 palette) {
    const u64 parts[4] = {bytes, palette, t.color, u64(t.width) << 32 | t.height};
    return XXH3_64bits(parts, sizeof parts);
}
void use_replacements() {
    auto ready = pack_ready();
    if (ready.empty()) return;
    std::unordered_map<u32, u64> now;
    for (auto& [k, e] : textures) now[e.id] = e.content;
    for (auto& r : ready) if (auto i = now.find(r.id); i != now.end() && i->second == r.hash) frame->uploads.push_back(std::move(r.upload));
}
bool bind_texture(int s, TextureRef* out, float* scale) {
    scale[0] = scale[1] = scale[2] = scale[3] = 1;
    const u32 res = d.texture_res[s];
    if (!res) return false;
    u32 data = r32(res + 4), format = r32(res + 12);
    const u32 size = r32(res + 16);
    if (d.is_switched[s]) { data = d.switched[s][0]; format = d.switched[s][1]; }
    TextureInfo t;
    if (!texture_info(data, format, size, &t)) { once("a texture in an unknown format"); return false; }
    if (t.linear) { scale[0] = 1.0f / float(t.width); scale[1] = 1.0f / float(t.height); }
    out->dims = t.dims;
    SamplerKey& k = out->sampler;
    k = {};
    const u32 mag = ts(s, tMagFilter), min = ts(s, tMinFilter), mip = ts(s, tMipFilter);
    k.u = address_mode(ts(s, tAddressU)); k.v = address_mode(ts(s, tAddressV)); k.w = address_mode(ts(s, tAddressW));
    k.mag = mag >= 2; k.min = min >= 2; k.mip = u8(t.levels > 1 ? mip : 0);
    k.aniso = u8(min == 3 || mag == 3 ? std::max(1u, std::min(ts(s, tMaxAniso), 16u)) : 1);
    k.max_mip = u8(std::min(ts(s, tMaxMip), 15u));
    k.bias = s16(std::clamp(rd<float>(d.stage + s * 0x80 + 4 * tMipBias), -16.0f, 15.99f) * 256);
    const u32 border = ts(s, tBorderColor);
    k.border = border >> 24 < 0x80 ? 0 : (border & 0xFF) > 0x80 ? 2 : 1;
    const u32 at = physical(data);
    if (t.dims == 2)
        if (const Target* g = target_at(at); g && g->desc.width == t.width && g->desc.height == t.height) {
            out->kind = TextureRef::Target;
            out->id = at;
            return true;
        }
    const u32* pal = nullptr;
    u64 pal_hash = 0;
    if (t.color == 0x0B) {
        if (!d.palette[s]) return false;
        const u32 count = 256u >> (r32(d.palette[s]) >> 30);
        pal = reinterpret_cast<const u32*>(phys(r32(d.palette[s] + 4)));
        pal_hash = XXH3_64bits(pal, count * 4);
        static u32 full[4][256];
        memset(full[s], 0, sizeof full[s]);
        memcpy(full[s], pal, count * 4);
        pal = full[s];
    }
    if (at + t.bytes > kRam) { once("a texture that ends beyond memory"); return false; }
    const u64 key = XXH3_64bits_withSeed(&t.size, 4, u64(at) << 32 | (format & 0xFFFFFFF7u)) ^ pal_hash;
    CachedTexture& e = textures[key];
    const bool fresh = !e.id;
    // Memory is compared with what was uploaded: every frame while it changes, more rarely once it has settled.
    if (fresh || (e.checked + e.wait < d.frames && e.checked != d.frames)) {
        const u64 h = XXH3_64bits(phys(at), t.bytes);
        if (fresh || h != e.hash) {
            Upload u;
            texture_decode(t, phys(at), pal, &u);
            if (!e.id) e.id = next_texture++;
            u.id = e.id;
            if (fresh || t.levels > 1) pack_texture(e.id, content_name(t, h, pal_hash), u);  // not what changes all the time, like a film
            frame->uploads.push_back(std::move(u));
            e.hash = h;
            e.content = content_name(t, h, pal_hash);
            e.wait = 0;
        } else e.wait = std::min(e.wait * 2 + 1, 15u);
        e.checked = d.frames;
    }
    e.used = d.frames;
    out->kind = TextureRef::Texture;
    out->id = e.id;
    return true;
}
void forget_old_textures() {
    if (d.frames % 64) return;
    for (auto i = textures.begin(); i != textures.end();) {
        if (i->second.used + 600 < d.frames) {
            Upload u;
            u.id = i->second.id;
            frame->uploads.push_back(std::move(u));
            i = textures.erase(i);
        } else ++i;
    }
}

// ---- draws ----
void use_targets() {
    if (!target_dirty) return;
    target_dirty = false;
    current_target = {describe(d.rt), describe(d.ds)};
    frame->commands.push_back({Command::Target, u32(frame->targets.size())});
    frame->targets.push_back(current_target);
}

template <class T> u32 intern(std::vector<T>& list, const T& v) {
    if (list.empty() || memcmp(&list.back(), &v, sizeof v)) list.push_back(v);
    return u32(list.size() - 1);
}

float unpack(u32 v, int shift, int bits) { return float(s32(v << (32 - bits - shift)) >> (32 - bits)) / float((1 << (bits - 1)) - 1); }

struct Source { const u8* base; u32 stride; u32 key; };  // key: guest address, 0 when the data is not in a buffer

// Copies the vertices a draw uses and describes them to the pipeline.
bool copy_vertices(const Layout& l, const Source* src, u32 first, u32 last, Draw* dr, PipelineKey* k) {
    u8 slot_of[16]; u32 used = 0;
    u32 stream_of[4] = {};
    memset(slot_of, 0xFF, sizeof slot_of);
    u32 sizes = 0, force_w = 0, converted_bytes = 0;
    struct Conv { int attr; u32 at, comps; } conv[16]; int convs = 0;
    for (int i = 0; i < 16; i++) {
        const Layout::Attr& a = l.a[i];
        if (!a.size || a.stream >= 16 || !src[a.stream].base) continue;
        VertexFormat f = VertexFormat::None;
        u32 comps = a.size == 7 ? 3 : a.size;
        switch (a.type) {
        case 0: f = VertexFormat::Color; break;
        case 4: f = VertexFormat::Ubyte4; break;
        case 2: f = VertexFormat(u8(VertexFormat::Float1) + comps - 1); break;
        case 1: f = comps == 1 ? VertexFormat::Short1N : comps == 2 ? VertexFormat::Short2N : VertexFormat::Short4N; break;
        case 5: f = comps == 1 ? VertexFormat::Short1 : comps == 2 ? VertexFormat::Short2 : VertexFormat::Short4; break;
        case 6: comps = 3; break;
        default: once("a vertex attribute in an unknown format"); continue;
        }
        if ((a.type == 1 || a.type == 5) && comps == 3) force_w |= 1u << i;
        if (i >= 9 && i <= 12) sizes |= comps << (i - 9) * 4;
        if (f == VertexFormat::None || !vertex_format_supported(f)) {
            conv[convs++] = {i, converted_bytes, comps};
            converted_bytes += comps * 4;
            force_w &= ~(1u << i);
            continue;
        }
        if (slot_of[a.stream] == 0xFF) {
            if (used == 3) { once("more vertex streams than supported"); continue; }
            stream_of[used] = a.stream;
            slot_of[a.stream] = u8(used++);
        }
        k->attr[i] = {f, slot_of[a.stream], u16(a.offset)};
    }
    k->vs[8] = sizes;
    k->vs[9] = force_w;
    const u32 count = last - first + 1;
    for (u32 s = 0; s < used; s++) {
        const Source& v = src[stream_of[s]];
        k->stride[s] = u16(v.stride);
        auto c = v.key ? copied.find(v.key) : copied.end();
        if (c != copied.end() && c->second.stride == v.stride && c->second.first <= first && c->second.last >= last) {
            dr->stream[s] = c->second.ref;
            dr->stream[s].offset += (first - c->second.first) * v.stride;
            continue;
        }
        const u32 bytes = v.stride ? count * v.stride : 64;
        void* to = frame_alloc(frame, bytes + 16, 16, &dr->stream[s]);
        memcpy(to, v.base + size_t(first) * v.stride, bytes);
        if (v.key) copied[v.key] = {v.stride, first, last, dr->stream[s]};
    }
    if (convs) {
        converted_bytes = std::max(converted_bytes, 16u);  // so that the general pipelines can read four floats
        k->stride[3] = u16(converted_bytes);
        float* to = static_cast<float*>(frame_alloc(frame, count * converted_bytes + 16, 16, &dr->stream[3]));
        for (int n = 0; n < convs; n++) {
            const Layout::Attr& a = l.a[conv[n].attr];
            const Source& v = src[a.stream];
            k->attr[conv[n].attr] = {VertexFormat(u8(VertexFormat::Float1) + conv[n].comps - 1), 3, u16(conv[n].at)};
            for (u32 i = 0; i < count; i++) {
                const u8* p = v.base + size_t(first + i) * v.stride + a.offset;
                float* o = to + (i * converted_bytes + conv[n].at) / 4;
                if (a.type == 6) { u32 w; memcpy(&w, p, 4); o[0] = unpack(w, 0, 11); o[1] = unpack(w, 11, 11); o[2] = unpack(w, 22, 10); }
                else for (u32 x = 0; x < conv[n].comps; x++) { s16 w; memcpy(&w, p + x * 2, 2); o[x] = a.type == 5 ? float(w) : std::max(float(w) / 32767.0f, -1.0f); }
            }
        }
    }
    frame->vertices += count;
    return true;
}

// Turns Direct3D's primitive types into lists and strips. Returns the topology: 0 points, 1 lines, 3 triangles, 4 strip.
template <class At> int make_indices(u32 prim, u32 n, At at, std::vector<u32>* out) {
    out->clear();
    auto tri = [&](u32 a, u32 b, u32 c) { out->push_back(at(a)); out->push_back(at(b)); out->push_back(at(c)); };
    switch (prim) {
    case 1: for (u32 i = 0; i < n; i++) out->push_back(at(i)); return 0;
    case 2: for (u32 i = 0; i < (n & ~1u); i++) out->push_back(at(i)); return 1;
    case 3: case 4: for (u32 i = 0; i + 1 < n; i++) { out->push_back(at(i)); out->push_back(at(i + 1)); }
        if (prim == 3 && n > 2) { out->push_back(at(n - 1)); out->push_back(at(0)); }
        return 1;
    case 5: for (u32 i = 0; i < n - n % 3; i++) out->push_back(at(i)); return 3;
    case 6: for (u32 i = 0; i < n; i++) out->push_back(at(i)); if (n < 3) out->clear(); return 4;
    case 7: case 10: for (u32 i = 1; i + 1 < n; i++) tri(0, i, i + 1); return 3;
    case 8: for (u32 i = 0; i + 3 < n; i += 4) { tri(i, i + 1, i + 2); tri(i, i + 2, i + 3); } return 3;
    case 9: for (u32 i = 0; i + 3 < n; i += 2) { tri(i, i + 1, i + 3); tri(i, i + 3, i + 2); } return 3;
    }
    return -1;
}

void light_state(LightBlock* b) {
    memset(b, 0, sizeof *b);
    memcpy(b->m_diffuse, d.material.diffuse, 16); memcpy(b->m_ambient, d.material.ambient, 16);
    memcpy(b->m_specular, d.material.specular, 16); memcpy(b->m_emissive, d.material.emissive, 16);
    color4(b->ambient, rs(dAmbient));
    b->params[0] = d.material.power;
    int n = 0;
    for (u32 i : d.lights_on) {
        if (n == 8 || i >= d.lights.size()) break;
        const Light& s = d.lights[i];
        LightBlock::Light& o = b->light[n++];
        memcpy(o.diffuse, s.diffuse, 16); memcpy(o.specular, s.specular, 16); memcpy(o.ambient, s.ambient, 16);
        const float* v = d.view.m;
        float len = 0;
        for (int j = 0; j < 3; j++) {
            o.position[j] = s.position[0] * v[j] + s.position[1] * v[4 + j] + s.position[2] * v[8 + j] + v[12 + j];
            o.direction[j] = s.direction[0] * v[j] + s.direction[1] * v[4 + j] + s.direction[2] * v[8 + j];
            len += o.direction[j] * o.direction[j];
        }
        len = len > 0 ? 1 / std::sqrt(len) : 0;
        for (int j = 0; j < 3; j++) o.direction[j] *= len;
        o.atten[0] = s.range; o.atten[1] = s.a0; o.atten[2] = s.a1; o.atten[3] = s.a2;
        o.spot[0] = s.falloff; o.spot[1] = std::cos(s.theta / 2); o.spot[2] = std::cos(s.phi / 2); o.spot[3] = float(s.type);
    }
    b->params[1] = float(n);
}

u32 stage_word(int s, Stage op, bool alpha) {
    auto arg = [&](Stage i) { const u32 a = ts(s, i); return (a & 15) | (a & 0x30); };
    const u32 o = ts(s, op) & 31;
    u32 w = o | arg(alpha ? tAlphaArg0 : tColorArg0) << 5 | arg(alpha ? tAlphaArg1 : tColorArg1) << 11 | arg(alpha ? tAlphaArg2 : tColorArg2) << 17;
    if (!alpha && ts(s, tResultArg) == 5) w |= 1u << 23;
    return w;
}

extern FILE* dump;
void dump_draw(const Draw& dr, const PipelineKey& k, const Layout& l, const Source* src, const std::vector<u32>& indices, const TransformBlock& x, const PixelBlock& p);

bool backdrop;  // the last draw that was placed is a picture behind everything, made for 4:3
// How a draw sits on a picture that is wider than the console's.
int place_of(const Layout& l, const Source* src, u32 first, u32 last) {
    backdrop = false;
    const TargetDesc& t = current_target.color;
    const TargetDesc back = describe(d.back[0]);
    if (t.width != back.width || t.height != back.height) return kPlaceStretch;  // not the screen: left alone
    if (hud_place >= 0) return hud_place;
    const Layout::Attr& a = l.a[0];
    if (a.size != 4 || a.type != 2) return kPlaceCentre;
    // Drawn in pixels. A colour or an earlier picture over the whole width covers the wider screen too.
    float low = 1e9f, high = -1e9f, top = 1e9f, bottom = -1e9f;
    for (u32 i = first; i <= last; i++) {
        const u8* at = src[a.stream].base + size_t(i) * src[a.stream].stride + a.offset;
        const float x = rd_float(at), y = rd_float(at + 4);
        low = std::min(low, x); high = std::max(high, x);
        top = std::min(top, y); bottom = std::max(bottom, y);
    }
    if (hud_place_box) if (const int p = hud_place_box(low, top, high, bottom); p >= 0) return p;
    const u32 tex = d.texture_res[0];
    // The game cleared the screen before, in a colour that the picture hid on the console.
    backdrop = tex && !simple(sBlend) && low < 1 && top < 1 && bottom > float(t.height) - 1 && high > float(t.width) / 2;
    if (low > 1 || high < float(t.width) - 1) return kPlaceCentre;
    if (!tex || (!d.ps && (ts(0, tColorOp) & 31) <= 1) || target_at(physical(r32(tex + 4)))) { backdrop = false; return kPlaceStretch; }
    return kPlaceCentre;
}

// A flat picture that the game shows texel by texel, on a finer screen: says which texels the console showed, and
// shifts the copied texture coordinates so that each lies in the middle of what was its pixel. The console took the
// texel under each pixel's corner, which for pictures stored upside down is one further than the edges say.
bool smooth_art(const Layout& l, const Source* src, const std::vector<u32>& indices, u32 first, Draw* dr, const PipelineKey& k, PixelBlock* p) {
    TextureRef& t = dr->texture[0];
    const float scale = settings.render_scale;
    if (scale <= 1 || !settings.smooth_art || t.kind != TextureRef::Texture || t.dims != 2 || t.sampler.mag || t.sampler.mip) return false;
    if ((k.ps[1] & 31) != 1 || indices.size() < 4 || indices.size() > 6 || (k.vs[6] & 0xFF) || k.vs[9] >> 9 & 1) return false;
    const Layout::Attr &pos = l.a[0], &tex = l.a[9];
    const auto& uv = k.attr[9];
    if (tex.type != 2 || tex.size < 2 || tex.size > 3 || uv.format < VertexFormat::Float2 || uv.format > VertexFormat::Float4) return false;
    TextureInfo info;
    const u32 res = d.texture_res[0];
    if (!texture_info(d.is_switched[0] ? d.switched[0][0] : r32(res + 4), d.is_switched[0] ? d.switched[0][1] : r32(res + 12), r32(res + 16), &info)) return false;
    const float size[2] = {float(info.width), float(info.height)};
    // Four corners of a rectangle, the texture not turned
    struct Corner { u32 index; float at[2], uv[2]; } c[4];
    u32 n = 0;
    float w = 0, low[2] = {1e9f, 1e9f}, high[2] = {-1e9f, -1e9f};
    for (u32 i : indices) {
        if (std::any_of(c, c + n, [&](auto& o) { return o.index == i; })) continue;
        if (n == 4) return false;
        const u8 *a = src[pos.stream].base + size_t(i) * src[pos.stream].stride + pos.offset, *b = src[tex.stream].base + size_t(i) * src[tex.stream].stride + tex.offset;
        const float rhw = rd_float(a + 12);
        if (n && rhw != w) return false;
        w = rhw;
        c[n] = {i, {rd_float(a), rd_float(a + 4)}, {rd_float(b) * p->scale[0][0] * size[0], rd_float(b + 4) * p->scale[0][1] * size[1]}};
        for (int j = 0; j < 2; j++) { low[j] = std::min(low[j], c[n].at[j]); high[j] = std::max(high[j], c[n].at[j]); }
        n++;
    }
    if (n != 4) return false;
    float start[2], step[2], larger = 1e9f;
    for (int j = 0; j < 2; j++) {
        float t0 = 0, t1 = 0;
        int seen = 0;
        for (auto& v : c) {
            const bool is_low = v.at[j] == low[j];
            if (!is_low && v.at[j] != high[j]) return false;
            float& to = is_low ? t0 : t1;
            if (seen & (is_low ? 1 : 2)) { if (std::abs(to - v.uv[j]) > 0.01f) return false; }
            to = v.uv[j];
            seen |= is_low ? 1 : 2;
        }
        if (seen != 3) return false;
        const float per_pixel = (t1 - t0) / (high[j] - low[j]);
        if (std::abs(per_pixel) < 1e-4f || std::abs(per_pixel) > 1.5f) return false;
        // The texels under the first and the last of the console's pixels
        const float a = std::ceil(low[j]), b = std::max(a, std::ceil(high[j]) - 1);
        auto texel = [&](float x) { return std::clamp(std::floor(t0 + (x - low[j]) * per_pixel + 0.01f), 0.0f, size[j] - 1); };
        const float ta = texel(a), tb = texel(b);
        p->art[j] = std::min(ta, tb); p->art[2 + j] = std::max(ta, tb);
        // Texel by texel they line up exactly; drawn larger or smaller only the direction counts.
        step[j] = std::abs(std::abs(per_pixel) - 1) < 0.02f ? per_pixel : (per_pixel < 0 ? -1.0f : 1.0f) * (std::abs(tb - ta) + 1) / (high[j] - low[j]);
        start[j] = std::abs(std::abs(per_pixel) - 1) < 0.02f ? ta + 0.5f + (low[j] - a - 0.5f) * per_pixel : per_pixel < 0 ? ta + 1 : ta;
        larger = std::min(larger, scale / std::abs(per_pixel));
    }
    BufferRef& r = dr->stream[uv.stream];
    if (src[tex.stream].key) {  // other draws may use the same copy
        const u32 bytes = 4 * k.stride[uv.stream], from = std::min({c[0].index, c[1].index, c[2].index, c[3].index}) - first;
        if (std::max({c[0].index, c[1].index, c[2].index, c[3].index}) - first - from > 3) return false;
        BufferRef own;
        void* copy = frame_alloc(frame, (from + 4) * k.stride[uv.stream] + 16, 16, &own);
        memcpy(static_cast<u8*>(copy) + size_t(from) * k.stride[uv.stream], frame->chunks[r.chunk].map + r.offset + size_t(from) * k.stride[uv.stream], bytes);
        r = own;
    }
    for (auto& v : c) {
        u8* to = frame->chunks[r.chunk].map + r.offset + size_t(v.index - first) * k.stride[uv.stream] + uv.offset;
        for (int j = 0; j < 2; j++) {
            const float q = (start[j] + (v.at[j] - low[j]) * step[j]) / size[j] / p->scale[0][j];
            memcpy(to + 4 * j, &q, 4);
        }
    }
    p->art_size[0] = size[0]; p->art_size[1] = size[1];
    p->art_size[2] = std::clamp(0.6f * larger, 1.4f, 6.0f);
    t.sampler.mag = t.sampler.min = 1;
    return true;
}

void draw(u32 prim, const Layout& l, const Source* src, const std::vector<u32>& indices, int topology, u64 identity) {
    if (indices.empty() || topology < 0 || !d.rt) return;
    if (l.program) { once("a vertex program is used: not translated yet, its draws are missing"); return; }
    use_targets();
    if (!current_target.color.addr) return;
    Draw dr{};
    PipelineKey k{};
    u32 first = ~0u, last = 0;
    for (u32 i : indices) { first = std::min(first, i); last = std::max(last, i); }
    if (last - first > 0x100000) { once("a draw with nonsense indices"); return; }
    if (!copy_vertices(l, src, first, last, &dr, &k)) return;

    const bool wide = last - first > 0xFFFE;
    dr.count = u32(indices.size());
    if (wide) {
        u32* to = static_cast<u32*>(frame_alloc(frame, dr.count * 4, 4, &dr.index));
        for (u32 i : indices) *to++ = i - first;
    } else {
        u16* to = static_cast<u16*>(frame_alloc(frame, dr.count * 2, 4, &dr.index));
        for (u32 i : indices) *to++ = u16(i - first);
    }
    k.topology = u8(topology | (wide ? 0x80 : 0));

    // vertices
    const bool screen = l.a[0].size == 4 && l.a[0].type == 2 && !l.program;
    const bool lighting = !screen && rs(dLighting), fog = rs(dFogEnable);
    const u32 blend = screen ? 0 : rx(xVertexBlend) & 7;
    k.vs[0] = screen;
    k.vs[1] = blend;
    k.vs[2] = lighting;
    k.vs[3] = (rs(dSpecularEnable) ? 1 : 0) | (rs(dLocalViewer) ? 2 : 0) | (rs(dColorVertex) ? 4 : 0) | (rx(xNormalize) ? 8 : 0) | (rs(dRangeFog) ? 16 : 0) | (fog && !rs(dFogTableMode) ? 32 : 0);
    auto source_of = [&](Deferred i) { const u32 v = rs(i) & 3; return v == 1 && !l.a[3].size ? 0u : v == 2 && !l.a[4].size ? 0u : v; };
    k.vs[4] = lighting ? source_of(dDiffuseSource) | source_of(dSpecularSource) << 2 | source_of(dAmbientSource) << 4 | source_of(dEmissiveSource) << 6 : 0;
    k.vs[5] = fog ? rs(dFogTableMode) & 3 : 0;

    TransformBlock x{};
    const float centre = pixel_centre();
    if (!screen) {
        Mat4 to_screen;
        if (d.direct) {
            for (int i = 0; i < 4; i++) x.modelview[i] = d.mv[i];
            to_screen = d.composite;
        } else {
            for (int i = 0; i < 4; i++) x.modelview[i] = d.world[i] * d.view;
            const Mat4 pv = d.projection * viewport_matrix();
            to_screen = blend ? pv : x.modelview[0] * pv;
        }
        x.clip = to_screen * screen_to_clip(float(d.vp.x) + centre + d.off_x, float(d.vp.y) + centre + d.off_y);
    }
    const float tw = current_target.color.width, th = current_target.color.height;
    x.screen[0] = 2 / tw; x.screen[1] = 2 / th;
    x.screen[2] = 2 * (centre + d.off_x) / tw - 1; x.screen[3] = 2 * (centre + d.off_y) / th - 1;
    x.view[0] = 1; x.view[1] = float(place_of(l, src, first, last)); x.view[2] = 1; x.view[3] = std::max(1.0f, rsf(dPointSize));

    // pixels
    PixelBlock p{};
    u32 modes = 0;
    bool on = true;
    u32 ps_modes = 0;
    const u32 def = d.ps ? r32(d.ps + 8) : 0;
    if (def) ps_modes = r32(def + 0xD8);
    for (int s = 0; s < 4; s++) {
        const u32 op = ts(s, tColorOp);
        if (!def && op <= 1) on = false;
        if (!def && !on) break;
        const u32 want = ps_modes >> (s * 5) & 31;
        if (def && !want) continue;
        const bool have = bind_texture(s, &dr.texture[s], p.scale[s]);
        u32 mode = def ? want : have ? (dr.texture[s].dims == 3 ? 2 : dr.texture[s].dims == 6 ? 3 : 1) : 0;
        if (def && !have && want != 4 && want != 5 && want != 17) mode = 0;
        // A pixel shader's "2D" projects whatever is bound.
        if (def && have && want <= 3) mode = dr.texture[s].dims == 3 ? 2 : dr.texture[s].dims == 6 ? 3 : 1;
        modes |= mode << (s * 5);
        const u32 index = ts(s, tTexCoordIndex), xf = ts(s, tTransformFlags);
        k.vs[6] |= ((index & 3) | std::min(index >> 16, 5u) << 4) << (s * 8);
        if (!screen) k.vs[7] |= ((xf & 7) | (xf & 0x100 ? 8 : 0)) << (s * 8);
        x.texture[s] = d.texture[s];
        if (ts(s, tAlphaKill)) k.ps[4] |= 1u << s;
        const int bs = def ? s : s - 1;
        if (bs >= 0) {
            memcpy(p.bump[s], ptr(d.stage + bs * 0x80 + 4 * tBump00), 16);
            std::swap(p.bump[s][2], p.bump[s][3]);  // stored 00 01 11 10
            memcpy(p.luminance[s], ptr(d.stage + bs * 0x80 + 4 * tBumpScale), 8);
        }
    }
    k.ps[1] = modes;
    if (simple(sAlphaTest)) { k.ps[2] = simple(sAlphaFunc) - 0x1FF; p.misc[0] = float(simple(sAlphaRef) & 255); if (k.ps[2] > 8) k.ps[2] = 0; }
    k.ps[3] = (fog ? 1 : 0) | (rs(dSpecularEnable) ? 2 : 0) | ((simple(sShadeMode) & 0xFFF) == 0xD00 ? 4 : 0);
    if (def) {
        k.ps[0] = 1;
        k.ps[3] &= ~3u;
        for (int i = 0; i < 8; i++) {
            k.ps[13 + i] = r32(def + 0x88 + 4 * i);  // RGB inputs
            k.ps[21 + i] = r32(def + 0xB4 + 4 * i);  // RGB outputs
            k.ps[29 + i] = r32(def + 4 * i);         // alpha inputs
            k.ps[37 + i] = r32(def + 0x68 + 4 * i);  // alpha outputs
            color4(p.c0[i], d.ps_c0[i]);
            color4(p.c1[i], d.ps_c1[i]);
        }
        k.ps[45] = r32(def + 0x20); k.ps[46] = r32(def + 0x24);
        k.ps[47] = r32(def + 0xD4); k.ps[48] = r32(def + 0xA8); k.ps[49] = r32(def + 0xDC); k.ps[50] = r32(def + 0xE0);
        color4(p.final0, d.ps_final[0]); color4(p.final1, d.ps_final[1]);
        for (int i = int(k.ps[47] & 15); i < 8; i++) k.ps[13 + i] = k.ps[21 + i] = k.ps[29 + i] = k.ps[37 + i] = 0;
    } else {
        on = true;
        for (int s = 0; s < 4; s++) {
            if ((ts(s, tColorOp) & 31) <= 1) on = false;
            k.ps[5 + s] = on ? stage_word(s, tColorOp, false) : 1;
            k.ps[9 + s] = on ? stage_word(s, tAlphaOp, true) : 1;
        }
        color4(p.factor, rx(xTextureFactor));
    }
    color4(p.fog_color, rx(xFogColor));
    if (screen && smooth_art(l, src, indices, first, &dr, k, &p)) k.ps[3] |= kSmoothArt;

    // the output
    k.color_format = current_target.color.format;
    k.has_depth = current_target.depth.addr != 0;
    k.wireframe = rx(xFillMode) == 0x1B01;
    const u32 mask = simple(sColorMask);
    k.color_mask = u8((mask & 0x10000 ? 1 : 0) | (mask & 0x100 ? 2 : 0) | (mask & 1 ? 4 : 0) | (mask & 0x1000000 ? 8 : 0));
    if (simple(sBlend)) { k.blend = 1; k.blend_src = u16(simple(sSrcBlend)); k.blend_dst = u16(simple(sDstBlend)); k.blend_op = u16(simple(sBlendOp)); }
    dr.blend_color = simple(sBlendColor);
    const bool z = rx(xZEnable) && k.has_depth;
    if (rx(xZEnable) == 2) once("depth comes from w");
    DepthStencil& ds = dr.ds;
    ds.test = z; ds.write = z && simple(sZWrite); ds.func = u8(simple(sZFunc) & 7);
    ds.stencil = rx(xStencilEnable) && k.has_depth;
    ds.sfunc = u8(simple(sStencilFunc) & 7); ds.sref = u8(simple(sStencilRef)); ds.smask = u8(simple(sStencilMask)); ds.swmask = u8(simple(sStencilWriteMask));
    auto sop = [](u32 v) -> u8 { return v == 0 ? 1 : v == 0x1E00 ? 0 : v == 0x1E01 ? 2 : v == 0x1E02 ? 3 : v == 0x1E03 ? 4 : v == 0x150A ? 5 : v == 0x8507 ? 6 : 7; };  // VkStencilOp
    ds.sfail = sop(rx(xStencilFail)); ds.szfail = sop(simple(sStencilZFail)); ds.spass = sop(simple(sStencilPass));
    ds.cull = u8(rx(xCullMode) == 0x900 ? 1 : rx(xCullMode) == 0x901 ? 2 : 0);
    if (simple(topology >= 3 ? sOffsetFill : topology == 0 ? sOffsetPoint : sOffsetLine)) {
        float v;
        const u32 a = simple(sOffsetScale), b = simple(sOffsetBias);
        memcpy(&v, &a, 4); dr.slope = v;
        memcpy(&v, &b, 4); dr.bias = v;
    }
    s32 r[4] = {s32(d.vp.x), s32(d.vp.y), s32(d.vp.w), s32(d.vp.h)};
    if (d.scissored && !d.scissor_exclusive) {
        const s32 x1 = std::min(r[0] + r[2], d.scissor[2]), y1 = std::min(r[1] + r[3], d.scissor[3]);
        r[0] = std::max(r[0], d.scissor[0]); r[1] = std::max(r[1], d.scissor[1]);
        r[2] = std::max(0, x1 - r[0]); r[3] = std::max(0, y1 - r[1]);
    }
    memcpy(dr.scissor, r, sizeof r);

    LightBlock lb;
    if (lighting) light_state(&lb); else memset(&lb, 0, sizeof lb);
    lb.fog[0] = rsf(dFogStart); lb.fog[1] = rsf(dFogEnd); lb.fog[2] = rsf(dFogDensity);
    dr.transform = intern(frame->transforms, x);
    dr.light = intern(frame->lights, lb);
    dr.pixel = intern(frame->pixels, p);
    const u64 h = XXH3_64bits(&k, sizeof k);
    auto [it, added] = pipeline_index.try_emplace(h, u32(frame->pipelines.size()));
    if (added) { frame->pipelines.push_back(k); pipeline_wanted(k); }
    dr.pipeline = it->second;
    dr.identity = identity;
    if (backdrop) {
        frame->commands.push_back({Command::Clear, u32(frame->clears.size())});
        frame->clears.push_back({kClearSides, 0, 0, 0, {}});
        backdrop = false;
    }
    frame->commands.push_back({Command::Draw, u32(frame->draws.size())});
    frame->draws.push_back(dr);
    if (dump) dump_draw(dr, k, l, src, indices, x, p);
    target_written(current_target.color);
    if (ds.write) target_written(current_target.depth);
    (void)prim;
}

// ---- the draw list as text ----
std::mutex dump_lock;
std::string dump_wanted;
FILE* dump = nullptr;

void dump_draw(const Draw& dr, const PipelineKey& k, const Layout& l, const Source* src, const std::vector<u32>& indices, const TransformBlock& x, const PixelBlock& p) {
    std::fprintf(dump, "draw %zu: %zu indices, topology %d, target %X, identity %llX\n", frame->draws.size() - 1, indices.size(), k.topology & 15, current_target.color.addr, (unsigned long long)dr.identity);
    std::fprintf(dump, "  called from%s\n", callers(nullptr, 12).c_str());
    std::fprintf(dump, "  %s blend %d lighting %d flags %X sources %X texgen %X transforms %X sizes %X; fog %d\n", k.vs[0] ? "screen" : "world", k.vs[1], k.vs[2], k.vs[3], k.vs[4], k.vs[6], k.vs[7], k.vs[8], k.vs[5]);
    if (k.ps[0]) {
        std::fprintf(dump, "  pixel shader, %u combiners, modes %X, inputs %X, final %08X %08X\n", k.ps[47] & 15, k.ps[1], k.ps[50], k.ps[45], k.ps[46]);
        for (u32 i = 0; i < (k.ps[47] & 15); i++) std::fprintf(dump, "    rgb %08X -> %05X  alpha %08X -> %05X  c0 %.2f %.2f %.2f %.2f  c1 %.2f %.2f %.2f %.2f\n", k.ps[13 + i], k.ps[21 + i], k.ps[29 + i], k.ps[37 + i], p.c0[i][0], p.c0[i][1], p.c0[i][2], p.c0[i][3], p.c1[i][0], p.c1[i][1], p.c1[i][2], p.c1[i][3]);
    } else {
        for (int s = 0; s < 4 && (k.ps[5 + s] & 31) > 1; s++) {
            const u32 a = k.ps[5 + s], b = k.ps[9 + s];
            std::fprintf(dump, "  stage %d: color op %u (%u %u %u), alpha op %u (%u %u %u)\n", s, a & 31, a >> 5 & 63, a >> 11 & 63, a >> 17 & 63, b & 31, b >> 5 & 63, b >> 11 & 63, b >> 17 & 63);
        }
        std::fprintf(dump, "  factor %.2f %.2f %.2f %.2f\n", p.factor[0], p.factor[1], p.factor[2], p.factor[3]);
    }
    for (int s = 0; s < 4; s++) if (dr.texture[s].kind) std::fprintf(dump, "  texture %d: %s %X, %d sides, format %X size %X at %X\n", s, dr.texture[s].kind == TextureRef::Target ? "target" : "id", dr.texture[s].id, dr.texture[s].dims, r32(d.texture_res[s] + 12), r32(d.texture_res[s] + 16), r32(d.texture_res[s] + 4));
    for (int s = 0; s < 4; s++) if (dr.texture[s].kind) std::fprintf(dump, "  sampler %d: mag %d min %d mip %d aniso %d, address %d %d\n", s, dr.texture[s].sampler.mag, dr.texture[s].sampler.min, dr.texture[s].sampler.mip, dr.texture[s].sampler.aniso, dr.texture[s].sampler.u, dr.texture[s].sampler.v);
    std::fprintf(dump, "  mix %d (%X %X %X), alpha test %u ref %.0f, colour mask %X, z %d%d func %d, stencil %d, cull %d, scissor %d %d %d %d\n", k.blend, k.blend_src, k.blend_dst, k.blend_op, k.ps[2], p.misc[0], k.color_mask, dr.ds.test, dr.ds.write, dr.ds.func, dr.ds.stencil, dr.ds.cull, dr.scissor[0], dr.scissor[1], dr.scissor[2], dr.scissor[3]);
    if (dr.ds.stencil) std::fprintf(dump, "  stencil func %d ref %u mask %X write %X, fail %d, z fail %d, pass %d\n", dr.ds.sfunc, dr.ds.sref, dr.ds.smask, dr.ds.swmask, dr.ds.sfail, dr.ds.szfail, dr.ds.spass);
    if (l.program) std::fprintf(dump, "  vertex program\n");
    float low[2] = {1e9f, 1e9f}, high[2] = {-1e9f, -1e9f};
    const Layout::Attr& a = l.a[0];
    if (a.type == 2 && a.stream < 16 && src[a.stream].base) {
        for (u32 i : indices) {
            float v[4] = {0, 0, 0, 1};
            memcpy(v, src[a.stream].base + size_t(i) * src[a.stream].stride + a.offset, std::min(a.size, 4u) * 4);
            float s[2] = {v[0], v[1]};
            if (!k.vs[0]) {
                float o[4];
                for (int j = 0; j < 4; j++) o[j] = v[0] * x.clip.m[j] + v[1] * x.clip.m[4 + j] + v[2] * x.clip.m[8 + j] + x.clip.m[12 + j];
                s[0] = (o[0] / o[3] + 1) / 2 * current_target.color.width; s[1] = (o[1] / o[3] + 1) / 2 * current_target.color.height;
            }
            for (int j = 0; j < 2; j++) { low[j] = std::min(low[j], s[j]); high[j] = std::max(high[j], s[j]); }
        }
        std::fprintf(dump, "  from %.1f %.1f to %.1f %.1f\n", low[0], low[1], high[0], high[1]);
        if (const Layout::Attr& t = l.a[9]; t.type == 2 && t.size >= 2 && t.stream < 16 && src[t.stream].base)
            for (size_t n = 0; n < std::min<size_t>(indices.size(), 6); n++) {
                float v[4] = {0, 0, 0, 1}, q[2];
                memcpy(v, src[a.stream].base + size_t(indices[n]) * src[a.stream].stride + a.offset, std::min(a.size, 4u) * 4);
                memcpy(q, src[t.stream].base + size_t(indices[n]) * src[t.stream].stride + t.offset, 8);
                std::fprintf(dump, "  vertex %.3f %.3f %.3f w %.4f, texture %.5f %.5f\n", v[0], v[1], v[2], v[3], q[0], q[1]);
            }
    }
    for (int i : {3, 4}) if (const Layout::Attr& c = l.a[i]; c.size && c.stream < 16 && src[c.stream].base && c.type == 0) {
        u32 v; memcpy(&v, src[c.stream].base + size_t(indices[0]) * src[c.stream].stride + c.offset, 4);
        std::fprintf(dump, "  %s %08X\n", i == 3 ? "diffuse" : "specular", v);
    }
    if (k.vs[2]) std::fprintf(dump, "  material diffuse %.2f %.2f %.2f %.2f ambient %.2f %.2f %.2f emissive %.2f %.2f %.2f, %zu lights, ambient %08X\n", d.material.diffuse[0], d.material.diffuse[1], d.material.diffuse[2], d.material.diffuse[3], d.material.ambient[0], d.material.ambient[1], d.material.ambient[2], d.material.emissive[0], d.material.emissive[1], d.material.emissive[2], d.lights_on.size(), rs(dAmbient));
}

// The vertex buffers in force, as draw() wants them.
Layout bound_vertices(Source* src) {
    const u32 handle = d.input_count ? d.input : d.vs;
    const Layout l = decode_shader(handle ? handle : d.vs);
    for (u32 i = 0; i < 16; i++) {
        const u32* s = d.input_count ? d.inputs[i] : d.streams[i];
        if (d.input_count ? i < d.input_count : s[0] != 0) {
            const u32 at = physical(r32(s[0] + 4) + s[2]);
            src[i] = {phys(at), s[1], at};
        }
    }
    return l;
}
template <class At> void draw_bound(u32 prim, u32 n, At at, u64 identity) {
    static std::vector<u32> list;
    Source src[16] = {};
    const Layout l = bound_vertices(src);
    const int topology = make_indices(prim, n, at, &list);
    draw(prim, l, src, list, topology, identity ^ src[0].key);
}
void draw_memory(u32 prim, u32 n, const u8* data, u32 stride, u64 identity, bool packed) {
    static std::vector<u32> list;
    Source src[16] = {};
    Layout l = decode_shader(d.vs);
    if (packed) {
        u32 at = 0;
        for (auto& a : l.a) if (a.size) { a.stream = 0; a.offset = at; at += attr_bytes(a); }
        stride = at;
    }
    for (auto& s : src) s = {data, stride, 0};
    const int topology = make_indices(prim, n, [](u32 i) { return i; }, &list);
    draw(prim, l, src, list, topology, identity);
}

// ---- the functions ----
#define FN(name) void name(DukeCtx* c)
#define A(i) arg(c, i)

FN(create_device) {
    const u32 pp = A(4), out = A(5);
    const u32 w = r32(pp) ? r32(pp) : 640, h = r32(pp + 4) ? r32(pp + 4) : 480;
    d.at = pool_alloc(0x3000);
    memset(ptr(d.at), 0, 0x3000);
    if (const u32 g = symbol("D3D_g_pDevice")) w32(g, d.at);
    d.scratch_size = 0x40000;
    d.scratch = kContig | pages_alloc(d.scratch_size, 0x1000, 0, kRam - 1, true);
    w32(d.at, d.scratch); w32(d.at + 4, d.scratch);
    const u32 pitch = (w * 4 + 63) & ~63u;
    auto surface = [&](u32 format) {
        const u32 s = pool_alloc(24), bytes = (pitch * h + 0x3FFF) & ~0x3FFFu;
        const u32 mem_at = pages_alloc(bytes, 0x4000, 0, kRam - 1, true);
        memset(phys(mem_at), 0, bytes);
        const u32 words[6] = {0x01050001u + kInternalRef, mem_at, 0, 0x00010029u | format << 8, (w - 1) | (h - 1) << 12 | (pitch / 64 - 1) << 24, 0};
        memcpy(ptr(s), words, sizeof words);
        return s;
    };
    d.back[0] = surface(0x1E);
    d.back[1] = surface(0x1E);
    if (r32(pp + 0x20)) d.depth = surface(0x2E);
    d.rt = d.back[0]; d.ds = d.depth;
    d.vp = {0, 0, w, h, 0, 1};
    log("graphics: %u x %u, Direct3D %d", w, h, d3d_build());

    // The library's defaults.
    auto def = [&](Deferred i, u32 v) { w32(d.deferred + 4 * i, v); };
    auto cpx = [&](Complex i, u32 v) { w32(d.complex + 4 * i, v); };
    for (int i = 0; i < dDeferredCount; i++) def(Deferred(i), 0);
    def(dFogEnd, 0x3F800000); def(dFogDensity, 0x3F800000); def(dLighting, 1); def(dLocalViewer, 1); def(dColorVertex, 1);
    def(dBackSpecularSource, 2); def(dBackDiffuseSource, 1); def(dSpecularSource, 2); def(dDiffuseSource, 1);
    def(dPointSize, 0x3F800000); def(dPointSizeMin, 0x3F800000); def(dPointA, 0x3F800000); def(dPointSizeMax, 0x42800000);
    for (int i = 0; i < xComplexCount; i++) cpx(Complex(i), 0);
    cpx(xFillMode, 0x1B02); cpx(xBackFillMode, 0x1B02); cpx(xZEnable, d.depth ? 1 : 0); cpx(xStencilFail, 0x1E00); cpx(xFrontFace, 0x900); cpx(xCullMode, 0x901);
    cpx(xTextureFactor, ~0u); cpx(xMultiSample, 1); cpx(xMultiSampleMask, ~0u); cpx(xLineWidth, 0x3F800000);
    for (int s = 0; s < 4; s++) {
        auto set = [&](Stage i, u32 v) { w32(d.stage + s * 0x80 + 4 * i, v); };
        for (int i = 0; i < 32; i++) set(Stage(i), 0);
        set(tAddressU, 1); set(tAddressV, 1); set(tAddressW, 1); set(tMagFilter, 1); set(tMinFilter, 1); set(tMaxAniso, 1);
        set(tColorOp, s ? 1 : 4); set(tColorArg0, 1); set(tColorArg1, 2); set(tColorArg2, 1);
        set(tAlphaOp, s ? 1 : 2); set(tAlphaArg0, 1); set(tAlphaArg1, 2); set(tAlphaArg2, 1); set(tResultArg, 1); set(tTexCoordIndex, u32(s));
    }
    auto smp = [&](Simple s, u32 v) { d.simple[s / 4] = v; };
    smp(sAlphaFunc, 0x207); smp(sSrcBlend, 1); smp(sDstBlend, 0); smp(sBlendOp, 0x8006); smp(sZFunc, 0x203); smp(sColorMask, 0x01010101); smp(sZWrite, 1); smp(sStencilWriteMask, ~0u);
    smp(sStencilFunc, 0x207); smp(sStencilMask, ~0u); smp(sStencilZFail, 0x1E00); smp(sStencilPass, 0x1E00); smp(sShadeMode, 0x1D01);
    for (auto& m : d.world) m = Mat4::identity();
    for (auto& m : d.texture) m = Mat4::identity();
    d.view = d.projection = d.composite = Mat4::identity();
    target_dirty = true;
    if (out) w32(out, d.at);
    ret(c, 0, 6);
}
template <int N> FN(nothing) { ret(c, 0, N); }
template <int N> FN(one) { ret(c, 1, N); }

FN(set_simple) {  // fastcall: method, value
    const u32 m = c->r[DUKE_ECX] & 0x1FFF, v = c->r[DUKE_EDX];
    if (m < 0x1000) d.simple[m / 4] = v;
    if (m >= 0xA60 && m < 0xA80) d.ps_c0[(m - 0xA60) / 4] = v;
    else if (m >= 0xA80 && m < 0xAA0) d.ps_c1[(m - 0xA80) / 4] = v;
    else if (m == 0x1E20 || m == 0x1E24) d.ps_final[(m - 0x1E20) / 4] = v;
    ret(c, 0, 0);
}
FN(set_state_not_inline) {
    const u32 s = A(0), v = A(1);
    if (s >= 57 && s < 57 + std::size(kSimpleOfState)) d.simple[kSimpleOfState[s - 57] / 4] = v;
    else if (s >= 10 && s < 18) d.ps_c0[s - 10] = v;
    else if (s >= 18 && s < 26) d.ps_c1[s - 18] = v;
    else if (s == 43 || s == 44) d.ps_final[s - 43] = v;
    ret(c, 0, 2);
}
template <Complex S> FN(set_complex) { w32(d.complex + 4 * S, A(0)); ret(c, 0, 1); }
FN(set_zbias) {
    const s32 n = s32(A(0));
    w32(d.complex + 4 * xZBias, u32(n));
    const float bias = -float(n), slope = -float(n) * 0.25f;
    memcpy(&d.simple[sOffsetBias / 4], &bias, 4);
    memcpy(&d.simple[sOffsetScale / 4], &slope, 4);
    d.simple[sOffsetPoint / 4] = d.simple[sOffsetLine / 4] = d.simple[sOffsetFill / 4] = n != 0;
    ret(c, 0, 1);
}
template <Stage S> FN(set_stage) { w32(d.stage + A(0) * 0x80 + 4 * S, A(1)); ret(c, 0, 2); }
FN(set_stage_any) { w32(d.stage + A(0) * 0x80 + 4 * A(1), A(2)); ret(c, 0, 3); }

FN(set_transform) {
    const u32 s = A(0);
    Mat4 m;
    memcpy(m.m, ptr(A(1)), 64);
    if (s == 0) d.view = m;
    else if (s == 1) d.projection = m;
    else if (s < 6) d.texture[s - 2] = m;
    else if (s < 10) d.world[s - 6] = m;
    ret(c, 0, 2);
}
FN(set_model_view) {  // model view, its inverse, model view * projection * viewport
    d.direct = A(2) != 0;
    if (d.direct) { memcpy(d.mv[0].m, ptr(A(0)), 64); memcpy(d.composite.m, ptr(A(2)), 64); }
    ret(c, 0, 3);
}
FN(set_blend_model_view) {  // count, model views, inverses, projection * viewport
    d.direct = A(1) != 0;
    if (d.direct) {
        for (u32 i = 0; i < std::min(A(0), 4u); i++) memcpy(d.mv[i].m, ptr(A(1) + 64 * i), 64);
        memcpy(d.composite.m, ptr(A(3)), 64);
    }
    ret(c, 0, 4);
}
FN(get_projection_viewport) { const Mat4 m = d.projection * viewport_matrix(); memcpy(ptr(A(0)), m.m, 64); ret(c, 0, 1); }
FN(get_viewport_scale) {
    const float zs = z_scale();
    const float off[4] = {d.vp.x + d.vp.w * 0.5f, d.vp.y + d.vp.h * 0.5f, d.vp.zmin * zs, 0}, sc[4] = {d.vp.w * 0.5f, d.vp.h * -0.5f, (d.vp.zmax - d.vp.zmin) * zs, 0};
    memcpy(ptr(A(0)), off, 16); memcpy(ptr(A(1)), sc, 16);
    ret(c, 0, 2);
}
void viewport_of_target() { const TargetDesc t = describe(d.rt); d.vp = {0, 0, t.width, t.height, 0, 1}; d.scissored = false; }
FN(set_viewport) {
    if (!A(0)) viewport_of_target();
    else {
        Viewport v;
        memcpy(&v, ptr(A(0)), sizeof v);
        const TargetDesc t = describe(d.rt);
        const s32 x0 = std::max(0, s32(v.x)), y0 = std::max(0, s32(v.y));
        const s32 x1 = s32(std::min<u32>(v.x + v.w, t.width)), y1 = s32(std::min<u32>(v.y + v.h, t.height));
        d.vp = {u32(x0), u32(y0), u32(std::max(0, x1 - x0)), u32(std::max(0, y1 - y0)), v.zmin, v.zmax};
    }
    d.scissored = false;
    ret(c, 0, 1);
}
FN(set_scissors) {
    d.scissored = A(0) != 0;
    d.scissor_exclusive = A(1) != 0;
    if (d.scissored) memcpy(d.scissor, ptr(A(2)), 16);
    if (A(0) > 1) once("more than one scissor rectangle");
    ret(c, 0, 3);
}
FN(set_screen_offset) { const u32 x = A(0), y = A(1); memcpy(&d.off_x, &x, 4); memcpy(&d.off_y, &y, 4); ret(c, 0, 2); }
FN(set_material) { memcpy(&d.material, ptr(A(0)), sizeof d.material); ret(c, 0, 1); }
FN(set_light) {
    const u32 i = A(0);
    if (i < 4096) { if (i >= d.lights.size()) d.lights.resize(i + 1); memcpy(&d.lights[i], ptr(A(1)), sizeof(Light)); }
    ret(c, 0, 2);
}
FN(light_enable) {
    const u32 i = A(0);
    auto at = std::find(d.lights_on.begin(), d.lights_on.end(), i);
    if (A(1) && at == d.lights_on.end()) {
        if (i >= d.lights.size()) {  // never set: Direct3D's default, a white light straight down the z axis
            d.lights.resize(i + 1);
            Light& l = d.lights[i];
            l.type = 3; l.diffuse[0] = l.diffuse[1] = l.diffuse[2] = 1; l.direction[2] = 1;
        }
        d.lights_on.push_back(i);
    } else if (!A(1) && at != d.lights_on.end()) d.lights_on.erase(at);
    ret(c, 0, 2);
}
FN(set_texture) {
    const u32 s = A(0) & 3, t = A(1), old = d.texture_res[s];
    hold(t);
    d.texture_res[s] = t;
    d.is_switched[s] = false;
    let_go(c, old);
    ret(c, 0, 2);
}
FN(switch_texture) {  // fastcall: method, data; stack: format
    const u32 s = (c->r[DUKE_ECX] & 0x1FFF) >> 6 & 3;
    d.switched[s][0] = c->r[DUKE_EDX];
    d.switched[s][1] = A(0);
    d.is_switched[s] = true;
    ret(c, 0, 1);
}
FN(set_palette) {
    const u32 s = A(0) & 3, p = A(1), old = d.palette[s];
    hold(p);
    d.palette[s] = p;
    let_go(c, old);
    ret(c, 0, 2);
}
FN(set_vertex_shader) { d.vs = A(0); ret(c, 0, 1); }
FN(set_shader_input) {
    const u32 h = A(0), n = std::min(h ? A(1) : 0u, 16u), s = A(2);
    u32 fresh[16][3] = {};
    for (u32 i = 0; i < n; i++) { memcpy(fresh[i], ptr(s + 12 * i), 12); hold(fresh[i][0]); }
    for (u32 i = 0; i < d.input_count; i++) let_go(c, d.inputs[i][0]);
    memcpy(d.inputs, fresh, sizeof fresh);
    d.input = h;
    d.input_count = n;
    ret(c, 0, 3);
}
FN(set_stream_source) {
    const u32 s = A(0) & 15, vb = A(1), old = d.streams[s][0];
    hold(vb);
    d.streams[s][0] = vb; d.streams[s][1] = A(2); d.streams[s][2] = 0;
    let_go(c, old);
    ret(c, 0, 3);
}
FN(set_indices) {
    const u32 ib = A(0), old = d.indices;
    hold(ib);
    d.indices = ib; d.base_vertex = A(1);
    let_go(c, old);
    ret(c, 0, 2);
}
FN(set_pixel_shader) {
    d.ps = A(0);
    if (d.ps) {
        const u32 def = r32(d.ps + 8);
        memcpy(d.ps_c0, ptr(def + 0x28), 32);
        memcpy(d.ps_c1, ptr(def + 0x48), 32);
        memcpy(d.ps_final, ptr(def + 0xAC), 8);
    }
    ret(c, 0, 1);
}
FN(set_render_target) {
    const u32 rt = A(0) ? A(0) : d.rt, ds = A(1), old_rt = d.rt, old_ds = d.ds;
    hold(rt); hold(ds);
    d.rt = rt; d.ds = ds;
    let_go(c, old_rt); let_go(c, old_ds);
    target_dirty = true;
    viewport_of_target();
    ret(c, 0, 2);
}
void add_ref(u32 s) { if (s) w32(s, r32(s) + 1); }
FN(get_render_target) { w32(A(0), d.rt); add_ref(d.rt); ret(c, 0, 1); }
FN(get_depth) { w32(A(0), d.ds); add_ref(d.ds); ret(c, d.ds ? 0 : 0x88760866u, 1); }
FN(get_back_buffer) { const u32 s = d.back[A(0) == ~0u ? 1 : 0]; w32(A(2), s); add_ref(s); ret(c, 0, 3); }

FN(clear) {
    use_targets();
    const u32 n = A(0), rects = A(1);
    Clear k{A(2), A(3), A(5), 0, {}};
    const u32 z = A(4);
    memcpy(&k.z, &z, 4);
    const s32 vx0 = s32(d.vp.x), vy0 = s32(d.vp.y), vx1 = vx0 + s32(d.vp.w), vy1 = vy0 + s32(d.vp.h);
    for (u32 i = 0; i < std::max(n, 1u); i++) {
        s32 r[4] = {vx0, vy0, vx1, vy1};
        if (n) {
            memcpy(r, ptr(rects + 16 * i), 16);
            r[0] = std::max(r[0], vx0); r[1] = std::max(r[1], vy0); r[2] = std::min(r[2], vx1); r[3] = std::min(r[3], vy1);
        }
        if (r[2] <= r[0] || r[3] <= r[1]) continue;
        k.rect[0] = r[0]; k.rect[1] = r[1]; k.rect[2] = r[2] - r[0]; k.rect[3] = r[3] - r[1];
        frame->commands.push_back({Command::Clear, u32(frame->clears.size())});
        frame->clears.push_back(k);
        if (dump) std::fprintf(dump, "clear: flags %X, colour %08X, z %g, stencil %u, target %X, from %d %d, %d x %d\n", k.flags, k.color, double(k.z), k.stencil, current_target.color.addr, k.rect[0], k.rect[1], k.rect[2], k.rect[3]);
    }
    if (k.flags & 0xF0) target_written(current_target.color);
    if (k.flags & 3) target_written(current_target.depth);
    ret(c, 0, 6);
}
FN(copy_rects) {
    const u32 src = A(0), rects = A(1), n = A(2), dst = A(3), points = A(4);
    const TargetDesc from = describe(src), to = describe(dst);
    const bool gpu = from.addr && target_at(from.addr);
    for (u32 i = 0; i < std::max(n, 1u) && from.addr && to.addr; i++) {
        s32 r[4] = {0, 0, from.width, from.height}, p[2] = {0, 0};
        if (rects) { memcpy(r, ptr(rects + 16 * i), 16); p[0] = r[0]; p[1] = r[1]; }
        if (points) memcpy(p, ptr(points + 8 * i), 8);
        if (gpu) {
            Copy k{from, to, {r[0], r[1], r[2] - r[0], r[3] - r[1]}, {p[0], p[1]}};
            frame->commands.push_back({Command::Copy, u32(frame->copies.size())});
            frame->copies.push_back(k);
            target_written(to);
        } else {
            TextureInfo a, b;
            texture_info(r32(src + 4), r32(src + 12), r32(src + 16), &a);
            texture_info(r32(dst + 4), r32(dst + 12), r32(dst + 16), &b);
            const u32 bpp = format_bits(a.color) / 8;
            if (!a.linear) memcpy(phys(b.data), phys(a.data), std::min(a.bytes, b.bytes));
            else for (s32 y = 0; y < r[3] - r[1]; y++) memcpy(phys(b.data + u32(p[1] + y) * b.pitch + u32(p[0]) * bpp), phys(a.data + u32(r[1] + y) * a.pitch + u32(r[0]) * bpp), size_t(r[2] - r[0]) * bpp);
        }
    }
    target_dirty = true;
    ret(c, 0, 5);
}

FN(draw_vertices) {  // type, first, count
    const u32 first = A(1);
    draw_bound(A(0), A(2), [&](u32 i) { return first + i; }, u64(first) << 32 | A(2) << 4 | 1);
    ret(c, 0, 3);
}
FN(draw_vertices_up) {  // type, count, data, stride
    draw_memory(A(0), A(1), ptr(A(2)), A(3), u64(A(2)) << 32 | A(1) << 4 | 2, false);
    ret(c, 0, 4);
}
FN(draw_indexed) {  // type, count, indices
    const u8* list = ptr(A(2));
    const u32 base = d.base_vertex;
    draw_bound(A(0), A(1), [&](u32 i) { u16 v; memcpy(&v, list + i * 2, 2); return base + v; }, u64(A(2)) << 32 | A(1) << 4 | 3);
    ret(c, 0, 3);
}
FN(draw_indexed_up) {  // type, count, indices, data, stride
    static std::vector<u32> list;
    const u8* idx = ptr(A(2));
    Source src[16] = {};
    for (auto& s : src) s = {ptr(A(3)), A(4), 0};
    const int topology = make_indices(A(0), A(1), [&](u32 i) { u16 v; memcpy(&v, idx + i * 2, 2); return u32(v); }, &list);
    draw(A(0), decode_shader(d.vs), src, list, topology, u64(A(2)) << 32 | A(1) << 4 | 4);
    ret(c, 0, 5);
}

// Games may write draws themselves, between BeginPush and EndPush: ready-made packets of indices or vertices. Only
// those packets mean anything here; they become ordinary draws.
FN(begin_push) {
    const u32 bytes = (A(0) + 16) * 4;
    if (bytes > d.scratch_size) {
        pages_free(d.scratch & (kRam - 1));
        d.scratch_size = (bytes * 2 + 0xFFF) & ~0xFFFu;
        d.scratch = kContig | pages_alloc(d.scratch_size, 0x1000, 0, kRam - 1, true);
    }
    ret(c, d.scratch, 1);
}
FN(end_push) {
    static std::vector<u32> idx;
    static std::vector<u8> inline_data;
    idx.clear(); inline_data.clear();
    u32 prim = 0;
    for (u32 p = d.scratch, end = A(0); p < end;) {
        const u32 h = r32(p), m = h & 0x1FFC, n = h >> 18 & 0x7FF;
        p += 4;
        if ((h & 0xA0030003) || n * 4 > end - p) { once("pushed data that is not understood"); break; }
        for (u32 i = 0; i < n; i++) {
            const u32 v = r32(p + 4 * i), at = h & 0x40000000 ? m : m + 4 * i;
            if (at == 0x17FC) {
                if (v) prim = v;
                else {
                    if (!inline_data.empty()) {
                        u32 stride = 0;
                        const Layout l = decode_shader(d.vs);
                        for (auto& a : l.a) if (a.size) stride += attr_bytes(a);
                        if (stride) draw_memory(prim, u32(inline_data.size()) / stride, inline_data.data(), 0, u64(c->r[DUKE_ESP]) << 32 | 5, true);
                    } else if (!idx.empty()) {
                        const u64 id = XXH3_64bits(idx.data(), std::min<size_t>(idx.size() * 4, 64)) ^ idx.size();
                        const u32 base = d.base_vertex;
                        draw_bound(prim, u32(idx.size()), [&](u32 j) { return base + idx[j]; }, id);
                    }
                    prim = 0; idx.clear(); inline_data.clear();
                }
            } else if (at == 0x1800) { idx.push_back(v & 0xFFFF); idx.push_back(v >> 16); }
            else if (at == 0x1808) idx.push_back(v);
            else if (at == 0x1810) for (u32 j = 0; j <= v >> 24; j++) idx.push_back((v & 0xFFFFFF) + j);
            else if (at == 0x1818) { const size_t o = inline_data.size(); inline_data.resize(o + 4); memcpy(&inline_data[o], &v, 4); }
            else once("a pushed command that is not a draw");
        }
        p += n * 4;
    }
    ret(c, 0, 1);
}

FN(make_space) { once("the library wants room for commands: some function is not replaced"); ret(c, d.scratch, 0); }

// 59.94 Hz, or the display's rate (halved, ...) when that is as good as the same.
std::atomic<u64> vblank_ns{16683333};
// The blank is a clock that every thread sees, not a step each waiter takes: games wait for it from several at once.
void wait_vblank() { const u64 p = vblank_ns; sleep_until((now_ns() / p + 1) * p); }
FN(block_until_vblank) { wait_vblank(); ret(c, 0, 0); }

FN(swap) {
    use_targets();
    frame->show = describe(d.back[0]);
    // The buffers trade places: what was drawn becomes what is shown.
    const u32 a = r32(d.back[0] + 4), b = r32(d.back[1] + 4);
    w32(d.back[0] + 4, b); w32(d.back[1] + 4, a);
    frame->number = d.frames++;
    if (on_frame) on_frame(c, d.frames);
    frame_submit(frame);
    frame = frame_begin();
    if (dump) { std::fclose(dump); dump = nullptr; }
    if (std::lock_guard l(dump_lock); !dump_wanted.empty()) { dump = std::fopen(dump_wanted.c_str(), "w"); dump_wanted.clear(); }
    copied.clear();
    pipeline_index.clear();
    target_dirty = true;
    use_replacements();
    forget_old_textures();
    ret(c, 0, 1);
}
FN(insert_fence) { ret(c, d.fence++, 0); }
FN(destroy_resource) {
    const u32 res = A(0), kind = r32(res) & 0x70000;
    if (kind == 0x40000 || kind == 0x50000) targets.erase(physical(r32(res + 4)));
    original(symbol("D3D_DestroyResource"))(c);
}
FN(block_on_resource) { ret(c, 0, 1); }
FN(surface_desc) {  // resource, level, D3DSURFACE_DESC; the library's own asks the device about its frame buffer
    const u32 res = A(0), level = A(1), out = A(2), kind = r32(res) & 0x70000;
    TextureInfo t;
    if (texture_info(r32(res + 4), r32(res + 12), r32(res + 16), &t)) {
        const u32 bits = format_bits(t.color);
        const bool blocks = t.color == 0x0C || t.color == 0x0E || t.color == 0x0F;
        const u32 w = std::max(1u, t.width >> level), h = std::max(1u, t.height >> level);
        const u32 bytes = t.linear ? t.pitch * h : (blocks ? std::max(w, 4u) * std::max(h, 4u) : w * h) * bits / 8;
        const u32 type = kind == 0x50000 ? 1 : t.dims == 6 ? 5 : t.dims == 3 ? 4 : 3;
        const u32 usage = level ? 0 : format_is_depth(t.color) ? 2 : targets.count(physical(t.data)) || t.color == 0x1E || t.color == 0x12 ? 1 : 0;
        const u32 words[7] = {t.color, type, usage, bytes, 0x11, w, h};
        memcpy(ptr(out), words, sizeof words);
    }
    ret(c, 0, 3);
}
FN(set_shader_constant) {
    s32 reg = s32(c->r[DUKE_ECX]);
    const u32 n = A(0);
    if (reg >= 0 && u32(reg) * 4 + n <= 192 * 4) memcpy(&d.constants[u32(reg) * 4], ptr(c->r[DUKE_EDX]), n * 4);
    ret(c, 0, 1);
}

struct Entry { const char* name; DukeFn fn; };
const Entry kEntries[] = {
    {"Direct3D_CreateDevice", create_device}, {"D3D_SetPushBufferSize", nothing<2>}, {"D3D_UnInit", nothing<0>}, {"D3DDevice_Swap", swap}, {"D3DDevice_Clear", clear},
    {"D3DDevice_SetRenderState_Simple", set_simple}, {"D3DDevice_SetRenderStateNotInline", set_state_not_inline},
    {"D3DDevice_SetRenderState_PSTextureModes", set_complex<xPSTextureModes>}, {"D3DDevice_SetRenderState_VertexBlend", set_complex<xVertexBlend>}, {"D3DDevice_SetRenderState_FogColor", set_complex<xFogColor>},
    {"D3DDevice_SetRenderState_FillMode", set_complex<xFillMode>}, {"D3DDevice_SetRenderState_BackFillMode", set_complex<xBackFillMode>}, {"D3DDevice_SetRenderState_TwoSidedLighting", set_complex<xTwoSided>},
    {"D3DDevice_SetRenderState_NormalizeNormals", set_complex<xNormalize>}, {"D3DDevice_SetRenderState_ZEnable", set_complex<xZEnable>}, {"D3DDevice_SetRenderState_StencilEnable", set_complex<xStencilEnable>},
    {"D3DDevice_SetRenderState_StencilFail", set_complex<xStencilFail>}, {"D3DDevice_SetRenderState_FrontFace", set_complex<xFrontFace>}, {"D3DDevice_SetRenderState_CullMode", set_complex<xCullMode>},
    {"D3DDevice_SetRenderState_TextureFactor", set_complex<xTextureFactor>}, {"D3DDevice_SetRenderState_ZBias", set_zbias}, {"D3DDevice_SetRenderState_LogicOp", set_complex<xLogicOp>},
    {"D3DDevice_SetRenderState_EdgeAntiAlias", set_complex<xEdgeAA>}, {"D3DDevice_SetRenderState_MultiSampleAntiAlias", set_complex<xMultiSample>}, {"D3DDevice_SetRenderState_MultiSampleMask", set_complex<xMultiSampleMask>},
    {"D3DDevice_SetRenderState_MultiSampleMode", set_complex<xMultiSampleMode>}, {"D3DDevice_SetRenderState_MultiSampleRenderTargetMode", set_complex<xMultiSampleTargetMode>},
    {"D3DDevice_SetRenderState_ShadowFunc", set_complex<xShadowFunc>}, {"D3DDevice_SetRenderState_LineWidth", set_complex<xLineWidth>}, {"D3DDevice_SetRenderState_YuvEnable", nothing<1>},
    {"D3DDevice_SetRenderState_OcclusionCullEnable", nothing<1>}, {"D3DDevice_SetRenderState_StencilCullEnable", nothing<1>}, {"D3DDevice_SetRenderState_RopZCmpAlwaysRead", nothing<1>},
    {"D3DDevice_SetRenderState_RopZRead", nothing<1>}, {"D3DDevice_SetRenderState_DoNotCullUncompressed", nothing<1>}, {"D3DDevice_SetRenderState_Dxt1NoiseEnable", nothing<1>},
    {"D3DDevice_SetTextureState_TexCoordIndex", set_stage<tTexCoordIndex>}, {"D3DDevice_SetTextureState_BorderColor", set_stage<tBorderColor>}, {"D3DDevice_SetTextureState_ColorKeyColor", set_stage<tColorKey>},
    {"D3DDevice_SetTextureState_BumpEnv", set_stage_any}, {"D3DDevice_SetTextureStageStateNotInline", set_stage_any},
    {"D3DDevice_SetTransform", set_transform}, {"D3DDevice_SetModelView", set_model_view}, {"D3DDevice_SetVertexBlendModelView", set_blend_model_view},
    {"D3DDevice_GetProjectionViewportMatrix", get_projection_viewport}, {"D3DDevice_GetViewportOffsetAndScale", get_viewport_scale}, {"D3DDevice_SetViewport", set_viewport},
    {"D3DDevice_SetScissors", set_scissors}, {"D3DDevice_SetScreenSpaceOffset", set_screen_offset}, {"D3DDevice_SetMaterial", set_material}, {"D3DDevice_SetLight", set_light}, {"D3DDevice_LightEnable", light_enable},
    {"D3DDevice_SetTexture", set_texture}, {"D3DDevice_SwitchTexture", switch_texture}, {"D3DDevice_SetPalette", set_palette},
    {"D3DDevice_SetVertexShader", set_vertex_shader}, {"D3DDevice_SetVertexShaderInput", set_shader_input}, {"D3DDevice_SetStreamSource", set_stream_source}, {"D3DDevice_SetIndices", set_indices},
    {"D3DDevice_SetPixelShader", set_pixel_shader}, {"D3DDevice_SetVertexShaderConstantNotInline", set_shader_constant},
    {"D3DDevice_SetRenderTarget", set_render_target}, {"D3DDevice_GetRenderTarget", get_render_target}, {"D3DDevice_GetDepthStencilSurface", get_depth}, {"D3DDevice_GetBackBuffer", get_back_buffer}, {"D3DDevice_CopyRects", copy_rects},
    {"D3DDevice_DrawVertices", draw_vertices}, {"D3DDevice_DrawVerticesUP", draw_vertices_up}, {"D3DDevice_DrawIndexedVertices", draw_indexed}, {"D3DDevice_DrawIndexedVerticesUP", draw_indexed_up},
    {"D3DDevice_BeginPush_4", begin_push}, {"D3DDevice_EndPush", end_push}, {"D3DDevice_MakeSpace", make_space},
    {"D3DDevice_BlockUntilVerticalBlank", block_until_vblank}, {"D3DDevice_InsertFence", insert_fence}, {"D3DDevice_BlockOnFence", nothing<1>}, {"D3DDevice_IsBusy", nothing<0>}, {"D3D_KickOffAndWaitForIdle", nothing<0>},
    {"D3D_BlockOnResource", block_on_resource}, {"D3D_BlockOnTime", nothing<2>}, {"Get2DSurfaceDesc", surface_desc}, {"D3D_DestroyResource", destroy_resource}, {"D3DDevice_Suspend", nothing<0>}, {"D3DDevice_Release", nothing<0>}, {"D3DDevice_Resume", nothing<1>}, {"D3DDevice_SetFlickerFilter", nothing<1>}, {"D3DDevice_SetSoftDisplayFilter", nothing<1>},
    {"D3DDevice_SetTile", nothing<2>}, {"D3DDevice_SetShaderConstantMode", nothing<1>},
};
}  // namespace

void set_frame_period(u64 ns) { vblank_ns = ns; }
u64 frame_period() { return vblank_ns; }
void dump_draws(const std::string& path) { std::lock_guard l(dump_lock); dump_wanted = path; }

bool install_d3d8(std::string* error) {
    d.deferred = symbol("D3D_g_DeferredRenderState");
    d.stage = symbol("D3D_g_DeferredTextureState");
    d.complex = symbol("D3D_g_ComplexRenderState");
    if (!symbol("Direct3D_CreateDevice") || !d.deferred || !d.stage || !d.complex) { *error = "This program's Direct3D library was not recognised."; return false; }
    pack_open();
    int n = 0;
    for (auto& e : kEntries) if (const u32 a = symbol(e.name)) { replace(a, e.fn); n++; }
    log("graphics: %d Direct3D functions replaced", n);
    frame = frame_begin();
    return true;
}

}  // namespace duke::gpu
