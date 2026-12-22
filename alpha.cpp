// alpha.cpp: the game's own alpha put back into an upscaled frame (D3D11; kuro.cpp). Punishing: Gray Raven's scene
// texture is RGBA16F with a mask in alpha; upscalers write 1 there and the game's bloom then lit whole characters up.
#include "bridge.h"
#include "restorealpha_cs.h" // kRestoreAlphaCs: restorealpha.hlsl, compiled by build.bat

namespace
{
struct Job
{
    void *scene, *upscaled, *result; // TextureRef's
} g_jobs[16];
unsigned g_jobIndex; // main thread

bool Is16F(ID3D11Resource* r, D3D11_TEXTURE2D_DESC& d)
{
    return Dx11Desc(r, d) && (d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS || d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) &&
           d.SampleDesc.Count == 1;
}
} // namespace

// Render thread: result = the upscaled colour, the scene's alpha. All three RGBA16F textures of ours, the same size.
bool RestoreAlpha11(ID3D11Resource* scene, ID3D11Resource* upscaled, ID3D11Resource* result)
{
    static ID3D11ComputeShader* cs;
    static ID3D11Device* csDevice;
    D3D11_TEXTURE2D_DESC a, b, c;
    if (!Is16F(scene, a) || !Is16F(upscaled, b) || !Is16F(result, c) || a.Width != c.Width || a.Height != c.Height ||
        b.Width != c.Width || b.Height != c.Height)
        return false;
    ID3D11Device* device = nullptr;
    result->GetDevice(&device);
    if (csDevice != device)
    {
        if (cs)
            cs->Release(), cs = nullptr;
        csDevice = device;
        if (FAILED(device->CreateComputeShader(kRestoreAlphaCs, sizeof(kRestoreAlphaCs), nullptr, &cs)))
            cs = nullptr;
    }
    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv {};
    sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, sv.Texture2D.MipLevels = 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uv {};
    uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ID3D11ShaderResourceView* srv[2] {};
    ID3D11UnorderedAccessView* uav = nullptr;
    bool ok = cs && SUCCEEDED(device->CreateShaderResourceView(scene, &sv, &srv[0])) &&
              SUCCEEDED(device->CreateShaderResourceView(upscaled, &sv, &srv[1])) &&
              SUCCEEDED(device->CreateUnorderedAccessView(result, &uv, &uav));
    if (ok)
    {
        // A texture still bound as a target or for writing reads as nothing: all of those off, and Unity's put back
        constexpr UINT kTargets = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, kUavs = D3D11_PS_CS_UAV_REGISTER_COUNT;
        ID3D11RenderTargetView* oldRtv[kTargets] {};
        ID3D11DepthStencilView* oldDsv = nullptr;
        ID3D11ComputeShader* oldCs = nullptr;
        ID3D11ShaderResourceView *oldSrv[2] {}, *noSrv[2] {};
        ID3D11UnorderedAccessView *oldUav[kUavs] {}, *noUav[kUavs] {};
        context->OMGetRenderTargets(kTargets, oldRtv, &oldDsv);
        context->CSGetShader(&oldCs, nullptr, nullptr);
        context->CSGetShaderResources(0, 2, oldSrv);
        context->CSGetUnorderedAccessViews(0, kUavs, oldUav);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->CSSetUnorderedAccessViews(0, kUavs, noUav, nullptr);
        context->CSSetShader(cs, nullptr, 0);
        context->CSSetShaderResources(0, 2, srv);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->Dispatch((c.Width + 7) / 8, (c.Height + 7) / 8, 1);
        context->CSSetShaderResources(0, 2, noSrv);
        context->CSSetUnorderedAccessViews(0, kUavs, oldUav, nullptr);
        context->CSSetShaderResources(0, 2, oldSrv);
        context->CSSetShader(oldCs, nullptr, 0);
        context->OMSetRenderTargets(kTargets, oldRtv, oldDsv);
        auto drop = [](IUnknown* u)
        {
            if (u)
                u->Release();
        };
        drop(oldCs), drop(oldDsv);
        for (auto* v : oldRtv)
            drop(v);
        for (auto* v : oldSrv)
            drop(v);
        for (auto* v : oldUav)
            drop(v);
    }
    for (auto* v : srv)
        if (v)
            v->Release();
    if (uav)
        uav->Release();
    context->Release();
    device->Release();
    return ok;
}

static void __stdcall OnAlphaEvent(int, void* data)
{
    Job j = *static_cast<const Job*>(data);
    ID3D11Resource* t[3] = { static_cast<ID3D11Resource*>(ResolveTexture(j.scene)),
                             static_cast<ID3D11Resource*>(ResolveTexture(j.upscaled)),
                             static_cast<ID3D11Resource*>(ResolveTexture(j.result)) };
    bool ok = t[0] && t[1] && t[2] && RestoreAlpha11(t[0], t[1], t[2]);
    static int told = -1; // render thread
    if (told != ok)
        told = ok, Log("alpha: the scene's own %s", ok ? "put back after the upscaler" : "could NOT be put back");
}

// Recorded after the NGX event; `result` keeps what it held when the pass cannot run.
void IssueAlphaEvent(void* cmd, void* scene, void* upscaled, void* result)
{
    Job& j = g_jobs[g_jobIndex++ % 16];
    j = { scene, upscaled, result };
    IssueEvent(cmd, &OnAlphaEvent, kNgxEvent + 1, &j);
}
