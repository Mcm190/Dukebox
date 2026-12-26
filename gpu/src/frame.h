// One frame, as the guest thread describes it to the render thread. Everything in it is a copy, so the game can go
// on changing its memory, and a frame can be drawn more than once.
#pragma once
#include <dukebox/runtime.h>

#include <array>
#include <memory>
#include <vector>

namespace duke::gpu {

struct Mat4 {
    float m[16];
    static Mat4 identity() { return {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}; }
};
// Direct3D's order: v * a * b.
inline Mat4 operator*(const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) r.m[i * 4 + j] = a.m[i * 4] * b.m[j] + a.m[i * 4 + 1] * b.m[4 + j] + a.m[i * 4 + 2] * b.m[8 + j] + a.m[i * 4 + 3] * b.m[12 + j];
    return r;
}

// Uniform blocks, laid out as the shaders read them.
struct TransformBlock {
    Mat4 modelview[4], clip, texture[4];
    float screen[4], view[4];  // view[1] is a Place until the renderer turns it into numbers
};
struct LightBlock {
    struct Light { float diffuse[4], specular[4], ambient[4], position[4], direction[4], atten[4], spot[4]; };
    float m_diffuse[4], m_ambient[4], m_specular[4], m_emissive[4];
    float ambient[4], params[4], fog[4];
    Light light[8];
};
struct PixelBlock {
    float c0[8][4], c1[8][4], final0[4], final1[4], factor[4], fog_color[4];
    float scale[4][4], bump[4][4], luminance[4][4], misc[4];
    float art[4], art_size[4];  // with kSmoothArt: the first and last texel of texture 0 that show, its size, how much larger it is drawn
};

enum class VertexFormat : u8 { None, Float1, Float2, Float3, Float4, Color, Ubyte4, Short1N, Short2N, Short4N, Short1, Short2, Short4 };

constexpr u32 kSmoothArt = 16;  // in ps[3]

// Everything a Vulkan pipeline is built from. Plain bytes: compared and hashed as such.
struct PipelineKey {
    struct Attr { VertexFormat format; u8 stream; u16 offset; } attr[16];
    u16 stride[4];
    u32 vs[10];         // specialization constants, by id
    u32 ps[51];
    u32 vertex_program; // index + 1 of a translated vertex program, 0: the fixed pipeline
    u16 blend_src, blend_dst, blend_op;
    u8 blend, color_mask, topology, wireframe, color_format, has_depth;
    u8 general;         // draws any material: `vs` and `ps` are 0 here and come from a MaterialBlock
    u8 pad[3];
    bool operator==(const PipelineKey& o) const { return memcmp(this, &o, sizeof *this) == 0; }
};
static_assert(std::has_unique_object_representations_v<PipelineKey>);
struct MaterialBlock { u32 vs[10], missing, pad, ps[52]; };  // a key's constants, as the general shaders read them

struct SamplerKey {
    u8 u, v, w, mag, min, mip, aniso, max_mip;
    s16 bias;  // 1/256 levels
    u8 border, pad;
    bool operator==(const SamplerKey& o) const { return memcmp(this, &o, sizeof *this) == 0; }
};
struct TextureRef {
    enum Kind : u8 { None, Texture, Target } kind = None;
    u8 dims = 2;      // 2, 3, or 6 for cubes
    u32 id = 0;       // texture id, or the target's guest address
    SamplerKey sampler{};
};

struct DepthStencil {
    u8 test, write, func, stencil, sfunc, sref, smask, swmask, sfail, szfail, spass, cull, front, pad[3];
};

struct BufferRef { u32 chunk = 0, offset = 0; };

struct Draw {
    u32 pipeline;                 // index into Frame::pipelines
    u32 transform, light, pixel;  // indices into the frame's blocks
    u32 program;                  // index into Frame::programs, for vertex programs
    BufferRef stream[4];
    BufferRef index;
    u32 count;                    // indices
    TextureRef texture[4];
    DepthStencil ds;
    float bias, slope;
    u32 blend_color;
    s32 scissor[4];               // x, y, w, h in the target's pixels
    u64 identity;                 // the same object in the next frame, for interpolation
};
struct TargetDesc { u32 addr = 0; u16 width = 0, height = 0; u8 format = 0, pad[3] = {}; };  // format: the D3DFORMAT
struct SetTarget { TargetDesc color, depth; };
struct Clear { u32 flags, color, stencil; float z; s32 rect[4]; };  // flags: D3DCLEAR_*, or:
constexpr u32 kClearSides = 0x100;  // what a widened picture has beyond the console's becomes black
struct Copy { TargetDesc from, to; s32 src[4], dst[2]; };

struct Command { enum Kind : u32 { Draw, Target, Clear, Copy } kind; u32 index; };

struct Upload {  // creates or replaces a texture; without levels: destroys it
    struct Level { u32 offset, size, width, height, depth; };
    u32 id = 0;
    u8 dims = 2;
    u32 vk_format = 0;
    std::vector<Level> levels;  // cubes: all levels of a face, then the next face
    std::vector<u8> data;
};

// Memory the graphics card reads directly; the guest thread writes vertices and indices straight into it.
struct Chunk { u8* map = nullptr; u32 size = 0, used = 0; void* buffer = nullptr; void* allocation = nullptr; };

struct Frame {
    u64 number = 0;
    std::vector<Command> commands;
    std::vector<Draw> draws;
    std::vector<SetTarget> targets;
    std::vector<Clear> clears;
    std::vector<Copy> copies;
    std::vector<PipelineKey> pipelines;
    std::vector<TransformBlock> transforms;
    std::vector<LightBlock> lights;
    std::vector<PixelBlock> pixels;
    std::vector<std::array<float, 192 * 4>> programs;
    std::vector<Upload> uploads;
    std::vector<Chunk> chunks;
    TargetDesc show;      // what the television would show
    float aspect = 4.0f / 3.0f;
    u32 vertices = 0;
    void clear() {
        commands.clear(); draws.clear(); targets.clear(); clears.clear(); copies.clear(); pipelines.clear();
        transforms.clear(); lights.clear(); pixels.clear(); programs.clear(); uploads.clear();
        for (auto& c : chunks) c.used = 0;
        show = {}; vertices = 0;
    }
};

// ---- renderer.cpp, called by the guest thread ----
Frame* frame_begin();              // an empty frame; waits while too many are on their way to the screen
void frame_submit(Frame* f);
void* frame_alloc(Frame* f, u32 bytes, u32 align, BufferRef* ref);
bool vertex_format_supported(VertexFormat f);
void pipeline_wanted(const PipelineKey& k);  // a draw will use it: made in the background unless it is there
struct ShaderInfo { u64 hash; const u32* code; size_t bytes; };
void set_vertex_programs(std::vector<ShaderInfo> programs);

// ---- texture.cpp ----
struct TextureInfo {  // a resource header, taken apart
    u32 data = 0, format = 0, size = 0;   // the header's words
    u32 color = 0;                        // D3DFORMAT
    u32 width = 0, height = 0, depth = 1, levels = 1, pitch = 0, bytes = 0;
    u8 dims = 2;
    bool linear = false;
};
bool texture_info(u32 data, u32 format, u32 size, TextureInfo* out);
u32 format_bits(u32 color);           // per pixel
bool format_is_depth(u32 color);
bool texture_decode(const TextureInfo& t, const u8* memory, const u32* palette, Upload* out);

// ---- texture_pack.cpp ----
struct Replacement { u32 id; u64 hash; Upload upload; };
void pack_open();
void pack_texture(u32 id, u64 hash, const Upload& u);  // a texture with this content is about to be used
std::vector<Replacement> pack_ready();                 // read since the last call

}  // namespace duke::gpu
