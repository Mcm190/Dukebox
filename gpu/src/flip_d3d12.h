// Windows: puts finished pictures on the screen through Direct3D 12 instead of a Vulkan swapchain. Some drivers, screens
// with variable refresh, and capture programs do better with that. The game is drawn with Vulkan all the same, into
// textures that both see; Direct3D only copies them into its own swapchain and flips.
#pragma once
#include <volk.h>

#include <memory>
#include <string>
#include <vector>

struct SDL_Window;

namespace duke::gpu {

class FlipD3d12 {
public:
    static constexpr VkFormat kFormat = VK_FORMAT_B8G8R8A8_UNORM;
    static constexpr const char* kNeeds = "VK_KHR_external_memory_win32";  // of the Vulkan device
    static std::unique_ptr<FlipD3d12> create(SDL_Window* window, VkPhysicalDevice physical, VkDevice device, std::string* error);
    virtual ~FlipD3d12() = default;
    // Pictures of this size to draw into. The card must be idle.
    virtual bool resize(unsigned width, unsigned height, std::string* error) = 0;
    virtual const std::vector<VkImage>& images() const = 0;
    // The next one that is free, waiting until the screen is ready for another. Layout undefined; draw it, leave it in GENERAL.
    virtual unsigned next() = 0;
    // Shows it once `drawn` is signalled.
    virtual bool show(unsigned image, VkFence drawn, bool vsync) = 0;
};

}  // namespace duke::gpu
