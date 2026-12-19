// boxmotion.hlsl: ObjectMotion where the build has no motion shader to draw with (Outer Wilds; unity.cpp, mvfix.cpp).
// Right after the rebuild, each pixel's view position is rebuilt from depth (as mvrebuild.hlsl does, with its
// projections) and tested against the moving objects' boxes in their own space; the first box that holds it gives the
// pixel that object's rigid motion, written over the rebuilt camera motion in place. With a number texture (useIds;
// the movers drawn with Hidden/Internal-Colored, their number as the colour's alpha, depth-tested) a numbered mover
// gives its motion to its own pixels only; a number that is not whole (vertex alpha scaled it) leaves the pixel alone.
// The box test is left to the rest (builds without that shader). Compiled with fxc (cs_5_0) into boxmotion_cs.h by
// build.bat.

cbuffer Constants : register(b0) {
    float4 P0;          // current GPU projection, the rebuild's: P00, P02, P11, P12
    float4 P1;          // P22, P23, P32, unused
    float4 Q0, Q1, Q3;  // previous GPU projection, the rebuild's, rows 0, 1 and 3
    uint width, height, count, useIds;
};

Texture2D<float> Depth : register(t0);
// Per object, 8 rows: current view -> object space (rows 0-2), current view -> previous view (rows 0-2), box min
// (w: 1 = box-tested, 0 = numbered), box max
StructuredBuffer<float4> Objects : register(t1);
Texture2D<float4> Ids : register(t2);  // with useIds: the mover seen at each pixel in alpha, row index + 1 (0: none)
RWTexture2D<float2> Motion : register(u0);

// Whether object i's box (in its own space) holds view position `view`.
bool InBox(uint i, float4 view) {
    uint b = i * 8;
    float3 local = float3(dot(Objects[b], view), dot(Objects[b + 1], view), dot(Objects[b + 2], view));
    return all(local >= Objects[b + 6].xyz) && all(local <= Objects[b + 7].xyz);
}

// Object i's motion at view position `view` (pixel `ndc`), in the rebuild's encoding.
void Apply(uint2 px, uint i, float4 view, float2 ndc) {
    uint b = i * 8;
    float4 prev = float4(dot(Objects[b + 3], view), dot(Objects[b + 4], view), dot(Objects[b + 5], view), 1.0);
    float3 clip = float3(dot(Q0, prev), dot(Q1, prev), dot(Q3, prev));
    if (clip.z > 0.0) {
        float2 d = ndc - clip.xy / clip.z;
        Motion[px] = float2(0.5 * d.x, -0.5 * d.y);  // the rebuild's encoding: UV units, v down
    }
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    float z = Depth[id.xy];
    if (z <= 0.0) return;  // reversed Z: the far plane (sky)
    float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float vz = P1.y / (z * P1.z - P1.x);
    float w = P1.z * vz;
    float4 view = float4((ndc.x * w - P0.y * vz) / P0.x, (ndc.y * w - P0.w * vz) / P0.z, vz, 1.0);
    float number = useIds ? Ids[id.xy].a : 0.0;
    uint seen = (uint)(number + 0.5);
    if (abs(number - seen) > 0.01)
        return;  // not a whole number: a mover's vertex alpha scaled it; camera motion
    // A numbered pixel whose depth lies outside that mover's box is something else in front of it (a mover drawn where
    // the depth test let it through): camera motion there
    if (seen > 0 && seen <= count) {
        if (InBox(seen - 1, view))
            Apply(id.xy, seen - 1, view, ndc);
        return;
    }
    for (uint i = 0; i < count; i++) {
        if (useIds && Objects[i * 8 + 6].w < 0.5)
            continue;  // numbered: its own pixels only, above
        if (!InBox(i, view))
            continue;
        Apply(id.xy, i, view, ndc);
        return;
    }
}
