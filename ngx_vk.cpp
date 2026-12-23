// ngx_vk.cpp: Vulkan backend. NGX records into Unity's own command buffer inside the plugin event, with Unity doing the
// image layout transitions (IUnityGraphicsVulkan::AccessTexture); textures go to NGX as image views. An output without
// storage usage (PPv1's render target) gets a twin: our own storage image, copied into the game's after NGX.
// sRGB (a URP camera with HDR off) cannot be storage: NGX then works on the encoded values, colour and output both
// going through UNORM twins (copies between the two formats keep the bits), as D3D's typeless textures have it.
#include "bridge.h"

bool g_vulkan;

// Minimal Vulkan types (no Vulkan SDK): every handle is pointer-sized on x64.
using VkHandle = void*;
struct VkExtent3D
{
    uint32_t width, height, depth;
};
struct VkImageSubresourceRange
{
    uint32_t aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount;
};
struct VkImageViewCreateInfo
{
    uint32_t sType; // VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15
    const void* pNext;
    uint32_t flags;
    VkHandle image;
    uint32_t viewType; // VK_IMAGE_VIEW_TYPE_2D = 1
    uint32_t format;
    uint32_t components[4]; // identity
    VkImageSubresourceRange subresourceRange;
};
struct VkImageCreateInfo
{
    uint32_t sType; // VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO = 14
    const void* pNext;
    uint32_t flags, imageType, format;
    VkExtent3D extent;
    uint32_t mipLevels, arrayLayers, samples, tiling, usage, sharingMode, queueFamilyIndexCount;
    const uint32_t* queueFamilyIndices;
    uint32_t initialLayout;
};
struct VkMemoryRequirements
{
    uint64_t size, alignment;
    uint32_t memoryTypeBits;
};
struct VkPhysicalDeviceMemoryProperties
{
    uint32_t memoryTypeCount;
    struct
    {
        uint32_t propertyFlags, heapIndex;
    } memoryTypes[32];
    uint32_t memoryHeapCount;
    struct
    {
        uint64_t size;
        uint32_t flags;
    } memoryHeaps[16];
};
struct VkMemoryAllocateInfo
{
    uint32_t sType; // VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5
    const void* pNext;
    uint64_t allocationSize;
    uint32_t memoryTypeIndex;
};
struct VkFormatProperties
{
    uint32_t linearTilingFeatures, optimalTilingFeatures, bufferFeatures;
};
struct VkImageSubresourceLayers
{
    uint32_t aspectMask, mipLevel, baseArrayLayer, layerCount;
};
struct VkOffset3D
{
    int32_t x, y, z;
};
struct VkImageCopy
{
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffset;
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffset;
    VkExtent3D extent;
};
struct VkImageMemoryBarrier
{
    uint32_t sType; // VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER = 45
    const void* pNext;
    uint32_t srcAccessMask, dstAccessMask, oldLayout, newLayout, srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkHandle image;
    VkImageSubresourceRange subresourceRange;
};
using GetProcAddrFn = void*(__stdcall*) (VkHandle instanceOrDevice, const char* name);
using CreateImageViewFn = int32_t(__stdcall*)(VkHandle device, const VkImageViewCreateInfo* info, const void* allocator,
                                              VkHandle* view);
using DestroyImageViewFn = void(__stdcall*)(VkHandle device, VkHandle view, const void* allocator);
constexpr uint32_t kAspectColor = 1, kAspectDepth = 2;
constexpr uint32_t kLayoutGeneral = 1, kLayoutDepthReadOnly = 4, kLayoutShaderReadOnly = 5;
constexpr uint32_t kStageCompute = 0x800, kAccessShaderRead = 0x20, kAccessShaderWrite = 0x40;
constexpr uint32_t kLayoutUndefined = 0, kLayoutTransferSrc = 6, kLayoutTransferDst = 7, kStageTransfer = 0x1000,
                   kAccessTransferRead = 0x800, kAccessTransferWrite = 0x1000;
constexpr uint32_t kUsageTransferSrc = 1, kUsageTransferDst = 2, kUsageSampled = 4, kUsageStorage = 8;
constexpr uint32_t kFormatFeatureStorageImage = 2, kMemoryDeviceLocal = 1;

// IUnityGraphicsVulkan.h
struct UnityVulkanInstance
{
    VkHandle pipelineCache, instance, physicalDevice, device, graphicsQueue;
    GetProcAddrFn getInstanceProcAddr;
    unsigned int queueFamilyIndex;
    void* reserved[8];
};
struct UnityVulkanMemory
{
    VkHandle memory;
    uint64_t offset, size;
    void* mapped;
    uint32_t flags;
    unsigned int memoryTypeIndex;
    void* reserved[4];
};
struct UnityVulkanImage
{
    UnityVulkanMemory memory;
    VkHandle image;
    uint32_t layout, aspect, usage, format;
    VkExtent3D extent;
    uint32_t tiling, type, samples;
    int layers, mipCount;
    void* reserved[4];
};
struct UnityVulkanRecordingState
{
    VkHandle commandBuffer;
    uint32_t commandBufferLevel;
    VkHandle renderPass, framebuffer;
    int subPassIndex;
    unsigned long long currentFrameNumber, safeFrameNumber;
    void* reserved[4];
};
struct UnityVulkanPluginEventConfig
{
    int renderPassPrecondition; // kUnityVulkanRenderPass_EnsureOutside = 2
    int graphicsQueueAccess;    // kUnityVulkanGraphicsQueueAccess_DontCare = 0
    uint32_t flags;             // EnsurePreviousFrameSubmission 1 (Unity's default) | SyncWorkerThreads 4 |
                                // ModifiesCommandBuffersState 8
};
struct IUnityGraphicsVulkan
{
    void *interceptInitialization, *interceptVulkanAPI;
    void(__stdcall* configureEvent)(int eventId, const UnityVulkanPluginEventConfig* config);
    UnityVulkanInstance(__stdcall* instance)();
    bool(__stdcall* commandRecordingState)(UnityVulkanRecordingState* out, int queueAccess);
    bool(__stdcall* accessTexture)(void* nativeTexture, const void* subResource, uint32_t layout, uint32_t stages,
                                   uint32_t access, int accessMode, UnityVulkanImage* out);
    void *accessRenderBufferTexture, *accessRenderBufferResolveTexture, *accessBuffer;
    void(__stdcall* ensureOutsideRenderPass)();
};
constexpr int kAccessObserveOnly = 0, kAccessPipelineBarrier = 1;

// nvsdk_ngx_vk.h
struct NgxImageViewVk
{
    VkHandle view, image;
    VkImageSubresourceRange range;
    uint32_t format;
    unsigned int width, height;
};
struct NgxResourceVk
{
    union
    {
        NgxImageViewVk image;
        uint8_t buffer[16]; // NVSDK_NGX_BufferInfo_VK
    } resource;
    int type; // NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW = 0
    bool readWrite;
};

static struct
{
    IUnityGraphicsVulkan* unity;
    UnityVulkanInstance instance;
    GetProcAddrFn getDeviceProcAddr;
    CreateImageViewFn createView;
    DestroyImageViewFn destroyView;
    struct View
    {
        VkHandle image, view;
        uint32_t format, aspect;
        unsigned long long lastUse;
    } views[32];                      // render thread
    unsigned long long current, safe; // Unity's frame numbers: views/features used up to `safe` may be destroyed
    NgxResourceVk resources[4];       // color, depth, motion vectors, output: alive through the evaluation
    struct
    {
        int32_t(__stdcall* createImage)(VkHandle, const VkImageCreateInfo*, const void*, VkHandle*);
        void(__stdcall* destroyImage)(VkHandle, VkHandle, const void*);
        void(__stdcall* requirements)(VkHandle, VkHandle, VkMemoryRequirements*);
        int32_t(__stdcall* allocate)(VkHandle, const VkMemoryAllocateInfo*, const void*, VkHandle*);
        void(__stdcall* free)(VkHandle, VkHandle, const void*);
        int32_t(__stdcall* bind)(VkHandle, VkHandle, VkHandle, uint64_t);
        void(__stdcall* barrier)(VkHandle, uint32_t, uint32_t, uint32_t, uint32_t, const void*, uint32_t, const void*,
                                 uint32_t, const VkImageMemoryBarrier*);
        void(__stdcall* copy)(VkHandle, VkHandle, uint32_t, VkHandle, uint32_t, uint32_t, const VkImageCopy*);
        void(__stdcall* memoryProperties)(VkHandle, VkPhysicalDeviceMemoryProperties*);
        void(__stdcall* formatProperties)(VkHandle, uint32_t, VkFormatProperties*);
    } fn;
    struct Twin
    {
        VkHandle image, memory;
        uint32_t format, width, height;
        bool general; // past its first use (layout GENERAL from then on)
        bool copied;  // its last access was the copy out (else NGX's compute write)
        bool input;   // holds a copy of the colour, not NGX's output
        unsigned long long lastUse;
    } twins[8]; // render thread
    struct
    {
        Twin* twin;
        void* output; // the game's texture, written by the copy after NGX
    } pending;
} g_vk;
using VkTwin = decltype(g_vk)::Twin;

bool VulkanAttach(IUnityInterfaces* interfaces)
{
    g_vk.unity = interfaces ? static_cast<IUnityGraphicsVulkan*>(
                                  interfaces->Get(0x95355348d4ef4e11ull, 0x9789313dfcffcc87ull))
                            : nullptr;
    if (!g_vk.unity)
        return false;
    g_vk.instance = g_vk.unity->instance();
    auto gipa = g_vk.instance.getInstanceProcAddr;
    g_vk.getDeviceProcAddr =
        gipa ? reinterpret_cast<GetProcAddrFn>(gipa(g_vk.instance.instance, "vkGetDeviceProcAddr")) : nullptr;
    if (!g_vk.getDeviceProcAddr || !g_vk.instance.device)
        return false;
    g_vk.createView =
        reinterpret_cast<CreateImageViewFn>(g_vk.getDeviceProcAddr(g_vk.instance.device, "vkCreateImageView"));
    g_vk.destroyView =
        reinterpret_cast<DestroyImageViewFn>(g_vk.getDeviceProcAddr(g_vk.instance.device, "vkDestroyImageView"));
    auto device = [&](auto& fn, const char* name)
    {
        fn =
            reinterpret_cast<std::remove_reference_t<decltype(fn)>>(g_vk.getDeviceProcAddr(g_vk.instance.device, name));
    };
    auto instance = [&](auto& fn, const char* name)
    { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(gipa(g_vk.instance.instance, name)); };
    device(g_vk.fn.createImage, "vkCreateImage"), device(g_vk.fn.destroyImage, "vkDestroyImage");
    device(g_vk.fn.requirements, "vkGetImageMemoryRequirements"), device(g_vk.fn.allocate, "vkAllocateMemory");
    device(g_vk.fn.free, "vkFreeMemory"), device(g_vk.fn.bind, "vkBindImageMemory");
    device(g_vk.fn.barrier, "vkCmdPipelineBarrier"), device(g_vk.fn.copy, "vkCmdCopyImage");
    instance(g_vk.fn.memoryProperties, "vkGetPhysicalDeviceMemoryProperties");
    instance(g_vk.fn.formatProperties, "vkGetPhysicalDeviceFormatProperties");
    // NGX binds its own pipelines and descriptors: Unity must know, and sync its graphics-job workers first (as D3D12).
    if (g_vk.unity->configureEvent)
    {
        const UnityVulkanPluginEventConfig config { 2, 0, 1 | 4 | 8 };
        g_vk.unity->configureEvent(kNgxEvent, &config);
        g_vk.unity->configureEvent(kNgxEvent + 1, &config); // copy events
        for (int slot = 0; slot < 16; slot++)
            g_vk.unity->configureEvent(kGlEvent + slot, &config); // PPv1
    }
    return g_vulkan = g_vk.createView && g_vk.destroyView;
}

// For NVSDK_NGX_VULKAN_Init.
void VulkanNgxDevice(void** instance, void** physicalDevice, void** device, void** gipa, void** gdpa)
{
    *instance = g_vk.instance.instance, *physicalDevice = g_vk.instance.physicalDevice, *device = g_vk.instance.device;
    *gipa = reinterpret_cast<void*>(g_vk.instance.getInstanceProcAddr),
    *gdpa = reinterpret_cast<void*>(g_vk.getDeviceProcAddr);
}

unsigned long long VulkanSubmitted() { return g_vk.current; }
unsigned long long VulkanCompleted() { return g_vk.safe; }

// Unity's current command buffer, outside any render pass (NGX dispatches compute). Render thread, in the event.
void* VulkanBegin()
{
    g_vk.unity->ensureOutsideRenderPass();
    UnityVulkanRecordingState state {};
    if (!g_vk.unity->commandRecordingState(&state, 0 /* kUnityVulkanGraphicsQueueAccess_DontCare */))
        return nullptr;
    g_vk.current = state.currentFrameNumber, g_vk.safe = state.safeFrameNumber;
    return state.commandBuffer;
}

// A view per image/format/aspect, reused across frames; the least recently used one is replaced once the GPU is done.
static VkHandle ViewFor(VkHandle image, uint32_t format, uint32_t aspect)
{
    std::remove_reference_t<decltype(g_vk.views[0])>* slot = nullptr;
    for (auto& v : g_vk.views)
    {
        if (v.view && v.image == image && v.format == format && v.aspect == aspect)
            return v.lastUse = g_vk.current, v.view;
        if (!v.view)
            slot = slot ? slot : &v;
    }
    if (!slot)
        for (auto& v : g_vk.views)
            if (v.lastUse <= g_vk.safe && (!slot || v.lastUse < slot->lastUse))
                slot = &v;
    if (!slot)
        return nullptr; // shortcut: 32 live images within the GPU's frame latency is not expected
    if (slot->view)
        g_vk.destroyView(g_vk.instance.device, slot->view, nullptr);
    VkImageViewCreateInfo info { 15, nullptr, 0, image, 1, format, { 0, 0, 0, 0 }, { aspect, 0, 1, 0, 1 } };
    VkHandle view = nullptr;
    if (g_vk.createView(g_vk.instance.device, &info, nullptr, &view) != 0)
        return *slot = {}, nullptr;
    *slot = { image, view, format, aspect, g_vk.current };
    return view;
}

// Unity transitions the texture for compute (read, or read/write for the output) and hands back its VkImage.
static NgxResourceVk* Access(void* native, bool write, NgxResourceVk& out)
{
    UnityVulkanImage image {};
    if (!native || !g_vk.unity->accessTexture(native, nullptr, 0, 0, 0, kAccessObserveOnly, &image))
        return nullptr;
    bool depth = (image.aspect & kAspectDepth) != 0;
    uint32_t layout = write ? kLayoutGeneral : depth ? kLayoutDepthReadOnly : kLayoutShaderReadOnly;
    uint32_t access = write ? kAccessShaderRead | kAccessShaderWrite : kAccessShaderRead;
    if (!g_vk.unity->accessTexture(native, nullptr, layout, kStageCompute, access, kAccessPipelineBarrier, &image))
        return nullptr;
    uint32_t aspect = depth ? kAspectDepth : kAspectColor;
    VkHandle view = ViewFor(image.image, image.format, aspect);
    if (!view)
        return nullptr;
    out = {};
    out.resource.image = { view,         image.image,        { aspect, 0, 1, 0, 1 },
                           image.format, image.extent.width, image.extent.height };
    out.type = 0;
    out.readWrite = write;
    return &out;
}

static bool TwinFunctions()
{
    auto& fn = g_vk.fn;
    return fn.createImage && fn.destroyImage && fn.requirements && fn.allocate && fn.free && fn.bind && fn.barrier &&
           fn.copy && fn.memoryProperties && fn.formatProperties;
}

// VK_FORMAT_R8G8B8A8_SRGB 43 -> _UNORM 37, B8G8R8A8 50 -> 44; others as they are.
static uint32_t WithoutSrgb(uint32_t format) { return format == 43 ? 37 : format == 50 ? 44 : format; }

// A storage image like `like` (single-sampled 2D), reused across frames; one is only replaced once the GPU is done.
static VkTwin* TwinFor(UnityVulkanImage like, bool input)
{
    like.format = WithoutSrgb(like.format);
    uint32_t w = like.extent.width, h = like.extent.height;
    for (auto& t : g_vk.twins)
        if (t.image && t.input == input && t.format == like.format && t.width == w && t.height == h)
            return t.lastUse = g_vk.current, &t;
    static uint32_t failedFormat = ~0u; // render thread: a format without storage support fails every time
    if (like.format == failedFormat || !TwinFunctions())
        return nullptr;
    VkFormatProperties props {};
    g_vk.fn.formatProperties(g_vk.instance.physicalDevice, like.format, &props);
    if (!(props.optimalTilingFeatures & kFormatFeatureStorageImage))
    {
        failedFormat = like.format;
        Log("Vulkan output format %u cannot be a storage image: no output twin", like.format);
        return nullptr;
    }
    VkTwin* slot = nullptr;
    for (auto& t : g_vk.twins)
        if (!t.image || (t.lastUse <= g_vk.safe && (!slot || (slot->image && t.lastUse < slot->lastUse))))
        {
            slot = &t;
            if (!t.image)
                break;
        }
    if (!slot)
        return nullptr; // all eight still in flight
    VkHandle dev = g_vk.instance.device, image = nullptr, memory = nullptr;
    VkImageCreateInfo info { 14,
                             nullptr,
                             0,
                             1,
                             like.format,
                             { w, h, 1 },
                             1,
                             1,
                             1,
                             0,
                             kUsageStorage | kUsageTransferSrc | kUsageTransferDst | kUsageSampled,
                             0,
                             0,
                             nullptr,
                             kLayoutUndefined };
    if (g_vk.fn.createImage(dev, &info, nullptr, &image) != 0)
        return nullptr;
    VkMemoryRequirements req {};
    g_vk.fn.requirements(dev, image, &req);
    VkPhysicalDeviceMemoryProperties mem {};
    g_vk.fn.memoryProperties(g_vk.instance.physicalDevice, &mem);
    uint32_t type = 0;
    while (type < mem.memoryTypeCount &&
           !((req.memoryTypeBits >> type & 1) && (mem.memoryTypes[type].propertyFlags & kMemoryDeviceLocal)))
        type++;
    VkMemoryAllocateInfo alloc { 5, nullptr, req.size, type };
    if (type == mem.memoryTypeCount || g_vk.fn.allocate(dev, &alloc, nullptr, &memory) != 0 ||
        g_vk.fn.bind(dev, image, memory, 0) != 0)
    {
        if (memory)
            g_vk.fn.free(dev, memory, nullptr);
        g_vk.fn.destroyImage(dev, image, nullptr);
        Log("cannot create a Vulkan output twin (%ux%u, format %u)", w, h, like.format);
        return nullptr;
    }
    if (slot->image)
    { // its views go with it
        for (auto& v : g_vk.views)
            if (v.view && v.image == slot->image)
                g_vk.destroyView(dev, v.view, nullptr), v = {};
        g_vk.fn.destroyImage(dev, slot->image, nullptr), g_vk.fn.free(dev, slot->memory, nullptr);
    }
    *slot = { image, memory, like.format, w, h, false, false, input, g_vk.current };
    Log(input ? "Vulkan color is sRGB as the output: read from a %ux%u twin (format %u), copied in"
              : "Vulkan output has no storage usage: evaluating into a %ux%u twin (format %u), copied back",
        w, h, like.format);
    return slot;
}

static void Barrier(VkHandle cmd, VkHandle image, uint32_t srcStage, uint32_t srcAccess, uint32_t dstStage,
                    uint32_t dstAccess, uint32_t oldLayout, uint32_t newLayout)
{
    VkImageMemoryBarrier b { 45,        nullptr, srcAccess, dstAccess, oldLayout,
                             newLayout, ~0u,     ~0u,       image,     { kAspectColor, 0, 1, 0, 1 } };
    g_vk.fn.barrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The game's output, or its twin when it has no storage usage (made ready for NGX's compute writes in `cmd`).
static NgxResourceVk* Output(VkHandle cmd, void* native, NgxResourceVk& out)
{
    UnityVulkanImage image {};
    if (!native || !g_vk.unity->accessTexture(native, nullptr, 0, 0, 0, kAccessObserveOnly, &image))
        return nullptr;
    if (image.usage & kUsageStorage)
        return Access(native, true, out);
    if (!(image.usage & kUsageTransferDst) || image.samples > 1)
        return nullptr;
    auto* twin = TwinFor(image, false);
    VkHandle view = twin ? ViewFor(twin->image, twin->format, kAspectColor) : nullptr;
    if (!view)
        return nullptr;
    // Our image stays in GENERAL; NGX waits for its last access: the copy out, NGX's own write (a frame whose copy
    // was not recorded), or nothing on first use.
    uint32_t srcStage = twin->copied ? kStageTransfer : kStageCompute;
    uint32_t srcAccess = !twin->general ? 0 : twin->copied ? kAccessTransferRead : kAccessShaderWrite;
    Barrier(cmd, twin->image, srcStage, srcAccess, kStageCompute, kAccessShaderRead | kAccessShaderWrite,
            twin->general ? kLayoutGeneral : kLayoutUndefined, kLayoutGeneral);
    twin->general = true, twin->copied = false;
    g_vk.pending = { twin, native };
    out = {};
    out.resource.image = { view, twin->image, { kAspectColor, 0, 1, 0, 1 }, twin->format, twin->width, twin->height };
    out.readWrite = true;
    return &out;
}

// An sRGB colour's encoded values, copied into a UNORM twin, for an sRGB output written the same way.
static NgxResourceVk* EncodedColor(VkHandle cmd, void* native, NgxResourceVk& out)
{
    UnityVulkanImage image {};
    if (!native || !g_vk.unity->accessTexture(native, nullptr, 0, 0, 0, kAccessObserveOnly, &image) ||
        WithoutSrgb(image.format) == image.format || !(image.usage & kUsageTransferSrc) || image.samples > 1)
        return nullptr;
    auto* twin = TwinFor(image, true);
    VkHandle view = twin ? ViewFor(twin->image, twin->format, kAspectColor) : nullptr;
    if (!view || !g_vk.unity->accessTexture(native, nullptr, kLayoutTransferSrc, kStageTransfer, kAccessTransferRead,
                                            kAccessPipelineBarrier, &image))
        return nullptr;
    // Its last use was NGX reading it (or none): nothing to flush, only to wait for.
    Barrier(cmd, twin->image, kStageCompute, 0, kStageTransfer, kAccessTransferWrite,
            twin->general ? kLayoutGeneral : kLayoutUndefined, kLayoutGeneral);
    twin->general = true;
    VkImageCopy region {
        { kAspectColor, 0, 0, 1 }, {}, { kAspectColor, 0, 0, 1 }, {}, { twin->width, twin->height, 1 }
    };
    g_vk.fn.copy(cmd, image.image, kLayoutTransferSrc, twin->image, kLayoutGeneral, 1, &region);
    Barrier(cmd, twin->image, kStageTransfer, kAccessTransferWrite, kStageCompute, kAccessShaderRead, kLayoutGeneral,
            kLayoutGeneral);
    out = {};
    out.resource.image = { view, twin->image, { kAspectColor, 0, 1, 0, 1 }, twin->format, twin->width, twin->height };
    return &out;
}

// The frame's textures as NGX image-view resources (in `out`), or false.
bool VulkanResources(void* cmd, const Frame& f, Frame& out)
{
    g_vk.pending = {};
    UnityVulkanImage target {};
    bool encoded = f.output && g_vk.unity->accessTexture(f.output, nullptr, 0, 0, 0, kAccessObserveOnly, &target) &&
                   WithoutSrgb(target.format) != target.format;
    out.color = encoded ? EncodedColor(cmd, f.color, g_vk.resources[0]) : Access(f.color, false, g_vk.resources[0]);
    out.depth = Access(f.depth, false, g_vk.resources[1]);
    out.mv = Access(f.mv, false, g_vk.resources[2]);
    out.output = Output(cmd, f.output, g_vk.resources[3]);
    out.exposure = nullptr;
    bool ok = out.color && out.depth && out.mv && out.output;
    if (!ok)
        Log("%s on Vulkan: color %s, depth %s, motion vectors %s, output %s (format %u, usage 0x%X, samples %u)",
            f.source, out.color ? "ok" : "FAILED", out.depth ? "ok" : "FAILED", out.mv ? "ok" : "FAILED",
            out.output ? "ok" : "FAILED", target.format, target.usage, target.samples);
    return ok;
}

// After NGX: a twin's result is copied into the game's texture, which Unity puts into TRANSFER_DST first.
void VulkanFinish(void* cmd, bool evaluated)
{
    auto pending = g_vk.pending;
    g_vk.pending = {};
    if (!pending.twin || !evaluated)
        return;
    UnityVulkanImage dst {};
    if (!g_vk.unity->accessTexture(pending.output, nullptr, kLayoutTransferDst, kStageTransfer, kAccessTransferWrite,
                                   kAccessPipelineBarrier, &dst))
        return;
    Barrier(cmd, pending.twin->image, kStageCompute, kAccessShaderWrite, kStageTransfer, kAccessTransferRead,
            kLayoutGeneral, kLayoutGeneral);
    VkImageCopy region {
        { kAspectColor, 0, 0, 1 }, {}, { kAspectColor, 0, 0, 1 }, {}, { pending.twin->width, pending.twin->height, 1 }
    };
    g_vk.fn.copy(cmd, pending.twin->image, kLayoutGeneral, dst.image, kLayoutTransferDst, 1, &region);
    pending.twin->copied = true;
}

// A copy event (URP's TAA turned into a copy): recorded into Unity's command buffer, Unity putting both images into
// transfer layouts. Images of different sizes or formats are skipped (Vulkan has no silent no-op like D3D11).
void VulkanCopy(void* dstNative, void* srcNative)
{
    VkHandle cmd = g_vk.fn.copy ? VulkanBegin() : nullptr;
    UnityVulkanImage src {}, dst {};
    if (!cmd || !g_vk.unity->accessTexture(srcNative, nullptr, 0, 0, 0, kAccessObserveOnly, &src) ||
        !g_vk.unity->accessTexture(dstNative, nullptr, 0, 0, 0, kAccessObserveOnly, &dst))
        return;
    if (src.extent.width != dst.extent.width || src.extent.height != dst.extent.height || src.format != dst.format ||
        src.samples != dst.samples)
    {
        static bool logged; // render thread
        if (!logged && (logged = true))
            Log("Vulkan copy skipped: %ux%u format %u -> %ux%u format %u do not match", src.extent.width,
                src.extent.height, src.format, dst.extent.width, dst.extent.height, dst.format);
        return;
    }
    if (!g_vk.unity->accessTexture(srcNative, nullptr, kLayoutTransferSrc, kStageTransfer, kAccessTransferRead,
                                   kAccessPipelineBarrier, &src) ||
        !g_vk.unity->accessTexture(dstNative, nullptr, kLayoutTransferDst, kStageTransfer, kAccessTransferWrite,
                                   kAccessPipelineBarrier, &dst))
        return;
    VkImageCopy region {
        { kAspectColor, 0, 0, 1 }, {}, { kAspectColor, 0, 0, 1 }, {}, { src.extent.width, src.extent.height, 1 }
    };
    g_vk.fn.copy(cmd, src.image, kLayoutTransferSrc, dst.image, kLayoutTransferDst, 1, &region);
}
