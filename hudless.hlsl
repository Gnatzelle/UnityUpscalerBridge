// Hudless (hudless.cpp): a gamma-space camera's float target into the screen's 8-bit format, values unchanged.
Texture2D<float4> src : register(t0);
RWTexture2D<unorm float4> dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) { dst[id] = saturate(src[id]); }  // out of range: reads 0, writes dropped
