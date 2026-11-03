// pure.h: the bridge's conversion rules, free of Unity, D3D and NGX calls so selftest.cpp can check them.
#pragma once

#include <algorithm>
#include <cstdint>
#include <dxgiformat.h>

// NGX result codes: failures are 0xBAD0xxxx.
inline bool NgxOk(int r) { return (static_cast<uint32_t>(r) & 0xFFF00000u) != 0xBAD00000u; }

// Unity DLSSQuality matches NVSDK_NGX_PerfQuality_Value except DLAA (4 -> 5).
inline int NgxQuality(uint32_t unityQuality) { return unityQuality == 4 ? 5 : static_cast<int>(unityQuality); }

// Unity DLSSQuality for the scale factor; NGX only uses it to pick a model, sizes are passed explicitly.
inline uint32_t QualityFor(uint32_t inW, uint32_t outW) {
    float r = static_cast<float>(outW) / static_cast<float>(inW ? inW : 1);
    return r < 1.01f ? 4u : r < 1.6f ? 2u : r < 1.86f ? 1u : r < 2.5f ? 0u : 3u;  // DLAA, 1.5, 1.72, 2, 3
}

// Unity DLSSFeatureFlags -> NGX DLSS.Feature.Create.Flags: the low four bits match, DoSharpening (16) and
// AutoExposure (32) move to NGX's 1 << 5 and 1 << 6.
inline int NgxFeatureFlags(uint32_t unityFlags) {
    int flags = static_cast<int>(unityFlags & 0xF);
    if (unityFlags & 16) flags |= 1 << 5;
    if (unityFlags & 32) flags |= 1 << 6;
    return flags;
}

// UrpRenderScale as read from an ini or the menu: 1/3 - 1.00 (1/3, not 0.33: 1920 x 0.33 is 633, a 3.03 ratio); anything not a positive number (a typo reads as 0) is
// 1.00, i.e. off, never the strongest upscale.
constexpr float kMinRenderScale = 1.0f / 3;
inline float ClampRenderScale(float scale) { return scale > 0.0f ? std::clamp(scale, kMinRenderScale, 1.0f) : 1.0f; }

// FidelityFX's camera planes for OptiScaler: with inverted depth, "near" is the far plane.
struct FsrPlanes {
    float cameraNear, cameraFar;  // not near/far: windows.h defines those as macros
};
inline FsrPlanes FsrCameraPlanes(float nearPlane, float farPlane, bool invertedDepth) {
    return invertedDepth ? FsrPlanes{farPlane, nearPlane} : FsrPlanes{nearPlane, farPlane};
}

// URP's m_JitterMatrix translates clip space by jitter * 2 / size: the image moves by +jitter pixels, which is what
// NGX is handed (HDRP's -taaJitter is its image shift too).
inline float UrpJitterPixels(float clipTranslation, uint32_t size) { return clipTranslation * static_cast<float>(size) * 0.5f; }

// D3D11 formats a depth input can come in: depth-stencil typeless/views and single-channel R32 / R16.
// The same two questions for Unity's RenderTextureFormat (as RenderTexture.format answers on the main thread):
// HDR = ARGBHalf, DefaultHDR, ARGB64, ARGBFloat, ARGBInt, RGB111110Float, RGBAUShort; depth-like = Depth, Shadowmap and
// the single-channel 32/16-bit formats DepthLikeFormat accepts (RFloat, RHalf, R16).
inline bool HdrRenderTextureFormat(int f) { return f == 2 || f == 9 || f == 10 || f == 11 || f == 17 || f == 22 || f == 24; }
inline bool DepthLikeRenderTextureFormat(int f) { return f == 1 || f == 3 || f == 14 || f == 15 || f == 28; }

inline bool DepthLikeFormat(DXGI_FORMAT f) {
    return (f >= DXGI_FORMAT_R32G8X24_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) ||
           (f >= DXGI_FORMAT_R32_TYPELESS && f <= DXGI_FORMAT_R32_FLOAT) ||
           (f >= DXGI_FORMAT_R24G8_TYPELESS && f <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) ||
           (f >= DXGI_FORMAT_R16_TYPELESS && f <= DXGI_FORMAT_R16_UNORM);
}
