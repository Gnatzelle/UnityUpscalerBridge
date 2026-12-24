// unity.h: managed-side helpers shared by ppv2.cpp, ppv1.cpp, builtin_taa.cpp and urp10.cpp (unity.cpp): global
// textures, textures of ours (RenderTextures and command-buffer blits), camera matrices.
#pragma once
#include "bridge.h"

// Global textures: Shader.PropertyToID / GetGlobalTexture(int), RenderTexture.GetNativeDepthBufferPtr
struct GlobalTextureApi
{
    Managed propertyToId;             // Shader.PropertyToID(string)
    Managed getGlobal;                // Shader.GetGlobalTexture(int), or its native binding when IL2CPP stripped it
    const MethodInfo* depthBufferPtr; // RenderTexture.GetNativeDepthBufferPtr()
    int mvId, depthId;
    bool mvNamed, depthNamed; // configured names differing from Unity's
};
extern GlobalTextureApi g_gt;
void EnsureGlobalIds(); // main thread, once: the configured motion-vector / depth names as ids
bool HasGlobalTexture();
void* GlobalTexture(int id);
void* GlobalDepthNative(int id);

// Textures of ours: RenderTextures filled by blits in the engine's command buffer
struct RtApi
{
    void *rtClass, *cbClass;
    const MethodInfo *rtCtor, *rtRandomWrite, *rtCreate, *destroy, *blitIds, *blitTexture, *blitTextureScaled, *copyIds,
        *rtiFromType, *rtiFromTexture;
    const MethodInfo* setHideFlags; // Object.hideFlags: optional, keeps our textures through UnloadUnusedAssets
    void *blitIcall, *copyIcall; // engine bindings behind Blit(RTI, RTI) / CopyTexture(RTI, RTI), IL2CPP stripped them
    void *blitTextureIcall, *randomWriteIcall; // ... behind Blit(Texture, RTI), RenderTexture.enableRandomWrite
    // RenderTargetIdentifier's fields and an object's instance id: the constructors' work, when IL2CPP stripped them
    size_t rtiType, rtiNameId, rtiInstance, rtiBuffer, rtiMip, rtiFace, rtiSlice;
    Managed getInstanceId; // Object.GetInstanceID, else read as it does:
    size_t cachedPtr;      // Object.m_CachedPtr (the native object)
    int instanceIdAt;      // + GetOffsetOfInstanceIDInCPlusPlusObject()
    bool rtiByFields;
    const MethodInfo *cbCtor, *cbClear;                 // CommandBuffer() / Clear
    const MethodInfo *getWidth, *getHeight, *getFormat; // RenderTexture getters, all three or none (TextureInput)
    int32_t rtiSize;
    bool ok;
};
extern RtApi g_rt;
constexpr int kCameraTarget = 2, kDepth = 3, kMotionVectors = 15; // BuiltinRenderTextureType
constexpr int kArgbHalf = 2, kDefaultHdr = 9, kArgbFloat = 11, kRgHalf = 13, kRFloat = 14,
              kRgb111110Float = 22; // RenderTextureFormat
// A RenderTargetIdentifier (by value: callers pass a pointer to this copy) from a built-in target or a texture.
struct Rti
{
    uint8_t bytes[64];
};
const MethodInfo* MethodWithParams(void* klass, const char* name, std::initializer_list<void*> params);
bool ResolveRtApi();
Rti RtiOf(int builtin, void* texture);
void Blit(void* cmd, Rti from, Rti to);
void Copy(void* cmd, Rti from, Rti to);
void BlitTexture(void* cmd, void* texture, Rti to);
void BlitTextureFlipped(void* cmd, void* texture, Rti to);
bool Alive(void* object);
void* NewTexture(uint32_t w, uint32_t h, int format, bool randomWrite, uintptr_t& handle);
void FreeTexture(void*& rt, uintptr_t& handle);
bool EnsureCommandBuffer(void*& cmd, uintptr_t& handle);
void ClearCommandBuffer(void* cmd);
void* TextureInput(void* texture, uint32_t& w, uint32_t& h, bool& hdr, bool depthGlobal = false);
int Renderer(); // main thread: UnityGfxRenderer, cached

// Camera matrices: PPv1 / PPv2 CameraMotionVectors, URP 10-13 Force TAA, built-in TAA
struct CameraMatrices
{
    const MethodInfo *getProj, *getNonJittered, *getView; // Camera.projectionMatrix / nonJittered / worldToCameraMatrix
    Mat4 proj, projJittered, view, prevProj, prevView;
    void *captured, *prevCamera; // the camera this frame's matrices are for (until its frame is filled), last frame's
};
extern CameraMatrices g_ppMv;
float Halton(unsigned i, unsigned base);
void GetMatrix(const MethodInfo* getter, void* camera, float m[16]);
void ToMat(const float m[16], Mat4 out, bool gpu);
void PpCaptureMatrices(void* camera);
void PpFillRebuild(Frame& f, void* camera, const char* label, bool always = false);
void ResolvePpMatrices();

// Object motion drawn by the bridge (unity.cpp), for ObjectMotion where the pipeline draws none: URP 10-11 (urp10.cpp)
// and built-in TAA without Unity's motion vectors (builtin_taa.cpp, Outer Wilds). The camera's matrices as Unity has
// them (column by column): world -> camera; the projection the frame was rendered with (jittered); without jitter.
// `body` (optional): the ground body the camera motion is rebuilt relative to (GroundBodyMotion), with its matrix;
// motion is then measured in its frame, as the rebuild's.
struct MoverCamera
{
    float view[16], proj[16], nonJittered[16];
    void* body;
    float bodyToWorld[16];
    bool allSkinned; // skinned meshes are never taken for effect volumes, whatever their shadows and bounds say (Kuro's URP)
};
// Install thread, attached; once. `spritesOnly` (URP 12-13): BoxMovers takes sprites alone, MoversAvailable stays false
void InstallMovers(bool spritesOnly = false);
bool SpriteMoversAvailable(); // installed with spritesOnly, and what it needs is there
void MoversWithSprites(); // after it: BoxMovers takes SpriteRenderers too (REPLACED's characters)
bool MoversAvailable();  // what drawing needs is there
// Main thread, recorded into `cmd` before the rebuild: the meshes that moved since last frame drawn into `target` (a
// motion texture of ours, the camera's size), depth-tested against `depth` (the camera's depth texture). False:
// nothing recorded. The rebuild then keeps them (keepObjects, nothing taken off).
bool DrawMovers(void* cmd, void* camera, void* target, Rti depth, const MoverCamera& c);
bool MoversCanDraw(); // main thread: the build has Unity's motion shader (Outer Wilds has not: boxes instead)
// Main thread, without the shader (built-in TAA): the moved meshes as boxes for the rebuild's box pass (D3D11), from
// the camera's view and last frame's as the rebuild has them (in the body's frame with one). Null: none.
const BoxMotion* BoxMovers(void* camera, const MoverCamera& c, const Mat4 view, const Mat4 prevView);
// Main thread, after BoxMovers, recorded into `cmd`: its movers' numbers (row index + 1) drawn into `target`'s alpha
// (ARGB half, the camera's size) where they pass the depth test, so the box pass gives each its own pixels. False: none
// drawn.
bool DrawMoverIds(void* cmd, void* target, Rti depth, const MoverCamera& c);
