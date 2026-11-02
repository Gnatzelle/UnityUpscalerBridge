// ngx_vk.cpp: Vulkan backend. NGX records into Unity's own command buffer inside the plugin event, with Unity doing the
// image layout transitions (IUnityGraphicsVulkan::AccessTexture); textures go to NGX as image views.
#include "bridge.h"

bool g_vulkan;

// Minimal Vulkan types (no Vulkan SDK): every handle is pointer-sized on x64.
using VkHandle = void*;
struct VkExtent3D {
    uint32_t width, height, depth;
};
struct VkImageSubresourceRange {
    uint32_t aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount;
};
struct VkImageViewCreateInfo {
    uint32_t sType;  // VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15
    const void* pNext;
    uint32_t flags;
    VkHandle image;
    uint32_t viewType;  // VK_IMAGE_VIEW_TYPE_2D = 1
    uint32_t format;
    uint32_t components[4];  // identity
    VkImageSubresourceRange subresourceRange;
};
using GetProcAddrFn = void*(__stdcall*)(VkHandle instanceOrDevice, const char* name);
using CreateImageViewFn = int32_t(__stdcall*)(VkHandle device, const VkImageViewCreateInfo* info, const void* allocator, VkHandle* view);
using DestroyImageViewFn = void(__stdcall*)(VkHandle device, VkHandle view, const void* allocator);
constexpr uint32_t kAspectColor = 1, kAspectDepth = 2;
constexpr uint32_t kLayoutGeneral = 1, kLayoutDepthReadOnly = 4, kLayoutShaderReadOnly = 5;
constexpr uint32_t kStageCompute = 0x800, kAccessShaderRead = 0x20, kAccessShaderWrite = 0x40;

// IUnityGraphicsVulkan.h
struct UnityVulkanInstance {
    VkHandle pipelineCache, instance, physicalDevice, device, graphicsQueue;
    GetProcAddrFn getInstanceProcAddr;
    unsigned int queueFamilyIndex;
    void* reserved[8];
};
struct UnityVulkanMemory {
    VkHandle memory;
    uint64_t offset, size;
    void* mapped;
    uint32_t flags;
    unsigned int memoryTypeIndex;
    void* reserved[4];
};
struct UnityVulkanImage {
    UnityVulkanMemory memory;
    VkHandle image;
    uint32_t layout, aspect, usage, format;
    VkExtent3D extent;
    uint32_t tiling, type, samples;
    int layers, mipCount;
    void* reserved[4];
};
struct UnityVulkanRecordingState {
    VkHandle commandBuffer;
    uint32_t commandBufferLevel;
    VkHandle renderPass, framebuffer;
    int subPassIndex;
    unsigned long long currentFrameNumber, safeFrameNumber;
    void* reserved[4];
};
struct IUnityGraphicsVulkan {
    void *interceptInitialization, *interceptVulkanAPI, *configureEvent;
    UnityVulkanInstance(__stdcall* instance)();
    bool(__stdcall* commandRecordingState)(UnityVulkanRecordingState* out, int queueAccess);
    bool(__stdcall* accessTexture)(void* nativeTexture, const void* subResource, uint32_t layout, uint32_t stages,
                                   uint32_t access, int accessMode, UnityVulkanImage* out);
    void *accessRenderBufferTexture, *accessRenderBufferResolveTexture, *accessBuffer;
    void(__stdcall* ensureOutsideRenderPass)();
};
constexpr int kAccessObserveOnly = 0, kAccessPipelineBarrier = 1;

// nvsdk_ngx_vk.h
struct NgxImageViewVk {
    VkHandle view, image;
    VkImageSubresourceRange range;
    uint32_t format;
    unsigned int width, height;
};
struct NgxResourceVk {
    union {
        NgxImageViewVk image;
        uint8_t buffer[16];  // NVSDK_NGX_BufferInfo_VK
    } resource;
    int type;  // NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW = 0
    bool readWrite;
};

static struct {
    IUnityGraphicsVulkan* unity;
    UnityVulkanInstance instance;
    GetProcAddrFn getDeviceProcAddr;
    CreateImageViewFn createView;
    DestroyImageViewFn destroyView;
    struct View {
        VkHandle image, view;
        uint32_t format, aspect;
        unsigned long long lastUse;
    } views[32];  // render thread
    unsigned long long current, safe;  // Unity's frame numbers: views/features used up to `safe` may be destroyed
    NgxResourceVk resources[4];        // color, depth, motion vectors, output: alive through the evaluation
} g_vk;

bool VulkanAttach(IUnityInterfaces* interfaces) {
    g_vk.unity = interfaces ? static_cast<IUnityGraphicsVulkan*>(interfaces->getInterfaceSplit(0x95355348d4ef4e11ull, 0x9789313dfcffcc87ull))
                            : nullptr;
    if (!g_vk.unity) return false;
    g_vk.instance = g_vk.unity->instance();
    auto gipa = g_vk.instance.getInstanceProcAddr;
    g_vk.getDeviceProcAddr = gipa ? reinterpret_cast<GetProcAddrFn>(gipa(g_vk.instance.instance, "vkGetDeviceProcAddr")) : nullptr;
    if (!g_vk.getDeviceProcAddr || !g_vk.instance.device) return false;
    g_vk.createView = reinterpret_cast<CreateImageViewFn>(g_vk.getDeviceProcAddr(g_vk.instance.device, "vkCreateImageView"));
    g_vk.destroyView = reinterpret_cast<DestroyImageViewFn>(g_vk.getDeviceProcAddr(g_vk.instance.device, "vkDestroyImageView"));
    return g_vulkan = g_vk.createView && g_vk.destroyView;
}

// For NVSDK_NGX_VULKAN_Init.
void VulkanNgxDevice(void** instance, void** physicalDevice, void** device, void** gipa, void** gdpa) {
    *instance = g_vk.instance.instance, *physicalDevice = g_vk.instance.physicalDevice, *device = g_vk.instance.device;
    *gipa = reinterpret_cast<void*>(g_vk.instance.getInstanceProcAddr), *gdpa = reinterpret_cast<void*>(g_vk.getDeviceProcAddr);
}

unsigned long long VulkanSubmitted() { return g_vk.current; }
unsigned long long VulkanCompleted() { return g_vk.safe; }

// Unity's current command buffer, outside any render pass (NGX dispatches compute). Render thread, in the event.
void* VulkanBegin() {
    g_vk.unity->ensureOutsideRenderPass();
    UnityVulkanRecordingState state{};
    if (!g_vk.unity->commandRecordingState(&state, 0 /* kUnityVulkanGraphicsQueueAccess_DontCare */)) return nullptr;
    g_vk.current = state.currentFrameNumber, g_vk.safe = state.safeFrameNumber;
    return state.commandBuffer;
}

// A view per image/format/aspect, reused across frames; the least recently used one is replaced once the GPU is done.
static VkHandle ViewFor(VkHandle image, uint32_t format, uint32_t aspect) {
    std::remove_reference_t<decltype(g_vk.views[0])>* slot = nullptr;
    for (auto& v : g_vk.views) {
        if (v.view && v.image == image && v.format == format && v.aspect == aspect) return v.lastUse = g_vk.current, v.view;
        if (!v.view) slot = slot ? slot : &v;
    }
    if (!slot)
        for (auto& v : g_vk.views)
            if (v.lastUse <= g_vk.safe && (!slot || v.lastUse < slot->lastUse)) slot = &v;
    if (!slot) return nullptr;  // shortcut: 32 live images within the GPU's frame latency is not expected
    if (slot->view) g_vk.destroyView(g_vk.instance.device, slot->view, nullptr);
    VkImageViewCreateInfo info{15, nullptr, 0, image, 1, format, {0, 0, 0, 0}, {aspect, 0, 1, 0, 1}};
    VkHandle view = nullptr;
    if (g_vk.createView(g_vk.instance.device, &info, nullptr, &view) != 0) return *slot = {}, nullptr;
    *slot = {image, view, format, aspect, g_vk.current};
    return view;
}

// Unity transitions the texture for compute (read, or read/write for the output) and hands back its VkImage.
static NgxResourceVk* Access(void* native, bool write, NgxResourceVk& out) {
    UnityVulkanImage image{};
    if (!native || !g_vk.unity->accessTexture(native, nullptr, 0, 0, 0, kAccessObserveOnly, &image)) return nullptr;
    bool depth = (image.aspect & kAspectDepth) != 0;
    uint32_t layout = write ? kLayoutGeneral : depth ? kLayoutDepthReadOnly : kLayoutShaderReadOnly;
    uint32_t access = write ? kAccessShaderRead | kAccessShaderWrite : kAccessShaderRead;
    if (!g_vk.unity->accessTexture(native, nullptr, layout, kStageCompute, access, kAccessPipelineBarrier, &image)) return nullptr;
    uint32_t aspect = depth ? kAspectDepth : kAspectColor;
    VkHandle view = ViewFor(image.image, image.format, aspect);
    if (!view) return nullptr;
    out = {};
    out.resource.image = {view, image.image, {aspect, 0, 1, 0, 1}, image.format, image.extent.width, image.extent.height};
    out.type = 0;
    out.readWrite = write;
    return &out;
}

// The frame's textures as NGX image-view resources (in `out`), or false.
bool VulkanResources(const Frame& f, Frame& out) {
    out.color = Access(f.color, false, g_vk.resources[0]);
    out.depth = Access(f.depth, false, g_vk.resources[1]);
    out.mv = Access(f.mv, false, g_vk.resources[2]);
    out.output = Access(f.output, true, g_vk.resources[3]);
    out.exposure = nullptr;
    return out.color && out.depth && out.mv && out.output;
}
