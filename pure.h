// pure.h: the bridge's conversion rules, free of Unity, D3D and NGX calls so selftest.cpp can check them.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <dxgiformat.h>

// NGX result codes: failures are 0xBAD0xxxx.
inline bool NgxOk(int r) { return (static_cast<uint32_t>(r) & 0xFFF00000u) != 0xBAD00000u; }

// Unity DLSSQuality matches NVSDK_NGX_PerfQuality_Value except DLAA (4 -> 5).
inline int NgxQuality(uint32_t unityQuality) { return unityQuality == 4 ? 5 : static_cast<int>(unityQuality); }

// Unity DLSSQuality for the scale factor; NGX only uses it to pick a model, sizes are passed explicitly.
inline uint32_t QualityFor(uint32_t inW, uint32_t outW)
{
    float r = static_cast<float>(outW) / static_cast<float>(inW ? inW : 1);
    return r < 1.01f ? 4u : r < 1.6f ? 2u : r < 1.86f ? 1u : r < 2.5f ? 0u : 3u; // DLAA, 1.5, 1.72, 2, 3
}

// Unity DLSSFeatureFlags -> NGX DLSS.Feature.Create.Flags: the low four bits match, DoSharpening (16) and
// AutoExposure (32) move to NGX's 1 << 5 and 1 << 6.
inline int NgxFeatureFlags(uint32_t unityFlags)
{
    int flags = static_cast<int>(unityFlags & 0xF);
    if (unityFlags & 16)
        flags |= 1 << 5;
    if (unityFlags & 32)
        flags |= 1 << 6;
    return flags;
}

// UrpRenderScale as read from an ini or the menu: 1/3 - 1.00; anything not a positive number (a typo reads as 0) is
// 1.00, i.e. off, never the strongest upscale. A value that shows (to two decimals) as 1/r for a one-decimal ratio r
// means exactly that ratio: 1920 x 0.67 is 1286, a 1.49 ratio, so 0.67 becomes 1/1.5 (a hair above, as URP truncates
// width x scale: 1080 x float(1/1.2) is 899.99997).
constexpr float kMinRenderScale = 1.0f / 3;
inline float ClampRenderScale(float scale)
{
    if (!(scale > 0.0f))
        return 1.0f;
    scale = std::clamp(scale, kMinRenderScale, 1.0f);
    for (int r10 = 11; r10 <= 30; r10++) // ratio 1.1 - 3.0
        if (std::lround(1000.0f / r10) == std::lround(scale * 100.0f))
            return (std::min)(10.0f / r10 + 1e-6f, 1.0f);
    return scale;
}

// FidelityFX's camera planes for OptiScaler: with inverted depth, "near" is the far plane.
struct FsrPlanes
{
    float cameraNear, cameraFar; // not near/far: windows.h defines those as macros
};
inline FsrPlanes FsrCameraPlanes(float nearPlane, float farPlane, bool invertedDepth)
{
    return invertedDepth ? FsrPlanes { farPlane, nearPlane } : FsrPlanes { nearPlane, farPlane };
}

// FSR turns depth into distance for a perspective camera (near, far, vertical field of view). An orthographic camera's
// depth is linear; a perspective camera far away with a narrow lens has nearly linear depth too, so an orthographic
// camera is described as one: pulled back by 100 x its depth range, its lens seeing the view's height there (TUNIC).
struct PerspectiveStandIn
{
    float nearPlane, farPlane, fovY;
};
inline PerspectiveStandIn OrthographicStandIn(float nearPlane, float farPlane, float size)
{
    float back = 100.0f * (farPlane - nearPlane);
    return { back + nearPlane, back + farPlane, 2.0f * std::atan(size / (back + 0.5f * (nearPlane + farPlane))) };
}

// URP's m_JitterMatrix translates clip space by jitter * 2 / size: the image moves by +jitter pixels, which is what
// NGX is handed (HDRP's -taaJitter is its image shift too).
inline float UrpJitterPixels(float clipTranslation, uint32_t size)
{
    return clipTranslation * static_cast<float>(size) * 0.5f;
}

// The jitter as NGX is handed it (the image's shift in pixels, rows downwards), from a perspective camera's GPU
// projections with and without it (Unity's column-major matrices); axis 0 is x, 1 is y. Clip y points up the texture.
inline float GpuJitterPixels(const float jittered[16], const float plain[16], int axis, uint32_t size)
{
    float clip = (jittered[8 + axis] - plain[8 + axis]) / plain[11]; // m02 or m12 over m32
    return UrpJitterPixels(axis ? -clip : clip, size);
}

// Unity's own (OpenGL-like) projection back from a D3D render-texture GPU projection (column-major): Y turned over again,
// depth from 1..0 to -1..1. CommandBuffer.SetViewProjectionMatrices takes the former.
inline void GlProjection(const float gpu[16], float gl[16])
{
    for (int c = 0; c < 4; c++)
    {
        const float *g = gpu + c * 4;
        gl[c * 4] = g[0], gl[c * 4 + 1] = -g[1], gl[c * 4 + 2] = g[3] - 2.0f * g[2], gl[c * 4 + 3] = g[3];
    }
}

// D3D11 formats a depth input can come in: depth-stencil typeless/views and single-channel R32 / R16.
// The same two questions for Unity's RenderTextureFormat (as RenderTexture.format answers on the main thread):
// HDR = ARGBHalf, DefaultHDR, ARGB64, ARGBFloat, ARGBInt, RGB111110Float, RGBAUShort; depth-like = Depth, Shadowmap and
// the single-channel 32/16-bit formats DepthLikeFormat accepts (RFloat, RHalf, R16).
inline bool HdrRenderTextureFormat(int f)
{
    return f == 2 || f == 9 || f == 10 || f == 11 || f == 17 || f == 22 || f == 24;
}
inline bool DepthLikeRenderTextureFormat(int f) { return f == 1 || f == 3 || f == 14 || f == 15 || f == 28; }

// A camera's texture under half the view's width and height, the view seen in the last 5 s: a screen inside the scene.
// Without a view it may be the game's own low-resolution picture, shown by another camera.
inline bool SmallBesideView(uint32_t w, uint32_t h, uint32_t viewW, uint32_t viewH, uint64_t msSinceView)
{
    return w && h && msSinceView < 5000 && w * 2 < viewW && h * 2 < viewH;
}

inline bool DepthLikeFormat(DXGI_FORMAT f)
{
    return (f >= DXGI_FORMAT_R32G8X24_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) ||
           (f >= DXGI_FORMAT_R32_TYPELESS && f <= DXGI_FORMAT_R32_FLOAT) ||
           (f >= DXGI_FORMAT_R24G8_TYPELESS && f <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) ||
           (f >= DXGI_FORMAT_R16_TYPELESS && f <= DXGI_FORMAT_R16_UNORM);
}
