// The render thread: turns frames into Vulkan commands and puts them on the screen.
#include <volk.h>
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
#define XXH_INLINE_ALL
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "dukebox/gpu.h"
#include "fixed_vert.h"
#include "flip_d3d12.h"
#include "frame.h"
#include "general_fixed_vert.h"
#include "general_pixel_frag.h"
#include "pixel_frag.h"
#include "screen_frag.h"
#include "screen_vert.h"

namespace duke::gpu {

Settings settings;
std::atomic<float> picture_shape{4.0f / 3};
int hud_place = -1;
int (*hud_place_box)(float, float, float, float) = nullptr;

namespace {
constexpr int kFrames = 5;  // one on the card, one being recorded, one being described, and room to fall behind a little
constexpr char kStatesMagic[] = "DUKEST02";  // changes with PipelineKey or the shaders' constants
constexpr VkFormat kColor = VK_FORMAT_B8G8R8A8_UNORM, kDepth = VK_FORMAT_D32_SFLOAT_S8_UINT;

struct Buffer { VkBuffer buffer = VK_NULL_HANDLE; VmaAllocation memory = nullptr; u8* map = nullptr; VkDeviceSize size = 0; };
struct Texture { VkImage image = VK_NULL_HANDLE; VmaAllocation memory = nullptr; VkImageView view = VK_NULL_HANDLE; VkFormat format{}; u32 w = 0, h = 0, d = 0, levels = 0; u8 dims = 2; };
struct GpuTarget {
    TargetDesc desc;
    VkImage image = VK_NULL_HANDLE; VmaAllocation memory = nullptr;
    VkImageView view = VK_NULL_HANDLE, sample = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    u32 w = 0, h = 0;
    bool depth = false;
};
// One picture for the screen. A frame of the game gives one, or two with an in-between picture before it.
struct Pass {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    Buffer uniforms;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkQueryPool times = VK_NULL_HANDLE;
    bool used = false;
};
struct PerFrame {
    Frame frame;
    Pass pass[2];
    Buffer staging;
    std::chrono::steady_clock::time_point handed_over;
    std::vector<std::function<void()>> garbage;  // destroyed once the card is done with this frame
};

SDL_Window* window;
VkInstance instance;
VkPhysicalDevice physical_device;
VkDevice device;
VkQueue queue;
u32 family;
VmaAllocator vma;
VkSurfaceKHR surface;
VkSwapchainKHR swapchain;
std::unique_ptr<FlipD3d12> flip;     // instead of a surface and a swapchain
VkExtent2D extent;
std::vector<VkImage> swap_images;
std::vector<VkSemaphore> swap_done;
std::vector<VkImageView> swap_views;
bool swap_stale = true;
VkPhysicalDeviceProperties props;
bool formats_ok[32];
bool free_blending;  // the driver takes the blending while drawing: VK_EXT_extended_dynamic_state3

VkDescriptorSetLayout set_layout, texture_layout;
VkPipelineLayout pipeline_layout;
VkDescriptorPool descriptor_pool;
VkShaderModule fixed_vs, pixel_fs, general_vs, general_fs;
VkPipelineCache pipeline_cache;
Buffer constants;
Texture dummy[3];
std::mutex pipeline_lock;                // for the next seven
std::condition_variable pipeline_news;
std::unordered_map<u64, VkPipeline> pipelines;
std::unordered_set<u64> pipelines_asked, pipelines_begun;  // asked: of the makers, ever; begun: somebody is making it now
std::deque<PipelineKey> pipelines_wanted;
std::vector<PipelineKey> pipeline_keys;  // everything used so far, for the next start
struct { double total = 0, longest = 0; } making;  // ms
std::vector<std::thread> makers;
u32 prepared_total;                      // materials asked for at the start
u64 general_frames;                      // drawn with a general shader somewhere
std::unordered_map<u64, VkSampler> samplers;
std::unordered_map<u32, Texture> textures;
std::unordered_map<u32, GpuTarget> targets;

PerFrame frames[kFrames];
std::mutex mutex;
std::condition_variable changed;
std::deque<PerFrame*> free_frames, queued;
std::thread worker;
std::atomic<bool> quit;
Image* capture_to;
bool capture_done, capture_window, capture_between;
Stats totals{};
PerFrame* now;  // the frame being recorded: garbage goes with it
Pass* pass;     // and which of its pictures

// ---- the shape of the picture ----
u16 screen_w = 640, screen_h = 480;  // what the game shows, in its own pixels
float shape = 4.0f / 3;              // of the picture on the screen
bool is_screen(const TargetDesc& d) { return d.width == screen_w && d.height == screen_h; }
// How a thing placed on a 4:3 screen sits on the wider one: x * scale + offset, in clip space.
struct Fit { float scale, offset; };
Fit fit(int place) {
    const float k = (4.0f / 3) / shape;
    if (place == kPlaceStretch) return {1, 0};
    if (place == kPlaceLeft && settings.hud_edges) return {k, k - 1};
    if (place == kPlaceRight && settings.hud_edges) return {k, 1 - k};
    return {k, 0};
}

// ---- images over the picture ----
struct Over { std::vector<u32> px; int w = 0, h = 0, x = 0, y = 0; u64 seq = 0; };
Over overs[kOverlays];
struct OverTexture { Texture t; int x = 0, y = 0; u64 seq = 0; };
OverTexture over_textures[kOverlays];
VkDescriptorSetLayout screen_set_layout;
VkPipelineLayout screen_layout;
VkPipeline screen_pipeline[2];  // opaque, blended
VkFormat screen_format;
VkShaderModule screen_vs, screen_fs;
VkSampler screen_sampler;

bool check(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return true;
    if (r == VK_ERROR_DEVICE_LOST) {
        {
            std::unique_lock l(mutex, std::try_to_lock);  // whoever holds it may be where this came from
            log("graphics: lost after %llu frames, shown with %s, %.2f times the console's resolution, %u draws, %.1f ms a picture on the card", (unsigned long long)totals.frames, shown_with(), double(settings.render_scale.load()), totals.draws, double(totals.gpu_ms));
        }
        if (flip) fatal("The graphics card stopped responding (%s).\n\nPlease choose Vulkan for \"Shown with\" in the graphics options, and see if there is a newer graphics driver.", what);
        fatal("The graphics card stopped responding (%s).\n\nA newer graphics driver may help, or a lower resolution.", what);
    }
    log("vulkan: %s failed (%d)", what, int(r));
    return false;
}

// ---- memory ----
Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool read_back = false) {
    Buffer b;
    VkBufferCreateInfo i{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    i.size = size; i.usage = usage;
    VmaAllocationCreateInfo a{};
    a.usage = VMA_MEMORY_USAGE_AUTO;
    a.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (read_back ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocationInfo info{};
    if (!check(vmaCreateBuffer(vma, &i, &a, &b.buffer, &b.memory, &info), "vmaCreateBuffer")) fatal("Out of graphics memory.");
    b.map = static_cast<u8*>(info.pMappedData);
    b.size = size;
    return b;
}
void drop(Buffer& b) { if (b.buffer) vmaDestroyBuffer(vma, b.buffer, b.memory); b = {}; }
// True when it is another buffer now. Comparing handles can't tell: a driver may give the freed one out again.
bool grow(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage) {
    if (b.size >= size) return false;
    drop(b);
    b = make_buffer(std::max<VkDeviceSize>(size + size / 2, 1 << 20), usage);
    return true;
}

void barrier(VkCommandBuffer c, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, bool give_away = false) {  // `give_away`: to another API
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = give_away ? family : VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = give_away ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1; d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(c, &d);
}

// ---- textures ----
Texture make_texture(VkFormat format, u8 dims, u32 w, u32 h, u32 d, u32 levels) {
    Texture t;
    t.format = format; t.dims = dims; t.w = w; t.h = h; t.d = d; t.levels = levels;
    VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    i.imageType = dims == 3 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    i.flags = dims == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    i.format = format; i.extent = {w, h, d}; i.mipLevels = levels; i.arrayLayers = dims == 6 ? 6 : 1;
    i.samples = VK_SAMPLE_COUNT_1_BIT; i.tiling = VK_IMAGE_TILING_OPTIMAL;
    i.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo a{};
    a.usage = VMA_MEMORY_USAGE_AUTO;
    if (!check(vmaCreateImage(vma, &i, &a, &t.image, &t.memory, nullptr), "vmaCreateImage")) fatal("Out of graphics memory.");
    VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    v.image = t.image; v.format = format;
    v.viewType = dims == 3 ? VK_IMAGE_VIEW_TYPE_3D : dims == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, i.arrayLayers};
    check(vkCreateImageView(device, &v, nullptr, &t.view), "vkCreateImageView");
    return t;
}
void drop_later(const Texture& t) {
    if (t.image) now->garbage.push_back([t] { vkDestroyImageView(device, t.view, nullptr); vmaDestroyImage(vma, t.image, t.memory); });
}
void upload(VkCommandBuffer c, const Upload& u, VkDeviceSize at) {
    auto it = textures.find(u.id);
    if (u.levels.empty()) {
        if (it != textures.end()) { drop_later(it->second); textures.erase(it); }
        return;
    }
    const u32 faces = u.dims == 6 ? 6 : 1, levels = u32(u.levels.size()) / faces;
    const auto& top = u.levels[0];
    const bool fits = it != textures.end() && it->second.format == VkFormat(u.vk_format) && it->second.w == top.width && it->second.h == top.height && it->second.d == top.depth && it->second.levels == levels && it->second.dims == u.dims;
    if (!fits) {
        if (it != textures.end()) drop_later(it->second);
        textures[u.id] = make_texture(VkFormat(u.vk_format), u.dims, top.width, top.height, top.depth, levels);
    }
    Texture& t = textures[u.id];
    barrier(c, t.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    std::vector<VkBufferImageCopy> copies;
    for (u32 f = 0; f < faces; f++)
        for (u32 l = 0; l < levels; l++) {
            const auto& s = u.levels[f * levels + l];
            VkBufferImageCopy k{};
            k.bufferOffset = at + s.offset;
            k.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1};
            k.imageExtent = {s.width, s.height, s.depth};
            copies.push_back(k);
        }
    vkCmdCopyBufferToImage(c, now->staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, u32(copies.size()), copies.data());
    barrier(c, t.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}
VkSampler sampler(const SamplerKey& k) {
    u64 key = 0;
    memcpy(&key, &k, sizeof key);
    key ^= u64(k.bias) << 48 ^ u64(k.border) << 40;
    key = XXH3_64bits(&k, sizeof k);
    if (auto i = samplers.find(key); i != samplers.end()) return i->second;
    static constexpr VkSamplerAddressMode modes[] = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    static constexpr VkBorderColor borders[] = {VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE};
    VkSamplerCreateInfo i{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    i.addressModeU = modes[k.u % 5]; i.addressModeV = modes[k.v % 5]; i.addressModeW = modes[k.w % 5];
    i.magFilter = k.mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    i.minFilter = k.min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    i.mipmapMode = k.mip >= 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    i.mipLodBias = float(k.bias) / 256;
    i.minLod = k.max_mip;
    i.maxLod = k.mip ? VK_LOD_CLAMP_NONE : float(k.max_mip) + 0.25f;
    i.borderColor = borders[k.border % 3];
    // Smoother than the console when asked for, but only where the game filters at all.
    const int an = k.mip >= 1 && k.min ? std::max<int>(k.aniso, settings.anisotropy) : k.aniso;
    i.anisotropyEnable = an > 1;
    i.maxAnisotropy = std::min(float(an), props.limits.maxSamplerAnisotropy);
    VkSampler s;
    check(vkCreateSampler(device, &i, nullptr, &s), "vkCreateSampler");
    return samplers[key] = s;
}

// ---- render targets ----
void drop_later(const GpuTarget& t) {
    now->garbage.push_back([t] {
        vkDestroyImageView(device, t.view, nullptr);
        if (t.sample != t.view) vkDestroyImageView(device, t.sample, nullptr);
        vmaDestroyImage(vma, t.image, t.memory);
    });
}
GpuTarget& target(VkCommandBuffer c, const TargetDesc& d, u32 key) {
    const bool depth = format_is_depth(d.format);
    const float scale = settings.render_scale;
    const u32 h = std::max(1u, u32(std::lround(d.height * scale))), w = std::max(1u, u32(std::lround((is_screen(d) ? d.height * shape * (3.0f * d.width) / (4.0f * d.height) : d.width) * scale)));
    if (auto i = targets.find(key); i != targets.end()) {
        if (i->second.w == w && i->second.h == h && i->second.depth == depth) return i->second;
        drop_later(i->second);
        targets.erase(i);
    }
    GpuTarget t;
    t.desc = d; t.w = w; t.h = h; t.depth = depth;
    VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    i.imageType = VK_IMAGE_TYPE_2D; i.format = depth ? kDepth : kColor; i.extent = {w, h, 1}; i.mipLevels = i.arrayLayers = 1;
    i.samples = VK_SAMPLE_COUNT_1_BIT;
    i.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    VmaAllocationCreateInfo a{};
    a.usage = VMA_MEMORY_USAGE_AUTO; a.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    if (!check(vmaCreateImage(vma, &i, &a, &t.image, &t.memory, nullptr), "vmaCreateImage")) fatal("Out of graphics memory. Try a lower resolution.");
    VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    v.image = t.image; v.viewType = VK_IMAGE_VIEW_TYPE_2D; v.format = i.format;
    v.subresourceRange = {VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    check(vkCreateImageView(device, &v, nullptr, &t.view), "vkCreateImageView");
    t.sample = t.view;
    if (depth) { v.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; check(vkCreateImageView(device, &v, nullptr, &t.sample), "vkCreateImageView"); }
    const VkImageAspectFlags all = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    barrier(c, t.image, all, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageSubresourceRange range{all, 0, 1, 0, 1};
    const VkClearColorValue black{};
    const VkClearDepthStencilValue far_away{1, 0};
    if (depth) vkCmdClearDepthStencilImage(c, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far_away, 1, &range);
    else vkCmdClearColorImage(c, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    t.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    return targets[key] = t;
}
void to_layout(VkCommandBuffer c, GpuTarget& t, VkImageLayout l) {
    if (t.layout == l) return;
    barrier(c, t.image, t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT, t.layout, l);
    t.layout = l;
}

// ---- pipelines ----
VkFormat vertex_format(VertexFormat f) {
    static constexpr VkFormat table[] = {VK_FORMAT_UNDEFINED, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                                         VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED};
    return table[int(f)];
}
VkBlendFactor blend_factor(u32 f) {
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}
// A driver takes from a few to hundreds of milliseconds to compile the shaders for a material, and a new scene brings
// dozens of materials at once. So they are made by threads in the background, and until one is there its draws use the
// general shaders, which read the material while drawing. What is left to tell general pipelines apart is little more
// than the blending, so a few of them do for a whole game and are made at the start.
constexpr u32 kAttributes[] = {0, 1, 2, 3, 4, 5, 6, 9, 10, 11, 12};  // those the vertex shader reads
constexpr bool is_floats(VertexFormat f) { return f >= VertexFormat::Float1 && f <= VertexFormat::Float4; }
u64 name_of(PipelineKey& k) { k.topology &= 0x7F; return XXH3_64bits(&k, sizeof k); }
PipelineKey general_key(PipelineKey k) {
    name_of(k);
    memset(k.vs, 0, sizeof k.vs); memset(k.ps, 0, sizeof k.ps);
    // Each attribute has a binding of its own, so where it lies in the vertex is said while drawing. Floats are read as
    // four whatever there is (behind the last vertex is room), but Vulkan wants them to fit into the stride.
    for (u32 i = 0; i < 16; i++) {
        auto& a = k.attr[i];
        VertexFormat f = a.format;
        if (f == VertexFormat::None) f = i == 3 || i == 4 ? VertexFormat::Color : i == 1 ? VertexFormat::Ubyte4 : VertexFormat::Float4;
        else if (is_floats(f) && k.stride[a.stream] >= 16) f = VertexFormat::Float4;
        a = {f, 0, 0};
    }
    memset(k.stride, 0, sizeof k.stride);
    if (k.topology == 4) k.topology = 3;
    if (free_blending) k.blend = k.color_mask = 0, k.blend_src = k.blend_dst = k.blend_op = 0;
    k.color_format = 0;
    k.general = 1;
    return k;
}
VkPipelineColorBlendAttachmentState blending(const PipelineKey& k) {
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = k.color_mask;
    ba.blendEnable = k.blend;
    ba.srcColorBlendFactor = blend_factor(k.blend_src); ba.dstColorBlendFactor = blend_factor(k.blend_dst);
    auto alpha = [](VkBlendFactor f) {
        switch (f) {
        case VK_BLEND_FACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case VK_BLEND_FACTOR_DST_COLOR: return VK_BLEND_FACTOR_DST_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case VK_BLEND_FACTOR_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return f;
        }
    };
    ba.srcAlphaBlendFactor = alpha(ba.srcColorBlendFactor); ba.dstAlphaBlendFactor = alpha(ba.dstColorBlendFactor);
    ba.colorBlendOp = ba.alphaBlendOp = k.blend_op == 0x800A || k.blend_op == 0xF005 ? VK_BLEND_OP_SUBTRACT : k.blend_op == 0x800B ? VK_BLEND_OP_REVERSE_SUBTRACT : k.blend_op == 0x8007 ? VK_BLEND_OP_MIN : k.blend_op == 0x8008 ? VK_BLEND_OP_MAX : VK_BLEND_OP_ADD;
    return ba;
}
VkPrimitiveTopology topology_of(u32 t) { return t == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : t == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : t == 4 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; }
VkPipeline make_pipeline(const PipelineKey& k);
VkPipeline pipeline(PipelineKey k) {  // makes it if it has to
    const u64 h = name_of(k);
    std::unique_lock l(pipeline_lock);
    for (;;) {
        if (auto i = pipelines.find(h); i != pipelines.end()) return i->second;
        if (pipelines_begun.insert(h).second) break;
        pipeline_news.wait(l);
    }
    l.unlock();
    const auto t = std::chrono::steady_clock::now();
    const VkPipeline p = make_pipeline(k);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    l.lock();
    making.total += ms; making.longest = std::max(making.longest, ms);
    pipelines[h] = p;
    pipelines_begun.erase(h);
    if (p) pipeline_keys.push_back(k);
    pipeline_news.notify_all();
    return p;
}
VkPipeline pipeline_if_made(PipelineKey k) {
    const u64 h = name_of(k);
    std::lock_guard l(pipeline_lock);
    auto i = pipelines.find(h);
    return i == pipelines.end() ? VK_NULL_HANDLE : i->second;
}
void make_pipelines(bool helps) {  // a maker; one that helps goes when what was asked for at the start is done
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    for (;;) {
        PipelineKey k;
        {
            std::unique_lock l(pipeline_lock);
            if (helps && pipelines_wanted.empty()) return;
            pipeline_news.wait(l, [] { return quit || !pipelines_wanted.empty(); });
            if (quit) return;
            k = pipelines_wanted.front();
            pipelines_wanted.pop_front();
        }
        pipeline(k);
    }
}
VkPipeline make_pipeline(const PipelineKey& k) {
    VkSpecializationMapEntry ve[10], pe[51];
    for (u32 i = 0; i < 10; i++) ve[i] = {i, i * 4, 4};
    for (u32 i = 0; i < 51; i++) pe[i] = {i, i * 4, 4};
    const VkSpecializationInfo vs{10, ve, sizeof k.vs, k.vs}, ps{51, pe, sizeof k.ps, k.ps};
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = k.general ? general_vs : fixed_vs; stages[0].pName = "main"; stages[0].pSpecializationInfo = k.general ? nullptr : &vs;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = k.general ? general_fs : pixel_fs; stages[1].pName = "main"; stages[1].pSpecializationInfo = k.general ? nullptr : &ps;

    VkVertexInputBindingDescription bind[std::size(kAttributes)];
    for (u32 i = 0; i < std::size(kAttributes); i++) bind[i] = {i, i < 4 ? k.stride[i] : 0u, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[16];
    u32 n = 0;
    for (u32 i : kAttributes) {
        const auto& a = k.attr[i];
        if (k.general) attrs[n] = {i, n, vertex_format(a.format), 0}, n++;
        else if (a.format != VertexFormat::None) attrs[n++] = {i, a.stream, vertex_format(a.format), a.offset};
        else attrs[n++] = {i, 4, VK_FORMAT_R32G32B32A32_SFLOAT, i == 3 ? 16u : i == 4 ? 32u : 0u};
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = k.general ? u32(std::size(kAttributes)) : 5; vi.pVertexBindingDescriptions = bind;
    vi.vertexAttributeDescriptionCount = n; vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = topology_of(k.topology);
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = k.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL; rs.lineWidth = 1; rs.depthBiasEnable = VK_TRUE;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    const VkPipelineColorBlendAttachmentState ba = blending(k);
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    static constexpr VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                                 VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
                                                 VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                                 VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,  // from here: general only
                                                 VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT};  // and free_blending
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = u32(std::size(dynamic)) - (!k.general ? 5 : !free_blending ? 3 : 0); dy.pDynamicStates = dynamic;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &kColor;
    if (k.has_depth) ri.depthAttachmentFormat = ri.stencilAttachmentFormat = kDepth;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    gp.stageCount = 2; gp.pStages = stages; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp; gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms; gp.pDepthStencilState = &ds; gp.pColorBlendState = &cb; gp.pDynamicState = &dy; gp.layout = pipeline_layout;
    VkPipeline p = VK_NULL_HANDLE;
    check(vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gp, nullptr, &p), "vkCreateGraphicsPipelines");
    return p;
}

// ---- a frame ----
VkDeviceSize align(VkDeviceSize v, VkDeviceSize a) { return (v + a - 1) & ~(a - 1); }

struct Recorder {
    VkCommandBuffer c;
    const Frame& f;
    GpuTarget* color = nullptr;
    GpuTarget* depth = nullptr;
    SetTarget at{};
    bool rendering = false;

    void end() { if (rendering) vkCmdEndRendering(c); rendering = false; }
    // What the last pass wrote must have arrived before the next one draws over it, also in the same layout.
    void to_attachment(GpuTarget& t, VkImageLayout l) {
        if (t.layout != l) return to_layout(c, t, l);
        barrier(c, t.image, t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT, l, l);
    }
    void begin(const VkClearAttachment* fresh = nullptr, u32 count = 0) {  // `fresh`: what starts out cleared
        if (rendering || !at.color.addr) return;
        color = &target(c, at.color, at.color.addr);
        // The pointer above stays valid: the map's nodes do not move.
        depth = at.depth.addr ? &target(c, at.depth, at.depth.addr) : nullptr;
        to_attachment(*color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (depth) to_attachment(*depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, sa;
        ca.imageView = color->view; ca.imageLayout = color->layout; ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo r{VK_STRUCTURE_TYPE_RENDERING_INFO};
        r.renderArea.extent = {color->w, color->h};
        r.layerCount = 1; r.colorAttachmentCount = 1; r.pColorAttachments = &ca;
        if (depth) {
            da.imageView = depth->view; da.imageLayout = depth->layout; da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            sa = da;
            r.pDepthAttachment = &da; r.pStencilAttachment = &sa;
            r.renderArea.extent = {std::min(color->w, depth->w), std::min(color->h, depth->h)};
        }
        for (u32 i = 0; i < count; i++) {
            auto clear = [&](VkRenderingAttachmentInfo& a) { a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.clearValue = fresh[i].clearValue; };
            if (fresh[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) clear(ca);
            if (depth && fresh[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) clear(da);
            if (depth && fresh[i].aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) clear(sa);
        }
        vkCmdBeginRendering(c, &r);
        const VkViewport vp{0, 0, float(color->w), float(color->h), 0, 1};
        vkCmdSetViewport(c, 0, 1, &vp);
        rendering = true;
    }
    VkRect2D scaled(const s32* r, const GpuTarget& t, int place = kPlaceCentre) const {
        const float sy = float(t.h) / t.desc.height;
        float sx = float(t.w) / t.desc.width, ox = 0;
        if (is_screen(t.desc) && (r[0] > 0 || r[0] + r[2] < t.desc.width)) {  // all of the width stays all of it
            const Fit f = fit(place);
            ox = (1 + f.offset - f.scale) / 2 * float(t.w);
            sx *= f.scale;
        }
        const s32 x0 = std::clamp(s32(std::lround(r[0] * sx + ox)), 0, s32(t.w)), y0 = std::clamp(s32(std::lround(r[1] * sy)), 0, s32(t.h));
        const s32 x1 = std::clamp(s32(std::lround((r[0] + r[2]) * sx + ox)), x0, s32(t.w)), y1 = std::clamp(s32(std::lround((r[1] + r[3]) * sy)), y0, s32(t.h));
        return {{x0, y0}, {u32(x1 - x0), u32(y1 - y0)}};
    }
    void clear(const Clear& k) {
        begin();
        if (!rendering) return;
        if (k.flags & kClearSides) {
            const u32 side = is_screen(color->desc) ? u32(std::lround((1 - fit(kPlaceCentre).scale) / 2 * float(color->w))) : 0;  // the picture comes next and has the last word at the seam
            const VkClearAttachment black{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
            const VkClearRect sides[2] = {{{{0, 0}, {side + 2, color->h}}, 0, 1}, {{{s32(color->w - side - 2), 0}, {side + 2, color->h}}, 0, 1}};
            if (side) vkCmdClearAttachments(c, 1, &black, 2, sides);
            return;
        }
        VkClearAttachment a[2]; u32 n = 0;
        if (k.flags & 0xF0) {
            a[n] = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
            for (int i = 0; i < 4; i++) a[n].clearValue.color.float32[i] = float(k.color >> (i == 3 ? 24 : 16 - 8 * i) & 255) / 255;
            n++;
        }
        if (depth && (k.flags & 3)) {
            a[n] = {VkImageAspectFlags((k.flags & 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (k.flags & 2 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)), 0, {}};
            a[n++].clearValue.depthStencil = {std::clamp(k.z, 0.0f, 1.0f), k.stencil & 255};
        }
        const VkClearRect r{scaled(k.rect, *color), 0, 1};
        // All of it: a new pass that starts out cleared. Clearing inside a pass is a draw to some graphics cards. A player's
        // Intel HD 620 showed black boxes of the last clear on the loading screens (CrazyTaxi3Recomp #4), which this should
        // prevent; it could not be tried on such a card.
        if (n && !r.rect.offset.x && !r.rect.offset.y && r.rect.extent.width == color->w && r.rect.extent.height == color->h && (!depth || (depth->w == color->w && depth->h == color->h))) {
            end();
            begin(a, n);
            return;
        }
        if (n && r.rect.extent.width && r.rect.extent.height) vkCmdClearAttachments(c, n, a, 1, &r);
    }
    void copy(const Copy& k) {
        end();
        GpuTarget& a = target(c, k.from, k.from.addr);
        GpuTarget& b = target(c, k.to, k.to.addr);
        if (a.depth != b.depth || &a == &b) return;
        to_layout(c, a, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        to_layout(c, b, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const s32 dr[4] = {k.dst[0], k.dst[1], k.src[2], k.src[3]};
        const VkRect2D s = scaled(k.src, a), d = scaled(dr, b);
        VkImageBlit r{};
        const VkImageAspectFlags as = a.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        r.srcSubresource = r.dstSubresource = {as, 0, 0, 1};
        r.srcOffsets[0] = {s.offset.x, s.offset.y, 0}; r.srcOffsets[1] = {s.offset.x + s32(s.extent.width), s.offset.y + s32(s.extent.height), 1};
        r.dstOffsets[0] = {d.offset.x, d.offset.y, 0}; r.dstOffsets[1] = {d.offset.x + s32(d.extent.width), d.offset.y + s32(d.extent.height), 1};
        vkCmdBlitImage(c, a.image, a.layout, b.image, b.layout, 1, &r, VK_FILTER_NEAREST);
    }

    VkDeviceSize xf_at = 0, li_at = 0, px_at = 0, mt_at = 0, xf_step = 0, li_step = 0, px_step = 0, mt_step = 0;
    bool general = false, ever_general = false;  // the bound pipeline is, any was
    u32 bound_pipeline = ~0u;
    VkPipeline last = VK_NULL_HANDLE;
    u64 bound_textures = 0;
    void draw(const Draw& d) {
        // What it reads from other render targets must be readable, which cannot happen inside a pass.
        for (auto& t : d.texture) {
            if (t.kind != TextureRef::Target) continue;
            auto i = targets.find(t.id);
            if (i == targets.end()) continue;
            if (t.id == at.color.addr || t.id == at.depth.addr) {  // reads what it draws to: from a copy
                end();
                GpuTarget& s = i->second;
                TargetDesc cd = s.desc;
                GpuTarget& k = target(c, cd, t.id | 1);
                to_layout(c, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                to_layout(c, k, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkImageCopy r{};
                r.srcSubresource = r.dstSubresource = {VkImageAspectFlags(s.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
                r.extent = {s.w, s.h, 1};
                vkCmdCopyImage(c, s.image, s.layout, k.image, k.layout, 1, &r);
                to_layout(c, k, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            } else if (i->second.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                end();
                to_layout(c, i->second, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
        begin();
        if (!rendering) return;
        const PipelineKey& k = f.pipelines[d.pipeline];
        if (d.pipeline != bound_pipeline) {
            bound_pipeline = d.pipeline;
            static const bool always = std::getenv("DUKEBOX_GENERAL");  // to compare the two
            VkPipeline p = always ? VK_NULL_HANDLE : pipeline_if_made(k);
            general = !p;
            if (general) { p = pipeline(general_key(k)); ever_general = true; }
            if (!p) { bound_pipeline = ~0u; return; }
            if (p != last) vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, last = p);
        }
        const VkRect2D sc = scaled(d.scissor, *color, int(f.transforms[d.transform].view[1]));
        if (!sc.extent.width || !sc.extent.height) return;
        vkCmdSetScissor(c, 0, 1, &sc);
        const DepthStencil& ds = d.ds;
        vkCmdSetDepthTestEnable(c, ds.test); vkCmdSetDepthWriteEnable(c, ds.write); vkCmdSetDepthCompareOp(c, VkCompareOp(ds.func));
        vkCmdSetStencilTestEnable(c, ds.stencil);
        vkCmdSetStencilOp(c, VK_STENCIL_FACE_FRONT_AND_BACK, VkStencilOp(ds.sfail), VkStencilOp(ds.spass), VkStencilOp(ds.szfail), VkCompareOp(ds.sfunc));
        vkCmdSetStencilCompareMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, ds.smask); vkCmdSetStencilWriteMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, ds.swmask);
        vkCmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, ds.sref);
        vkCmdSetCullMode(c, ds.cull ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE);  // "front" is whatever Direct3D culls
        vkCmdSetFrontFace(c, ds.cull == 1 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
        vkCmdSetDepthBias(c, d.bias, 0, d.slope);
        float bc[4];
        for (int i = 0; i < 4; i++) bc[i] = float(d.blend_color >> (i == 3 ? 24 : 16 - 8 * i) & 255) / 255;
        vkCmdSetBlendConstants(c, bc);

        const u32 off[4] = {u32(xf_at + d.transform * xf_step), u32(li_at + d.light * li_step), u32(px_at + d.pixel * px_step), u32(mt_at + d.pipeline * mt_step)};
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &pass->set, 4, off);

        const u64 th = XXH3_64bits(d.texture, sizeof d.texture) | 1;
        if (th != bound_textures) {
            bound_textures = th;
            VkDescriptorImageInfo info[12];
            for (u32 i = 0; i < 12; i++) info[i] = {sampler({1, 1, 1, 1, 1, 0, 1, 0, 0, 0, 0}), dummy[i / 4].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            for (u32 s = 0; s < 4; s++) {
                const TextureRef& t = d.texture[s];
                const u32 slot = (t.dims == 3 ? 4 : t.dims == 6 ? 8 : 0) + s;
                if (t.kind == TextureRef::Texture) {
                    if (auto i = textures.find(t.id); i != textures.end()) info[slot] = {sampler(t.sampler), i->second.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                } else if (t.kind == TextureRef::Target) {
                    const u32 id = t.id == at.color.addr || t.id == at.depth.addr ? t.id | 1 : t.id;
                    if (auto i = targets.find(id); i != targets.end()) info[slot] = {sampler(t.sampler), i->second.sample, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                }
            }
            VkWriteDescriptorSet w[3];
            for (u32 i = 0; i < 3; i++) {
                w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w[i].dstBinding = i * 4; w[i].descriptorCount = 4; w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[i].pImageInfo = info + i * 4;
            }
            vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 3, w);
        }
        VkBuffer b[std::size(kAttributes)]; VkDeviceSize o[std::size(kAttributes)], strides[std::size(kAttributes)];
        if (general) {
            u32 n = 0;
            for (u32 i : kAttributes) {
                const auto& a = k.attr[i];
                const bool used = a.format != VertexFormat::None;
                b[n] = used ? static_cast<VkBuffer>(f.chunks[d.stream[a.stream].chunk].buffer) : constants.buffer;
                o[n] = used ? d.stream[a.stream].offset + a.offset : i == 3 ? 48 : i == 1 || i == 4 ? 52 : 0;
                strides[n++] = used ? k.stride[a.stream] : 0;
            }
            vkCmdBindVertexBuffers2(c, 0, n, b, o, nullptr, strides);
            vkCmdSetPrimitiveTopology(c, topology_of(k.topology & 0x7F));
            if (free_blending) {
                const VkPipelineColorBlendAttachmentState ba = blending(k);
                const VkColorBlendEquationEXT e{ba.srcColorBlendFactor, ba.dstColorBlendFactor, ba.colorBlendOp, ba.srcAlphaBlendFactor, ba.dstAlphaBlendFactor, ba.alphaBlendOp};
                vkCmdSetColorBlendEnableEXT(c, 0, 1, &ba.blendEnable);
                vkCmdSetColorBlendEquationEXT(c, 0, 1, &e);
                vkCmdSetColorWriteMaskEXT(c, 0, 1, &ba.colorWriteMask);
            }
        } else {
            for (int i = 0; i < 4; i++) {
                const bool used = k.stride[i] || i == 0;
                b[i] = used ? static_cast<VkBuffer>(f.chunks[d.stream[i].chunk].buffer) : constants.buffer;
                o[i] = used ? d.stream[i].offset : 0;
            }
            b[4] = constants.buffer; o[4] = 0;
            vkCmdBindVertexBuffers(c, 0, 5, b, o);
        }
        vkCmdBindIndexBuffer(c, static_cast<VkBuffer>(f.chunks[d.index.chunk].buffer), d.index.offset, k.topology & 0x80 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(c, d.count, 1, 0, 0, 0);
    }
};

// ---- in-between pictures ----
// The last frame's transforms, found again by what was drawn with them.
struct Before { std::vector<TransformBlock> transforms; std::unordered_multimap<u64, u32> by_identity; } before;

void remember(const Frame& f) {
    before.transforms = f.transforms;
    before.by_identity.clear();
    before.by_identity.reserve(f.draws.size());
    for (auto& d : f.draws) before.by_identity.emplace(d.identity, d.transform);
}
float size3(const Mat4& m) {
    const float* a = m.m;
    return a[0] * (a[5] * a[10] - a[6] * a[9]) - a[1] * (a[4] * a[10] - a[6] * a[8]) + a[2] * (a[4] * a[9] - a[5] * a[8]);
}
// Halfway from `a` to `b`, or `b` when the two can't be the same thing a moment apart.
void halfway(const TransformBlock& a, TransformBlock* b) {
    auto mix = [](const Mat4& x, const Mat4& y) { Mat4 r; for (int i = 0; i < 16; i++) r.m[i] = (x.m[i] + y.m[i]) * 0.5f; return r; };
    const Mat4 m = mix(a.modelview[0], b->modelview[0]);
    const float now3 = size3(b->modelview[0]), then3 = size3(a.modelview[0]), mid3 = size3(m);
    if (now3 * then3 <= 0 || mid3 / now3 < 0.7f || mid3 / now3 > 1.4f) return;  // turned too far: mixing would shrink it
    for (int i = 0; i < 4; i++) b->modelview[i] = mix(a.modelview[i], b->modelview[i]);
    b->clip = mix(a.clip, b->clip);
    for (int i = 0; i < 4; i++) b->texture[i] = mix(a.texture[i], b->texture[i]);
}
u32 world_draws, matched_draws;  // of the last in-between picture
std::vector<TransformBlock> in_between(const Frame& f) {
    world_draws = matched_draws = 0;
    std::vector<TransformBlock> t = f.transforms;
    std::vector<u8> done(t.size());
    for (auto& d : f.draws) {
        if (done[d.transform]) continue;
        done[d.transform] = 1;
        if (f.pipelines[d.pipeline].vs[0]) continue;  // drawn in pixels
        const float* p = &t[d.transform].modelview[0].m[12];
        float best = 1e30f;
        const TransformBlock* from = nullptr;
        for (auto [i, end] = before.by_identity.equal_range(d.identity); i != end; ++i) {  // several of the same: the nearest
            const TransformBlock& o = before.transforms[i->second];
            const float* q = &o.modelview[0].m[12];
            const float far = (p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]);
            if (far < best) { best = far; from = &o; }
        }
        // A jump of more than a third of the distance to it is a cut or another thing, not movement.
        const float away = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
        world_draws++;
        if (from && best <= std::max(settings.jump * settings.jump, away * 0.11f)) matched_draws++;
        else if (settings.explain) log("not blended: identity %llX, %u indices, %s, %.2f of %.2f away", (unsigned long long)d.identity, d.count, from ? "moved" : "new", std::sqrt(best), std::sqrt(away));
        if (from && best <= std::max(settings.jump * settings.jump, away * 0.11f)) halfway(*from, &t[d.transform]);
    }
    settings.explain = false;
    return t;
}

void record(PerFrame& p, Pass& s, const std::vector<TransformBlock>& transforms, bool uploads, bool unseen = false) {
    const Frame& f = p.frame;
    const VkCommandBuffer c = s.cmd;
    Recorder r{c, f};
    const VkDeviceSize ua = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
    r.xf_step = align(sizeof(TransformBlock), ua); r.li_step = align(sizeof(LightBlock), ua); r.px_step = align(sizeof(PixelBlock), ua); r.mt_step = align(sizeof(MaterialBlock), ua);
    r.li_at = r.xf_step * transforms.size();
    r.px_at = r.li_at + r.li_step * f.lights.size();
    r.mt_at = r.px_at + r.px_step * f.pixels.size();
    if (grow(s.uniforms, r.mt_at + r.mt_step * f.pipelines.size() + 4096, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) {
        const VkDescriptorBufferInfo bi[4] = {{s.uniforms.buffer, 0, sizeof(TransformBlock)}, {s.uniforms.buffer, 0, sizeof(LightBlock)}, {s.uniforms.buffer, 0, sizeof(PixelBlock)}, {s.uniforms.buffer, 0, sizeof(MaterialBlock)}};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = s.set; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        for (u32 i = 0; i < 4; i++) { w.dstBinding = i; w.pBufferInfo = &bi[i]; vkUpdateDescriptorSets(device, 1, &w, 0, nullptr); }
    }
    for (size_t i = 0; i < transforms.size(); i++) {
        TransformBlock x = transforms[i];
        const Fit k = fit(int(x.view[1]));
        x.view[0] = k.scale; x.view[1] = k.offset; x.view[3] *= settings.render_scale;
        memcpy(s.uniforms.map + r.xf_at + i * r.xf_step, &x, sizeof x);
    }
    for (size_t i = 0; i < f.lights.size(); i++) memcpy(s.uniforms.map + r.li_at + i * r.li_step, &f.lights[i], sizeof(LightBlock));
    for (size_t i = 0; i < f.pixels.size(); i++) memcpy(s.uniforms.map + r.px_at + i * r.px_step, &f.pixels[i], sizeof(PixelBlock));
    for (size_t i = 0; i < f.pipelines.size(); i++) {
        MaterialBlock b{};
        memcpy(b.vs, f.pipelines[i].vs, sizeof f.pipelines[i].vs); memcpy(b.ps, f.pipelines[i].ps, sizeof f.pipelines[i].ps);
        for (u32 a : kAttributes) if (const VertexFormat vf = f.pipelines[i].attr[a].format; is_floats(vf)) b.missing |= u32(int(VertexFormat::Float4) - int(vf)) << (a * 2);
        memcpy(s.uniforms.map + r.mt_at + i * r.mt_step, &b, sizeof b);
    }

    VkDeviceSize bytes = 0;
    if (uploads) for (auto& u : f.uploads) bytes = align(bytes, 16) + u.data.size();
    if (!uploads) {}
    else if (bytes) {
        grow(p.staging, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        VkDeviceSize at = 0;
        for (auto& u : f.uploads) {
            at = align(at, 16);
            memcpy(p.staging.map + at, u.data.data(), u.data.size());
            upload(c, u, at);
            at += u.data.size();
        }
    } else for (auto& u : f.uploads) upload(c, u, 0);

    // Of a frame nobody will see, only what later ones may use is made: textures and pictures other than the screen.
    bool idle = false;
    for (auto& k : f.commands) if (!idle || k.kind == Command::Target) switch (k.kind) {
        case Command::Target: r.end(); r.at = f.targets[k.index]; idle = unseen && r.at.color.addr == f.show.addr; break;
        case Command::Clear: r.clear(f.clears[k.index]); break;
        case Command::Copy: r.copy(f.copies[k.index]); break;
        case Command::Draw: r.draw(f.draws[k.index]); break;
    }
    r.end();
    general_frames += r.ever_general;
}

// ---- the screen ----
bool free_running = false;  // more pictures a second than the display has: don't wait for it
void drop_swapchain() {
    for (auto s : swap_done) vkDestroySemaphore(device, s, nullptr);
    for (auto v : swap_views) vkDestroyImageView(device, v, nullptr);
    swap_done.clear();
    swap_views.clear();
}
void make_screen_pipelines(VkFormat format) {
    if (screen_format == format) return;
    for (auto& p : screen_pipeline) if (p) vkDestroyPipeline(device, p, nullptr);
    screen_format = format;
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = screen_vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = screen_fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2; dy.pDynamicStates = dynamic;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &format;
    for (int blend = 0; blend < 2; blend++) {
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 15; ba.blendEnable = blend != 0;
        ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;  // premultiplied
        ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1; cb.pAttachments = &ba;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp; gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms; gp.pColorBlendState = &cb; gp.pDynamicState = &dy; gp.layout = screen_layout;
        check(vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gp, nullptr, &screen_pipeline[blend]), "vkCreateGraphicsPipelines");
    }
}
void view_images(VkFormat format) {
    for (VkImage im : swap_images) {
        VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        v.image = im; v.viewType = VK_IMAGE_VIEW_TYPE_2D; v.format = format; v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(device, &v, nullptr, &swap_views.emplace_back()), "vkCreateImageView");
    }
    make_screen_pipelines(format);
    swap_stale = false;
}
bool resize_flip() {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) return false;
    vkDeviceWaitIdle(device);
    drop_swapchain();
    std::string why;
    if (!flip->resize(u32(w), u32(h), &why)) { log("graphics: Direct3D 12: %s", why.c_str()); return false; }
    extent = {u32(w), u32(h)};
    swap_images = flip->images();
    view_images(FlipD3d12::kFormat);
    return true;
}
bool resize_flip_test(std::string* why) {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    return flip->resize(u32(std::max(w, 16)), u32(std::max(h, 16)), why);
}
bool make_swapchain() {
    if (flip) return resize_flip();
    VkSurfaceCapabilitiesKHR caps{};
    if (!check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &caps), "surface capabilities")) return false;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D e = caps.currentExtent;
    if (e.width == ~0u) e = {std::clamp(u32(w), caps.minImageExtent.width, caps.maxImageExtent.width), std::clamp(u32(h), caps.minImageExtent.height, caps.maxImageExtent.height)};
    if (!e.width || !e.height) return false;
    vkDeviceWaitIdle(device);
    u32 n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fs(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &n, fs.data());
    VkSurfaceFormatKHR pick = fs.at(0);
    for (auto& f : fs) if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { pick = f; break; }
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface, &n, nullptr);
    std::vector<VkPresentModeKHR> ms(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface, &n, ms.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!settings.vsync || free_running) for (auto want : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR}) if (std::find(ms.begin(), ms.end(), want) != ms.end()) { mode = want; break; }
    VkSwapchainCreateInfoKHR i{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    i.surface = surface;
    i.minImageCount = std::max(3u, caps.minImageCount);
    if (caps.maxImageCount) i.minImageCount = std::min(i.minImageCount, caps.maxImageCount);
    i.imageFormat = pick.format; i.imageColorSpace = pick.colorSpace; i.imageExtent = e; i.imageArrayLayers = 1;
    i.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    i.preTransform = caps.currentTransform;
    i.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    i.presentMode = mode; i.clipped = VK_TRUE; i.oldSwapchain = swapchain;
    VkSwapchainKHR fresh = VK_NULL_HANDLE;
    if (!check(vkCreateSwapchainKHR(device, &i, nullptr, &fresh), "vkCreateSwapchainKHR")) return false;
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
    drop_swapchain();
    swapchain = fresh;
    extent = e;
    vkGetSwapchainImagesKHR(device, swapchain, &n, nullptr);
    swap_images.resize(n);
    vkGetSwapchainImagesKHR(device, swapchain, &n, swap_images.data());
    swap_done.resize(n);
    const VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto& s : swap_done) vkCreateSemaphore(device, &si, nullptr, &s);
    view_images(pick.format);
    return true;
}

// The newest of the images over the picture, on the card.
void update_overlays(VkCommandBuffer c) {
    for (int n = 0; n < kOverlays; n++) {
        OverTexture& o = over_textures[n];
        Buffer b;
        {
            std::lock_guard l(mutex);
            Over& from = overs[n];
            if (from.seq == o.seq) continue;
            o.seq = from.seq; o.x = from.x; o.y = from.y;
            drop_later(o.t);
            o.t = {};
            if (!from.w) continue;
            b = make_buffer(VkDeviceSize(from.w) * from.h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            memcpy(b.map, from.px.data(), size_t(from.w) * from.h * 4);
            o.t = make_texture(VK_FORMAT_R8G8B8A8_UNORM, 2, u32(from.w), u32(from.h), 1, 1);
        }
        barrier(c, o.t.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy k{};
        k.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        k.imageExtent = {o.t.w, o.t.h, 1};
        vkCmdCopyBufferToImage(c, b.buffer, o.t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &k);
        barrier(c, o.t.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        now->garbage.push_back([b]() mutable { drop(b); });
    }
}
// The picture and what lies over it, into a view of the window's size.
void compose(VkCommandBuffer c, VkImageView to, u32 w, u32 h, const GpuTarget* t) {
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = to; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color = {{0, 0, 0, 1}};
    VkRenderingInfo r{VK_STRUCTURE_TYPE_RENDERING_INFO};
    r.renderArea.extent = {w, h}; r.layerCount = 1; r.colorAttachmentCount = 1; r.pColorAttachments = &ca;
    vkCmdBeginRendering(c, &r);
    const VkViewport vp{0, 0, float(w), float(h), 0, 1};
    vkCmdSetViewport(c, 0, 1, &vp);
    vkCmdSetScissor(c, 0, 1, &r.renderArea);
    auto image = [&](VkImageView v, float iw, float ih, float x, float y, float dw, float dh, bool blend) {
        const VkDescriptorImageInfo info{screen_sampler, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &info;
        const float push[8] = {x / float(w) * 2 - 1, y / float(h) * 2 - 1, (x + dw) / float(w) * 2 - 1, (y + dh) / float(h) * 2 - 1, iw / dw, ih / dh, 1 / iw, 1 / ih};
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, screen_pipeline[blend]);
        vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, screen_layout, 0, 1, &wr);
        vkCmdPushConstants(c, screen_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
        vkCmdDraw(c, 4, 1, 0, 0);
    };
    if (t) {
        const float a = is_screen(t->desc) ? shape : 4.0f / 3, ww = float(w), wh = float(h);
        const float dw = std::round(std::min(ww, wh * a)), dh = std::round(std::min(wh, ww / a));
        image(t->view, float(t->w), float(t->h), std::floor((ww - dw) / 2), std::floor((wh - dh) / 2), dw, dh, false);
    }
    for (auto& o : over_textures) if (o.t.image) image(o.t.view, float(o.t.w), float(o.t.h), float(o.x), float(o.y), float(o.t.w), float(o.t.h), true);
    vkCmdEndRendering(c);
}
void window_size(u32* w, u32* h) {
    int a = 0, b = 0;
    if (window) SDL_GetWindowSizeInPixels(window, &a, &b);
    *w = u32(a); *h = u32(b);
}
void choose_shape(const Frame& f) {
    if (f.show.width) { screen_w = f.show.width; screen_h = f.show.height; }
    float a = 4.0f / 3;
    if (settings.expanded) {
        u32 w, h;
        window_size(&w, &h);
        a = settings.shape > 0 ? settings.shape.load() : w && h ? float(w) / float(h) : a;
        a = std::clamp(a, 4.0f / 3, settings.widest.load());
    }
    shape = a;
    picture_shape = a;
}

// Puts what the pass drew on the screen, waiting for the display when it is in step with it.
void present(PerFrame& p, Pass& s, bool last) {
    const VkCommandBuffer c = s.cmd;
    const Frame& f = p.frame;
    u32 image = 0;
    bool show = false;
    if (window && !(SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)) {
        for (int tries = 0; tries < 2 && !show; tries++) {
            if (swap_stale && !make_swapchain()) break;
            if (flip) { image = flip->next(); show = true; break; }
            const VkResult r = vkAcquireNextImageKHR(device, swapchain, 1000000000, s.acquired, VK_NULL_HANDLE, &image);
            if (r == VK_ERROR_OUT_OF_DATE_KHR) { swap_stale = true; continue; }
            if (r == VK_SUBOPTIMAL_KHR) swap_stale = true;
            show = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
            if (!show) break;
        }
    }
    GpuTarget* t = f.show.addr ? &target(c, f.show, f.show.addr) : nullptr;
    if (t) to_layout(c, *t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    update_overlays(c);
    Buffer read;
    u32 rw = 0, rh = 0;
    Image* cap = nullptr;
    { std::lock_guard l(mutex); if (last != capture_between) cap = capture_to; }
    if (cap && t) {
        VkImage from = t->image;
        rw = t->w; rh = t->h;
        window_size(&rw, &rh);
        if (capture_window && rw && screen_format) {
            GpuTarget o;
            VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            i.imageType = VK_IMAGE_TYPE_2D; i.format = screen_format; i.extent = {rw, rh, 1}; i.mipLevels = i.arrayLayers = 1; i.samples = VK_SAMPLE_COUNT_1_BIT;
            i.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            VmaAllocationCreateInfo a{};
            a.usage = VMA_MEMORY_USAGE_AUTO;
            check(vmaCreateImage(vma, &i, &a, &o.image, &o.memory, nullptr), "vmaCreateImage");
            VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            v.image = o.image; v.viewType = VK_IMAGE_VIEW_TYPE_2D; v.format = i.format; v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            check(vkCreateImageView(device, &v, nullptr, &o.view), "vkCreateImageView");
            o.sample = o.view;
            barrier(c, o.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            compose(c, o.view, rw, rh, t);
            barrier(c, o.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            from = o.image;
            drop_later(o);
        } else {
            rw = t->w; rh = t->h;
            to_layout(c, *t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        }
        read = make_buffer(VkDeviceSize(rw) * rh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        VkBufferImageCopy k{};
        k.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        k.imageExtent = {rw, rh, 1};
        vkCmdCopyImageToBuffer(c, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read.buffer, 1, &k);
        to_layout(c, *t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (show) {
        const VkImage to = swap_images[image];
        barrier(c, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        compose(c, swap_views[image], extent.width, extent.height, t);
        barrier(c, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, flip ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, flip != nullptr);
    }
    vkCmdWriteTimestamp2(c, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, s.times, 1);
    check(vkEndCommandBuffer(c), "vkEndCommandBuffer");
    VkCommandBufferSubmitInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    ci.commandBuffer = c;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, done{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1; si.pCommandBufferInfos = &ci;
    if (show && !flip) {
        wait.semaphore = s.acquired; wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        done.semaphore = swap_done[image]; done.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.waitSemaphoreInfoCount = si.signalSemaphoreInfoCount = 1; si.pWaitSemaphoreInfos = &wait; si.pSignalSemaphoreInfos = &done;
    }
    check(vkQueueSubmit2(queue, 1, &si, s.fence), "vkQueueSubmit2");
    s.used = true;
    if (show && flip) {
        if (!flip->show(image, s.fence, settings.vsync && !free_running)) swap_stale = true;
    } else if (show) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &swap_done[image]; pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &image;
        const VkResult r = vkQueuePresentKHR(queue, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) swap_stale = true;
        else check(r, "vkQueuePresentKHR");
    }
    if (read.buffer) {
        vkWaitForFences(device, 1, &s.fence, VK_TRUE, ~0ull);
        cap->width = int(rw); cap->height = int(rh);
        cap->rgba.assign(read.map, read.map + size_t(rw) * rh * 4);
        const bool swap = !(capture_window && screen_format == VK_FORMAT_R8G8B8A8_UNORM);
        for (size_t i = 0; i < cap->rgba.size(); i += 4) { if (swap) std::swap(cap->rgba[i], cap->rgba[i + 2]); cap->rgba[i + 3] = 255; }
        drop(read);
        { std::lock_guard l(mutex); capture_to = nullptr; capture_done = true; }
        changed.notify_all();
    }
}

void reclaim(PerFrame& p) {
    for (Pass& s : p.pass) {
        if (!s.used) continue;
        s.used = false;
        vkWaitForFences(device, 1, &s.fence, VK_TRUE, ~0ull);
        u64 t[2] = {};
        if (vkGetQueryPoolResults(device, s.times, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            std::lock_guard l(mutex);
            totals.gpu_ms = totals.gpu_ms * 0.9f + 0.1f * float(double(t[1] - t[0]) * props.limits.timestampPeriod * 1e-6);
        }
    }
    for (auto& g : p.garbage) g();
    p.garbage.clear();
    p.frame.clear();
}

void begin(Pass& s) {
    pass = &s;
    vkResetFences(device, 1, &s.fence);
    vkResetCommandPool(device, s.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s.cmd, &bi);
    vkCmdResetQueryPool(s.cmd, s.times, 0, 2);
    vkCmdWriteTimestamp2(s.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, s.times, 0);
}
float display_rate() {
    static float rate = 60;
    static u32 age = 0;
    if (window && age++ % 60 == 0)
        if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)); m && m->refresh_rate > 0) rate = m->refresh_rate;
    return rate;
}
void recycle(std::deque<PerFrame*>& flying) {
    while (flying.size() > 1) {
        PerFrame* o = flying.front();
        flying.pop_front();
        reclaim(*o);
        { std::lock_guard l(mutex); free_frames.push_back(o); }
        changed.notify_all();
    }
}
void finish(Pass& s) {  // hands the work to the card without showing anything
    vkCmdWriteTimestamp2(s.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, s.times, 1);
    check(vkEndCommandBuffer(s.cmd), "vkEndCommandBuffer");
    VkCommandBufferSubmitInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    ci.commandBuffer = s.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1; si.pCommandBufferInfos = &ci;
    check(vkQueueSubmit2(queue, 1, &si, s.fence), "vkQueueSubmit2");
    s.used = true;
}
// The game takes one step per frame it hands over, so waiting for a slow computer would slow the game down. Instead the
// frame rate gives way: first the pictures in between are left out for a while, then whole frames go undrawn.
class Pace {
public:
    // Before each frame: how long it has been waiting to be drawn.
    void waited(double ms, double due) {
        behind_ = ms > 0.4 * due;
        frames_++;
        if (behind_ && doubled_ && ++late_ >= 3) {
            const auto t = std::chrono::steady_clock::now();
            rest_ = t - resume_ < std::chrono::seconds(10) ? std::min(rest_ * 2, 64) : 2;
            resume_ = t + std::chrono::seconds(rest_);
            late_ = 0;
        }
        if (frames_ >= 60) frames_ = late_ = 0;
    }
    bool behind() const { return behind_; }
    bool may_double() const { return std::chrono::steady_clock::now() >= resume_; }
    void drew(bool doubled) { doubled_ = doubled; }
private:
    std::chrono::steady_clock::time_point resume_{};
    int frames_ = 0, late_ = 0, rest_ = 2;
    bool behind_ = false, doubled_ = false;
};
// Can a frame go undrawn? Not when it keeps something of the screen for later.
bool can_skip(const Frame& f) {
    if (!f.copies.empty()) return false;
    const SetTarget* at = nullptr;
    for (auto& k : f.commands) {
        if (k.kind == Command::Target) at = &f.targets[k.index];
        else if (k.kind == Command::Draw && at && at->color.addr != f.show.addr)
            for (auto& t : f.draws[k.index].texture) if (t.kind == TextureRef::Target && t.id == f.show.addr) return false;
    }
    return true;
}
void render_loop() {
    using clock = std::chrono::steady_clock;
    std::deque<PerFrame*> flying;
    clock::time_point arrived{};
    Pace pace;
    int skipped = 0;
    const char* const test = std::getenv("DUKEBOX_PICTURE_MS");  // makes every picture take longer, to see how that is handled
    const int extra = test ? std::atoi(test) : 0;
    for (;;) {
        PerFrame* p;
        {
            std::unique_lock l(mutex);
            changed.wait(l, [] { return quit || !queued.empty(); });
            if (quit) break;
            p = queued.front();
            queued.pop_front();
        }
        now = p;
        const auto t0 = clock::now();
        const double since = std::chrono::duration<double, std::milli>(t0 - arrived).count();
        const bool steady = since < 40;  // the game shows a frame every 16.7 ms
        arrived = t0;
        choose_shape(p->frame);
        pace.waited(std::chrono::duration<double, std::milli>(t0 - p->handed_over).count(), double(frame_period()) * 1e-6);
        if (pace.behind() && skipped < 3 && can_skip(p->frame)) {
            skipped++;
            pace.drew(false);
            begin(p->pass[1]);
            record(*p, p->pass[1], p->frame.transforms, true, true);
            finish(p->pass[1]);
            remember(p->frame);
            { std::lock_guard l(mutex); totals.frames++; }
            flying.push_back(p);
            recycle(flying);
            continue;
        }
        skipped = 0;
        const float hz = display_rate();
        const int want = settings.in_between;
        const bool between = steady && pace.may_double() && !before.transforms.empty() && (want == 2 || (want == 1 && hz > 100));
        if (const bool f = between && hz < 100; f != free_running) { free_running = f; swap_stale = true; }
        float ms = 0;
        if (between) {
            begin(p->pass[0]);
            const auto r0 = clock::now();
            record(*p, p->pass[0], in_between(p->frame), true);
            ms = std::chrono::duration<float, std::milli>(clock::now() - r0).count();
            if (extra) std::this_thread::sleep_for(std::chrono::milliseconds(extra));
            present(*p, p->pass[0], false);
            // Half a game frame later. A 120 Hz display keeps the time by itself.
            if (hz < 100 || hz > 125) std::this_thread::sleep_until(t0 + std::chrono::microseconds(8300));
        }
        begin(p->pass[1]);
        const auto r0 = clock::now();
        record(*p, p->pass[1], p->frame.transforms, !between);
        ms += std::chrono::duration<float, std::milli>(clock::now() - r0).count();
        if (extra) std::this_thread::sleep_for(std::chrono::milliseconds(extra));
        remember(p->frame);
        present(*p, p->pass[1], true);
        pace.drew(between);
        {
            std::lock_guard l(mutex);
            totals.frames++; totals.pictures += between ? 2 : 1;
            totals.blended = world_draws ? float(matched_draws) / float(world_draws) : 0; totals.draws = u32(p->frame.draws.size()); totals.vertices = p->frame.vertices;
            totals.textures = u32(textures.size());
            { std::lock_guard pl(pipeline_lock); totals.pipelines = u32(pipelines.size()); }
            totals.cpu_ms = totals.cpu_ms * 0.9f + ms * 0.1f;
        }
        flying.push_back(p);
        recycle(flying);
    }
    for (auto* p : flying) reclaim(*p);
}

VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* m, void*) {
    static std::unordered_map<std::string, int> seen;
    if (seen[m->pMessageIdName ? m->pMessageIdName : ""]++ < 3) log("vulkan: %s", m->pMessage);
    return VK_FALSE;
}
VkShaderModule module(const u32* code, size_t bytes) {
    VkShaderModuleCreateInfo i{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    i.codeSize = bytes; i.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    check(vkCreateShaderModule(device, &i, nullptr, &m), "vkCreateShaderModule");
    return m;
}
std::string cache_path(const char* name = "pipelines.bin") { return settings.cache_dir.empty() ? "" : settings.cache_dir + "/" + name; }
FILE* open_file(const std::string& path, const char* mode) {
#ifdef _WIN32
    const std::u8string u(path.begin(), path.end());
    return _wfopen(std::filesystem::path(u).c_str(), std::wstring(mode, mode + strlen(mode)).c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}
std::vector<u8> read_all(const std::string& path) {
    std::vector<u8> v;
    if (path.empty()) return v;
    if (FILE* in = open_file(path, "rb")) {
        u8 b[65536];
        for (size_t k; (k = std::fread(b, 1, sizeof b, in)) > 0;) v.insert(v.end(), b, b + k);
        std::fclose(in);
    }
    return v;
}
// Made before the game asks: general pipelines for the usual ways of blending, then what earlier sessions drew with.
void warm_up() {
    std::vector<PipelineKey> keys;
    const std::vector<u8> v = read_all(cache_path("states.bin"));
    if (v.size() >= 8 && !memcmp(v.data(), kStatesMagic, 8)) {
        keys.resize((v.size() - 8) / sizeof(PipelineKey));
        memcpy(keys.data(), v.data() + 8, keys.size() * sizeof(PipelineKey));
        log("graphics: preparing %zu materials from earlier", keys.size());
        std::stable_partition(keys.begin(), keys.end(), [](auto& k) { return k.general; });
    }
    constexpr u16 kAdd = 0x8006, kUsual[][2] = {{0, 0}, {0x302, 0x303}, {0x302, 1}, {1, 1}, {1, 0x303}, {0x306, 0x303}, {0, 1}};  // GL's numbers: source, destination
    for (size_t i = std::size(kUsual); i--;) {
        PipelineKey k{};
        k.stride[0] = 16;
        if (i) { k.blend = 1; k.blend_src = kUsual[i][0]; k.blend_dst = kUsual[i][1]; k.blend_op = kAdd; }
        k.color_mask = 15; k.has_depth = 1;
        for (u8 t : {0, 1, 3}) if (k.topology = t; t == 3 || !i) keys.insert(keys.begin(), general_key(k));
    }
    std::lock_guard l(pipeline_lock);
    for (auto& k : keys) if (pipelines_asked.insert(name_of(k)).second) pipelines_wanted.push_back(k);
    prepared_total = u32(pipelines_wanted.size());
}
}  // namespace

bool start(SDL_Window* w, std::string* error) {
    window = w;
    auto fail = [&](const char* m) { *error = m; return false; };
    if (volkInitialize() != VK_SUCCESS) return fail("This PC has no Vulkan driver.");
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3) return fail("The graphics driver is too old: Vulkan 1.3 is needed.");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = app.pEngineName = "Dukebox";
    app.apiVersion = VK_API_VERSION_1_3;
    std::vector<const char*> ext, layers;
    if (window) {
        u32 n = 0;
        const char* const* e = SDL_Vulkan_GetInstanceExtensions(&n);
        ext.assign(e, e + n);
    }
    if (settings.validation) { layers.push_back("VK_LAYER_KHRONOS_validation"); ext.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME); }
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    ii.enabledExtensionCount = u32(ext.size()); ii.ppEnabledExtensionNames = ext.data();
    ii.enabledLayerCount = u32(layers.size()); ii.ppEnabledLayerNames = layers.data();
    if (vkCreateInstance(&ii, nullptr, &instance) != VK_SUCCESS) return fail("Vulkan would not start.");
    volkLoadInstance(instance);
    if (settings.validation) {
        VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        m.pfnUserCallback = on_message;
        VkDebugUtilsMessengerEXT handle;
        vkCreateDebugUtilsMessengerEXT(instance, &m, nullptr, &handle);
    }
    if (window && !SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) return fail("The window can't show Vulkan graphics.");

    u32 n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(instance, &n, devs.data());
    int best = -1;
    for (auto p : devs) {
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(p, &pr);
        if (pr.apiVersion < VK_API_VERSION_1_3) continue;
        u32 q = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(p, &q, nullptr);
        std::vector<VkQueueFamilyProperties> qs(q);
        vkGetPhysicalDeviceQueueFamilyProperties(p, &q, qs.data());
        for (u32 i = 0; i < q; i++) {
            VkBool32 ok = VK_TRUE;
            if (surface) vkGetPhysicalDeviceSurfaceSupportKHR(p, i, surface, &ok);
            if (!(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !ok) continue;
            const int score = pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (score > best) { best = score; physical_device = p; family = i; props = pr; }
            break;
        }
    }
    if (best < 0) return fail("No graphics card with Vulkan 1.3 was found.");
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 more{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    vkGetPhysicalDeviceProperties2(physical_device, &more);
    log("graphics: %s, Vulkan %u.%u, driver %s %s", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), driver.driverName, driver.driverInfo);

    VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES}, f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have13}, f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    vkGetPhysicalDeviceFeatures2(physical_device, &have);
    f13.dynamicRendering = f13.synchronization2 = f13.shaderDemoteToHelperInvocation = VK_TRUE;
    f.features.samplerAnisotropy = have.features.samplerAnisotropy;
    f.features.fillModeNonSolid = have.features.fillModeNonSolid;
    f.features.textureCompressionBC = have.features.textureCompressionBC;
    if (!have.features.samplerAnisotropy) props.limits.maxSamplerAnisotropy = 1, settings.anisotropy = 1;
    const float one = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family; qi.queueCount = 1; qi.pQueuePriorities = &one;
    std::vector<const char*> dext{VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    u32 en = 0;
    vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> es(en);
    vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &en, es.data());
    auto offers = [&](const char* name) { return std::any_of(es.begin(), es.end(), [&](auto& x) { return !strcmp(x.extensionName, name); }); };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT fb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    if (offers(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT h{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 ask{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &h};
        vkGetPhysicalDeviceFeatures2(physical_device, &ask);
        free_blending = h.extendedDynamicState3ColorBlendEnable && h.extendedDynamicState3ColorBlendEquation && h.extendedDynamicState3ColorWriteMask;
    }
    if (free_blending) {
        dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
        fb.extendedDynamicState3ColorBlendEnable = fb.extendedDynamicState3ColorBlendEquation = fb.extendedDynamicState3ColorWriteMask = VK_TRUE;
        f13.pNext = &fb;
    }
    bool d3d12 = settings.present_d3d12 && window;
    if (d3d12) {
        d3d12 = offers(FlipD3d12::kNeeds);
        if (d3d12) dext.push_back(FlipD3d12::kNeeds);
        else log("graphics: Direct3D 12: the Vulkan driver can't share pictures with it");
    }
    if (window) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f};
    di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = u32(dext.size()); di.ppEnabledExtensionNames = dext.data();
    if (vkCreateDevice(physical_device, &di, nullptr, &device) != VK_SUCCESS) return fail("The graphics card lacks a feature that is needed.");
    volkLoadDevice(device);
    vkGetDeviceQueue(device, family, 0, &queue);
    if (d3d12) {
        // Tried out before the surface goes: a window belongs to one of the two.
        std::string why;
        vkDestroySurfaceKHR(instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
        flip = FlipD3d12::create(window, physical_device, device, &why);
        if (flip && !resize_flip_test(&why)) flip.reset();
        if (!flip) {
            log("graphics: Direct3D 12 can't be used, Vulkan shows the pictures: %s", why.c_str());
            if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) return fail("The window can't show Vulkan graphics.");
        }
    }
    log("graphics: shown with %s", shown_with());
    for (int i = 1; i <= int(VertexFormat::Short4); i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(physical_device, vertex_format(VertexFormat(i)), &fp);
        formats_ok[i] = fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
    }

    VmaVulkanFunctions fn{};
    fn.vkGetInstanceProcAddr = vkGetInstanceProcAddr; fn.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo ai{};
    ai.physicalDevice = physical_device; ai.device = device; ai.instance = instance; ai.vulkanApiVersion = VK_API_VERSION_1_3; ai.pVulkanFunctions = &fn;
    if (!check(vmaCreateAllocator(&ai, &vma), "vmaCreateAllocator")) return fail("Graphics memory could not be set up.");

    VkDescriptorSetLayoutBinding ub[4], tb[3];
    for (u32 i = 0; i < 4; i++) ub[i] = {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    for (u32 i = 0; i < 3; i++) {
        tb[i] = {i * 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 4; li.pBindings = ub;
    vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout);
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; li.bindingCount = 3; li.pBindings = tb;
    vkCreateDescriptorSetLayout(device, &li, nullptr, &texture_layout);
    const VkDescriptorSetLayout sets[2] = {set_layout, texture_layout};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = sets;
    vkCreatePipelineLayout(device, &pl, nullptr, &pipeline_layout);
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4 * 2 * kFrames};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 2 * kFrames; dp.poolSizeCount = 1; dp.pPoolSizes = &ps;
    vkCreateDescriptorPool(device, &dp, nullptr, &descriptor_pool);
    screen_vs = module(screen_vert, sizeof screen_vert);
    screen_fs = module(screen_frag, sizeof screen_frag);
    {
        const VkDescriptorSetLayoutBinding one_image{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        si.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; si.bindingCount = 1; si.pBindings = &one_image;
        vkCreateDescriptorSetLayout(device, &si, nullptr, &screen_set_layout);
        const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo sl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        sl.setLayoutCount = 1; sl.pSetLayouts = &screen_set_layout; sl.pushConstantRangeCount = 1; sl.pPushConstantRanges = &range;
        vkCreatePipelineLayout(device, &sl, nullptr, &screen_layout);
        VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
        sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(device, &sc, nullptr, &screen_sampler);
    }
    fixed_vs = module(fixed_vert, sizeof fixed_vert);
    pixel_fs = module(pixel_frag, sizeof pixel_frag);
    general_vs = module(general_fixed_vert, sizeof general_fixed_vert);
    general_fs = module(general_pixel_frag, sizeof general_pixel_frag);

    const std::vector<u8> saved = read_all(cache_path());
    VkPipelineCacheCreateInfo pc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pc.initialDataSize = saved.size(); pc.pInitialData = saved.data();
    vkCreatePipelineCache(device, &pc, nullptr, &pipeline_cache);

    constants = make_buffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    const float defaults[12] = {0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0};
    const u32 bytes[2] = {0xFFFFFFFF, 0};
    memcpy(constants.map, defaults, sizeof defaults);
    memcpy(constants.map + sizeof defaults, bytes, sizeof bytes);

    for (auto& f : frames) {
        for (Pass& p : f.pass) {
        VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        ci.queueFamilyIndex = family;
        vkCreateCommandPool(device, &ci, nullptr, &p.pool);
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.commandPool = p.pool; ca.commandBufferCount = 1;
        vkAllocateCommandBuffers(device, &ca, &p.cmd);
        const VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vkCreateFence(device, &fi, nullptr, &p.fence);
        const VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(device, &si, nullptr, &p.acquired);
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        da.descriptorPool = descriptor_pool; da.descriptorSetCount = 1; da.pSetLayouts = &set_layout;
        vkAllocateDescriptorSets(device, &da, &p.set);
        VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qp.queryType = VK_QUERY_TYPE_TIMESTAMP; qp.queryCount = 2;
        vkCreateQueryPool(device, &qp, nullptr, &p.times);
        }
        free_frames.push_back(&f);
    }
    {   // what is sampled where nothing is bound
        Pass& p = frames[0].pass[0];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(p.cmd, &bi);
        for (int i = 0; i < 3; i++) {
            dummy[i] = make_texture(VK_FORMAT_B8G8R8A8_UNORM, i == 1 ? 3 : i == 2 ? 6 : 2, 1, 1, 1, 1);
            barrier(p.cmd, dummy[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkClearColorValue v{{0, 0, 0, 1}};
            const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(p.cmd, dummy[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
            barrier(p.cmd, dummy[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        vkEndCommandBuffer(p.cmd);
        VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        s.commandBufferCount = 1; s.pCommandBuffers = &p.cmd;
        vkQueueSubmit(queue, 1, &s, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);
    }
    warm_up();
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency()), always = std::clamp(cores / 2, 1u, 12u);
    for (unsigned n = 0; n < std::max(always, std::min(cores, 16u)); n++) makers.emplace_back(make_pipelines, n >= always);
    worker = std::thread(render_loop);
    return true;
}

void shutdown() {
    if (!worker.joinable()) return;
    { std::scoped_lock l(mutex, pipeline_lock); quit = true; }
    changed.notify_all();
    pipeline_news.notify_all();
    worker.join();
    for (auto& m : makers) m.join();
    log("graphics: %zu materials made in %.1f s, the longest in %.0f ms; %llu of %llu frames used the general shaders", pipelines.size(), making.total / 1000, making.longest, (unsigned long long)general_frames, (unsigned long long)totals.frames);
    vkDeviceWaitIdle(device);
    if (flip) { drop_swapchain(); flip.reset(); }
    save_materials();
}
void save_materials() {
    static size_t saved = 0;
    if (cache_path().empty()) return;
    std::vector<PipelineKey> keys;
    { std::lock_guard l(pipeline_lock); keys = pipeline_keys; keys.insert(keys.end(), pipelines_wanted.begin(), pipelines_wanted.end()); }
    if (keys.size() == saved) return;
    saved = keys.size();
    // The old file is whole until the new one is.
    auto write = [](const std::string& path, std::initializer_list<std::pair<const void*, size_t>> parts) {
        FILE* out = open_file(path + ".new", "wb");
        if (!out) return;
        bool good = true;
        for (auto& [p, n] : parts) good &= std::fwrite(p, 1, n, out) == n;
        if (std::fclose(out) || !good) return;
        auto name = [](const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); };
        std::error_code e;
        std::filesystem::rename(name(path + ".new"), name(path), e);
    };
    write(cache_path("states.bin"), {{kStatesMagic, 8}, {keys.data(), keys.size() * sizeof(PipelineKey)}});
    size_t n = 0;
    vkGetPipelineCacheData(device, pipeline_cache, &n, nullptr);
    std::vector<u8> b(n);
    if (vkGetPipelineCacheData(device, pipeline_cache, &n, b.data()) == VK_SUCCESS) write(cache_path(), {{b.data(), n}});
}
Preparing preparing() {
    std::lock_guard l(pipeline_lock);
    const u32 left = u32(pipelines_wanted.size() + pipelines_begun.size());
    return {prepared_total - std::min(left, prepared_total), prepared_total};
}
void show_overlays() {
    Frame* f = frame_begin();
    f->clear();
    frame_submit(f);
}

Frame* frame_begin() {
    std::unique_lock l(mutex);
    changed.wait(l, [] { return quit || !free_frames.empty(); });
    if (quit) { l.unlock(); for (;;) std::this_thread::sleep_for(std::chrono::hours(1)); }
    PerFrame* p = free_frames.front();
    free_frames.pop_front();
    return &p->frame;
}
void frame_submit(Frame* f) {
    for (auto& p : frames) if (&p.frame == f) { std::lock_guard l(mutex); p.handed_over = std::chrono::steady_clock::now(); queued.push_back(&p); }
    changed.notify_all();
}
void* frame_alloc(Frame* f, u32 bytes, u32 al, BufferRef* ref) {
    constexpr u32 kChunk = 16u << 20;
    for (u32 i = 0; i < f->chunks.size(); i++) {
        Chunk& c = f->chunks[i];
        const u32 at = (c.used + al - 1) & ~(al - 1);
        if (u64(at) + bytes > c.size) continue;
        c.used = at + bytes;
        *ref = {i, at};
        return c.map + at;
    }
    const Buffer b = make_buffer(std::max(kChunk, bytes), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    f->chunks.push_back({b.map, u32(b.size), bytes, b.buffer, b.memory});
    *ref = {u32(f->chunks.size() - 1), 0};
    return b.map;
}
void pipeline_wanted(const PipelineKey& key) {
    PipelineKey k = key;
    const u64 h = name_of(k);
    std::lock_guard l(pipeline_lock);
    if (!pipelines_asked.insert(h).second) return;
    pipelines_wanted.push_front(k);  // before what an earlier session used
    if (PipelineKey g = general_key(k); pipelines_asked.insert(name_of(g)).second) pipelines_wanted.push_front(g);
    pipeline_news.notify_all();
}
bool vertex_format_supported(VertexFormat f) { return formats_ok[int(f)]; }

const char* shown_with() { return flip ? "Direct3D 12" : "Vulkan"; }

bool capture(Image* out, Capture what) {
    std::unique_lock l(mutex);
    capture_to = out; capture_done = false; capture_window = what == Capture::Window; capture_between = what == Capture::InBetween;
    return changed.wait_for(l, std::chrono::seconds(5), [] { return capture_done; }) || (capture_to = nullptr, false);
}
void set_overlay(int slot, std::vector<u32> px, int w, int h, int x, int y) {
    std::lock_guard l(mutex);
    if (slot < 0 || slot >= kOverlays || px.size() < size_t(w) * size_t(h)) return;
    if (!w && !overs[slot].w) return;
    overs[slot] = {std::move(px), w, h, x, y, overs[slot].seq + 1};
}
Stats stats() { std::lock_guard l(mutex); return totals; }

bool write_png(const std::string& path, const Image& m) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    static u32 table[256];
    if (!table[1]) for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1; table[i] = c; }
    auto chunk = [&](const char* name, const std::vector<u8>& d) {
        std::vector<u8> b(name, name + 4);
        b.insert(b.end(), d.begin(), d.end());
        u32 c = ~0u;
        for (u8 v : b) c = table[(c ^ v) & 255] ^ c >> 8;
        c = ~c;
        const u32 n = u32(d.size());
        const u8 h[4] = {u8(n >> 24), u8(n >> 16), u8(n >> 8), u8(n)}, t[4] = {u8(c >> 24), u8(c >> 16), u8(c >> 8), u8(c)};
        std::fwrite(h, 1, 4, f); std::fwrite(b.data(), 1, b.size(), f); std::fwrite(t, 1, 4, f);
    };
    const u8 sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::fwrite(sig, 1, 8, f);
    std::vector<u8> head;
    for (int v : {m.width, m.height}) for (int s = 24; s >= 0; s -= 8) head.push_back(u8(v >> s));
    for (u8 v : {8, 2, 0, 0, 0}) head.push_back(v);
    chunk("IHDR", head);
    std::vector<u8> raw;
    raw.reserve(size_t(m.width * 3 + 1) * m.height);
    for (int y = 0; y < m.height; y++) {
        raw.push_back(0);
        for (int x = 0; x < m.width; x++) { const u8* p = &m.rgba[size_t(y * m.width + x) * 4]; raw.insert(raw.end(), p, p + 3); }
    }
    std::vector<u8> z{0x78, 1};  // stored, not compressed
    u32 a = 1, b = 0;
    for (size_t i = 0; i < raw.size(); i += 65535) {
        const u32 n = u32(std::min<size_t>(65535, raw.size() - i));
        z.push_back(i + n == raw.size());
        for (u32 v : {n & 255, n >> 8, ~n & 255, ~n >> 8 & 255}) z.push_back(u8(v));
        z.insert(z.end(), raw.begin() + long(i), raw.begin() + long(i + n));
    }
    for (u8 v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    for (u32 v : {b >> 8, b & 255, a >> 8, a & 255}) z.push_back(u8(v));
    chunk("IDAT", z);
    chunk("IEND", {});
    return std::fclose(f) == 0;
}

}  // namespace duke::gpu
