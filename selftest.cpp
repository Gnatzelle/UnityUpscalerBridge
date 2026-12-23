// selftest.cpp: checks pure.h's rules; build.bat builds and runs it before the plugin, and stops on a failure.
#include <cmath>
#include <cstdio>
#include "pure.h"

static int g_failed;
#define CHECK(x) (void) ((x) || (std::printf("selftest FAILED: %s (line %d)\n", #x, __LINE__), ++g_failed))

int main()
{
    CHECK(NgxOk(1) && NgxOk(0) && !NgxOk(static_cast<int>(0xBAD00005u)));
    CHECK(NgxQuality(4) == 5 && NgxQuality(2) == 2);

    CHECK(QualityFor(1920, 1920) == 4); // DLAA
    CHECK(QualityFor(1280, 1920) == 2); // 1.5x, Quality
    CHECK(QualityFor(1114, 1920) == 1); // 1.72x, Balanced
    CHECK(QualityFor(960, 1920) == 0);  // 2x, Performance
    CHECK(QualityFor(640, 1920) == 3);  // 3x, Ultra Performance
    CHECK(QualityFor(0, 1920) == 3);    // no division by zero

    CHECK(NgxFeatureFlags(0x1 | 0x2 | 0x8) == 0xB);   // IsHDR | MVLowRes | DepthInverted pass through
    CHECK(NgxFeatureFlags(0x2 | 0x8 | 0x20) == 0x4A); // AutoExposure 32 -> 1 << 6
    CHECK(NgxFeatureFlags(0x10) == 0x20);             // DoSharpening 16 -> 1 << 5

    CHECK(static_cast<int>(1920 * ClampRenderScale(0.67f)) == 1280); // 1.5, not 1286 (1.49)
    CHECK(static_cast<int>(1920 * ClampRenderScale(0.1f)) == 640 &&
          static_cast<int>(1080 * ClampRenderScale(0.33f)) == 360);
    CHECK(ClampRenderScale(0.65f) == 0.65f); // not 1/r for a one-decimal r: kept
    for (int r10 = 11; r10 <= 30; r10++)     // every one-decimal ratio, as the menu shows it, gives exact sizes
        for (int h : { 720, 900, 1080, 1440, 2160 })
        {
            float shown = std::lround(1000.0f / r10) / 100.0f;
            CHECK(static_cast<int>(h * ClampRenderScale(shown)) == h * 10 / r10);
        }
    CHECK(ClampRenderScale(2.0f) == 1.0f);
    CHECK(ClampRenderScale(0.0f) == 1.0f); // "abc" in the ini reads as 0: off, not 1/3
    CHECK(ClampRenderScale(-1.0f) == 1.0f);

    FsrPlanes inverted = FsrCameraPlanes(0.3f, 300.0f, true), normal = FsrCameraPlanes(0.3f, 300.0f, false);
    CHECK(inverted.cameraNear == 300.0f && inverted.cameraFar == 0.3f);
    CHECK(normal.cameraNear == 0.3f && normal.cameraFar == 300.0f);

    // TUNIC's camera: orthographic, size 51.93, near 1, far 231.8. The stand-in's reversed perspective depth halfway
    // through the range is within 1% of the orthographic one (0.5), and its lens sees the view height there.
    PerspectiveStandIn s = OrthographicStandIn(1.0f, 231.8f, 51.93f);
    float mid = 0.5f * (s.nearPlane + s.farPlane);
    float reversed = s.nearPlane * (s.farPlane - mid) / (mid * (s.farPlane - s.nearPlane));
    CHECK(s.nearPlane < s.farPlane && std::fabs(reversed - 0.5f) < 0.01f);
    CHECK(std::fabs(2.0f * mid * std::tan(0.5f * s.fovY) - 2.0f * 51.93f) < 0.1f);

    CHECK(std::fabs(UrpJitterPixels(2.0f / 1920.0f, 1920) - 1.0f) < 1e-5f); // clip translation of one pixel
    CHECK(UrpJitterPixels(-0.5f * 2.0f / 1080.0f, 1080) < 0.0f);

    // T(offset) * P, as REPLACED jitters: clip x and y move by offset * w, and w is -view z (m32 = -1)
    float plain[16] = { 1.0f, 0, 0, 0, 0, 1.8f, 0, 0, 0.1f, 0.2f, 0, -1.0f, 0, 0, 0.3f, 0 }, moved[16];
    std::copy(plain, plain + 16, moved);
    moved[8] -= 2.0f * 0.25f / 1920.0f, moved[9] -= 2.0f * 0.25f / 1080.0f; // right and up by a quarter pixel
    CHECK(std::fabs(GpuJitterPixels(moved, plain, 0, 1920) - 0.25f) < 1e-3f);
    CHECK(std::fabs(GpuJitterPixels(moved, plain, 1, 1080) + 0.25f) < 1e-3f); // up: rows get smaller

    // A Unity projection made a GPU one (Y turned over, z' = (w - z) / 2), and back
    float unity[16] = { 1.0f, 0, 0, 0, 0, 1.8f, 0, 0, 0.1f, 0.2f, -1.004f, -1.0f, 0, 0, -0.6f, 0 }, gpu[16], back[16];
    std::copy(unity, unity + 16, gpu);
    for (int c = 0; c < 4; c++)
        gpu[c * 4 + 1] = -unity[c * 4 + 1], gpu[c * 4 + 2] = 0.5f * (unity[c * 4 + 3] - unity[c * 4 + 2]);
    GlProjection(gpu, back);
    for (int i = 0; i < 16; i++)
        CHECK(std::fabs(back[i] - unity[i]) < 1e-5f);

    CHECK(DepthLikeFormat(DXGI_FORMAT_R32G8X24_TYPELESS) && DepthLikeFormat(DXGI_FORMAT_R32_FLOAT) &&
          DepthLikeFormat(DXGI_FORMAT_R24G8_TYPELESS) && DepthLikeFormat(DXGI_FORMAT_D16_UNORM));
    CHECK(!DepthLikeFormat(DXGI_FORMAT_R16G16B16A16_FLOAT) && !DepthLikeFormat(DXGI_FORMAT_R11G11B10_FLOAT) &&
          !DepthLikeFormat(DXGI_FORMAT_R16G16_FLOAT));

    CHECK(HdrRenderTextureFormat(2) && HdrRenderTextureFormat(22) && !HdrRenderTextureFormat(0) &&
          !HdrRenderTextureFormat(1));
    CHECK(DepthLikeRenderTextureFormat(1) && DepthLikeRenderTextureFormat(14) && !DepthLikeRenderTextureFormat(2));

    CHECK(SmallBesideView(360, 240, 2560, 1440, 16)); // Nuclear Option's targeting screen
    CHECK(!SmallBesideView(2560, 1440, 2560, 1440, 16) && !SmallBesideView(1280, 720, 2560, 1440, 16));
    CHECK(!SmallBesideView(360, 240, 0, 0, 16) && !SmallBesideView(360, 240, 2560, 1440, 6000));

    if (g_failed)
        return 1;
    std::printf("selftest ok\n");
    return 0;
}
