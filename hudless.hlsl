// hudless.hlsl: a float capture (a camera's HDR target) into the screen's 8 / 10-bit format, so the Hudless frame
// holds what the screen will: OptiScaler compares the two, and a float copy differed on every pixel. Linear colour
// space: the screen's sRGB view encodes on write, so the values are encoded here. Compiled with fxc (cs_5_0) into
// hudless_cs.h by build.bat.

cbuffer Constants : register(b0) {
    uint encode;  // 1: linear values to sRGB
    uint3 unused;
};

Texture2D<float4> Source : register(t0);
RWTexture2D<unorm float4> Target : register(u0);

float3 LinearToSrgb(float3 c)
{
    c = saturate(c);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID)
{
    uint width, height;
    Target.GetDimensions(width, height);
    if (id.x >= width || id.y >= height)
        return;
    float4 c = Source[id];
    Target[id] = float4(encode ? LinearToSrgb(c.rgb) : saturate(c.rgb), saturate(c.a));
}
