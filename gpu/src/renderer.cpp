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
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "dukebox/gpu.h"
#include "fixed_vert.h"
#include "frame.h"
#include "pixel_frag.h"

namespace duke::gpu {

Settings settings;

namespace {
constexpr int kFrames = 3;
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
struct PerFrame {
    Frame frame;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    Buffer uniforms, staging;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkQueryPool times = VK_NULL_HANDLE;
    bool timed = false;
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
VkExtent2D extent;
std::vector<VkImage> swap_images;
std::vector<VkSemaphore> swap_done;
bool swap_stale = true;
VkPhysicalDeviceProperties props;
bool formats_ok[32];

VkDescriptorSetLayout set_layout, texture_layout;
VkPipelineLayout pipeline_layout;
VkDescriptorPool descriptor_pool;
VkShaderModule fixed_vs, pixel_fs;
VkPipelineCache pipeline_cache;
Buffer constants;
Texture dummy[3];
std::unordered_map<u64, VkPipeline> pipelines;
std::unordered_map<u64, VkSampler> samplers;
std::unordered_map<u32, Texture> textures;
std::unordered_map<u32, GpuTarget> targets;

PerFrame frames[kFrames];
std::mutex mutex;
std::condition_variable changed;
std::deque<PerFrame*> free_frames, queued;
std::thread worker;
bool quit;
Image* capture_to;
bool capture_done;
Stats totals{};
PerFrame* now;  // the frame being recorded: garbage goes with it

bool check(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return true;
    if (r == VK_ERROR_DEVICE_LOST) fatal("The graphics card stopped responding (%s).", what);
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

void barrier(VkCommandBuffer c, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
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
    const u32 w = std::max(1u, u32(std::lround(d.width * settings.render_scale))), h = std::max(1u, u32(std::lround(d.height * settings.render_scale)));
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
VkPipeline pipeline(PipelineKey k) {
    k.topology &= 0x7F;
    const u64 h = XXH3_64bits(&k, sizeof k);
    if (auto i = pipelines.find(h); i != pipelines.end()) return i->second;

    VkSpecializationMapEntry ve[10], pe[51];
    for (u32 i = 0; i < 10; i++) ve[i] = {i, i * 4, 4};
    for (u32 i = 0; i < 51; i++) pe[i] = {i, i * 4, 4};
    const VkSpecializationInfo vs{10, ve, sizeof k.vs, k.vs}, ps{51, pe, sizeof k.ps, k.ps};
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = fixed_vs; stages[0].pName = "main"; stages[0].pSpecializationInfo = &vs;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = pixel_fs; stages[1].pName = "main"; stages[1].pSpecializationInfo = &ps;

    VkVertexInputBindingDescription bind[5];
    for (u32 i = 0; i < 4; i++) bind[i] = {i, k.stride[i], VK_VERTEX_INPUT_RATE_VERTEX};
    bind[4] = {4, 0, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[16];
    u32 n = 0;
    for (u32 i : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 9u, 10u, 11u, 12u}) {
        const auto& a = k.attr[i];
        if (a.format != VertexFormat::None) attrs[n++] = {i, a.stream, vertex_format(a.format), a.offset};
        else attrs[n++] = {i, 4, VK_FORMAT_R32G32B32A32_SFLOAT, i == 3 ? 16u : i == 4 ? 32u : 0u};
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 5; vi.pVertexBindingDescriptions = bind;
    vi.vertexAttributeDescriptionCount = n; vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = k.topology == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : k.topology == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : k.topology == 4 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = k.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL; rs.lineWidth = 1; rs.depthBiasEnable = VK_TRUE;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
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
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    static constexpr VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                                 VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
                                                 VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = std::size(dynamic); dy.pDynamicStates = dynamic;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &kColor;
    if (k.has_depth) ri.depthAttachmentFormat = ri.stencilAttachmentFormat = kDepth;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    gp.stageCount = 2; gp.pStages = stages; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp; gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms; gp.pDepthStencilState = &ds; gp.pColorBlendState = &cb; gp.pDynamicState = &dy; gp.layout = pipeline_layout;
    VkPipeline p = VK_NULL_HANDLE;
    check(vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gp, nullptr, &p), "vkCreateGraphicsPipelines");
    return pipelines[h] = p;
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
    void begin() {
        if (rendering || !at.color.addr) return;
        color = &target(c, at.color, at.color.addr);
        // The pointer above stays valid: the map's nodes do not move.
        depth = at.depth.addr ? &target(c, at.depth, at.depth.addr) : nullptr;
        to_layout(c, *color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (depth) to_layout(c, *depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = color->view; ca.imageLayout = color->layout; ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo r{VK_STRUCTURE_TYPE_RENDERING_INFO};
        r.renderArea.extent = {color->w, color->h};
        r.layerCount = 1; r.colorAttachmentCount = 1; r.pColorAttachments = &ca;
        if (depth) {
            da.imageView = depth->view; da.imageLayout = depth->layout; da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            r.pDepthAttachment = r.pStencilAttachment = &da;
            r.renderArea.extent = {std::min(color->w, depth->w), std::min(color->h, depth->h)};
        }
        vkCmdBeginRendering(c, &r);
        const VkViewport vp{0, 0, float(color->w), float(color->h), 0, 1};
        vkCmdSetViewport(c, 0, 1, &vp);
        rendering = true;
    }
    VkRect2D scaled(const s32* r, const GpuTarget& t) const {
        const float sx = float(t.w) / t.desc.width, sy = float(t.h) / t.desc.height;
        const s32 x0 = std::clamp(s32(std::lround(r[0] * sx)), 0, s32(t.w)), y0 = std::clamp(s32(std::lround(r[1] * sy)), 0, s32(t.h));
        const s32 x1 = std::clamp(s32(std::lround((r[0] + r[2]) * sx)), x0, s32(t.w)), y1 = std::clamp(s32(std::lround((r[1] + r[3]) * sy)), y0, s32(t.h));
        return {{x0, y0}, {u32(x1 - x0), u32(y1 - y0)}};
    }
    void clear(const Clear& k) {
        begin();
        if (!rendering) return;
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

    VkDeviceSize xf_at = 0, li_at = 0, px_at = 0, xf_step = 0, li_step = 0, px_step = 0;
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
            const VkPipeline p = pipeline(k);
            if (!p) { bound_pipeline = ~0u; return; }
            if (p != last) vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, last = p);
        }
        const VkRect2D sc = scaled(d.scissor, *color);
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

        const u32 off[3] = {u32(xf_at + d.transform * xf_step), u32(li_at + d.light * li_step), u32(px_at + d.pixel * px_step)};
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &now->set, 3, off);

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
        VkBuffer b[5]; VkDeviceSize o[5];
        for (int i = 0; i < 4; i++) {
            const bool used = k.stride[i] || i == 0;
            b[i] = used ? static_cast<VkBuffer>(f.chunks[d.stream[i].chunk].buffer) : constants.buffer;
            o[i] = used ? d.stream[i].offset : 0;
        }
        b[4] = constants.buffer; o[4] = 0;
        vkCmdBindVertexBuffers(c, 0, 5, b, o);
        vkCmdBindIndexBuffer(c, static_cast<VkBuffer>(f.chunks[d.index.chunk].buffer), d.index.offset, k.topology & 0x80 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(c, d.count, 1, 0, 0, 0);
    }
};

void record(PerFrame& p) {
    const Frame& f = p.frame;
    const VkCommandBuffer c = p.cmd;
    Recorder r{c, f};
    const VkDeviceSize ua = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
    r.xf_step = align(sizeof(TransformBlock), ua); r.li_step = align(sizeof(LightBlock), ua); r.px_step = align(sizeof(PixelBlock), ua);
    r.li_at = r.xf_step * f.transforms.size();
    r.px_at = r.li_at + r.li_step * f.lights.size();
    if (grow(p.uniforms, r.px_at + r.px_step * f.pixels.size() + 4096, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) {
        const VkDescriptorBufferInfo bi[3] = {{p.uniforms.buffer, 0, sizeof(TransformBlock)}, {p.uniforms.buffer, 0, sizeof(LightBlock)}, {p.uniforms.buffer, 0, sizeof(PixelBlock)}};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = p.set; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        for (u32 i = 0; i < 3; i++) { w.dstBinding = i; w.pBufferInfo = &bi[i]; vkUpdateDescriptorSets(device, 1, &w, 0, nullptr); }
    }
    for (size_t i = 0; i < f.transforms.size(); i++) memcpy(p.uniforms.map + r.xf_at + i * r.xf_step, &f.transforms[i], sizeof(TransformBlock));
    for (size_t i = 0; i < f.lights.size(); i++) memcpy(p.uniforms.map + r.li_at + i * r.li_step, &f.lights[i], sizeof(LightBlock));
    for (size_t i = 0; i < f.pixels.size(); i++) memcpy(p.uniforms.map + r.px_at + i * r.px_step, &f.pixels[i], sizeof(PixelBlock));

    VkDeviceSize bytes = 0;
    for (auto& u : f.uploads) bytes = align(bytes, 16) + u.data.size();
    if (bytes) {
        grow(p.staging, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        VkDeviceSize at = 0;
        for (auto& u : f.uploads) {
            at = align(at, 16);
            memcpy(p.staging.map + at, u.data.data(), u.data.size());
            upload(c, u, at);
            at += u.data.size();
        }
    } else for (auto& u : f.uploads) upload(c, u, 0);

    for (auto& k : f.commands) switch (k.kind) {
        case Command::Target: r.end(); r.at = f.targets[k.index]; break;
        case Command::Clear: r.clear(f.clears[k.index]); break;
        case Command::Copy: r.copy(f.copies[k.index]); break;
        case Command::Draw: r.draw(f.draws[k.index]); break;
    }
    r.end();
}

// ---- the screen ----
void drop_swapchain() {
    for (auto s : swap_done) vkDestroySemaphore(device, s, nullptr);
    swap_done.clear();
}
bool make_swapchain() {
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
    if (!settings.vsync) for (auto want : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR}) if (std::find(ms.begin(), ms.end(), want) != ms.end()) { mode = want; break; }
    VkSwapchainCreateInfoKHR i{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    i.surface = surface;
    i.minImageCount = std::max(3u, caps.minImageCount);
    if (caps.maxImageCount) i.minImageCount = std::min(i.minImageCount, caps.maxImageCount);
    i.imageFormat = pick.format; i.imageColorSpace = pick.colorSpace; i.imageExtent = e; i.imageArrayLayers = 1;
    i.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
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
    swap_stale = false;
    return true;
}

void present(PerFrame& p) {
    const VkCommandBuffer c = p.cmd;
    const Frame& f = p.frame;
    u32 image = 0;
    bool show = false;
    if (window && !(SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)) {
        for (int tries = 0; tries < 2 && !show; tries++) {
            if (swap_stale && !make_swapchain()) break;
            const VkResult r = vkAcquireNextImageKHR(device, swapchain, 1000000000, p.acquired, VK_NULL_HANDLE, &image);
            if (r == VK_ERROR_OUT_OF_DATE_KHR) { swap_stale = true; continue; }
            if (r == VK_SUBOPTIMAL_KHR) swap_stale = true;
            show = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
            if (!show) break;
        }
    }
    GpuTarget* t = f.show.addr ? &target(c, f.show, f.show.addr) : nullptr;
    Buffer read;
    if (t) to_layout(c, *t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    Image* cap;
    { std::lock_guard l(mutex); cap = capture_to; }
    if (cap && t) {
        read = make_buffer(VkDeviceSize(t->w) * t->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        VkBufferImageCopy k{};
        k.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        k.imageExtent = {t->w, t->h, 1};
        vkCmdCopyImageToBuffer(c, t->image, t->layout, read.buffer, 1, &k);
    }
    if (show) {
        const VkImage to = swap_images[image];
        barrier(c, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue black{{0, 0, 0, 1}};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(c, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        if (t) {
            const float ww = float(extent.width), wh = float(extent.height);
            const float w = std::min(ww, wh * f.aspect), h = std::min(wh, ww / f.aspect);
            const s32 x = s32((ww - w) / 2), y = s32((wh - h) / 2);
            VkImageBlit b{};
            b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b.srcOffsets[1] = {s32(t->w), s32(t->h), 1};
            b.dstOffsets[0] = {x, y, 0}; b.dstOffsets[1] = {x + s32(w), y + s32(h), 1};
            vkCmdBlitImage(c, t->image, t->layout, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
        }
        barrier(c, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    vkCmdWriteTimestamp2(c, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, p.times, 1);
    p.timed = true;
    check(vkEndCommandBuffer(c), "vkEndCommandBuffer");
    VkCommandBufferSubmitInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    ci.commandBuffer = c;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, done{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    VkSubmitInfo2 s{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    s.commandBufferInfoCount = 1; s.pCommandBufferInfos = &ci;
    if (show) {
        wait.semaphore = p.acquired; wait.stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        done.semaphore = swap_done[image]; done.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        s.waitSemaphoreInfoCount = s.signalSemaphoreInfoCount = 1; s.pWaitSemaphoreInfos = &wait; s.pSignalSemaphoreInfos = &done;
    }
    check(vkQueueSubmit2(queue, 1, &s, p.fence), "vkQueueSubmit2");
    if (show) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &swap_done[image]; pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &image;
        const VkResult r = vkQueuePresentKHR(queue, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) swap_stale = true;
        else check(r, "vkQueuePresentKHR");
    }
    if (read.buffer) {
        vkWaitForFences(device, 1, &p.fence, VK_TRUE, ~0ull);
        cap->width = int(t->w); cap->height = int(t->h);
        cap->rgba.assign(read.map, read.map + size_t(t->w) * t->h * 4);
        for (size_t i = 0; i < cap->rgba.size(); i += 4) { std::swap(cap->rgba[i], cap->rgba[i + 2]); cap->rgba[i + 3] = 255; }
        drop(read);
        { std::lock_guard l(mutex); capture_to = nullptr; capture_done = true; }
        changed.notify_all();
    }
}

void reclaim(PerFrame& p) {
    vkWaitForFences(device, 1, &p.fence, VK_TRUE, ~0ull);
    if (p.timed) {
        u64 t[2] = {};
        if (vkGetQueryPoolResults(device, p.times, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            std::lock_guard l(mutex);
            totals.gpu_ms = totals.gpu_ms * 0.9f + 0.1f * float(double(t[1] - t[0]) * props.limits.timestampPeriod * 1e-6);
        }
    }
    for (auto& g : p.garbage) g();
    p.garbage.clear();
    p.frame.clear();
}

void render_loop() {
    std::deque<PerFrame*> flying;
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
        const auto t0 = std::chrono::steady_clock::now();
        vkResetFences(device, 1, &p->fence);
        vkResetCommandPool(device, p->pool, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(p->cmd, &bi);
        vkCmdResetQueryPool(p->cmd, p->times, 0, 2);
        vkCmdWriteTimestamp2(p->cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, p->times, 0);
        record(*p);
        const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        present(*p);
        {
            std::lock_guard l(mutex);
            totals.frames++;
            totals.draws = u32(p->frame.draws.size()); totals.vertices = p->frame.vertices;
            totals.textures = u32(textures.size()); totals.pipelines = u32(pipelines.size());
            totals.cpu_ms = totals.cpu_ms * 0.9f + ms * 0.1f;
        }
        flying.push_back(p);
        while (flying.size() > 1) {  // one frame on the card, one being recorded, one being described
            PerFrame* o = flying.front();
            flying.pop_front();
            reclaim(*o);
            { std::lock_guard l(mutex); free_frames.push_back(o); }
            changed.notify_all();
        }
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
std::string cache_path() { return settings.cache_dir.empty() ? "" : settings.cache_dir + "/pipelines.bin"; }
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
    log("graphics: %s, Vulkan %u.%u", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));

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
    if (window) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f};
    di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = u32(dext.size()); di.ppEnabledExtensionNames = dext.data();
    if (vkCreateDevice(physical_device, &di, nullptr, &device) != VK_SUCCESS) return fail("The graphics card lacks a feature that is needed.");
    volkLoadDevice(device);
    vkGetDeviceQueue(device, family, 0, &queue);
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

    VkDescriptorSetLayoutBinding ub[3], tb[3];
    for (u32 i = 0; i < 3; i++) {
        ub[i] = {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        tb[i] = {i * 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 3; li.pBindings = ub;
    vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout);
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; li.pBindings = tb;
    vkCreateDescriptorSetLayout(device, &li, nullptr, &texture_layout);
    const VkDescriptorSetLayout sets[2] = {set_layout, texture_layout};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = sets;
    vkCreatePipelineLayout(device, &pl, nullptr, &pipeline_layout);
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 3 * kFrames};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = kFrames; dp.poolSizeCount = 1; dp.pPoolSizes = &ps;
    vkCreateDescriptorPool(device, &dp, nullptr, &descriptor_pool);
    fixed_vs = module(fixed_vert, sizeof fixed_vert);
    pixel_fs = module(pixel_frag, sizeof pixel_frag);

    std::vector<u8> saved;
    if (!cache_path().empty())
        if (FILE* in = std::fopen(cache_path().c_str(), "rb")) {
            u8 b[65536];
            for (size_t k; (k = std::fread(b, 1, sizeof b, in)) > 0;) saved.insert(saved.end(), b, b + k);
            std::fclose(in);
        }
    VkPipelineCacheCreateInfo pc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pc.initialDataSize = saved.size(); pc.pInitialData = saved.data();
    vkCreatePipelineCache(device, &pc, nullptr, &pipeline_cache);

    constants = make_buffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    const float defaults[12] = {0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0};
    memcpy(constants.map, defaults, sizeof defaults);

    for (auto& p : frames) {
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
        free_frames.push_back(&p);
    }
    {   // what is sampled where nothing is bound
        PerFrame& p = frames[0];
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
    worker = std::thread(render_loop);
    return true;
}

void shutdown() {
    if (!worker.joinable()) return;
    { std::lock_guard l(mutex); quit = true; }
    changed.notify_all();
    worker.join();
    vkDeviceWaitIdle(device);
    if (!cache_path().empty()) {
        size_t n = 0;
        vkGetPipelineCacheData(device, pipeline_cache, &n, nullptr);
        std::vector<u8> b(n);
        if (vkGetPipelineCacheData(device, pipeline_cache, &n, b.data()) == VK_SUCCESS)
            if (FILE* out = std::fopen(cache_path().c_str(), "wb")) { std::fwrite(b.data(), 1, n, out); std::fclose(out); }
    }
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
    for (auto& p : frames) if (&p.frame == f) { std::lock_guard l(mutex); queued.push_back(&p); }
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
bool vertex_format_supported(VertexFormat f) { return formats_ok[int(f)]; }

bool capture(Image* out) {
    std::unique_lock l(mutex);
    capture_to = out; capture_done = false;
    return changed.wait_for(l, std::chrono::seconds(5), [] { return capture_done; }) || (capture_to = nullptr, false);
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
