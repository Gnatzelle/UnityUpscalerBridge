// srgbencode.hlsl: Hudless (hudless.cpp), built-in pipeline in linear colour space: the frame captured from the
// cameras' shared HDR float target holds linear values, which Unity encodes to sRGB only in its final blit to the
// screen. Encoded here as that blit does, so the copy matches the screen OptiScaler composites with. Compiled with
// fxc (cs_5_0) into srgbencode_cs.h by build.bat.

Texture2D<float4> Src : register(t0);
RWTexture2D<float4> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    Src.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float4 c = Src[id.xy];
    float3 l = saturate(c.rgb);
    float3 s = l <= 0.0031308 ? l * 12.92 : 1.055 * pow(l, 1.0 / 2.4) - 0.055;
    Dst[id.xy] = float4(s, c.a);
}
