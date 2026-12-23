// mvfix.cpp: the upscaler's depth and motion vectors copied into textures of ours (D3D11 / D3D12), with camera motion
// rebuilt from depth where URP's is wrong (mvrebuild.hlsl).
// Two reasons for the copy. URP 17's TAA upscaling hands NGX the base camera's depth and motion vectors at the FSR
// pass, which a camera stack runs in its last camera's render graph: by then the render graph has given those pooled
// textures to the overlay cameras, which clear the depth (shapez 2: all of it 0). And with a far plane millions of
// times the near plane, URP's camera motion vectors break down (see the shader).
#include "bridge.h"
#include <vector>
#include "mvrebuild_cs.h" // kMvRebuildCs: mvrebuild.hlsl, compiled by build.bat
#include "mvrebuild_late_cs.h" // kMvRebuildLateCs: the same with LATE_DEPTH, for D3D11
#include "boxmotion_cs.h" // kBoxMotionCs: boxmotion.hlsl, compiled by build.bat

namespace
{

constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

struct Constants
{
    float p0[4], p1[4], m[12], q[12];
    uint32_t width, height, keepObjects, useLate;
    float fix[4], p2[4];
};
static_assert(sizeof(Constants) == 176, "matches the shader's cbuffer");

// Readable view formats for depth / motion-vector textures; UNKNOWN: not supported.
DXGI_FORMAT DepthView(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}
DXGI_FORMAT MotionView(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
        return DXGI_FORMAT_R32G32_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Textures of ours per camera: motion vectors (R16G16 float) and depth (R32 float), both readable and writable.
struct Own
{
    const void* key;
    UINT w, h;
    unsigned lastUse;
    ID3D11Texture2D *mv11, *depth11;
    ID3D11UnorderedAccessView *mvUav11, *depthUav11;
    ID3D12Resource *mv12, *depth12; // rest in kRead
};
Own g_own[8]; // render thread
unsigned g_ownClock;
std::atomic<void*>
    g_ownList[16]; // every texture of ours, for IsRebuiltInput (read on the render thread only, but cheap)

void Publish()
{
    int n = 0;
    for (auto& slot : g_ownList)
        slot = nullptr;
    for (const Own& x : g_own)
        for (void* t : { static_cast<void*>(x.mv11), static_cast<void*>(x.depth11), static_cast<void*>(x.mv12),
                         static_cast<void*>(x.depth12) })
            if (t && n < 16)
                g_ownList[n++] = t;
}

// D3D12 textures replaced while the GPU may still read them: released once it is past their last use.
struct Retired12
{
    ID3D12Resource* r;
    UINT64 done;
} g_retired12[16];
void Retire12(ID3D12Resource* r)
{
    if (!r)
        return;
    UINT64 completed = D3D12Completed();
    for (auto& x : g_retired12)
        if (x.r && x.done <= completed)
            x.r->Release(), x.r = nullptr;
    for (auto& x : g_retired12)
        if (!x.r)
            return void(x = { r, D3D12Submitted() });
    r->Release(); // shortcut: 16 replacements within the GPU's latency is not expected
}

void Free(Own& o)
{
    for (ID3D11View* v : { static_cast<ID3D11View*>(o.mvUav11), static_cast<ID3D11View*>(o.depthUav11) })
        if (v)
            v->Release();
    for (ID3D11Texture2D* t : { o.mv11, o.depth11 })
        if (t)
            t->Release();
    Retire12(o.mv12), Retire12(o.depth12);
    o = {};
}

Own* OwnFor(const void* key, UINT w, UINT h)
{
    Own* slot = nullptr;
    for (Own& o : g_own)
        if (o.key == key)
            slot = &o;
    if (slot && (slot->w != w || slot->h != h))
        Free(*slot), slot->key = nullptr;
    if (!slot || !slot->key)
    {
        if (!slot)
        {
            slot = &g_own[0];
            for (Own& o : g_own)
                if (!o.key || o.lastUse < slot->lastUse)
                    slot = &o;
            Free(*slot);
        }
        slot->key = key, slot->w = w, slot->h = h;
    }
    slot->lastUse = ++g_ownClock;
    return slot;
}

// --- D3D11 ---
struct
{
    ID3D11Device* device;
    ID3D11ComputeShader* cs;
    ID3D11Buffer* cb;
    bool failed;
} g11;

bool Ready11(ID3D11Device* device)
{
    if (g11.failed)
        return false;
    if (g11.device == device && g11.cs)
        return true;
    if (g11.cs)
        g11.cs->Release(), g11.cb->Release(), g11 = {};
    D3D11_BUFFER_DESC b { sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    if (FAILED(device->CreateComputeShader(kMvRebuildLateCs, sizeof(kMvRebuildLateCs), nullptr, &g11.cs)) ||
        FAILED(device->CreateBuffer(&b, nullptr, &g11.cb)))
    {
        g11.failed = true;
        Log("motion vector rebuild: D3D11 compute shader not created, the game's depth and motion vectors are used");
        return false;
    }
    g11.device = device;
    return true;
}

bool Textures11(ID3D11Device* device, Own& o)
{
    if (o.mv11)
        return true;
    D3D11_TEXTURE2D_DESC d { o.w,
                             o.h,
                             1,
                             1,
                             DXGI_FORMAT_R16G16_FLOAT,
                             { 1, 0 },
                             D3D11_USAGE_DEFAULT,
                             D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                             0,
                             0 };
    bool ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &o.mv11));
    d.Format = DXGI_FORMAT_R32_FLOAT;
    ok = ok && SUCCEEDED(device->CreateTexture2D(&d, nullptr, &o.depth11)) &&
         SUCCEEDED(device->CreateUnorderedAccessView(o.mv11, nullptr, &o.mvUav11)) &&
         SUCCEEDED(device->CreateUnorderedAccessView(o.depth11, nullptr, &o.depthUav11));
    if (!ok)
        Free(o);
    else
        Publish();
    return ok;
}

// ObjectMotion as boxes (boxmotion.hlsl), after the rebuild: its shader, constants and the objects' rows.
struct BoxConstants
{
    float p0[4], p1[4], q[12];
    uint32_t width, height, count, useIds;
};
static_assert(sizeof(BoxConstants) == 96, "matches the shader's cbuffer");
struct
{
    ID3D11Device* device;
    ID3D11ComputeShader* cs;
    ID3D11Buffer *cb, *objects;
    ID3D11ShaderResourceView* objectsSrv;
    bool failed;
} gBox11;

bool BoxReady11(ID3D11Device* device)
{
    if (gBox11.failed || (gBox11.device == device && gBox11.cs))
        return !gBox11.failed;
    D3D11_BUFFER_DESC cb { sizeof(BoxConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    D3D11_BUFFER_DESC sb { kMaxBoxes * 8 * 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
                           D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16 };
    D3D11_SHADER_RESOURCE_VIEW_DESC sv {};
    sv.Format = DXGI_FORMAT_UNKNOWN, sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sv.Buffer.NumElements = kMaxBoxes * 8;
    gBox11.failed = FAILED(device->CreateComputeShader(kBoxMotionCs, sizeof(kBoxMotionCs), nullptr, &gBox11.cs)) ||
                    FAILED(device->CreateBuffer(&cb, nullptr, &gBox11.cb)) ||
                    FAILED(device->CreateBuffer(&sb, nullptr, &gBox11.objects)) ||
                    FAILED(device->CreateShaderResourceView(gBox11.objects, &sv, &gBox11.objectsSrv));
    if (gBox11.failed)
        Log("object motion boxes: D3D11 shader or buffers not created, camera motion only");
    gBox11.device = device;
    return !gBox11.failed;
}

// Within the rebuild's dispatch state (render thread): the boxes' motion written over `o`'s rebuilt motion, from its
// depth. Unity's compute state is put back by the caller.
void Boxes11(ID3D11Device* device, ID3D11DeviceContext* ctx, Own& o, const Constants& c, const BoxMotion& b,
             ID3D11Resource* ids)
{
    ID3D11ShaderResourceView *depthSrv = nullptr, *idsSrv = nullptr;
    if (ids)
    { // the movers' numbers in alpha (Unity's ARGBHalf render texture, maybe typeless)
        D3D11_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(ids, &v, &idsSrv)))
            idsSrv = nullptr;
    }
    D3D11_MAPPED_SUBRESOURCE map {};
    if (!BoxReady11(device) || FAILED(device->CreateShaderResourceView(o.depth11, nullptr, &depthSrv)))
        return;
    unsigned count = (std::min)(b.count, kMaxBoxes);
    if (SUCCEEDED(ctx->Map(gBox11.objects, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
    {
        memcpy(map.pData, b.rows, size_t { count } * 8 * 16);
        ctx->Unmap(gBox11.objects, 0);
        BoxConstants k {};
        memcpy(k.p0, c.p0, sizeof k.p0), memcpy(k.p1, c.p1, sizeof k.p1), memcpy(k.q, c.q, sizeof k.q);
        k.width = c.width, k.height = c.height, k.count = count, k.useIds = idsSrv ? 1 : 0;
        ctx->UpdateSubresource(gBox11.cb, 0, nullptr, &k, 0, 0);
        ID3D11UnorderedAccessView* uav[2] = { o.mvUav11, nullptr }; // depth leaves its UAV slot to be read
        ID3D11ShaderResourceView* srv[3] = { depthSrv, gBox11.objectsSrv, idsSrv };
        ctx->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
        ctx->CSSetShaderResources(0, 3, srv);
        ctx->CSSetShader(gBox11.cs, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &gBox11.cb);
        ctx->Dispatch((c.width + 7) / 8, (c.height + 7) / 8, 1);
        static bool told; // render thread
        if (!told && (told = true))
            Log("object motion boxes: %u object(s) written over the rebuilt motion (D3D11), %s", count,
                idsSrv ? "numbered ones on their own pixels" : "no number texture: all as boxes");
        ID3D11ShaderResourceView* none = nullptr; // not left bound: Unity renders into it next frame
        ctx->CSSetShaderResources(2, 1, &none);
    }
    depthSrv->Release();
    if (idsSrv)
        idsSrv->Release();
}

bool Rebuild11(Frame& f, ID3D11Resource* depth, ID3D11Resource* mv, Constants c)
{
    ID3D11Device* device = nullptr;
    depth->GetDevice(&device);
    ID3D11DeviceContext* ctx = nullptr;
    device->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC dd {}, md {};
    static_cast<ID3D11Texture2D*>(depth)->GetDesc(&dd);
    if (mv)
        static_cast<ID3D11Texture2D*>(mv)->GetDesc(&md);
    // Without motion vectors every pixel is rebuilt: an empty slot, read as 0
    DXGI_FORMAT dv = DepthView(dd.Format), mvv = mv ? MotionView(md.Format) : DXGI_FORMAT_R16G16_FLOAT;
    Own* o = nullptr;
    ID3D11ShaderResourceView *depthSrv = nullptr, *mvSrv = nullptr, *lateSrv = nullptr;
    bool ok = dv && mvv && dd.SampleDesc.Count == 1 && (!mv || md.SampleDesc.Count == 1) && Ready11(device) &&
              (o = OwnFor(f.key, c.width, c.height)) && Textures11(device, *o);
    if (ok)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC v {};
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, v.Texture2D.MipLevels = 1;
        v.Format = dv;
        ok = SUCCEEDED(device->CreateShaderResourceView(depth, &v, &depthSrv));
        v.Format = mvv;
        ok = ok && (!mv || SUCCEEDED(device->CreateShaderResourceView(mv, &v, &mvSrv)));
        auto* late = ok && f.rebuild.late ? static_cast<ID3D11Resource*>(ResolveTexture(f.rebuild.late)) : nullptr;
        v.Format = DXGI_FORMAT_R32_FLOAT; // a texture of ours, the depth's size
        c.useLate = late && SUCCEEDED(device->CreateShaderResourceView(late, &v, &lateSrv));
        static bool told; // render thread
        if (f.rebuild.late && !told && (told = true))
            Log("late depth: %s", c.useLate ? "read, taken where it is nearer than the depth texture"
                                            : "not readable, the depth texture alone is used");
    }
    if (ok)
    {
        // Unity's compute state, put back afterwards.
        ID3D11ComputeShader* oldCs = nullptr;
        ID3D11Buffer* oldCb = nullptr;
        ID3D11ShaderResourceView* oldSrv[3] {};
        ID3D11UnorderedAccessView* oldUav[2] {};
        ctx->CSGetShader(&oldCs, nullptr, nullptr);
        ctx->CSGetConstantBuffers(0, 1, &oldCb);
        ctx->CSGetShaderResources(0, 3, oldSrv);
        ctx->CSGetUnorderedAccessViews(0, 2, oldUav);
        ctx->UpdateSubresource(g11.cb, 0, nullptr, &c, 0, 0);
        // A texture still bound as Unity's render target (the last Blit into it: URP 12's motion copy) is read as
        // nothing by the dispatch (D3D11 drops the shader view): no render targets during it, Unity's put back after.
        ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
        ID3D11DepthStencilView* oldDsv = nullptr;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
        static bool toldBound; // render thread
        for (ID3D11RenderTargetView* v : oldRtv)
        {
            ID3D11Resource* r = nullptr;
            if (v)
                v->GetResource(&r);
            if (r && (r == mv || r == depth) && !toldBound && (toldBound = true))
                Log("motion vector rebuild: its %s input was still Unity's render target, unbound for the rebuild",
                    r == mv ? "motion" : "depth");
            if (r)
                r->Release();
        }
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        ID3D11ShaderResourceView* srv[3] = { depthSrv, mvSrv, lateSrv };
        ID3D11UnorderedAccessView* uav[2] = { o->mvUav11, o->depthUav11 };
        ctx->CSSetShader(g11.cs, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &g11.cb);
        ctx->CSSetShaderResources(0, 3, srv);
        ctx->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
        ctx->Dispatch((c.width + 7) / 8, (c.height + 7) / 8, 1);
        if (f.rebuild.on && f.rebuild.boxes && f.rebuild.boxes->count)
            Boxes11(device, ctx, *o, c, *f.rebuild.boxes,
                    f.rebuild.boxIds ? static_cast<ID3D11Resource*>(ResolveTexture(f.rebuild.boxIds)) : nullptr);
        ctx->CSSetShader(oldCs, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &oldCb);
        ctx->CSSetShaderResources(0, 3, oldSrv);
        ctx->CSSetUnorderedAccessViews(0, 2, oldUav, nullptr);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
        for (ID3D11RenderTargetView* v : oldRtv)
            if (v)
                v->Release();
        if (oldDsv)
            oldDsv->Release();
        for (IUnknown* u : { static_cast<IUnknown*>(oldCs), static_cast<IUnknown*>(oldCb),
                             static_cast<IUnknown*>(oldSrv[0]), static_cast<IUnknown*>(oldSrv[1]), static_cast<IUnknown*>(oldSrv[2]),
                             static_cast<IUnknown*>(oldUav[0]), static_cast<IUnknown*>(oldUav[1]) })
            if (u)
                u->Release();
        f.mv = o->mv11, f.depth = o->depth11;
    }
    if (depthSrv)
        depthSrv->Release();
    if (mvSrv)
        mvSrv->Release();
    if (lateSrv)
        lateSrv->Release();
    ctx->Release();
    device->Release();
    return ok;
}

// --- D3D12 ---
constexpr UINT kHeapSets = 64; // descriptor sets of 4 in a ring, far more than frames in flight
struct
{
    ID3D12Device* device;
    ID3D12RootSignature* root;
    ID3D12PipelineState* pso;
    ID3D12DescriptorHeap* heap;
    UINT increment, next;
    bool failed;
} g12;

bool Ready12(ID3D12Device* device)
{
    if (g12.failed)
        return false;
    if (g12.pso)
        return g12.device == device;
    using SerializeFn =
        HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    auto serialize =
        d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 },
                                         { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2 } };
    D3D12_ROOT_PARAMETER params[2] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = { 0, 0, sizeof(Constants) / 4 };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = { 2, ranges };
    D3D12_ROOT_SIGNATURE_DESC rs { 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob *blob = nullptr, *error = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSets * 4,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    bool ok = serialize && SUCCEEDED(serialize(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) &&
              SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                    IID_PPV_ARGS(&g12.root)));
    if (ok)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = g12.root;
        pd.CS = { kMvRebuildCs, sizeof(kMvRebuildCs) };
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g12.pso))) &&
             SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g12.heap)));
    }
    if (blob)
        blob->Release();
    if (error)
        error->Release();
    if (!ok)
    {
        g12.failed = true;
        Log("motion vector rebuild: D3D12 compute pipeline not created, the game's depth and motion vectors are used");
        return false;
    }
    g12.device = device;
    g12.increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

bool Textures12(ID3D12Device* device, Own& o)
{
    if (o.mv12)
        return true;
    D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC d { D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                            0,
                            o.w,
                            o.h,
                            1,
                            1,
                            DXGI_FORMAT_R16G16_FLOAT,
                            { 1, 0 },
                            D3D12_TEXTURE_LAYOUT_UNKNOWN,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
    bool ok = SUCCEEDED(
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&o.mv12)));
    d.Format = DXGI_FORMAT_R32_FLOAT;
    ok = ok && SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr,
                                                         IID_PPV_ARGS(&o.depth12)));
    if (!ok)
        Free(o);
    else
        Publish();
    return ok;
}

bool Rebuild12(Frame& f, ID3D12Resource* depth, ID3D12Resource* mv, const Constants& c)
{
    ID3D12Device* device = g_d3d12 ? g_d3d12->getDevice() : nullptr;
    D3D12_RESOURCE_DESC dd = depth->GetDesc(), md {};
    if (mv)
        md = mv->GetDesc();
    // Without motion vectors every pixel is rebuilt: a null descriptor, read as 0
    DXGI_FORMAT dv = DepthView(dd.Format), mvv = mv ? MotionView(md.Format) : DXGI_FORMAT_R16G16_FLOAT;
    Own* o = nullptr;
    if (!device || !dv || !mvv || dd.SampleDesc.Count != 1 || (mv && md.SampleDesc.Count != 1) || !Ready12(device) ||
        !(o = OwnFor(f.key, c.width, c.height)) || !Textures12(device, *o))
        return false;
    ID3D12GraphicsCommandList* list = nullptr;
    int slot = D3D12OpenList(&list);
    if (slot < 0)
        return false;
    UINT first = (g12.next++ % kHeapSets) * 4;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g12.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g12.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(first) * g12.increment, gpu.ptr += static_cast<UINT64>(first) * g12.increment;
    D3D12_SHADER_RESOURCE_VIEW_DESC s {};
    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Texture2D.MipLevels = 1;
    s.Format = dv;
    device->CreateShaderResourceView(depth, &s, cpu);
    cpu.ptr += g12.increment;
    s.Format = mvv;
    device->CreateShaderResourceView(mv, &s, cpu);
    cpu.ptr += g12.increment;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    u.Format = DXGI_FORMAT_R16G16_FLOAT;
    device->CreateUnorderedAccessView(o->mv12, nullptr, &u, cpu);
    cpu.ptr += g12.increment;
    u.Format = DXGI_FORMAT_R32_FLOAT;
    device->CreateUnorderedAccessView(o->depth12, nullptr, &u, cpu);
    D3D12_RESOURCE_BARRIER b[2] {};
    for (int i = 0; i < 2; i++)
    {
        b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[i].Transition = { i ? o->depth12 : o->mv12, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kRead,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    }
    list->ResourceBarrier(2, b);
    list->SetComputeRootSignature(g12.root);
    list->SetDescriptorHeaps(1, &g12.heap);
    list->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->SetPipelineState(g12.pso);
    list->Dispatch((c.width + 7) / 8, (c.height + 7) / 8, 1);
    for (auto& x : b)
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    list->ResourceBarrier(2, b);
    UnityD3D12ResourceState states[2] = { { depth, kRead, kRead }, { mv, kRead, kRead } };
    D3D12SubmitList(slot, states, mv ? 2 : 1);
    f.mv = o->mv12, f.depth = o->depth12;
    return true;
}

} // namespace

void MatMul(const Mat4 a, const Mat4 b, Mat4 out)
{
    Mat4 r {};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            for (int k = 0; k < 4; k++)
                r[i][j] += a[i][k] * b[k][j];
    memcpy(out, r, sizeof r);
}
// Gauss-Jordan with partial pivoting; false if singular.
bool Invert(const Mat4 m, Mat4 out)
{
    double a[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++)
            a[i][j] = j < 4 ? m[i][j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; c++)
    {
        int p = c;
        for (int r = c + 1; r < 4; r++)
            if (fabs(a[r][c]) > fabs(a[p][c]))
                p = r;
        if (fabs(a[p][c]) < 1e-30)
            return false;
        if (p != c)
            for (int j = 0; j < 8; j++)
                std::swap(a[p][j], a[c][j]);
        double d = a[c][c];
        for (int j = 0; j < 8; j++)
            a[c][j] /= d;
        for (int r = 0; r < 4; r++)
            if (r != c && a[r][c] != 0.0)
            {
                double k = a[r][c];
                for (int j = 0; j < 8; j++)
                    a[r][j] -= k * a[c][j];
            }
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out[i][j] = a[i][j + 4];
    return true;
}

bool FillRebuild(MvRebuild& r, const Mat4 p, const Mat4 v, const Mat4 pp, const Mat4 pv, float threshold)
{
    Mat4 invV, rel;
    if (!Invert(v, invV))
        return false;
    MatMul(pv, invV, rel); // current view -> previous view: the camera's own motion, small numbers
    float p0[4] = { float(p[0][0]), float(p[0][2]), float(p[1][1]), float(p[1][2]) };
    float p1[4] = { float(p[2][2]), float(p[2][3]), float(p[3][2]), threshold };
    float p2[4] = { float(p[0][3]), float(p[1][3]), float(p[3][3]) };
    memcpy(r.p0, p0, sizeof p0), memcpy(r.p1, p1, sizeof p1), memcpy(r.p2, p2, sizeof p2);
    for (int i = 0; i < 3; i++)
        for (int c = 0; c < 4; c++)
            r.m[i * 4 + c] = float(rel[i][c]), r.q[i * 4 + c] = float(pp[i == 2 ? 3 : i][c]);
    return r.on = true;
}

bool IsRebuiltInput(const void* native)
{
    if (!native)
        return false;
    for (const auto& slot : g_ownList)
        if (slot.load(std::memory_order_relaxed) == native)
            return true;
    return false;
}

// Diagnosis, once (D3D11, render thread): what URP 12's motion pass left in the rebuild's input
// (ObjectMotion) and what the rebuild made of it, in pixels: kept pixels hold URP's value less the jitter fix, the
// others the rebuilt camera motion; where they differ, how far URP's camera motion is from the rebuild's.
static bool ReadRg16(ID3D11Resource* tex, std::vector<float>& out, UINT& w, UINT& h)
{
    D3D11_TEXTURE2D_DESC d {};
    static_cast<ID3D11Texture2D*>(tex)->GetDesc(&d);
    if (d.Format != DXGI_FORMAT_R16G16_FLOAT && d.Format != DXGI_FORMAT_R16G16_TYPELESS)
        return false;
    ID3D11Device* device = nullptr;
    tex->GetDevice(&device);
    ID3D11DeviceContext* ctx = nullptr;
    device->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING, s.BindFlags = 0, s.CPUAccessFlags = D3D11_CPU_ACCESS_READ, s.MiscFlags = 0;
    s.MipLevels = 1, s.ArraySize = 1;
    ID3D11Texture2D* staging = nullptr;
    D3D11_MAPPED_SUBRESOURCE m {};
    bool ok = false;
    if (SUCCEEDED(device->CreateTexture2D(&s, nullptr, &staging)))
    {
        ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, nullptr);
        if ((ok = SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))))
        {
            auto half = [](uint16_t v) -> float
            {
                uint32_t sign = (v & 0x8000u) << 16, e = (v >> 10) & 0x1F, man = v & 0x3FF;
                if (e == 0) // zero or subnormal
                    return (sign ? -1.0f : 1.0f) * static_cast<float>(man) * (1.0f / 16777216.0f);
                uint32_t bits = sign | (e == 31 ? 0x7F800000u | (man << 13) : ((e + 112) << 23) | (man << 13));
                float f;
                memcpy(&f, &bits, sizeof f);
                return f;
            };
            w = d.Width, h = d.Height;
            out.clear();
            for (UINT y = 0; y < h; y += 4)
                for (UINT x = 0; x < w; x += 4)
                {
                    const uint8_t* row = static_cast<const uint8_t*>(m.pData) + y * m.RowPitch;
                    auto* px = reinterpret_cast<const uint16_t*>(row) + x * 2;
                    out.push_back(half(px[0]) * static_cast<float>(w));
                    out.push_back(half(px[1]) * static_cast<float>(h));
                }
            ctx->Unmap(staging, 0);
        }
        staging->Release();
    }
    ctx->Release();
    device->Release();
    return ok;
}

static void LogUrpMotion(ID3D11Resource* in, ID3D11Resource* out, const Frame& f)
{
    // Render thread: once, ~10 s in (past the menu's camera), and three times with sprites moving: their pixels differ
    // from URP's as its pass leaves sprites out; none differing means it still draws them, as whole quads
    static unsigned calls, moving;
    unsigned sprites = f.rebuild.boxes ? f.rebuild.boxes->count : 0;
    bool sample = sprites && (++moving == 60 || moving == 600 || moving == 1800);
    if (++calls != 600 && !sample)
        return;
    std::vector<float> a, b;
    UINT w = 0, h = 0, w2 = 0, h2 = 0;
    if (!ReadRg16(in, a, w, h) || !ReadRg16(out, b, w2, h2) || a.size() != b.size())
        return Log("URP 12 motion: input / output not read");
    float fx = f.rebuild.fix[0] * static_cast<float>(w), fy = f.rebuild.fix[1] * static_cast<float>(h);
    unsigned kept = 0, count = 0;
    double ix = 0, iy = 0, ox = 0, oy = 0, dx = 0, dy = 0, dmax = 0;
    for (size_t i = 0; i < a.size(); i += 2)
    {
        float ux = a[i] - fx, uy = a[i + 1] - fy; // URP's value less the jitter fix
        count++, ix += ux, iy += uy, ox += b[i], oy += b[i + 1];
        if (std::fabs(ux - b[i]) < 0.01f && std::fabs(uy - b[i + 1]) < 0.01f)
            kept++;
        dx += ux - b[i], dy += uy - b[i + 1];
        dmax = (std::max)(dmax, static_cast<double>(std::hypot(ux - b[i], uy - b[i + 1])));
    }
    double n = count ? count : 1;
    Log("URP 12 motion %ux%u: URP's less the jitter fix (%.3f,%.3f) mean %.3f,%.3f px; rebuilt mean %.3f,%.3f px; "
        "%.2f%% the same (kept or agreeing); URP's minus rebuilt mean %.3f,%.3f px, max %.2f px; %u moving sprites",
        w, h, fx, fy, ix / n, iy / n, ox / n, oy / n, 100.0 * kept / n, dx / n, dy / n, dmax, sprites);
}

// Render thread, in an event recorded where URP's depth and motion vectors are current (its TAA pass): `f`'s depth
// and motion vectors are swapped for textures of ours. False (Vulkan, an unsupported format, an API failure) leaves
// them as they were. No motion vectors at all (REPLACED) is fine when every pixel is rebuilt.
bool RebuildInputs(Frame& f)
{
    void* depth = ResolveTexture(f.depth);
    void* mv = ResolveTexture(f.mv);
    bool rebuildAll = f.rebuild.on && !f.rebuild.keepObjects && f.rebuild.p1[3] > 1.0f; // threshold past any depth
    if (g_disabled || !depth || (!mv && (f.mv || !rebuildAll)))
        return false;
    int api = RenderThreadApi(depth);
    Constants c {};
    memcpy(c.p0, f.rebuild.p0, sizeof c.p0), memcpy(c.p1, f.rebuild.p1, sizeof c.p1);
    memcpy(c.p2, f.rebuild.p2, sizeof c.p2);
    memcpy(c.m, f.rebuild.m, sizeof c.m), memcpy(c.q, f.rebuild.q, sizeof c.q);
    if (!f.rebuild.on)
        c.p1[3] = -1.0f; // a plain copy
    c.width = f.init.inW, c.height = f.init.inH, c.keepObjects = f.rebuild.keepObjects;
    memcpy(c.fix, f.rebuild.fix, sizeof f.rebuild.fix);
    bool ok = api == 11   ? Rebuild11(f, static_cast<ID3D11Resource*>(depth), static_cast<ID3D11Resource*>(mv), c)
              : api == 12 ? Rebuild12(f, static_cast<ID3D12Resource*>(depth), static_cast<ID3D12Resource*>(mv), c)
                          : false;
    if (ok && api == 11 && f.rebuild.keepObjects && f.rebuild.fix[2] > 0) // URP 12's motion pass (ObjectMotion)
        LogUrpMotion(static_cast<ID3D11Resource*>(mv), static_cast<ID3D11Resource*>(f.mv), f);
    static bool logged; // render thread
    if (!logged && (logged = true))
        Log("motion vector rebuild: %s%s",
            ok ? "depth and motion vectors copied into textures of ours (D3D11 / D3D12)"
               : "not available here, the game's depth and motion vectors are used",
            ok && f.rebuild.on ? ", camera motion rebuilt from depth" : "");
    return ok;
}

static void __stdcall OnRebuildEvent(int, void* data) { RebuildInputs(*static_cast<Frame*>(data)); }

void IssueRebuildEvent(void* cmd, Frame* f) { IssueEvent(cmd, &OnRebuildEvent, kNgxEvent + 1, f); }
