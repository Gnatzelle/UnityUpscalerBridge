// unity.cpp: managed-side helpers shared by the built-in pipeline and URP 10-13 paths (unity.h).
#include "unity.h"
#include <unordered_map>
#include <vector>

GlobalTextureApi g_gt;
RtApi g_rt;
// CameraMotionVectors for PPv1 / PPv2 TAA: camera motion rebuilt from depth, as built-in TAA (Subnautica). Main thread:
// the matrices captured while the camera is jittered (PPv1: after its SetProjectionMatrix; PPv2: while it records its
// TAA), and last frame's.
CameraMatrices g_ppMv;

// Shared by PPv1 and PPv2: Shader.PropertyToID / GetGlobalTexture(int) and RenderTexture.GetNativeDepthBufferPtr.
// Install thread, metadata only; true when globals can be looked up.
bool ResolveGlobalTextureApi()
{
    static bool done, ok;
    if (done)
        return ok;
    done = true;
    void* shader = FindClass("UnityEngine", "Shader");
    g_gt.propertyToId = FindManaged("UnityEngine", "Shader", "PropertyToID", 1, "UnityEngine.Shader::PropertyToID");
    void* renderTexture = FindClass("UnityEngine", "RenderTexture");
    g_gt.depthBufferPtr = renderTexture ? il2cpp.methodFromName(renderTexture, "GetNativeDepthBufferPtr", 0) : nullptr;
    if (g_gt.depthBufferPtr && IsStub(g_gt.depthBufferPtr))
        g_gt.depthBufferPtr = nullptr;
    void* int32 = FindClass("System", "Int32");
    void* iter = nullptr;
    while (const MethodInfo* m =
               shader ? il2cpp.classGetMethods(shader, &iter) : nullptr) // GetGlobalTexture(int), not (string)
        if (!strcmp(il2cpp.methodGetName(m), "GetGlobalTexture") && il2cpp.methodGetParamCount(m) == 1 &&
            il2cpp.classFromType(il2cpp.methodGetParam(m, 0)) == int32 && !IsStub(m))
            g_gt.getGlobal.method = m;
    // Unity 2019.4 IL2CPP builds strip GetGlobalTexture(int) when the game never calls it (Life is Strange: Before the
    // Storm Remastered); the engine still registers its binding, which returns the Texture object.
    if (!g_gt.getGlobal.method && il2cpp.resolveIcall)
        g_gt.getGlobal.icall = il2cpp.resolveIcall("UnityEngine.Shader::GetGlobalTextureImpl");
    return ok = g_gt.propertyToId.found() && il2cpp.stringNew;
}

// Shader.PropertyToID(name); main thread, after ResolveGlobalTextureApi.
int ShaderPropertyId(const char* name)
{
    void* text = il2cpp.stringNew(name);
    return CallManaged<int>(g_gt.propertyToId, text);
}

// The configured motion-vector / depth names as shader property ids; main thread, once.
void EnsureGlobalIds()
{
    static bool done;
    if (done)
        return;
    done = true;
    g_gt.mvId = ShaderPropertyId(g_opt.ppMotionVectors);
    g_gt.depthId = ShaderPropertyId(g_opt.ppDepth);
    g_gt.mvNamed = strcmp(g_opt.ppMotionVectors, "_CameraMotionVectorsTexture") != 0;
    g_gt.depthNamed = strcmp(g_opt.ppDepth, "_CameraDepthTexture") != 0;
    Log("motion vectors from %s, depth from %s (global textures; PPv2 reads Unity's own from its bound TAA inputs)",
        g_opt.ppMotionVectors, g_opt.ppDepth);
}

bool HasGlobalTexture() { return g_gt.getGlobal.found(); }

void* GlobalTexture(int id) { return CallManaged<void*>(g_gt.getGlobal, id); }

void* GlobalNative(int id)
{
    void* texture = GlobalTexture(id);
    return texture ? NativeTexture(texture) : nullptr;
}

void* NativeDepthBuffer(void* renderTexture)
{
    return g_gt.depthBufferPtr ? reinterpret_cast<void* (*) (void*, const MethodInfo*)>(Code(g_gt.depthBufferPtr))(
                                     renderTexture, g_gt.depthBufferPtr)
                               : nullptr;
}

// The depth texture set globally under `id`. A global naming a RenderTexture whose colour is not depth-like (The Long
// Dark's _MergedDepthTexture: an RGBA16F motion-vector target) stands for that target's depth buffer.
void* GlobalDepthNative(int id)
{
    void* texture = GlobalTexture(id);
    void* native = texture ? NativeTexture(texture) : nullptr;
    static void* renderTexture = FindClass("UnityEngine", "RenderTexture"); // main thread
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;                               // D3D11 or D3D12 (PPv1 runs on both)
    ID3D12Resource* d3d12 = nullptr;
    if (D3D11_TEXTURE2D_DESC d; Dx11Desc(native, d))
        format = d.Format;
    else if (native && SUCCEEDED(static_cast<IUnknown*>(native)->QueryInterface(IID_PPV_ARGS(&d3d12))))
        format = d3d12->GetDesc().Format, d3d12->Release();
    if (!native || !g_gt.depthBufferPtr || ObjectClass(texture) != renderTexture || format == DXGI_FORMAT_UNKNOWN ||
        DepthLikeFormat(format))
        return native;
    void* depth = NativeDepthBuffer(texture);
    return depth ? depth : native;
}

bool TextureSize(void* native, uint32_t& w, uint32_t& h, bool& hdr)
{
    auto unknown = static_cast<IUnknown*>(native);
    ID3D11Texture2D* t11 = nullptr;
    ID3D12Resource* t12 = nullptr;
    DXGI_FORMAT format;
    if (!unknown)
        return false;
    if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&t11))))
    {
        D3D11_TEXTURE2D_DESC d;
        t11->GetDesc(&d);
        t11->Release();
        w = d.Width, h = d.Height, format = d.Format;
    }
    else if (SUCCEEDED(unknown->QueryInterface(IID_PPV_ARGS(&t12))))
    {
        D3D12_RESOURCE_DESC d = t12->GetDesc();
        t12->Release();
        w = static_cast<uint32_t>(d.Width), h = d.Height, format = d.Format;
    }
    else
    {
        return false;
    }
    hdr = (format >= DXGI_FORMAT_R32G32B32A32_TYPELESS && format <= DXGI_FORMAT_R32G32B32A32_SINT) ||
          (format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && format <= DXGI_FORMAT_R16G16B16A16_SINT) ||
          format == DXGI_FORMAT_R11G11B10_FLOAT;
    return true;
}

// --- Textures of ours, filled by blits in the engine's command buffer (PPv2 on D3D12, built-in Force TAA) ---
// Where the bridge cannot read what the engine has bound, it copies the engine's targets into RenderTextures of its own
// and hands NGX those as render-buffer references, which resolve on D3D11, D3D12 and Vulkan alike.

// A method by name whose parameters are exactly these classes (overloads).
const MethodInfo* MethodWithParams(void* klass, const char* name, std::initializer_list<void*> params)
{
    void* iter = nullptr;
    while (const MethodInfo* m = klass ? il2cpp.classGetMethods(klass, &iter) : nullptr)
    {
        if (strcmp(il2cpp.methodGetName(m), name) != 0 || il2cpp.methodGetParamCount(m) != params.size())
            continue;
        uint32_t i = 0;
        bool all = true;
        for (void* p : params)
            all = all && il2cpp.classFromType(il2cpp.methodGetParam(m, i++)) == p;
        if (all && !IsStub(m))
            return m;
    }
    return nullptr;
}

// Metadata only, once; true when every method is there (the log names what is missing).
bool ResolveRtApi()
{
    static bool done;
    if (done)
        return g_rt.ok;
    done = true;
    void* intClass = FindClass("System", "Int32");
    void* texture = FindClass("UnityEngine", "Texture");
    void* rti = FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    g_rt.rtClass = FindClass("UnityEngine", "RenderTexture");
    g_rt.cbClass = FindClass("UnityEngine.Rendering", "CommandBuffer");
    g_rt.rtCtor = MethodWithParams(g_rt.rtClass, ".ctor",
                                   { intClass, intClass, intClass, FindClass("UnityEngine", "RenderTextureFormat"),
                                     FindClass("UnityEngine", "RenderTextureReadWrite") });
    g_rt.rtRandomWrite = MethodWithParams(g_rt.rtClass, "set_enableRandomWrite", { FindClass("System", "Boolean") });
    if (!g_rt.rtRandomWrite && il2cpp.resolveIcall) // a property setter's binding: (this, value) in every version
        g_rt.randomWriteIcall = il2cpp.resolveIcall("UnityEngine.RenderTexture::set_enableRandomWrite");
    g_rt.rtCreate = MethodWithParams(g_rt.rtClass, "Create", {});
    g_rt.destroy =
        MethodWithParams(FindClass("UnityEngine", "Object"), "Destroy", { FindClass("UnityEngine", "Object") });
    g_rt.setHideFlags = MethodWithParams(FindClass("UnityEngine", "Object"), "set_hideFlags",
                                         { FindClass("UnityEngine", "HideFlags") });
    g_rt.blitIds = MethodWithParams(g_rt.cbClass, "Blit", { rti, rti });
    g_rt.blitTexture = MethodWithParams(g_rt.cbClass, "Blit", { texture, rti });
    void* vector2 = FindClass("UnityEngine", "Vector2");
    g_rt.blitTextureScaled = MethodWithParams(g_rt.cbClass, "Blit", { texture, rti, vector2, vector2 });
    g_rt.copyIds = MethodWithParams(g_rt.cbClass, "CopyTexture", { rti, rti });
    // IL2CPP stripped the C# wrappers the game never calls (POSTAL: Brain Damaged); the engine keeps the bindings.
    // Their parameters are taken from Unity's C# reference source, read for 2020.3 and 2021.3 (identical there): other
    // versions are not guessed. Unity 6 passes the command buffer's pointer instead and renames them.
    int year = 0, minor = 0, patch = 0;
    bool known = UnityVersion(year, minor, patch) && minor == 3 && (year == 2020 || year == 2021);
    if (known && il2cpp.resolveIcall && !g_rt.blitIds)
        g_rt.blitIcall = il2cpp.resolveIcall("UnityEngine.Rendering.CommandBuffer::Blit_Identifier_Injected");
    if (known && il2cpp.resolveIcall && !g_rt.copyIds)
        g_rt.copyIcall = il2cpp.resolveIcall("UnityEngine.Rendering.CommandBuffer::CopyTexture_Internal");
    if (known && il2cpp.resolveIcall && !g_rt.blitTexture) // TUNIC
        g_rt.blitTextureIcall = il2cpp.resolveIcall("UnityEngine.Rendering.CommandBuffer::Blit_Texture_Injected");
    if (g_rt.blitIcall || g_rt.copyIcall || g_rt.blitTextureIcall || g_rt.randomWriteIcall)
        Log("textures of ours: %s%s%s%s through the engine binding (stripped, Unity %d.%d)",
            g_rt.blitIcall ? "CommandBuffer.Blit(RTI, RTI) " : "", g_rt.copyIcall ? "CopyTexture " : "",
            g_rt.blitTextureIcall ? "Blit(Texture, RTI) " : "", g_rt.randomWriteIcall ? "enableRandomWrite " : "", year,
            minor);
    g_rt.rtiFromType =
        MethodWithParams(rti, ".ctor", { FindClass("UnityEngine.Rendering", "BuiltinRenderTextureType") });
    g_rt.rtiFromTexture = MethodWithParams(rti, ".ctor", { texture });
    if (!g_mono && g_rt.rtiFromType && g_rt.rtiFromTexture && RtiOf(kCameraTarget, nullptr).bytes[0] != kCameraTarget)
    { // Prodeus: both kept with bodies that set nothing (every identifier all zeros)
        g_rt.rtiFromType = g_rt.rtiFromTexture = nullptr;
        Log("textures of ours: RenderTargetIdentifier constructors set nothing");
    }
    if (!g_rt.rtiFromType || !g_rt.rtiFromTexture)
    { // TUNIC: both stripped; what they do is filling these
        bool fields = true;
        g_rt.rtiType = FieldOffset(rti, "m_Type", true, fields);
        g_rt.rtiNameId = FieldOffset(rti, "m_NameID", true, fields);
        g_rt.rtiInstance = FieldOffset(rti, "m_InstanceID", true, fields);
        g_rt.rtiBuffer = FieldOffset(rti, "m_BufferPointer", true, fields);
        g_rt.rtiMip = FieldOffset(rti, "m_MipLevel", true, fields);
        g_rt.rtiFace = FieldOffset(rti, "m_CubeFace", true, fields);
        g_rt.rtiSlice = FieldOffset(rti, "m_DepthSlice", true, fields);
        // Since Unity 2018 the id lives in the native object; GetInstanceID reads it there (no managed field)
        g_rt.getInstanceId = FindManaged("UnityEngine", "Object", "GetInstanceID", 0, nullptr);
        if (!g_rt.getInstanceId.found())
        {
            Managed offset = FindManaged("UnityEngine", "Object", "GetOffsetOfInstanceIDInCPlusPlusObject", 0,
                                         "UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject");
            g_rt.cachedPtr = FieldOffset(FindClass("UnityEngine", "Object"), "m_CachedPtr", false, fields);
            g_rt.instanceIdAt = offset.found() ? CallManaged<int>(offset) : -1;
            fields = fields && g_rt.instanceIdAt >= 0;
        }
        g_rt.rtiByFields = fields;
        Log("textures of ours: RenderTargetIdentifier constructors stripped, %s",
            fields ? "filled field by field"
            : g_rt.instanceIdAt < 0 && !g_rt.getInstanceId.found()
                ? "no instance id (Object.GetInstanceID / GetOffsetOfInstanceIDInCPlusPlusObject)"
                : "its fields not found by name");
    }
    uint32_t align = 0;
    g_rt.rtiSize = rti && il2cpp.classValueSize ? il2cpp.classValueSize(rti, &align) : 0;
    g_rt.cbCtor = MethodWithParams(g_rt.cbClass, ".ctor", {});
    g_rt.cbClear = MethodWithParams(g_rt.cbClass, "Clear", {});
    struct Need
    {
        const char* name;
        bool found;
    } needs[] = {
        { "RenderTexture(w, h, depth, format, readWrite)", g_rt.rtCtor != nullptr },
        { "RenderTexture.enableRandomWrite", g_rt.rtRandomWrite || g_rt.randomWriteIcall },
        { "RenderTexture.Create", g_rt.rtCreate != nullptr },
        { "Object.Destroy", g_rt.destroy != nullptr },
        { "CommandBuffer.Blit / CopyTexture", (g_rt.blitIds || g_rt.blitIcall) && (g_rt.copyIds || g_rt.copyIcall) },
        { "RenderTargetIdentifier constructors",
          ((g_rt.rtiFromType && g_rt.rtiFromTexture) || g_rt.rtiByFields) && g_rt.rtiSize > 0 && g_rt.rtiSize <= 64 },
        { "object creation", il2cpp.objectNew && il2cpp.gchandleNew },
    };
    char missing[512] = "";
    for (const Need& n : needs)
        if (!n.found)
            strcat_s(missing, *missing ? "; " : ""), strcat_s(missing, n.name);
    if (*missing)
        return Log("textures of ours unavailable, missing (stripped?): %s", missing), false;
    return g_rt.ok = true;
}

static int InstanceIdOf(void* object)
{
    auto* native = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(object) + g_rt.cachedPtr);
    return native ? *reinterpret_cast<int*>(native + g_rt.instanceIdAt) : 0;
}

Rti RtiOf(int builtin, void* texture)
{
    Rti r {};
    const MethodInfo* ctor = texture ? g_rt.rtiFromTexture : g_rt.rtiFromType;
    if (!ctor)
    { // As RenderTargetIdentifier(BuiltinRenderTextureType) / (Texture) set them (Unity's C# reference source)
        constexpr int kRenderTexture = -2, kBindableTexture = -1, kCubeFaceUnknown = -1; // BuiltinRenderTextureType
        auto at = [&](size_t off) -> int& { return *reinterpret_cast<int*>(r.bytes + off); };
        at(g_rt.rtiType) = !texture                               ? builtin
                           : ObjectClass(texture) == g_rt.rtClass ? kRenderTexture
                                                                  : kBindableTexture;
        at(g_rt.rtiNameId) = -1;
        at(g_rt.rtiInstance) = !texture                     ? 0
                               : g_rt.getInstanceId.found() ? CallManaged<int>(g_rt.getInstanceId, texture)
                                                            : InstanceIdOf(texture);
        *reinterpret_cast<void**>(r.bytes + g_rt.rtiBuffer) = nullptr;
        at(g_rt.rtiMip) = 0, at(g_rt.rtiFace) = kCubeFaceUnknown, at(g_rt.rtiSlice) = 0;
        return r;
    }
    if (texture)
        reinterpret_cast<void (*)(Rti*, void*, const MethodInfo*)>(Code(ctor))(&r, texture, ctor);
    else
        reinterpret_cast<void (*)(Rti*, int, const MethodInfo*)>(Code(ctor))(&r, builtin, ctor);
    return r;
}
void Blit(void* cmd, Rti from, Rti to)
{
    if (g_rt.blitIds)
        return reinterpret_cast<void (*)(void*, Rti*, Rti*, const MethodInfo*)>(Code(g_rt.blitIds))(cmd, &from, &to,
                                                                                                    g_rt.blitIds);
    // What Blit(RTI, RTI) passes: no material, pass -1, scale (1, 1), offset (0, 0), Texture2DArray.allSlices (-1),
    // slice 0; the Vector2s go by reference (the _Injected binding)
    float scale[2] = { 1.0f, 1.0f }, offset[2] = { 0.0f, 0.0f };
    reinterpret_cast<void (*)(void*, Rti*, Rti*, void*, int, float*, float*, int, int)>(g_rt.blitIcall)(
        cmd, &from, &to, nullptr, -1, scale, offset, -1, 0);
}
// Bytes as they are (same size, compatible formats): no sRGB decode / encode on the way.
void Copy(void* cmd, Rti from, Rti to)
{
    if (g_rt.copyIds)
        return reinterpret_cast<void (*)(void*, Rti*, Rti*, const MethodInfo*)>(Code(g_rt.copyIds))(cmd, &from, &to,
                                                                                                    g_rt.copyIds);
    // What CopyTexture(RTI, RTI) passes: whole source (-1 x 6), whole destination (-1 x 4), mode 0x1
    reinterpret_cast<void (*)(void*, Rti*, int, int, int, int, int, int, Rti*, int, int, int, int, int)>(
        g_rt.copyIcall)(cmd, &from, -1, -1, -1, -1, -1, -1, &to, -1, -1, -1, -1, 0x1);
}
// Blit(Texture, RTI) through its binding: no material, pass -1, the given scale and offset (by reference),
// Texture2DArray.allSlices (-1), slice 0, as the C# overloads pass them
static void BlitTextureBinding(void* cmd, void* texture, Rti* to, float sx, float sy, float ox, float oy)
{
    float scale[2] = { sx, sy }, offset[2] = { ox, oy };
    reinterpret_cast<void (*)(void*, void*, Rti*, void*, int, float*, float*, int, int)>(g_rt.blitTextureIcall)(
        cmd, texture, to, nullptr, -1, scale, offset, -1, 0);
}
void BlitTexture(void* cmd, void* texture, Rti to)
{
    if (!g_rt.blitTexture)
        return BlitTextureBinding(cmd, texture, &to, 1.0f, 1.0f, 0.0f, 0.0f);
    reinterpret_cast<void (*)(void*, void*, Rti*, const MethodInfo*)>(Code(g_rt.blitTexture))(cmd, texture, &to,
                                                                                              g_rt.blitTexture);
}
// Upside down: uv * (1, -1) + (0, 1); a texture source only (from the backbuffer Unity copies and ignores the scale).
// Vector2 (8 bytes) goes by value in one register. Without that overload (stripped by IL2CPP), as it is.
void BlitTextureFlipped(void* cmd, void* texture, Rti to)
{
    if (!g_rt.blitTextureScaled && g_rt.blitTextureIcall)
        return BlitTextureBinding(cmd, texture, &to, 1.0f, -1.0f, 0.0f, 1.0f);
    if (!g_rt.blitTextureScaled)
        return BlitTexture(cmd, texture, to);
    auto vec2 = [](float x, float y)
    {
        uint64_t v;
        float xy[2] = { x, y };
        memcpy(&v, xy, 8);
        return v;
    };
    reinterpret_cast<void (*)(void*, void*, Rti*, uint64_t, uint64_t, const MethodInfo*)>(Code(g_rt.blitTextureScaled))(
        cmd, texture, &to, vec2(1.0f, -1.0f), vec2(0.0f, 1.0f), g_rt.blitTextureScaled);
}

// Whether a UnityEngine.Object's engine object still exists (C#'s `obj != null`). A destroyed one keeps its managed
// wrapper, and its engine bindings throw NullReferenceException, which crashes through a frame of ours.
bool Alive(void* object)
{
    static size_t cachedPtr = OptionalOffset(FindClass("UnityEngine", "Object"), "m_CachedPtr", false); // metadata only
    return object && (cachedPtr == kNoField || *reinterpret_cast<void**>(static_cast<uint8_t*>(object) + cachedPtr));
}

// A RenderTexture of ours (no depth buffer), kept alive by a GC handle. ARGBHalf has no sRGB variant, so an output in
// it can take random writes. A GC handle is no root for Resources.UnloadUnusedAssets, which destroys a texture only
// our handle holds (KSP runs it on every scene change): DontUnloadUnusedAsset keeps it.
void* NewTexture(uint32_t w, uint32_t h, int format, bool randomWrite, uintptr_t& handle)
{
    void* rt = il2cpp.objectNew(g_rt.rtClass);
    if (!rt)
        return nullptr;
    constexpr int kLinear = 1; // RenderTextureReadWrite: no sRGB view, so 8-bit data stays as stored (and takes UAVs)
    constexpr int kDontUnloadUnusedAsset = 32; // HideFlags
    reinterpret_cast<void (*)(void*, int, int, int, int, int, const MethodInfo*)>(Code(g_rt.rtCtor))(
        rt, static_cast<int>(w), static_cast<int>(h), 0, format, kLinear, g_rt.rtCtor);
    if (g_rt.setHideFlags)
        reinterpret_cast<void (*)(void*, int, const MethodInfo*)>(Code(g_rt.setHideFlags))(rt, kDontUnloadUnusedAsset,
                                                                                           g_rt.setHideFlags);
    if (randomWrite)
        CallManaged<void>(Managed { g_rt.rtRandomWrite, g_rt.randomWriteIcall }, rt, true);
    if (!reinterpret_cast<bool (*)(void*, const MethodInfo*)>(Code(g_rt.rtCreate))(rt, g_rt.rtCreate))
        return nullptr;
    handle = il2cpp.gchandleNew(rt, false);
    return rt;
}
void FreeTexture(void*& rt, uintptr_t& handle)
{
    if (Alive(rt))
        reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_rt.destroy))(rt, g_rt.destroy);
    if (handle && il2cpp.gchandleFree)
        il2cpp.gchandleFree(handle);
    rt = nullptr, handle = 0;
}

// Our command buffer, made on the main thread the first time a frame needs it (constructors run game code).
bool EnsureCommandBuffer(void*& cmd, uintptr_t& handle)
{
    if (cmd)
        return true;
    void* made = il2cpp.objectNew(g_rt.cbClass);
    if (!made)
        return false;
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_rt.cbCtor))(made, g_rt.cbCtor);
    handle = il2cpp.gchandleNew(made, false);
    cmd = made;
    return true;
}
void ClearCommandBuffer(void* cmd)
{
    reinterpret_cast<void (*)(void*, const MethodInfo*)>(Code(g_rt.cbClear))(cmd, g_rt.cbClear);
}

// PPv1/PPv2 read texture sizes and formats through D3D: on Vulkan (a texture pointer is a VkImage*) both step aside.
int Renderer()
{
    static int renderer = -1; // main thread
    if (renderer < 0)
        renderer = MainThreadRenderer();
    return renderer;
}

// A RenderTexture input (PPv1, built-in TAA): its reference, size and HDR-ness. A RenderTexture answers from managed
// state; anything else (a global left unset can be a Texture2D) through its native texture. `depthGlobal`: a
// RenderTexture whose colour is not depth-like stands for its depth buffer (The Long Dark's _MergedDepthTexture, as
// GlobalDepthNative).
void* TextureInput(void* texture, uint32_t& w, uint32_t& h, bool& hdr, bool depthGlobal)
{
    static void* renderTexture = FindClass("UnityEngine", "RenderTexture"); // main thread
    if (!texture)
        return nullptr;
    if (!g_rt.getWidth || ObjectClass(texture) != renderTexture)
    {
        if (Renderer() == kRendererVulkan)
            return nullptr; // TextureSize reads D3D descriptions: a VkImage* is not one
        void* native = NativeTexture(texture);
        return native && TextureSize(native, w, h, hdr) ? native : nullptr;
    }
    if (!Alive(texture))
        return nullptr; // a global still naming a texture since destroyed, or ours unloaded
    auto get = [&](const MethodInfo* m)
    { return reinterpret_cast<int (*)(void*, const MethodInfo*)>(Code(m))(texture, m); };
    int format = get(g_rt.getFormat);
    w = static_cast<uint32_t>(get(g_rt.getWidth)), h = static_cast<uint32_t>(get(g_rt.getHeight));
    hdr = HdrRenderTextureFormat(format);
    if (depthGlobal && g_gt.depthBufferPtr && !DepthLikeRenderTextureFormat(format))
    {
        // Vulkan: a depth buffer pointer is not a texture IUnityGraphicsVulkan::AccessTexture takes; v1 keeps its TAA.
        if (Renderer() == kRendererVulkan)
            return nullptr;
        if (void* depth = TextureRef(texture, true))
            return depth; // none: the texture itself, as GlobalDepthNative
    }
    return TextureRef(texture);
}

float Halton(unsigned i, unsigned base)
{
    float f = 1.0f, r = 0.0f;
    for (; i; i /= base)
        f /= static_cast<float>(base), r += f * static_cast<float>(i % base);
    return r;
}

void GetMatrix(const MethodInfo* getter, void* camera, float m[16])
{
    void* code = Code(getter);
    if (g_mono)
        reinterpret_cast<void (*)(void*, float*, const MethodInfo*)>(code)(camera, m, getter);
    else
        reinterpret_cast<void (*)(float*, void*, const MethodInfo*)>(code)(m, camera, getter);
}

// Unity's Matrix4x4 (column by column) as rows and columns; `gpu`: a projection as the GPU gets it on D3D when the
// camera renders into a texture (GL.GetGPUProjectionMatrix(p, true)): Y flipped, Z reversed into [0, 1]. That is the
// space Unity's depth texture holds (bottom row first), which the rebuild shader reads.
void ToMat(const float m[16], Mat4 out, bool gpu)
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            out[r][c] = m[c * 4 + r];
    if (!gpu)
        return;
    for (int c = 0; c < 4; c++)
        out[1][c] = -out[1][c], out[2][c] = -0.5 * out[2][c] + 0.5 * out[3][c];
}

// PPv1 / PPv2 + CameraMotionVectors (main thread), while the camera is jittered: projectionMatrix is jittered,
// nonJitteredProjectionMatrix not; depth is rendered with the jittered one.
void PpCaptureMatrices(void* camera)
{
    if (!g_ppMv.getProj)
        return;
    float p[16], np[16], v[16];
    GetMatrix(g_ppMv.getProj, camera, p), GetMatrix(g_ppMv.getNonJittered, camera, np),
        GetMatrix(g_ppMv.getView, camera, v);
    ToMat(np, g_ppMv.proj, true), ToMat(p, g_ppMv.projJittered, true), ToMat(v, g_ppMv.view, false);
    g_ppMv.captured = camera;
}

// As built-in TAA's rebuild: every pixel gets camera motion only (objects moving on their own get none), or with
// ObjectMotion the game's own value where it reads as an object's motion (exact zeros count as missing). `always`: the
// path has no motion vectors of its own (URP 10-13), so the options do not decide.
void PpFillRebuild(Frame& f, void* camera, const char* label, bool always)
{
    if (!camera || camera != g_ppMv.captured || !(g_opt.cameraMotionVectors || g_opt.objectMotion || always) ||
        (Renderer() != kRendererD3D11 && Renderer() != kRendererD3D12))
    {
        if (camera != g_ppMv.captured)
            g_ppMv.prevCamera = nullptr; // no matrices this frame: the next starts over
        return;
    }
    g_ppMv.captured = nullptr;
    if (g_ppMv.prevCamera != camera) // a new camera: no motion this frame
        memcpy(g_ppMv.prevProj, g_ppMv.proj, sizeof(Mat4)), memcpy(g_ppMv.prevView, g_ppMv.view, sizeof(Mat4));
    Mat4 prevShifted; // last frame's projection with this frame's jitter, so the jitter cancels out of the motion
    memcpy(prevShifted, g_ppMv.prevProj, sizeof(Mat4));
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++)
            prevShifted[r][c] += g_ppMv.projJittered[r][c] - g_ppMv.proj[r][c];
    if (FillRebuild(f.rebuild, g_ppMv.projJittered, g_ppMv.view, prevShifted, g_ppMv.prevView, 2.0f))
    {
        bool keep = !always && g_opt.objectMotion; // Unity's own motion: unjittered, nothing to take off
        f.rebuild.keepObjects = keep, f.rebuild.fix[3] = keep ? 1.0f : 0.0f;
        static const char* told[2]; // main thread: once per label
        if (told[0] != label && told[1] != label)
        {
            (told[0] ? told[1] : told[0]) = label;
            Log("%s TAA: camera motion rebuilt from depth%s", label,
                always ? ""
                : keep ? ", the game's own kept where it reads as an object's motion (ObjectMotion)"
                       : " (CameraMotionVectors)");
        }
    }
    memcpy(g_ppMv.prevProj, g_ppMv.proj, sizeof(Mat4)), memcpy(g_ppMv.prevView, g_ppMv.view, sizeof(Mat4));
    g_ppMv.prevCamera = camera;
}

// Camera matrix getters, all three or none (install thread; PPv1 and PPv2 both call it).
void ResolvePpMatrices()
{
    void* camera = FindClass("UnityEngine", "Camera");
    if (!camera || g_ppMv.getProj)
        return;
    auto getter = [&](const char* name) -> const MethodInfo*
    {
        const MethodInfo* m = il2cpp.methodFromName(camera, name, 0);
        return m && !IsStub(m) ? m : nullptr;
    };
    g_ppMv.getProj = getter("get_projectionMatrix"), g_ppMv.getNonJittered = getter("get_nonJitteredProjectionMatrix");
    g_ppMv.getView = getter("get_worldToCameraMatrix");
    if (!g_ppMv.getProj || !g_ppMv.getNonJittered || !g_ppMv.getView)
        g_ppMv.getProj = g_ppMv.getNonJittered = g_ppMv.getView = nullptr;
}

// A managed string as ASCII ('?' for anything else), for the log.
void Ascii(void* str, char* out, size_t size)
{
    size_t n = 0;
    if (str)
    {
        int32_t length = *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(str) + kStringLength);
        auto chars = reinterpret_cast<const char16_t*>(static_cast<uint8_t*>(str) + kStringChars);
        for (int32_t i = 0; i < length && n + 1 < size; i++)
            out[n++] = chars[i] < 0x80 ? static_cast<char>(chars[i]) : '?';
    }
    out[n] = 0;
}

// --- ObjectMotion drawn by the bridge (URP 10-11: Neon White; built-in, no motion vectors from Unity: Outer Wilds) ---
// No motion-vector pass of the pipeline's own. Every frame each mesh renderer's matrix is read; those that moved since
// last frame are drawn into our motion texture with Unity's built-in Hidden/Internal-MotionVectors (pass 0: ZTest
// LEqual, ZWrite Off), depth-tested against the camera's depth texture. What the built-in renderer would set for it is
// set by hand: last frame's matrix as _PreviousM (a global before each draw), the unjittered view-projections
// _NonJitteredVP / _PreviousVP (Y flipped as for a render texture, rows bottom first, as the rebuild's camera motion:
// measured, slope 1.00; Unity's plain projection turned vertical motion upside down). The texture is cleared to a value
// the rebuild reads as broken (beyond 256 px): pixels no object drew get camera motion, an object's exact zero (moving
// with the camera) is kept. Transparent materials are left out (no depth: drawn, they covered what is behind them).
// Skinned meshes are drawn with their root bone's matrix, which Unity draws them with (against the rebuilt camera
// motion: within 1 px; the renderer's own matrix was 40 px off), and move as a whole by their own transform (the
// hips sway with an idle animation). Their animation is not seen: Unity hands a command
// buffer's draw no previous skinning (with _HasLastPositionData, TEXCOORD4 held other vertex data: 300-2900 px of
// motion on idle characters).
// With a ground body (Outer Wilds: the planet moves through Unity's world) matrices are compared in its frame, so what
// stands on it counts as still; a mover's last pose and last frame's view-projection are carried along with the body,
// which makes its motion relative to the body, as the rebuilt camera motion is.
// shortcut: the renderer list is found again every 60 frames (objects spawned in between wait up to a second).
static struct
{
    void *materialClass, *meshClass, *skinnedClass, *rendererType;
    bool findInactive; // `find` is FindObjectsOfType(Type, bool): the one with the type alone is stripped
    Managed transform; // Component.transform: its matrix where Renderer.localToWorldMatrix is stripped
    Managed find, shaderFind, isVisible, gameObject, layer, materialCount, rootBone;
    Managed sharedMaterial, renderQueue;  // transparent materials skipped
    Managed frameCount, cullingMask, name; // Time.frameCount, Camera.cullingMask, Object.name
    const MethodInfo* bounds;               // Renderer.bounds: the scan's distance, skinned meshes' boxes
    const MethodInfo *getComponent, *meshBounds; // Component.GetComponent(Type), Mesh.bounds: mesh renderers' boxes
    Managed sharedMesh;                          // MeshFilter.sharedMesh
    void* meshFilterType;                        // System.Type of MeshFilter
    // Sprites, only where a pipeline asks for them (MoversWithSprites: REPLACED; URP 12-13), always as boxes
    void* spriteClass;
    bool spritesOnly;               // URP 12-13: URP's own pass has the meshes; `ready` stays false (nothing drawn)
    Managed setMotionMode;          // Renderer.motionVectorGenerationMode, with spritesOnly
    Managed sprite;                 // SpriteRenderer.sprite
    const MethodInfo* spriteBounds; // Sprite.bounds, in the renderer's own space
    // Object numbers where the build has no motion shader (Outer Wilds): Hidden/Internal-Colored, in every build (GL
    // lines), draws a mesh in its _Color times its vertex colour; one material per number, the number as the colour
    const MethodInfo *setVector, *setMatFloat; // Material.SetVector / SetFloat(int)
    Managed shadowMode; // Renderer.shadowCastingMode: effect volumes (a blob shadow's projector cube) cast none
    int colorId, srcBlendId, dstBlendId, zWriteId, zTestId, cullId, zBiasId;
    const MethodInfo *materialCtor, *localToWorld, *transformToWorld, *setTarget, *clear, *setVp, *setMatrix, *setFloat,
        *draw;
    int prevMId, nonJitteredId, prevVpId, biasId;
    bool installed, ready;
    // main thread
    void* material;
    uintptr_t materialHandle;
    bool shaderMissing;
    void* list; // Renderer[] (held by a GC handle, so its renderers' pointers stay valid)
    uintptr_t listHandle;
    int listFrame;
    void* listCamera; // the camera the list was found for
    size_t scanPos;   // the rolling scan's next index
    Mat4 prevVpBody; // last frame's view-projection (no jitter) in the body's frame (world without a body)
    void *vpCamera, *vpBody;
    int vpFrame;
    double micros;
    unsigned frames, moved, drawn, skinnedMoved, renderers, transparent;
    void* listedCamera; // the camera whose visible renderers were last logged
    void* idShader;     // main thread: Hidden/Internal-Colored
    bool idShaderMissing;
    void* idMaterials[kMaxBoxes]; // main thread: number i + 1's
    unsigned numbered[2], boxed[2]; // diagnosis, over the log's 600 frames: mesh renderers [0], skinned [1]
    unsigned enclosing, shadowless; // movers left out as effect volumes, over the log's 600 frames
} g_mov;

// A candidate: a mesh renderer seen visible within kMoverRange of the camera by the rolling scan.
struct MoverPrev
{
    Mat4 m; // in the body's frame (world without a body)
    int frame;
    bool hasBox;          // a mesh renderer's mesh bounds, in its own space (the boxes; read once)
    float lo[3], hi[3];
};
static std::unordered_map<void*, MoverPrev> g_movPrev; // main thread: the candidates, with their matrix when last read
constexpr double kMoverRange = 200.0; // metres: further away, objects are left to camera motion

static void ToCols(const Mat4 m, float out[16]) // back to Unity's layout
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            out[c * 4 + r] = static_cast<float>(m[r][c]);
}

// Whether a matrix changed beyond rounding (the body's frame is recomputed every frame): rotation and scale by 1e-5,
// position by 0.1 mm.
static bool Moved(const Mat4 a, const Mat4 b)
{
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++)
            if (fabs(a[r][c] - b[r][c]) > (c == 3 ? 1e-4 : 1e-5))
                return true;
    return false;
}

// Main thread, first use: our material on Unity's built-in motion shader (kept through UnloadUnusedAssets).
static bool MoversMaterial()
{
    if (Alive(g_mov.material))
        return true;
    if (g_mov.shaderMissing)
        return false;
    void* name = il2cpp.stringNew("Hidden/Internal-MotionVectors");
    void* shader = name ? CallManaged<void*>(g_mov.shaderFind, name) : nullptr;
    void* material = shader ? il2cpp.objectNew(g_mov.materialClass) : nullptr;
    if (!material)
    {
        g_mov.shaderMissing = true;
        Log("drawn object motion: Hidden/Internal-MotionVectors not in this build, camera motion only");
        return false;
    }
    CallManaged<void>(Managed { g_mov.materialCtor, nullptr }, material, shader);
    constexpr int kDontUnloadUnusedAsset = 32; // HideFlags
    if (g_rt.setHideFlags)
        CallManaged<void>(Managed { g_rt.setHideFlags, nullptr }, material, kDontUnloadUnusedAsset);
    if (g_mov.materialHandle)
        il2cpp.gchandleFree(g_mov.materialHandle);
    g_mov.materialHandle = il2cpp.gchandleNew(material, false);
    g_mov.material = material;
    Log("drawn object motion: material on Hidden/Internal-MotionVectors created");
    return true;
}

// Main thread: the scene's renderers, found again every 600 frames and for a new camera (Outer Wilds keeps 37 000
// loaded: the search takes milliseconds); candidates no longer there dropped. Sprites alone are few: every 60 frames.
static void MoversList(int frame, bool fresh)
{
    if (!fresh && g_mov.list && frame - g_mov.listFrame < (g_mov.spritesOnly ? 60 : 600) && frame >= g_mov.listFrame)
        return;
    auto* list = g_mov.findInactive ? CallManaged<uint8_t*>(g_mov.find, g_mov.rendererType, false)
                                    : CallManaged<uint8_t*>(g_mov.find, g_mov.rendererType);
    if (g_mov.listHandle)
        il2cpp.gchandleFree(g_mov.listHandle);
    g_mov.list = list, g_mov.listHandle = list ? il2cpp.gchandleNew(list, false) : 0, g_mov.listFrame = frame;
    size_t n = list ? *reinterpret_cast<uintptr_t*>(list + kArrayLength) : 0;
    std::unordered_map<void*, MoverPrev> kept;
    kept.reserve(n);
    for (size_t i = 0; i < n; i++)
    {
        void* r = reinterpret_cast<void**>(list + kArrayData)[i];
        // URP's pass draws a moving sprite as its whole quad, cut-out and all, while it faces the camera (Between
        // Horizons: a box around who walks right, none walking left): told camera motion only, it leaves it out
        constexpr int kCameraMotionOnly = 0; // MotionVectorGenerationMode.Camera
        if (g_mov.spritesOnly && g_mov.setMotionMode.found() && Alive(r))
            CallManaged<void>(g_mov.setMotionMode, r, kCameraMotionOnly);
        auto it = g_movPrev.find(r);
        if (it != g_movPrev.end())
            kept.emplace(r, it->second);
    }
    g_movPrev.swap(kept);
    g_mov.renderers = static_cast<unsigned>(n), g_mov.scanPos = 0;
}

// A struct a method returns (Bounds, 6 floats), read as GetMatrix reads a Matrix4x4: the same return convention.
static void GetBounds(const MethodInfo* getter, void* object, float b[16]) { GetMatrix(getter, object, b); }

// Main thread, once per candidate: a mesh renderer's mesh bounds in its own space, for its box (skinned meshes: from
// the world bounds each frame, as their root bone's space is not the mesh's).
static void MoverMeshInfo(void* r, MoverPrev& p)
{
    p.hasBox = false;
    if (!g_mov.getComponent || !g_mov.meshBounds || ObjectClass(r) != g_mov.meshClass)
        return;
    void* filter = CallManaged<void*>(Managed { g_mov.getComponent, nullptr }, r, g_mov.meshFilterType);
    void* mesh = Alive(filter) ? CallManaged<void*>(g_mov.sharedMesh, filter) : nullptr;
    if (!Alive(mesh))
        return;
    float b[16] = {};
    GetBounds(g_mov.meshBounds, mesh, b);
    for (int a = 0; a < 3; a++)
        p.lo[a] = b[a] - b[3 + a], p.hi[a] = b[a] + b[3 + a];
    p.hasBox = true;
}

// Main thread, every frame: the next slice of the scene's renderers (all of them within about 30 frames) checked for
// being a candidate: a mesh renderer, visible, its bounds within kMoverRange of the camera. Only candidates have their
// matrix read every frame (Outer Wilds: 37 000 renderers, 19 ms when all were read).
static void MoversScan(const double camera[3])
{
    auto* list = static_cast<uint8_t*>(g_mov.list);
    size_t n = list ? *reinterpret_cast<uintptr_t*>(list + kArrayLength) : 0;
    for (size_t k = 0, step = (std::max)(size_t { 256 }, n / 30); n && k < step && k < n; k++)
    {
        void* r = reinterpret_cast<void**>(list + kArrayData)[g_mov.scanPos++ % n];
        void* klass = Alive(r) ? ObjectClass(r) : nullptr;
        bool inRange = klass &&
                    (klass == g_mov.meshClass || klass == g_mov.skinnedClass || klass == g_mov.spriteClass) &&
                    (!g_mov.isVisible.found() || CallManaged<bool>(g_mov.isVisible, r));
        if (inRange && g_mov.bounds)
        {
            float b[16] = {};
            GetBounds(g_mov.bounds, r, b);
            double d = sqrt((b[0] - camera[0]) * (b[0] - camera[0]) + (b[1] - camera[1]) * (b[1] - camera[1]) +
                            (b[2] - camera[2]) * (b[2] - camera[2]));
            inRange = d - sqrt(double { b[3] } * b[3] + double { b[4] } * b[4] + double { b[5] } * b[5]) < kMoverRange;
        }
        auto it = g_movPrev.find(r);
        if (inRange && it == g_movPrev.end())
        {
            MoverPrev p {};
            p.frame = -10;
            MoverMeshInfo(r, p);
            g_movPrev.emplace(r, p);
        }
        else if (!inRange && it != g_movPrev.end())
            g_movPrev.erase(it);
    }
}

// Diagnosis, once per view camera (main thread): the renderers it can see, as the list has them (what moves on screen
// and is not among them is no Renderer: UI, or a texture of another camera).
static void MoversLogVisible(void* camera, uint32_t mask)
{
    if (camera == g_mov.listedCamera || !g_mov.list || !g_mov.isVisible.found())
        return;
    g_mov.listedCamera = camera;
    auto* list = static_cast<uint8_t*>(g_mov.list);
    size_t n = *reinterpret_cast<uintptr_t*>(list + kArrayLength);
    char cameraName[64];
    Ascii(CallManaged<void*>(g_mov.name, camera), cameraName, sizeof cameraName);
    unsigned visible = 0;
    for (size_t i = 0; i < n; i++)
    {
        void* r = reinterpret_cast<void**>(list + kArrayData)[i];
        if (!Alive(r) || !CallManaged<bool>(g_mov.isVisible, r))
            continue;
        void* go = g_mov.layer.found() ? CallManaged<void*>(g_mov.gameObject, r) : nullptr;
        int layer = go ? CallManaged<int>(g_mov.layer, go) & 31 : -1;
        if (layer >= 0 && !(mask >> layer & 1))
            continue;
        if (visible++ >= 24)
            continue;
        char name[64];
        Ascii(CallManaged<void*>(g_mov.name, r), name, sizeof name);
        Log("drawn object motion: '%s' sees %s '%s' (layer %d)", cameraName, il2cpp.classGetName(ObjectClass(r)), name,
            layer);
    }
    Log("drawn object motion: '%s' sees %u of %zu renderers%s", cameraName, visible, n,
        visible > 24 ? " (the first 24 listed)" : "");
}

// One frame's pass over the scene's renderers (main thread): the body's frame, whether last frame is there to compare
// with, the camera's layers, and the counts for the log.
struct MoverFrame
{
    int frame;
    bool prevOk;
    void* bodyKey;
    Mat4 body, toBody; // body -> world, world -> body (identity without a body)
    uint32_t mask;
    unsigned moved, used, skinnedMoved;
    LARGE_INTEGER t0;
};

static void MoversBegin(void* camera, const MoverCamera& c, MoverFrame& mf)
{
    QueryPerformanceCounter(&mf.t0);
    mf.frame = CallManaged<int>(g_mov.frameCount);
    mf.bodyKey = c.body;
    if (mf.bodyKey)
        ToMat(c.bodyToWorld, mf.body, false);
    if (!mf.bodyKey || !Invert(mf.body, mf.toBody))
    {
        mf.bodyKey = nullptr;
        for (int r = 0; r < 4; r++)
            for (int k = 0; k < 4; k++)
                mf.body[r][k] = mf.toBody[r][k] = r == k ? 1.0 : 0.0;
    }
    mf.prevOk = g_mov.vpCamera == camera && g_mov.vpBody == mf.bodyKey && g_mov.vpFrame == mf.frame - 1;
    g_mov.vpCamera = camera, g_mov.vpBody = mf.bodyKey, g_mov.vpFrame = mf.frame;
    MoversList(mf.frame, camera != g_mov.listCamera);
    g_mov.listCamera = camera;
    Mat4 view, toWorld;
    ToMat(c.view, view, false);
    double at[3] = {};
    if (Invert(view, toWorld)) // the camera's position
        at[0] = toWorld[0][3], at[1] = toWorld[1][3], at[2] = toWorld[2][3];
    MoversScan(at);
    mf.mask = static_cast<uint32_t>(CallManaged<int>(g_mov.cullingMask, camera));
    mf.moved = mf.used = mf.skinnedMoved = 0;
    MoversLogVisible(camera, mf.mask);
}

// Each renderer that moved since last frame (in the body's frame), is visible, on one of the camera's layers and
// opaque or cut-out: use(renderer, last frame's matrix, this frame's, both in the body's frame, the world matrix Unity
// draws it with) says whether it was used.
template <class Use> static void MoversEach(MoverFrame& mf, Use use)
{
    for (auto& [r, p] : g_movPrev)
    {
        void* klass = Alive(r) ? ObjectClass(r) : nullptr;
        if (!klass || (klass != g_mov.meshClass && klass != g_mov.skinnedClass && klass != g_mov.spriteClass))
            continue;
        // The object's own transform says whether and how it moved. A skinned mesh's root bone (the hips) sways with
        // its animation: compared, an idle character always moved, its hips' turn spread over the whole body (COCOON)
        float m[16];
        if (g_mov.localToWorld)
            GetMatrix(g_mov.localToWorld, r, m);
        else if (void* t = CallManaged<void*>(g_mov.transform, r))
            GetMatrix(g_mov.transformToWorld, t, m);
        else
            continue;
        Mat4 world, inBody, prev;
        ToMat(m, world, false);
        MatMul(mf.toBody, world, inBody);
        bool hasPrev = mf.prevOk && p.frame == mf.frame - 1;
        memcpy(prev, p.m, sizeof(Mat4));
        memcpy(p.m, inBody, sizeof(Mat4)), p.frame = mf.frame;
        if (!hasPrev || !Moved(prev, inBody))
            continue;
        (klass == g_mov.skinnedClass ? mf.skinnedMoved : mf.moved)++;
        if (g_mov.isVisible.found() && !CallManaged<bool>(g_mov.isVisible, r))
            continue;
        void* go = g_mov.layer.found() ? CallManaged<void*>(g_mov.gameObject, r) : nullptr;
        if (go && !(mf.mask >> (CallManaged<int>(g_mov.layer, go) & 31) & 1))
            continue;
        // Shadows only: never on screen (Outer Wilds' player body, Player_Head_ShadowCaster: drawn, it took the floor)
        constexpr int kShadowsOnly = 3; // ShadowCastingMode.ShadowsOnly
        if (g_mov.shadowMode.found() && CallManaged<int>(g_mov.shadowMode, r) == kShadowsOnly)
            continue;
        // Transparent materials (queue 2500+) write no depth: drawn, they would pass the depth test over everything
        // behind them (a camera-attached overlay took the whole frame). Opaque and cut-out only, as URP 12's pass.
        // shortcut: the first material decides for every submesh
        // Sprites are never drawn here, only matched by depth: one that writes none matches nothing (REPLACED). URP's
        // transparent ones (glows, icons) are left out: what lies on their plane behind them would take their motion
        void* material = g_mov.renderQueue.found() && (klass != g_mov.spriteClass || g_mov.spritesOnly)
                             ? CallManaged<void*>(g_mov.sharedMaterial, r)
                             : nullptr;
        if (material && CallManaged<int>(g_mov.renderQueue, material) >= 2500)
        {
            g_mov.transparent++;
            continue;
        }
        // What Unity draws it with: a skinned mesh's root bone (measured: within 1 px; its transform was 40 px off),
        // its position and rotation only: the skinning carries the scale (COCOON: same parts, same wrong colours)
        Mat4 draw;
        memcpy(draw, world, sizeof(Mat4));
        void* bone = klass == g_mov.skinnedClass ? CallManaged<void*>(g_mov.rootBone, r) : nullptr;
        if (Alive(bone))
        {
            float b[16];
            GetMatrix(g_mov.transformToWorld, bone, b);
            ToMat(b, draw, false);
            double scale[3];
            for (int c = 0; c < 3; c++)
            {
                scale[c] = sqrt(draw[0][c] * draw[0][c] + draw[1][c] * draw[1][c] + draw[2][c] * draw[2][c]);
                for (int k = 0; k < 3 && scale[c] > 1e-9; k++)
                    draw[k][c] /= scale[c];
            }
            static unsigned told; // main thread: a few rigs' scales, to see what was taken off
            if (told < 6 && (fabs(scale[0] - 1.0) > 1e-3 || fabs(scale[1] - 1.0) > 1e-3 || fabs(scale[2] - 1.0) > 1e-3))
            {
                told++;
                char name[64];
                Ascii(CallManaged<void*>(g_mov.name, r), name, sizeof name);
                Log("object motion: '%s' root bone scale %.4f %.4f %.4f, drawn without it", name, scale[0], scale[1],
                    scale[2]);
            }
        }
        if (use(r, prev, inBody, draw, p))
            mf.used++;
    }
}

static void MoversEnd(const MoverFrame& mf, const char* how)
{
    LARGE_INTEGER t1, freq;
    QueryPerformanceCounter(&t1), QueryPerformanceFrequency(&freq);
    g_mov.micros += 1e6 * static_cast<double>(t1.QuadPart - mf.t0.QuadPart) / static_cast<double>(freq.QuadPart);
    g_mov.moved += mf.moved, g_mov.drawn += mf.used, g_mov.skinnedMoved += mf.skinnedMoved;
    if (++g_mov.frames % 600 == 0) // averaged over the last 600 frames
    {
        Log("object motion: %u renderers, %zu near and visible; per frame %.1f meshes moved, %.1f skinned moved, %.1f "
            "%s%s; %.0f us on the main thread",
            g_mov.renderers, g_movPrev.size(), g_mov.moved / 600.0, g_mov.skinnedMoved / 600.0, g_mov.drawn / 600.0,
            how, mf.bodyKey ? " (relative to the ground body)" : "", g_mov.micros / 600.0);
        if (g_mov.transparent)
            Log("object motion: %.1f transparent per frame left out", g_mov.transparent / 600.0);
        if (g_mov.numbered[0] + g_mov.numbered[1] + g_mov.boxed[0] + g_mov.boxed[1])
            Log("object motion: per frame numbered %.1f meshes, %.1f skinned; as boxes %.1f meshes, %.1f skinned "
                "(no numbers)",
                g_mov.numbered[0] / 600.0, g_mov.numbered[1] / 600.0, g_mov.boxed[0] / 600.0, g_mov.boxed[1] / 600.0);
        g_mov.numbered[0] = g_mov.numbered[1] = g_mov.boxed[0] = g_mov.boxed[1] = 0;
        g_mov.moved = g_mov.drawn = g_mov.skinnedMoved = g_mov.transparent = 0, g_mov.micros = 0.0;
    }
}

bool MoversCanDraw() { return g_mov.ready && MoversMaterial(); }

bool DrawMovers(void* cmd, void* camera, void* target, Rti depth, const MoverCamera& c)
{
    if (!MoversCanDraw() || !Alive(target))
        return false;
    MoverFrame mf;
    MoversBegin(camera, c, mf);
    Mat4 view, nonJittered, vp, vpBody, prevVp;
    ToMat(c.view, view, false), ToMat(c.nonJittered, nonJittered, false);
    MatMul(nonJittered, view, vp);
    MatMul(vp, mf.body, vpBody); // the view-projection in the body's frame, kept for next frame
    if (mf.prevOk)
        MatMul(g_mov.prevVpBody, mf.toBody, prevVp); // last frame's, carried along with the body
    else
        memcpy(prevVp, vp, sizeof(Mat4));
    memcpy(g_mov.prevVpBody, vpBody, sizeof(Mat4));
    float vpCols[16], prevVpCols[16];
    ToCols(vp, vpCols), ToCols(prevVp, prevVpCols);
    for (int k = 0; k < 4; k++) // row 1 negated: GL.GetGPUProjectionMatrix(p, true)'s Y (Z is not read)
        vpCols[k * 4 + 1] = -vpCols[k * 4 + 1], prevVpCols[k * 4 + 1] = -prevVpCols[k * 4 + 1];
    auto call = [](const MethodInfo* m) { return Managed { m, nullptr }; };
    Rti to = RtiOf(0, target);
    CallManaged<void>(call(g_mov.setTarget), cmd, &to, &depth);
    float sentinel[4] = { 1000.0f, 1000.0f, 0.0f, 0.0f }; // UV units: far beyond 256 px, read as no object here
    CallManaged<void>(call(g_mov.clear), cmd, false, true, sentinel);
    float viewCols[16], projCols[16];
    memcpy(viewCols, c.view, sizeof viewCols), memcpy(projCols, c.proj, sizeof projCols);
    CallManaged<void>(call(g_mov.setVp), cmd, viewCols, projCols); // jittered: pixels land as the depth did
    CallManaged<void>(call(g_mov.setMatrix), cmd, g_mov.nonJitteredId, vpCols);
    CallManaged<void>(call(g_mov.setMatrix), cmd, g_mov.prevVpId, prevVpCols);
    if (g_mov.setFloat) // toward the camera, a hair: the game's shaders and this one may round depth differently
        CallManaged<void>(call(g_mov.setFloat), cmd, g_mov.biasId, -1e-7f);
    MoversEach(mf,
               [&](void* r, Mat4 prev, const Mat4 cur, const Mat4 draw, const MoverPrev&)
               {
                   // Last frame's pose: the drawing matrix moved back by the object's own change (with the body)
                   Mat4 now, toNow;
                   MatMul(mf.body, cur, now);
                   if (!Invert(now, toNow))
                       return false;
                   MatMul(mf.body, prev, prev);
                   MatMul(prev, toNow, prev);
                   MatMul(prev, draw, prev);
                   float prevCols[16];
                   ToCols(prev, prevCols);
                   CallManaged<void>(call(g_mov.setMatrix), cmd, g_mov.prevMId, prevCols);
                   int subMeshes = g_mov.materialCount.found() ? CallManaged<int>(g_mov.materialCount, r) : 1;
                   for (int s = 0; s < (std::clamp)(subMeshes, 1, 8); s++)
                       CallManaged<void>(call(g_mov.draw), cmd, r, g_mov.material, s, 0);
                   return true;
               });
    MoversEnd(mf, "drawn");
    return true;
}

// Main thread: number `n`'s material on Hidden/Internal-Colored (made on first use; null without the shader). The
// number goes in its colour's alpha: Unity converts a colour property from sRGB to linear in a linear-space game even
// set with SetVector (Outer Wilds: only 1 stayed 1, 2 became about 4.6), alpha never. Written as it is (Blend One Zero)
// where the mesh passes the depth test (LEqual, a unit nearer to win ties with the scene's own depth), back faces
// culled, no depth written.
static void* IdMaterial(unsigned n)
{
    if (n == 0 || n > kMaxBoxes || g_mov.idShaderMissing)
        return nullptr;
    void*& m = g_mov.idMaterials[n - 1];
    if (Alive(m))
        return m;
    if (!Alive(g_mov.idShader))
    {
        void* name = il2cpp.stringNew("Hidden/Internal-Colored");
        g_mov.idShader = name ? CallManaged<void*>(g_mov.shaderFind, name) : nullptr;
        if (!g_mov.idShader || !g_mov.setVector || !g_mov.setMatFloat)
        {
            g_mov.idShaderMissing = true;
            Log("object motion: Hidden/Internal-Colored or Material.SetVector / SetFloat missing, boxes only");
            return nullptr;
        }
        il2cpp.gchandleNew(g_mov.idShader, false);
    }
    m = il2cpp.objectNew(g_mov.materialClass);
    if (!m)
        return nullptr;
    auto call = [](const MethodInfo* x) { return Managed { x, nullptr }; };
    CallManaged<void>(call(g_mov.materialCtor), m, g_mov.idShader);
    constexpr int kDontUnloadUnusedAsset = 32; // HideFlags
    if (g_rt.setHideFlags)
        CallManaged<void>(call(g_rt.setHideFlags), m, kDontUnloadUnusedAsset);
    il2cpp.gchandleNew(m, false);
    float color[4] = { 0.0f, 0.0f, 0.0f, static_cast<float>(n) };
    CallManaged<void>(call(g_mov.setVector), m, g_mov.colorId, color);
    // BlendMode One / Zero, CompareFunction.LessEqual, CullMode.Back
    constexpr float kOne = 1.0f, kZero = 0.0f, kLessEqual = 4.0f, kCullBack = 2.0f;
    CallManaged<void>(call(g_mov.setMatFloat), m, g_mov.srcBlendId, kOne);
    CallManaged<void>(call(g_mov.setMatFloat), m, g_mov.dstBlendId, kZero);
    CallManaged<void>(call(g_mov.setMatFloat), m, g_mov.zWriteId, kZero);
    CallManaged<void>(call(g_mov.setMatFloat), m, g_mov.zTestId, kLessEqual);
    CallManaged<void>(call(g_mov.setMatFloat), m, g_mov.cullId, kCullBack);
    CallManaged<void>(call(g_mov.setMatFloat), m, g_mov.zBiasId, -1.0f);
    return m;
}

// Main thread: a moved sprite's box, flat on its plane (its vertices lie at z 0; BoxMovers adds the margin). The box
// pass finds a pixel's place from its depth, so only the sprite's visible pixels fall in it, not its cut-out surround.
// False: turned around since last frame (a flip of its transform), which is no motion of its pixels, or no sprite.
static bool SpriteBox(void* r, const Mat4 prev, const Mat4 cur, float lo[3], float hi[3])
{
    if (prev[0][0] * cur[0][0] + prev[1][0] * cur[1][0] + prev[2][0] * cur[2][0] <= 0.0)
        return false;
    void* sprite = CallManaged<void*>(g_mov.sprite, r); // read every frame: the animation swaps it
    if (!Alive(sprite))
        return false;
    float b[16] = {};
    GetBounds(g_mov.spriteBounds, sprite, b);
    // flipX / flipY mirror the sprite about its pivot, not its bounds: both sides taken
    for (int a = 0; a < 2; a++)
        hi[a] = fabsf(b[a]) + b[3 + a], lo[a] = -hi[a];
    lo[2] = hi[2] = 0.0f;
    static void* seen[16]; // main thread, diagnosis: the first moving sprites, once each
    static unsigned seenCount;
    if (seenCount < 16 && std::find(seen, seen + seenCount, r) == seen + seenCount)
    {
        seen[seenCount++] = r;
        void* material = g_mov.renderQueue.found() ? CallManaged<void*>(g_mov.sharedMaterial, r) : nullptr;
        char name[64];
        Ascii(CallManaged<void*>(g_mov.name, r), name, sizeof name);
        Log("object motion: moving sprite '%s' %.2f x %.2f, queue %d", name, 2 * b[3], 2 * b[4],
            Alive(material) ? CallManaged<int>(g_mov.renderQueue, material) : -1);
    }
    return true;
}

// This frame's numbered movers (BoxMovers -> DrawMoverIds), main thread.
static std::vector<std::pair<void*, unsigned>> g_idDraws;

bool DrawMoverIds(void* cmd, void* target, Rti depth, const MoverCamera& c)
{
    if (g_idDraws.empty() || !Alive(target))
        return false;
    auto call = [](const MethodInfo* m) { return Managed { m, nullptr }; };
    Rti to = RtiOf(0, target);
    CallManaged<void>(call(g_mov.setTarget), cmd, &to, &depth);
    float none[4] = {}; // number 0: no mover here
    CallManaged<void>(call(g_mov.clear), cmd, false, true, none);
    float viewCols[16], projCols[16];
    memcpy(viewCols, c.view, sizeof viewCols), memcpy(projCols, c.proj, sizeof projCols);
    CallManaged<void>(call(g_mov.setVp), cmd, viewCols, projCols); // jittered: pixels land as the depth did
    for (auto [r, n] : g_idDraws)
    {
        void* m = Alive(r) ? IdMaterial(n) : nullptr;
        int subMeshes = m && g_mov.materialCount.found() ? CallManaged<int>(g_mov.materialCount, r) : 1;
        for (int s = 0; m && s < (std::clamp)(subMeshes, 1, 8); s++)
            CallManaged<void>(call(g_mov.draw), cmd, r, m, s, 0);
    }
    static bool told; // main thread
    if (!told && (told = true))
        Log("object motion: %zu mover(s) drawn as numbers (Hidden/Internal-Colored), their own pixels only",
            g_idDraws.size());
    return true;
}

const BoxMotion* BoxMovers(void* camera, const MoverCamera& c, const Mat4 view, const Mat4 prevView)
{
    static BoxMotion ring[16]; // main thread writes, the render thread reads within the frames' ring (as g_frames)
    static unsigned next;
    if (!(g_mov.ready || g_mov.spritesOnly) || !g_mov.bounds)
        return nullptr;
    BoxMotion& out = ring[next++ % 16];
    out.count = 0;
    g_idDraws.clear();
    // The shader there: movers numbered, else boxes only
    bool ids = !g_mov.spritesOnly && !g_mov.idShaderMissing && IdMaterial(1);
    MoverFrame mf;
    MoversBegin(camera, c, mf);
    Mat4 toBodyFromView;
    if (!Invert(view, toBodyFromView)) // current view -> the body's frame
        return nullptr;
    double eye[3] = { toBodyFromView[0][3], toBodyFromView[1][3], toBodyFromView[2][3] }; // the camera, in it
    bool logNow = (g_mov.frames + 1) % 600 == 0; // the 600 frames' log is written this frame
    char leftOut[48] = "", enclosing[48] = "";
    struct Box
    {
        void* r;
        Mat4 prev, cur;
        float lo[3], hi[3];
        double volume;
        bool skinned, sprite;
    };
    static std::vector<Box> boxes; // main thread
    boxes.clear();
    MoversEach(mf,
               [&](void* r, const Mat4 prev, const Mat4 cur, const Mat4, const MoverPrev& p)
               {
                   if (ObjectClass(r) == g_mov.spriteClass)
                   {
                       Box s { r, {}, {}, {}, {}, 0.0, false, true };
                       if (!SpriteBox(r, prev, cur, s.lo, s.hi))
                           return false;
                       memcpy(s.prev, prev, sizeof(Mat4)), memcpy(s.cur, cur, sizeof(Mat4));
                       s.volume = 1e-6 * s.hi[0] * s.hi[1]; // before every mesh, the smaller sprite first
                       boxes.push_back(s);
                       return true;
                   }
                   // Not a surface the player sees but an effect volume moving with them (Outer Wilds' ShadowProjector,
                   // a cube projecting a blob shadow: the floor in it took the player's motion). Solid movers cast
                   // shadows. shortcut: a moving prop set to cast none gets camera motion only
                   constexpr int kShadowsOff = 0; // ShadowCastingMode.Off
                   bool skinned = ObjectClass(r) == g_mov.skinnedClass;
                   if (!(skinned && c.allSkinned) && g_mov.shadowMode.found() &&
                       CallManaged<int>(g_mov.shadowMode, r) == kShadowsOff)
                   {
                       g_mov.shadowless++;
                       if (logNow && !*leftOut)
                           Ascii(CallManaged<void*>(g_mov.name, r), leftOut, sizeof leftOut);
                       return false;
                   }
                   Box x { r, {}, {}, { 1e30f, 1e30f, 1e30f }, { -1e30f, -1e30f, -1e30f }, 0.0,
                           ObjectClass(r) == g_mov.skinnedClass, false };
                   memcpy(x.prev, prev, sizeof(Mat4)), memcpy(x.cur, cur, sizeof(Mat4));
                   // The mesh's own bounds fit a long, turned object (a stick's world bounds took the ground in)
                   if (p.hasBox)
                   {
                       memcpy(x.lo, p.lo, sizeof x.lo), memcpy(x.hi, p.hi, sizeof x.hi);
                       x.volume = 1.0;
                       for (int a = 0; a < 3; a++)
                           x.volume *= double { p.hi[a] } - p.lo[a];
                       boxes.push_back(x);
                       return true;
                   }
                   // Skinned: Unity's world bounds into the root bone's space
                   float b[16] = {};
                   GetBounds(g_mov.bounds, r, b);
                   Mat4 world, toLocal;
                   MatMul(mf.body, cur, world);
                   if (!Invert(world, toLocal))
                       return false;
                   for (int k = 0; k < 8; k++)
                   {
                       double corner[3], l[3];
                       for (int a = 0; a < 3; a++)
                           corner[a] = b[a] + (k >> a & 1 ? b[3 + a] : -b[3 + a]);
                       for (int a = 0; a < 3; a++)
                           l[a] = toLocal[a][0] * corner[0] + toLocal[a][1] * corner[1] + toLocal[a][2] * corner[2] +
                                  toLocal[a][3];
                       for (int a = 0; a < 3; a++)
                           x.lo[a] = (std::min)(x.lo[a], static_cast<float>(l[a])),
                           x.hi[a] = (std::max)(x.hi[a], static_cast<float>(l[a]));
                   }
                   x.volume = 8.0 * b[3] * b[4] * b[5];
                   boxes.push_back(x);
                   return true;
               });
    // The first box holding a pixel wins: the smallest first (a crew member before the ship around them)
    std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) { return a.volume < b.volume; });
    if (logNow) // diagnosis, with the 600 frames' log: the largest movers this frame
    {
        char line[1024] = "";
        size_t n = boxes.size();
        for (size_t i = n; i > 0 && i + 5 > n; i--)
        {
            const Box& x = boxes[i - 1];
            char name[48];
            Ascii(CallManaged<void*>(g_mov.name, x.r), name, sizeof name);
            double dx = x.cur[0][3] - x.prev[0][3], dy = x.cur[1][3] - x.prev[1][3], dz = x.cur[2][3] - x.prev[2][3];
            char item[160];
            sprintf_s(item, "%s%s '%s' %.1f x %.1f x %.1f, moved %.1f mm", *line ? "; " : "",
                      x.skinned ? "skinned" : x.sprite ? "sprite" : "mesh", name, x.hi[0] - x.lo[0],
                      x.hi[1] - x.lo[1], x.hi[2] - x.lo[2],
                      1000.0 * sqrt(dx * dx + dy * dy + dz * dz));
            strcat_s(line, item);
        }
        if (*line)
            Log("object motion: largest movers (own units, moved against the ground body): %s", line);
    }
    for (const Box& x : boxes)
    {
        if (out.count == kMaxBoxes)
            break;
        Mat4 inv, toLocal, back;
        if (!Invert(x.cur, inv))
            continue;
        // A box around the camera is a shell, not a surface in front of it (Outer Wilds' Atmosphere_LOD0, FogSphere:
        // every pixel lay in it, the floor and walls took their motion). A moving ship the player is in is the
        // ground body, no mover.
        double in[3];
        for (int a = 0; a < 3; a++)
            in[a] = inv[a][0] * eye[0] + inv[a][1] * eye[1] + inv[a][2] * eye[2] + inv[a][3];
        if (!(x.skinned && c.allSkinned && ids) && in[0] >= x.lo[0] && in[0] <= x.hi[0] && in[1] >= x.lo[1] && in[1] <= x.hi[1] && in[2] >= x.lo[2] &&
            in[2] <= x.hi[2])
        {
            g_mov.enclosing++;
            if (logNow && !*enclosing)
                Ascii(CallManaged<void*>(g_mov.name, x.r), enclosing, sizeof enclosing);
            continue;
        }
        MatMul(inv, toBodyFromView, toLocal); // current view -> the mover's space
        MatMul(x.prev, toLocal, back);        // -> where that point was last frame, in the body's frame
        MatMul(prevView, back, back);         // -> last frame's view
        float(*rows)[4] = out.rows + out.count * 8;
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < 4; k++)
                rows[r][k] = static_cast<float>(toLocal[r][k]), rows[3 + r][k] = static_cast<float>(back[r][k]);
        for (int a = 0; a < 3; a++) // 5 cm around, in the mover's own units (a row of the inverse: 1 / its scale)
        {
            double perMetre = sqrt(inv[a][0] * inv[a][0] + inv[a][1] * inv[a][1] + inv[a][2] * inv[a][2]);
            float margin = static_cast<float>(0.05 * perMetre);
            rows[6][a] = x.lo[a] - margin, rows[7][a] = x.hi[a] + margin;
        }
        // w: 1 = tested as a box (no numbers in this build); 0 = numbered, its own pixels only. Vertex colours with an
        // alpha other than 1 would scale the number: not a whole number, the box pass leaves that pixel alone.
        bool numbered = ids && !x.sprite;
        rows[6][3] = numbered ? 0.0f : 1.0f, rows[7][3] = x.skinned ? 1.0f : 0.0f; // w: skinned, for the log only
        (numbered ? g_mov.numbered : g_mov.boxed)[x.skinned]++;
        out.count++;
        if (numbered)
            g_idDraws.emplace_back(x.r, out.count);
    }
    if (logNow && (g_mov.enclosing || g_mov.shadowless))
        Log("object motion: left out as effect volumes per frame %.1f around the camera (e.g. '%s'), %.1f casting no "
            "shadow (e.g. '%s')",
            g_mov.enclosing / 600.0, enclosing, g_mov.shadowless / 600.0, leftOut);
    if (logNow)
        g_mov.enclosing = g_mov.shadowless = 0;
    MoversEnd(mf, "as boxes");
    return &out;
}

void InstallMovers(bool spritesOnly)
{
    if (g_mov.installed)
        return;
    g_mov.installed = true;
    ResolveRtApi();
    void* cb = g_rt.cbClass;
    void* rti = FindClass("UnityEngine.Rendering", "RenderTargetIdentifier");
    void* matrix = FindClass("UnityEngine", "Matrix4x4");
    void* intClass = FindClass("System", "Int32");
    void* rendererClass = FindClass("UnityEngine", "Renderer");
    void* shaderClass = FindClass("UnityEngine", "Shader");
    g_mov.materialClass = FindClass("UnityEngine", "Material");
    g_mov.meshClass = FindClass("UnityEngine", "MeshRenderer");
    g_mov.skinnedClass = FindClass("UnityEngine", "SkinnedMeshRenderer");
    g_mov.rendererType = rendererClass && il2cpp.typeObject ? il2cpp.typeObject(rendererClass) : nullptr;
    void* objectClass = FindClass("UnityEngine", "Object");
    g_mov.find = { MethodWithParams(objectClass, "FindObjectsOfType", { FindClass("System", "Type") }), nullptr };
    if (!g_mov.find.found())
    {
        g_mov.find = { MethodWithParams(objectClass, "FindObjectsOfType",
                                        { FindClass("System", "Type"), FindClass("System", "Boolean") }),
                       nullptr };
        g_mov.findInactive = true;
    }
    g_mov.shaderFind = FindManaged("UnityEngine", "Shader", "Find", 1, nullptr);
    g_mov.materialCtor = MethodWithParams(g_mov.materialClass, ".ctor", { shaderClass });
    g_mov.localToWorld = rendererClass ? il2cpp.methodFromName(rendererClass, "get_localToWorldMatrix", 0) : nullptr;
    void* transformClass = FindClass("UnityEngine", "Transform"); // skinned meshes: their root bone's matrix
    g_mov.transformToWorld =
        transformClass ? il2cpp.methodFromName(transformClass, "get_localToWorldMatrix", 0) : nullptr;
    if (g_mov.localToWorld && IsStub(g_mov.localToWorld)) // stripped (Between Horizons): from the transform instead
        g_mov.localToWorld = nullptr;
    g_mov.transform =
        FindManaged("UnityEngine", "Component", "get_transform", 0, "UnityEngine.Component::get_transform");
    g_mov.rootBone = FindManaged("UnityEngine", "SkinnedMeshRenderer", "get_rootBone", 0, nullptr);
    g_mov.bounds = rendererClass ? il2cpp.methodFromName(rendererClass, "get_bounds", 0) : nullptr;
    void* filterClass = FindClass("UnityEngine", "MeshFilter");
    void* meshClass = FindClass("UnityEngine", "Mesh");
    g_mov.meshFilterType = filterClass && il2cpp.typeObject ? il2cpp.typeObject(filterClass) : nullptr;
    if (g_mov.meshFilterType && il2cpp.gchandleNew)
        il2cpp.gchandleNew(g_mov.meshFilterType, false);
    g_mov.getComponent = g_mov.meshFilterType ? MethodWithParams(FindClass("UnityEngine", "Component"), "GetComponent",
                                                                 { FindClass("System", "Type") })
                                              : nullptr;
    g_mov.sharedMesh = FindManaged("UnityEngine", "MeshFilter", "get_sharedMesh", 0, nullptr);
    g_mov.meshBounds = meshClass && g_mov.sharedMesh.found() ? il2cpp.methodFromName(meshClass, "get_bounds", 0)
                                                             : nullptr;
    g_mov.shadowMode = FindManaged("UnityEngine", "Renderer", "get_shadowCastingMode", 0,
                                   "UnityEngine.Renderer::get_shadowCastingMode");
    void* vector4 = FindClass("UnityEngine", "Vector4");
    g_mov.setVector = MethodWithParams(g_mov.materialClass, "SetVector", { intClass, vector4 });
    g_mov.setMatFloat = MethodWithParams(g_mov.materialClass, "SetFloat", { intClass, FindClass("System", "Single") });
    g_mov.setTarget = MethodWithParams(cb, "SetRenderTarget", { rti, rti });
    g_mov.clear = MethodWithParams(cb, "ClearRenderTarget",
                                   { FindClass("System", "Boolean"), FindClass("System", "Boolean"),
                                     FindClass("UnityEngine", "Color") });
    g_mov.setVp = MethodWithParams(cb, "SetViewProjectionMatrices", { matrix, matrix });
    g_mov.setMatrix = MethodWithParams(cb, "SetGlobalMatrix", { intClass, matrix });
    g_mov.setFloat = MethodWithParams(cb, "SetGlobalFloat", { intClass, FindClass("System", "Single") });
    g_mov.draw = MethodWithParams(cb, "DrawRenderer", { rendererClass, g_mov.materialClass, intClass, intClass });
    g_mov.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    g_mov.cullingMask =
        FindManaged("UnityEngine", "Camera", "get_cullingMask", 0, "UnityEngine.Camera::get_cullingMask");
    g_mov.name = FindManaged("UnityEngine", "Object", "get_name", 0, nullptr);
    // optional: without them every moved mesh is drawn, with one submesh
    g_mov.isVisible = FindManaged("UnityEngine", "Renderer", "get_isVisible", 0, "UnityEngine.Renderer::get_isVisible");
    g_mov.gameObject = FindManaged("UnityEngine", "Component", "get_gameObject", 0, nullptr);
    g_mov.layer = FindManaged("UnityEngine", "GameObject", "get_layer", 0, "UnityEngine.GameObject::get_layer");
    if (!g_mov.gameObject.found())
        g_mov.layer = {};
    g_mov.materialCount = FindManaged("UnityEngine", "Renderer", "GetMaterialCount", 0, nullptr);
    g_mov.sharedMaterial = FindManaged("UnityEngine", "Renderer", "get_sharedMaterial", 0, nullptr);
    g_mov.renderQueue =
        FindManaged("UnityEngine", "Material", "get_renderQueue", 0, "UnityEngine.Material::get_renderQueue");
    if (!g_mov.sharedMaterial.found())
        g_mov.renderQueue = {};
    Managed toId = FindManaged("UnityEngine", "Shader", "PropertyToID", 1, nullptr);
    auto id = [&](const char* name)
    {
        void* s = il2cpp.stringNew ? il2cpp.stringNew(name) : nullptr;
        return toId.found() && s ? CallManaged<int>(toId, s) : 0;
    };
    g_mov.prevMId = id("_PreviousM"), g_mov.nonJitteredId = id("_NonJitteredVP"), g_mov.prevVpId = id("_PreviousVP");
    g_mov.biasId = id("_MotionVectorDepthBias");
    g_mov.colorId = id("_Color"), g_mov.srcBlendId = id("_SrcBlend"), g_mov.dstBlendId = id("_DstBlend");
    g_mov.zWriteId = id("_ZWrite"), g_mov.zTestId = id("_ZTest"), g_mov.cullId = id("_Cull");
    g_mov.zBiasId = id("_ZBias");
    if (!g_mov.transformToWorld || !g_mov.rootBone.found()) // skinned meshes not drawn: their matrix is unknown
        g_mov.skinnedClass = nullptr;
    bool matrix4 = g_mov.localToWorld || (g_mov.transform.found() && g_mov.transformToWorld);
    if (spritesOnly)
    {
        MoversWithSprites();
        g_mov.meshClass = g_mov.skinnedClass = nullptr;
        g_mov.setMotionMode = FindManaged("UnityEngine", "Renderer", "set_motionVectorGenerationMode", 1,
                                          "UnityEngine.Renderer::set_motionVectorGenerationMode");
        g_mov.rendererType = g_mov.spriteClass && il2cpp.typeObject ? il2cpp.typeObject(g_mov.spriteClass) : nullptr;
        g_mov.spritesOnly = g_mov.rendererType && g_mov.find.found() && matrix4 && g_mov.bounds &&
                            g_mov.frameCount.found() && g_mov.cullingMask.found() && g_mov.name.found() &&
                            il2cpp.gchandleNew && il2cpp.gchandleFree && il2cpp.gchandleNew(g_mov.rendererType, false);
        Log("sprite motion: %s%s%s", g_mov.spritesOnly ? "available (ObjectMotion, D3D11), over URP's motion pass"
                                                     : "unavailable (a method it needs is missing, stripped?)",
            g_mov.spritesOnly && !g_mov.localToWorld ? "; matrices from their transforms" : "",
            !g_mov.spritesOnly              ? ""
            : g_mov.setMotionMode.found() ? "; taken out of URP's pass"
                                          : "; URP's pass may draw them as quads (setter missing)");
        return;
    }
    g_mov.ready = g_mov.rendererType && g_mov.meshClass && g_mov.find.found() && g_mov.shaderFind.found() &&
                  g_mov.materialCtor && matrix4 && g_mov.setTarget && g_mov.clear && g_mov.setVp &&
                  g_mov.setMatrix && g_mov.draw && g_mov.frameCount.found() && g_mov.cullingMask.found() &&
                  g_mov.name.found() && g_mov.prevMId && g_mov.nonJitteredId && g_mov.prevVpId && il2cpp.stringNew &&
                  il2cpp.objectNew && il2cpp.gchandleNew && il2cpp.gchandleFree &&
                  il2cpp.gchandleNew(g_mov.rendererType, false);
    Log("drawn object motion: %s",
        g_mov.ready ? "available (ObjectMotion, experimental; moving meshes drawn with Unity's motion shader)"
                    : "unavailable (a method it needs is missing, stripped?)");
}

void MoversWithSprites()
{
    void* spriteClass = FindClass("UnityEngine", "Sprite");
    g_mov.sprite = FindManaged("UnityEngine", "SpriteRenderer", "get_sprite", 0, nullptr);
    g_mov.spriteBounds = spriteClass ? il2cpp.methodFromName(spriteClass, "get_bounds", 0) : nullptr;
    if (g_mov.sprite.found() && g_mov.spriteBounds)
        g_mov.spriteClass = FindClass("UnityEngine", "SpriteRenderer");
    Log("object motion: sprites %s", g_mov.spriteClass ? "included" : "not included (Sprite.bounds missing)");
}

bool MoversAvailable() { return g_mov.ready; }
bool SpriteMoversAvailable() { return g_mov.spritesOnly; }
