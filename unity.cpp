// unity.cpp: managed-side helpers shared by the built-in pipeline and URP 10-13 paths (unity.h).
#include "unity.h"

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
