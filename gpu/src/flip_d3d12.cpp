#include "flip_d3d12.h"

#ifndef _WIN32
namespace duke::gpu {
std::unique_ptr<FlipD3d12> FlipD3d12::create(SDL_Window*, VkPhysicalDevice, VkDevice, std::string* error) { *error = "only Windows has it"; return nullptr; }
}  // namespace duke::gpu
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <vulkan/vulkan_win32.h>

#include <SDL3/SDL.h>
#include <dukebox/runtime.h>

#include <cstdio>
#include <utility>

#include <cstring>

namespace duke::gpu {
namespace {

template <class T> struct Ref {  // a COM object held once
    T* p = nullptr;
    Ref() = default;
    Ref(Ref&& o) noexcept : p(std::exchange(o.p, nullptr)) {}
    Ref& operator=(Ref&& o) noexcept { std::swap(p, o.p); return *this; }
    ~Ref() { drop(); }
    void drop() { if (p) std::exchange(p, nullptr)->Release(); }
    T* operator->() const { return p; }
    explicit operator bool() const { return p; }
    T** out() { drop(); return &p; }
};
#define IID_OUT(r) __uuidof(*(r).p), reinterpret_cast<void**>((r).out())

struct Flip final : FlipD3d12 {
    static constexpr unsigned kImages = 3, kBuffers = 3;
    struct Shared {
        Ref<ID3D12Resource> texture;
        Ref<ID3D12CommandAllocator> commands;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        UINT64 busy_until = 0;       // Direct3D has read it once the fence is here
    };

    VkDevice vk = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    HWND hwnd = nullptr;
    Ref<ID3D12Device> d3d;
    Ref<ID3D12CommandQueue> queue;
    Ref<ID3D12GraphicsCommandList> list;
    Ref<ID3D12Fence> fence;
    Ref<IDXGISwapChain3> chain;
    HANDLE reached = nullptr, ready = nullptr;  // `ready`: the swapchain takes another picture
    UINT flags = 0;
    UINT64 count = 0;
    unsigned turn = 0;
    Shared shared[kImages];
    std::vector<VkImage> list_of_images;

    ~Flip() override {
        drop_images();
        if (ready) CloseHandle(ready);
        if (reached) CloseHandle(reached);
    }
    void wait(UINT64 value) {
        if (fence && fence->GetCompletedValue() < value && SUCCEEDED(fence->SetEventOnCompletion(value, reached))) WaitForSingleObject(reached, 2000);
    }
    void drop_images() {
        if (queue && fence && SUCCEEDED(queue->Signal(fence.p, ++count))) wait(count);
        for (Shared& s : shared) {
            if (s.image) vkDestroyImage(vk, s.image, nullptr);
            if (s.memory) vkFreeMemory(vk, s.memory, nullptr);
            s = {};
        }
        list_of_images.clear();
    }

    bool start(std::string* error) {
        auto failed = [&](const char* what, HRESULT r = 0) { char b[120]; std::snprintf(b, sizeof b, "%s (%08lX)", what, static_cast<unsigned long>(r)); *error = b; return false; };
        // Loaded here: the program has to start on computers that lack them.
        HMODULE a = LoadLibraryW(L"d3d12.dll"), b = LoadLibraryW(L"dxgi.dll");
        const auto create_device = a ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(a, "D3D12CreateDevice"))) : nullptr;
        const auto create_factory = b ? reinterpret_cast<HRESULT(WINAPI*)(UINT, REFIID, void**)>(reinterpret_cast<void*>(GetProcAddress(b, "CreateDXGIFactory2"))) : nullptr;
        if (!create_device || !create_factory) return failed("Direct3D 12 is not installed");
        Ref<IDXGIFactory5> factory;
        HRESULT r = create_factory(0, IID_OUT(factory));
        if (FAILED(r)) return failed("CreateDXGIFactory2", r);

        // The same card that draws.
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 pr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vkGetPhysicalDeviceProperties2(physical, &pr);
        Ref<IDXGIAdapter1> card;
        for (UINT i = 0; id.deviceLUIDValid && SUCCEEDED(factory->EnumAdapters1(i, card.out())); i++) {
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(card->GetDesc1(&d)) && !std::memcmp(&d.AdapterLuid, id.deviceLUID, sizeof d.AdapterLuid)) break;
        }
        if (!card) return failed("Direct3D does not know the graphics card that Vulkan uses");
        if (FAILED(r = create_device(card.p, D3D_FEATURE_LEVEL_11_0, IID_OUT(d3d)))) return failed("D3D12CreateDevice", r);
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(r = d3d->CreateCommandQueue(&q, IID_OUT(queue)))) return failed("CreateCommandQueue", r);
        if (FAILED(r = d3d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_OUT(fence)))) return failed("CreateFence", r);
        reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        BOOL tearing = FALSE;
        factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing);
        flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u);
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = d.Height = 16;  // resize() comes before the first picture
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = kBuffers;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.Flags = flags;
        Ref<IDXGISwapChain1> first;
        if (FAILED(r = factory->CreateSwapChainForHwnd(queue.p, hwnd, &d, nullptr, nullptr, first.out()))) return failed("CreateSwapChainForHwnd", r);
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);  // the program has its own
        if (FAILED(r = first->QueryInterface(IID_OUT(chain)))) return failed("IDXGISwapChain3", r);
        chain->SetMaximumFrameLatency(2);
        ready = chain->GetFrameLatencyWaitableObject();
        return true;
    }

    bool resize(unsigned w, unsigned h, std::string* error) override {
        auto failed = [&](const char* what, long r) { char b[120]; std::snprintf(b, sizeof b, "%s (%08lX)", what, static_cast<unsigned long>(r)); *error = b; return false; };
        drop_images();
        HRESULT r = chain->ResizeBuffers(kBuffers, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
        if (FAILED(r)) return failed("ResizeBuffers", r);
        for (Shared& s : shared) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC t{};
            t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            t.Width = w; t.Height = h; t.DepthOrArraySize = 1; t.MipLevels = 1;
            t.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            t.SampleDesc.Count = 1;
            // Simultaneous access: always in the common state, so neither side has to hand it over.
            t.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            if (FAILED(r = d3d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &t, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_OUT(s.texture)))) return failed("a shared texture", r);
            if (FAILED(r = d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_OUT(s.commands)))) return failed("CreateCommandAllocator", r);
            HANDLE handle = nullptr;
            if (FAILED(r = d3d->CreateSharedHandle(s.texture.p, nullptr, GENERIC_ALL, nullptr, &handle))) return failed("CreateSharedHandle", r);
            const VkResult v = import(s, handle, w, h);
            CloseHandle(handle);  // Vulkan keeps the memory, not the handle
            if (v != VK_SUCCESS) return failed("Vulkan can't use the shared texture", v);
            list_of_images.push_back(s.image);
        }
        if (!list) {
            if (FAILED(r = d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, shared[0].commands.p, nullptr, IID_OUT(list)))) return failed("CreateCommandList", r);
            list->Close();
        }
        turn = 0;
        return true;
    }

    VkResult import(Shared& s, HANDLE handle, unsigned w, unsigned h) {
        constexpr auto kKind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        VkExternalMemoryImageCreateInfo outside{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        outside.handleTypes = kKind;
        VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &outside};
        i.imageType = VK_IMAGE_TYPE_2D; i.format = kFormat; i.extent = {w, h, 1}; i.mipLevels = i.arrayLayers = 1;
        i.samples = VK_SAMPLE_COUNT_1_BIT; i.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (const VkResult r = vkCreateImage(vk, &i, nullptr, &s.image)) return r;
        VkMemoryRequirements need;
        vkGetImageMemoryRequirements(vk, s.image, &need);
        u32 types = need.memoryTypeBits;
        const auto ask = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(vkGetDeviceProcAddr(vk, "vkGetMemoryWin32HandlePropertiesKHR"));
        VkMemoryWin32HandlePropertiesKHR can{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        if (ask && ask(vk, kKind, handle, &can) == VK_SUCCESS && (types & can.memoryTypeBits)) types &= can.memoryTypeBits;
        VkPhysicalDeviceMemoryProperties m;
        vkGetPhysicalDeviceMemoryProperties(physical, &m);
        u32 type = ~0u;
        for (u32 t = 0; t < m.memoryTypeCount; t++)
            if (types >> t & 1 && (type == ~0u || (m.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && !(m.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))) type = t;
        if (type == ~0u) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        VkMemoryDedicatedAllocateInfo only{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        only.image = s.image;
        VkImportMemoryWin32HandleInfoKHR from{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &only};
        from.handleType = kKind; from.handle = handle;
        VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &from};
        a.allocationSize = need.size; a.memoryTypeIndex = type;
        if (const VkResult r = vkAllocateMemory(vk, &a, nullptr, &s.memory)) return r;
        return vkBindImageMemory(vk, s.image, s.memory, 0);
    }

    const std::vector<VkImage>& images() const override { return list_of_images; }
    unsigned next() override {
        if (ready) WaitForSingleObject(ready, 1000);
        turn = (turn + 1) % kImages;
        wait(shared[turn].busy_until);
        return turn;
    }
    bool show(unsigned n, VkFence drawn, bool vsync) override {
        Shared& s = shared[n];
        // Waiting here is what every driver offers; a fence that both sides share is not.
        if (vkWaitForFences(vk, 1, &drawn, VK_TRUE, 2000000000ull) != VK_SUCCESS) return false;
        Ref<ID3D12Resource> back;
        if (FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_OUT(back)))) return false;
        s.commands->Reset();
        list->Reset(s.commands.p, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {back.p, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
        list->ResourceBarrier(1, &b);
        list->CopyResource(back.p, s.texture.p);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* const one[] = {list.p};
        queue->ExecuteCommandLists(1, one);
        const HRESULT r = chain->Present(vsync ? 1 : 0, !vsync && flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING ? UINT(DXGI_PRESENT_ALLOW_TEARING) : 0u);
        queue->Signal(fence.p, ++count);
        s.busy_until = count;
        return SUCCEEDED(r);
    }
};

}  // namespace

std::unique_ptr<FlipD3d12> FlipD3d12::create(SDL_Window* window, VkPhysicalDevice physical, VkDevice device, std::string* error) {
    auto f = std::make_unique<Flip>();
    f->vk = device;
    f->physical = physical;
    f->hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!f->start(error)) return nullptr;
    return f;
}

}  // namespace duke::gpu
#endif
