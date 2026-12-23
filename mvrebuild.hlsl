// mvrebuild.hlsl: the upscaler's motion vectors and depth, copied out of URP's into textures of ours, with camera
// motion rebuilt from depth for the pixels selected by `threshold` (all of them, or only the most distant).
// URP finds a pixel's camera motion by reconstructing its world position through the inverse of the whole
// view-projection matrix. With a far plane millions of times the near plane (shapez 2: 0.4 / 1e6) that inverse mixes
// magnitudes float cannot hold together, and a still camera gets motion of thousands of pixels on distant pixels.
// Here the view-space position comes from depth and a few projection terms, the camera's motion since last frame is
// a rigid transform computed in double on the CPU (small numbers), and last frame's projection maps the result. No
// jitter on either side. Compiled with fxc (cs_5_0) into mvrebuild_cs.h by build.bat; D3D11 and D3D12 both run it.
// With LATE_DEPTH defined (mvrebuild_late_cs.h, D3D11's) it also takes a second depth, read after the transparents.

cbuffer Constants : register(b0) {
    float4 P0;        // current GPU projection (no jitter): P00, P02, P11, P12
    float4 P1;        // P22, P23, P32, threshold (reversed-Z depth below which motion is rebuilt; 2 = everywhere)
    float4 M0, M1, M2;  // current view -> previous view, rows 0-2
    float4 Q0, Q1, Q3;  // previous GPU projection (no jitter), rows 0, 1 and 3
    uint width, height, keepObjects, useLate;  // keepObjects: URP's value stays where it reads as object motion
    float4 Fix;  // xy: taken off URP's value (URP 12: the jitter it bakes in); z: tolerance per pixel of camera motion;
                 // w: 1 = an exact zero is missing motion (Unity's own on some surfaces), never kept
    float4 P2;   // current GPU projection: P03, P13, P33 (an orthographic camera's; 0 in perspective), unused
};

Texture2D<float> Depth : register(t0);
Texture2D<float2> Motion : register(t1);
#ifdef LATE_DEPTH
Texture2D<float> Late : register(t2);  // with useLate: the camera's depth buffer after the transparents
#endif
RWTexture2D<float2> OutMotion : register(u0);
RWTexture2D<float> OutDepth : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    float z = Depth[id.xy];
    // Nearer in the late depth: a transparent that writes depth lies there (reversed Z; 0.1% apart is rounding). The
    // motion texture was drawn before it and holds what is behind: camera motion at its own depth instead. A late depth
    // that reads empty (0) changes nothing.
    bool covered = false;
#ifdef LATE_DEPTH
    float late = useLate ? Late[id.xy] : 0.0;
    covered = late > z * 1.001;
    if (covered) z = late;
#endif
    float2 raw = Motion[id.xy];
    float2 mv = raw - Fix.xy;
    if (z < P1.w) {
        float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
        float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);  // D3D viewport: v grows downwards
        // Device depth z = (P22 vz + P23) / (P32 vz + P33), solved for view z; then x and y from their rows.
        float vz = (P1.y - z * P2.z) / (z * P1.z - P1.x);
        float w = P1.z * vz + P2.z;
        float4 view = float4((ndc.x * w - P0.y * vz - P2.x) / P0.x, (ndc.y * w - P0.w * vz - P2.y) / P0.z, vz, 1.0);
        float4 prev = float4(dot(M0, view), dot(M1, view), dot(M2, view), 1.0);
        float3 clip = float3(dot(Q0, prev), dot(Q1, prev), dot(Q3, prev));
        float2 camera = 0;  // behind last frame's camera: none
        if (clip.z > 0.0) {
            float2 d = ndc - clip.xy / clip.z;
            camera = float2(0.5 * d.x, -0.5 * d.y);  // URP's encoding: UV units, current minus previous, v down
        }
        // URP's own value is either its camera motion (within a few thousandths of a pixel of this one, or off by
        // thousands of pixels where its reconstruction breaks down) or an object's own motion from its MotionVectors
        // pass. Within 0.05 pixel of the camera motion it is the former; beyond 256 pixels it is broken; in between it
        // is an object moving (zoomed out, belt items move well under a pixel per frame). URP 12 stores its camera
        // motion in half floats: off by a fraction of a pixel per few hundred moved (Fix.z).
        float2 size = float2(width, height);
        float off = length((mv - camera) * size);
        bool missing = Fix.w > 0.0 && all(raw == 0.0);
        if (!keepObjects || covered || missing || off <= 0.05 + Fix.z * length(camera * size) || off >= 256.0) mv = camera;
    }
    OutMotion[id.xy] = mv;
    OutDepth[id.xy] = z;
}
