// textures.cpp: native textures and render-buffer references (TextureRef, resolved on the render thread),
// D3D11 descriptions.
#include "bridge.h"

// 16-byte handles go by pointer (to a copy), 8-byte ones by value.
void* TextureHandleRef(const uint8_t* handle, const MethodInfo* toRenderTexture, int32_t handleSize)
{
    uint8_t copy[16] = {};
    memcpy(copy, handle, static_cast<size_t>(handleSize));
    void* fn = Code(toRenderTexture);
    void* rt = handleSize > 8 ? reinterpret_cast<void* (*) (const void*, const MethodInfo*)>(fn)(copy, toRenderTexture)
                              : reinterpret_cast<void* (*) (uint64_t, const MethodInfo*)>(fn)(
                                    *reinterpret_cast<uint64_t*>(copy), toRenderTexture);
    return TextureRef(rt);
}

bool Dx11Desc(void* resource, D3D11_TEXTURE2D_DESC& desc)
{
    desc = {};
    ID3D11Texture2D* t = nullptr;
    if (g_vulkan || UnityRenderer() == kRendererVulkan)
        return false; // a VkImage*, not a COM object
    if (!resource || RenderBuffersOf(resource) ||
        FAILED(static_cast<IUnknown*>(resource)->QueryInterface(IID_PPV_ARGS(&t))))
        return false; // a render-buffer reference is only resolved on the render thread
    t->GetDesc(&desc);
    t->Release();
    return true;
}

void LogFrameTextures(const Frame& f)
{
    for (auto [what, r] : { std::pair<const char*, void*> { "color", f.color },
                            { "depth", f.depth },
                            { "motion vectors", f.mv },
                            { "output", f.output } })
    {
        D3D11_TEXTURE2D_DESC d;
        Dx11Desc(r, d);
        Log("  %s: %p %ux%u format %d bind 0x%X samples %u", what, r, d.Width, d.Height, d.Format, d.BindFlags,
            d.SampleDesc.Count);
    }
}

// ID3D11Resource* or ID3D12Resource* (Vulkan: VkImage*), depending on the API Unity runs.
void* NativeTexture(void* texture)
{
    if (!texture)
        return nullptr;
    if (g_game.nativePtr)
        return reinterpret_cast<NativePtrFn>(Code(g_game.nativePtr))(texture, g_game.nativePtr);
    auto icall = reinterpret_cast<void* (*) (void*)>(g_game.nativePtrIcall);
    return icall(g_game.nativePtrInjected ? *reinterpret_cast<void**>(static_cast<uint8_t*>(texture) + g_game.cachedPtr)
                                          : texture);
}

// --- Render buffers ---
// GetNativeTexturePtr makes the main thread wait for Unity's render thread (R.E.P.O.: ~180 us a call; HF2: spikes up to
// 34 ms). A RenderTexture's render buffers (colorBuffer / depthBuffer) cost ~0.2 us to read, and Unity's plugin
// interface (TextureFromRenderBuffer) turns a render surface into the GPU resource on the render thread. So a texture
// bound for a frame goes as a tagged pointer to its render buffers, resolved in the render event: colour first, else
// depth (a depth-only texture has no colour resource), as GetNativeTexturePtr answers.
// With threaded rendering (the default) the main thread only holds Unity's client-side proxy of each surface, which
// TextureFromRenderBuffer misreads (HF2: a non-COM pointer; with -force-gfx-direct it matched). The proxy points at the
// render thread's surface at an offset Unity does not document, so it is found at run time: on the first textures,
// which also carry GetNativeTexturePtr's answer, by reading only committed memory for a pointer whose object leads (in
// one or two hops) to that exact resource, and TextureFromRenderBuffer on it giving the same answer. Until 8 textures
// agree every texture keeps that answer as a fallback; no match or any difference turns the route off for good.
// D3D11 / D3D12 only: Vulkan's AccessRenderBufferTexture changes resource state, so it cannot be probed this way.
// shortcut: 256 slots outlive the 16-frame ring (at most 6 textures each, plus copy events); grow them together.
static RenderBuffers g_rb[256]; // main thread writes, the render thread reads a frame or two later
static unsigned g_rbIndex;
static std::atomic<bool> g_rbOff, g_rbVerified;
constexpr ptrdiff_t kSurfaceUnknown = -2, kSurfaceDirect = -1;
static ptrdiff_t g_rbSurface = kSurfaceUnknown; // render thread: proxy offset of the render-thread surface
static struct
{
    bool resolved, usable;
    int renderer;
    void* renderTexture;
    const MethodInfo *color, *depth;                   // RenderTexture.colorBuffer / depthBuffer getters
    size_t bufferPtr;                                  // RenderBuffer.m_BufferPtr
    void*(__stdcall* fromRenderBuffer)(void* surface); // IUnityGraphicsD3D11/D3D12 TextureFromRenderBuffer
} g_rbApi;

static bool RenderBuffersUsable()
{
    if (g_rbApi.resolved)
        return g_rbApi.usable && !g_rbOff;
    int renderer = UnityRenderer(); // -1 until Unity's interfaces are captured (never under Wine): ask again later
    IUnityInterfaces* ui = g_unityInterfaces;
    if (renderer < 0 || !ui)
        return false;
    g_rbApi.resolved = true;
    g_rbApi.renderer = renderer;
    g_rbApi.renderTexture = FindClass("UnityEngine", "RenderTexture");
    void* renderBuffer = FindClass("UnityEngine", "RenderBuffer");
    auto getter = [&](const char* property, const char* method) -> const MethodInfo*
    {
        for (const char* name : { property, method })
            if (const MethodInfo* m =
                    g_rbApi.renderTexture ? il2cpp.methodFromName(g_rbApi.renderTexture, name, 0) : nullptr;
                m && !IsStub(m))
                return m;
        return nullptr;
    };
    g_rbApi.color = getter("get_colorBuffer", "GetColorBuffer");
    g_rbApi.depth = getter("get_depthBuffer", "GetDepthBuffer");
    bool ok = renderBuffer && g_rbApi.color && g_rbApi.depth;
    g_rbApi.bufferPtr = ok ? FieldOffset(renderBuffer, "m_BufferPtr", true, ok) : 0;
    if (renderer == kRendererD3D11)
    {
        auto d3d11 = static_cast<void* const*>(ui->getInterfaceSplit(0xAAB37EF87A87D748ull, 0xBF76967F07EFB177ull));
        g_rbApi.fromRenderBuffer = d3d11 ? reinterpret_cast<decltype(g_rbApi.fromRenderBuffer)>(d3d11[1]) : nullptr;
    }
    else if (renderer == kRendererD3D12)
    { // v5+ only; v7 has three more entries before it
        auto v7 = static_cast<void* const*>(ui->getInterfaceSplit(0x4624B0DA41B64AACull, 0x915AABCB9BC3F0D3ull));
        auto v6 = static_cast<void* const*>(ui->getInterfaceSplit(0xA396DCE58CAC4D78ull, 0xAFDD9B281F20B840ull));
        auto v5 = static_cast<void* const*>(ui->getInterfaceSplit(0xF5C8D8A37D37BC42ull, 0xB02DFE93B5064A27ull));
        void* fn = v7 ? v7[9] : v6 ? v6[6] : v5 ? v5[6] : nullptr;
        g_rbApi.fromRenderBuffer = reinterpret_cast<decltype(g_rbApi.fromRenderBuffer)>(fn);
    }
    g_rbApi.usable = ok = ok && g_rbApi.fromRenderBuffer;
    Log("textures: %s", ok ? "render buffers, resolved on the render thread (TextureFromRenderBuffer)"
                           : "GetNativeTexturePtr (no render-buffer route for this build / API)");
    return ok;
}

static void* BufferOf(void* texture, const MethodInfo* getter)
{
    alignas(16) uint8_t buffer[16] = {}; // RenderBuffer { int instanceId; IntPtr m_BufferPtr; }
    void* fn = Code(getter);
    if (g_mono)
        reinterpret_cast<void (*)(void*, void*, const MethodInfo*)>(fn)(texture, buffer, getter); // Mono: this, ret
    else
        reinterpret_cast<void (*)(void*, void*, const MethodInfo*)>(fn)(buffer, texture, getter); // MSVC: ret, this
    return *reinterpret_cast<void**>(buffer + g_rbApi.bufferPtr);
}

void* TextureRef(void* texture, bool depthBuffer)
{
    if (!texture)
        return nullptr;
    auto native = [&] { return depthBuffer ? NativeDepthBuffer(texture) : NativeTexture(texture); };
    if (!RenderBuffersUsable() || ObjectClass(texture) != g_rbApi.renderTexture)
        return native();
    RenderBuffers& rb = g_rb[g_rbIndex++ % 256];
    rb = { depthBuffer ? nullptr : BufferOf(texture, g_rbApi.color), BufferOf(texture, g_rbApi.depth), nullptr };
    if (!rb.color && !rb.depth)
        return native();
    if (!g_rbVerified)
        rb.check = native();
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(&rb) | 1);
}

const RenderBuffers* RenderBuffersOf(const void* ref)
{
    auto bits = reinterpret_cast<uintptr_t>(ref);
    return bits & 1 ? reinterpret_cast<const RenderBuffers*>(bits & ~uintptr_t { 1 }) : nullptr;
}

// How many bytes from `p` (up to `want`) are committed and readable, without touching them.
static size_t ReadableBytes(const void* p, size_t want)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (reinterpret_cast<uintptr_t>(p) < 0x10000 || (reinterpret_cast<uintptr_t>(p) & 7) ||
        !VirtualQuery(p, &mbi, sizeof mbi))
        return 0;
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & readable))
        return 0;
    size_t left = static_cast<size_t>(static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize -
                                      static_cast<const uint8_t*>(p));
    return (std::min)(left, want);
}

// `object` holds `value` within its first 0x200 bytes, directly or through one pointer it holds (Unity 6 D3D12:
// surface +0x128 -> resource holder -> ID3D12Resource*, read so by TextureFromRenderBuffer; D3D11 within 0x100).
static bool LeadsTo(const void* object, const void* value, int hops)
{
    size_t n = ReadableBytes(object, 0x200) / sizeof(void*);
    auto slots = static_cast<void* const*>(object);
    for (size_t i = 0; i < n; i++)
        if (slots[i] == value || (hops > 1 && LeadsTo(slots[i], value, hops - 1)))
            return true;
    return false;
}

// Unity's D3D12 TextureFromRenderBuffer faults when called outside its frame (Touhou, Unity 2022.3: the device's
// current-frame context is null between EndFrame and BeginFrame, read after Unity raised its device-ownership count).
// So on D3D12 it is only called to calibrate (see D3D12Texture); a fault there is caught and turns the route off.
static struct
{
    void* code;
    ULONG_PTR data;
} g_rbFault; // render thread: where the last guarded fault was

static int FaultFilter(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    g_rbFault = { e->ExceptionRecord->ExceptionAddress, e->ExceptionRecord->ExceptionInformation[1] };
    return EXCEPTION_EXECUTE_HANDLER;
}

static void* SafeFromRenderBuffer(void* surface)
{
    __try
    {
        return g_rbApi.fromRenderBuffer(surface);
    }
    __except (FaultFilter(GetExceptionInformation()))
    {
        return reinterpret_cast<void*>(1); // marker: faulted (never a real resource, which is aligned)
    }
}

static void* FromRenderBuffer(void* surface)
{
    void* r = SafeFromRenderBuffer(surface);
    if (r != reinterpret_cast<void*>(1))
        return r;
    // A fault may leave Unity's state half-changed: never call it again.
    if (!g_rbOff.exchange(true))
    {
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH] = L"?";
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(g_rbFault.code), &module);
        if (module)
            GetModuleFileNameW(module, path, MAX_PATH);
        Log("textures: Unity's render-buffer lookup faulted at %ls+0x%zX reading %p (surface %p): frame skipped, "
            "back to GetNativeTexturePtr",
            wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path,
            static_cast<size_t>(static_cast<uint8_t*>(g_rbFault.code) - reinterpret_cast<uint8_t*>(module)),
            reinterpret_cast<void*>(g_rbFault.data), surface);
    }
    return nullptr;
}

// D3D12: the surface's texture holder, whose first field is the ID3D12Resource* (Unity 2021-6: +0x128), found on the
// calibration texture. Read directly afterwards: no Unity call, so no frame state or lock involved. A holder or
// resource that is missing, or whose vtable is not the calibration resource's (one per driver), reads as no texture
// (a depth-only texture's colour surface has none). Not found: Unity's lookup stays, guarded.
static ptrdiff_t g_rbHolder = -1; // render thread
static void* g_rbResourceVtable;

static void LearnHolder(void* surface, void* resource)
{
    if (g_rbApi.renderer != kRendererD3D12)
        return;
    auto slots = static_cast<void* const*>(surface);
    size_t n = ReadableBytes(surface, 0x200) / sizeof(void*);
    for (size_t i = 0; i < n; i++)
        if (ReadableBytes(slots[i], sizeof(void*)) && *static_cast<void* const*>(slots[i]) == resource)
        {
            g_rbHolder = static_cast<ptrdiff_t>(i * sizeof(void*));
            g_rbResourceVtable = *static_cast<void**>(resource);
            return Log("textures: D3D12 texture holder at +0x%zX of each surface, read directly",
                       static_cast<size_t>(g_rbHolder));
        }
}

static void* D3D12Texture(void* surface)
{
    auto read = [](const void* p) { return ReadableBytes(p, sizeof(void*)) ? *static_cast<void* const*>(p) : nullptr; };
    void* resource = read(read(static_cast<uint8_t*>(surface) + g_rbHolder));
    return resource && read(resource) == g_rbResourceVtable ? resource : nullptr;
}

// Render thread, on a texture with GetNativeTexturePtr's answer: where the render-thread surface is.
static void FindSurface(const RenderBuffers& rb)
{
    for (void* proxy : { rb.color, rb.depth }) // single-threaded rendering: the buffer is the surface itself
        if (proxy && LeadsTo(proxy, rb.check, 2) && FromRenderBuffer(proxy) == rb.check)
        {
            g_rbSurface = kSurfaceDirect;
            LearnHolder(proxy, rb.check);
            return Log("textures: render buffers are the render thread's surfaces (single-threaded rendering)");
        }
    for (ptrdiff_t k = 0; k < 0x100; k += sizeof(void*))
        for (void* proxy : { rb.color, rb.depth })
        {
            void* surface = proxy && ReadableBytes(static_cast<uint8_t*>(proxy) + k, 8)
                                ? *reinterpret_cast<void**>(static_cast<uint8_t*>(proxy) + k)
                                : nullptr;
            if (surface && LeadsTo(surface, rb.check, 2) && FromRenderBuffer(surface) == rb.check)
            {
                g_rbSurface = k;
                LearnHolder(surface, rb.check);
                return Log("textures: threaded rendering, render-thread surface at +0x%zX of each render buffer",
                           static_cast<size_t>(k));
            }
        }
    if (!g_rbOff.exchange(true))
        Log("textures: no render-thread surface found behind the render buffers: back to GetNativeTexturePtr");
}

static void* SurfaceTexture(void* proxy)
{
    if (!proxy)
        return nullptr;
    void* surface = proxy;
    if (g_rbSurface != kSurfaceDirect)
    {
        auto link = static_cast<uint8_t*>(proxy) + g_rbSurface;
        surface = ReadableBytes(link, sizeof(void*)) ? *reinterpret_cast<void**>(link) : nullptr;
    }
    if (!surface || g_rbOff)
        return nullptr;
    return g_rbHolder >= 0 ? D3D12Texture(surface) : FromRenderBuffer(surface);
}

// Render thread: the GPU resource behind one of Unity's own render buffers (the screen's), through the calibrated
// render-thread surface and Unity's lookup, never the holder read (a swap-chain surface may change its resource).
void* ResolveRenderBuffer(void* proxy)
{
    if (!proxy || g_rbSurface == kSurfaceUnknown || g_rbOff || !g_rbApi.fromRenderBuffer)
        return nullptr;
    void* surface = proxy;
    if (g_rbSurface != kSurfaceDirect)
    {
        auto link = static_cast<uint8_t*>(proxy) + g_rbSurface;
        surface = ReadableBytes(link, sizeof(void*)) ? *reinterpret_cast<void**>(link) : nullptr;
    }
    return surface ? FromRenderBuffer(surface) : nullptr;
}

void* ResolveTexture(void* ref)
{
    const RenderBuffers* rb = RenderBuffersOf(ref);
    if (!rb)
        return ref;
    if (g_rbSurface == kSurfaceUnknown && rb->check && !g_rbOff)
        FindSurface(*rb);
    void* r = nullptr;
    if (g_rbSurface != kSurfaceUnknown && !(g_rbOff && rb->check))
    {
        r = SurfaceTexture(rb->color);
        if (!r)
            r = SurfaceTexture(rb->depth);
    }
    if (!rb->check)
        return r;
    static int verified; // render thread
    if (r == rb->check)
    {
        if (++verified == 8 && !g_rbVerified.exchange(true))
            Log("textures: render buffers verified against GetNativeTexturePtr (8 textures)");
        return r;
    }
    if (!g_rbOff.exchange(true))
        Log("textures: render buffer resolved to %p, GetNativeTexturePtr says %p: back to GetNativeTexturePtr", r,
            rb->check);
    return rb->check;
}
