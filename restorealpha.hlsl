// restorealpha.hlsl: Kuro's URP (alpha.cpp). The scene's alpha is the game's own (a glow mask its bloom reads), which
// upscalers do not keep: the upscaled colour with the alpha the scene came with. Compiled with fxc (cs_5_0) into
// restorealpha_cs.h by build.bat.

Texture2D<float4> Scene : register(t0);
Texture2D<float4> Upscaled : register(t1);
RWTexture2D<float4> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    Dst.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    Dst[id.xy] = float4(max(Upscaled[id.xy].rgb, 0.0), Scene[id.xy].a);
}
