// instancemv.cpp: object motion vectors for instanced draws that come without a previous transform
// (InstanceMotionVectors). Graphics.RenderMeshInstanced takes per-instance structs whose layout says where
// objectToWorld and, optionally, prevObjectToWorld sit; with the previous matrix and RenderParams.motionVectorMode =
// Object, URP's motion-vector pass draws each instance's own motion. Games that draw everything this way with plain
// Matrix4x4 arrays (shapez 2: belt items, trains, building animations, rebuilt from the simulation every frame) give
// URP no previous matrix, so all of it carries camera motion only and ghosts under the upscaler. Every such draw ends
// in Graphics.Internal_RenderMeshInstanced(rparams, mesh, submesh, data, layout, count). Its matrices are swapped for
// {objectToWorld, prevObjectToWorld} pairs, the previous matrix being that of the instance of the same mesh, material
// and submesh last frame found by:
// - the nearest within kReach of where it should be now (its position plus the motion it was matched with last frame):
//   things move a fraction of their spacing per frame, so that is the same thing; a rotating part matches itself;
// - else the one at the same index within kIndexReach: the game rebuilds its lists in the same order every frame, which
//   catches a fast object (the main menu's trains) before it has a motion to predict from.
// - else, when the draw names its camera, the one where it is now less the camera's own movement since last frame,
//   within kCameraTolerance: backdrops placed at the camera's position plus an offset (shapez 2's background cylinders
//   and dark matter) travel with the camera, farther than kReach while zooming. Unmatched, they counted as standing
//   still in the world and showed the whole zoom as their motion.
// An instance known to have stood still last frame matches nothing farther than kStart (except with the camera): a belt
// piece placed next to others, with no previous self, took its neighbour's (one unit off) and kept that motion as its
// own, so static belts moved. Unmatched, it has no known motion, and matches itself the next frame.
// Among candidates the one also closest in rotation and scale wins, and on a tie the one at the same index: pieces of
// one mesh stacked at one spot (shapez 2's hub portal layers) otherwise swapped, and the difference between two layers
// showed as motion.
// Instances without a match keep their current matrix (no motion). Only materials whose shader has a MotionVectors pass
// are changed: URP draws object motion with that pass only.
#include "bridge.h"
#include <memory>
#include <unordered_map>
#include <vector>

namespace
{

constexpr float kReach = 1.5f;            // world units from its predicted position an instance may be and be matched
constexpr float kCell = 2.0f * kReach;    // hash cell: a 2x2x2 block of cells covers every point within kReach
constexpr float kIndexReach = 12.0f;      // world units the same-index instance may have moved
constexpr float kStart = 0.25f;           // world units something standing still may move in one frame
constexpr float kCameraTolerance = 0.05f; // world units off the camera's movement a camera-attached instance may be
constexpr int kMotionObject = 1;          // MotionVectorGenerationMode.Object

using RenderInstancedFn = void (*)(uint8_t* rparams, void* mesh, int submesh, uint8_t* data, int32_t* layout,
                                   uint32_t count, const MethodInfo* method);
struct
{
    RenderInstancedFn orig;
    size_t motionMode, material, camera; // RenderParams (value type)
    size_t cachedPtr;                    // UnityEngine.Object.m_CachedPtr
    Managed frameCount, findPass, getName;
    // Component.transform (the managed Transform), Transform.get_position_Injected(native, out position). Not
    // get_transform_Injected: Unity 6 returns a managed-object handle from it, not the native transform.
    Managed transformOf, positionOf;
    void* passName; // "MotionVectors", kept alive by a GC handle
    bool installed;
} g;

struct Mat
{
    float m[16]; // Matrix4x4 as stored: column by column, translation in 12-14
};
struct Vec
{
    float x, y, z;
};
struct Motion
{
    Vec v;      // motion since its match last frame
    bool known; // it was matched (else new last frame: its motion is unknown)
};

// Open-addressing table of cells over a set of points, each cell heading a chain through `next`.
struct Grid
{
    std::vector<uint64_t> cellKeys;
    std::vector<int32_t> cellHeads, next;
    bool built = false;
};

// One mesh / material / submesh: this frame's instances so far, last frame's with spatial hashes over where they should
// be now and where they were.
struct Track
{
    int frame = -1;
    std::vector<Mat> current, previous;
    std::vector<Motion> currentMotion, previousMotion; // per instance, as for current / previous
    Grid predicted, raw;
};

struct Key
{
    void *mesh, *material;
    int submesh;
    bool operator==(const Key& o) const { return mesh == o.mesh && material == o.material && submesh == o.submesh; }
};
struct KeyHash
{
    size_t operator()(const Key& k) const
    {
        return std::hash<void*>()(k.mesh) * 31 ^ std::hash<void*>()(k.material) * 7 ^ static_cast<size_t>(k.submesh);
    }
};

std::unordered_map<Key, Track, KeyHash> g_tracks;   // main thread
std::unordered_map<void*, bool> g_hasPass;          // main thread: material (native) -> has a MotionVectors pass
std::vector<std::unique_ptr<uint8_t[]>> g_arena[3]; // main thread: instance data handed to Unity, per frame
int g_frame = -1;
struct
{
    unsigned draws, instances, matched, byIndex, skippedMaterials;
    int sinceFrame;
    float largest; // largest motion matched, world units
} g_stats;

uint64_t CellKey(int x, int y, int z)
{
    auto u = [](int v) { return static_cast<uint64_t>(static_cast<uint32_t>(v) & 0x1FFFFF); };
    return u(x) | u(y) << 21 | u(z) << 42;
}
int CellOf(float v) { return static_cast<int>(floorf(v / kCell)); }

// Where last frame's instance `i` should be now.
Vec Predicted(const Track& t, size_t i)
{
    const float* m = t.previous[i].m;
    const Vec& v = t.previousMotion[i].v;
    return { m[12] + v.x, m[13] + v.y, m[14] + v.z };
}
float Distance2(Vec a, const float* m)
{
    float dx = a.x - m[12], dy = a.y - m[13], dz = a.z - m[14];
    return dx * dx + dy * dy + dz * dz;
}

// Whether last frame's instance `j`, `d2` away from where it should be, may be this one: anything known to have stood
// still moves at most kStart.
bool Plausible(const Track& t, size_t j, float d2)
{
    const Motion& m = t.previousMotion[j];
    bool still = m.known && m.v.x == 0.0f && m.v.y == 0.0f && m.v.z == 0.0f;
    return !still || d2 <= kStart * kStart;
}

Vec Raw(const Track& t, size_t i)
{
    const float* m = t.previous[i].m;
    return { m[12], m[13], m[14] };
}

size_t Slot(uint64_t key, size_t mask) { return static_cast<size_t>(key * 0x9E3779B97F4A7C15ull >> 20) & mask; }

template <typename Position> void Build(Grid& g, size_t n, Position position)
{
    size_t size = 16;
    while (size < n * 2)
        size <<= 1;
    g.cellKeys.assign(size, ~uint64_t { 0 });
    g.cellHeads.assign(size, -1);
    g.next.assign(n, -1);
    for (size_t i = 0; i < n; i++)
    {
        Vec p = position(i);
        uint64_t key = CellKey(CellOf(p.x), CellOf(p.y), CellOf(p.z));
        size_t slot = Slot(key, size - 1);
        while (g.cellKeys[slot] != ~uint64_t { 0 } && g.cellKeys[slot] != key)
            slot = (slot + 1) & (size - 1);
        g.cellKeys[slot] = key;
        g.next[i] = g.cellHeads[slot];
        g.cellHeads[slot] = static_cast<int32_t>(i);
    }
    g.built = true;
}

// How much last frame's instance `j` differs from `m` in rotation and scale: the squared difference of the 3x3 parts.
// Pieces stacked at one spot (shapez 2's hub portal: layers of one mesh) are told apart by it, not by position.
float ShapeDifference(const Track& t, size_t j, const float* m)
{
    const float* p = t.previous[j].m;
    float sum = 0.0f;
    for (int c = 0; c < 3; c++)
        for (int r = 0; r < 3; r++)
        {
            float d = p[c * 4 + r] - m[c * 4 + r];
            sum += d * d;
        }
    return sum;
}

// The point of `g` (positions by `position`) within `reach` (at most kReach) of `q` that `accept` takes, with the least
// position and shape difference to `m`; on a tie, `preferred` (the same index as `m`). -1 when none.
template <typename Position, typename Accept>
int Nearest(const Track& t, const Grid& g, Vec q, float reach, const float* m, size_t preferred, Position position,
            Accept accept)
{
    size_t mask = g.cellKeys.size() - 1;
    float bestCost = 0.0f;
    int found = -1;
    float qa[3] = { q.x, q.y, q.z };
    int c[3], d[3];
    for (int a = 0; a < 3; a++)
    {
        float v = qa[a] / kCell;
        c[a] = static_cast<int>(floorf(v));
        d[a] = v - static_cast<float>(c[a]) < 0.5f ? -1 : 1; // the neighbouring cell on the near side
    }
    for (int i = 0; i < 8; i++)
    {
        uint64_t key = CellKey(c[0] + (i & 1 ? d[0] : 0), c[1] + (i & 2 ? d[1] : 0), c[2] + (i & 4 ? d[2] : 0));
        size_t slot = Slot(key, mask);
        while (g.cellKeys[slot] != ~uint64_t { 0 } && g.cellKeys[slot] != key)
            slot = (slot + 1) & mask;
        for (int j = g.cellKeys[slot] == key ? g.cellHeads[slot] : -1; j >= 0; j = g.next[j])
        {
            Vec p = position(static_cast<size_t>(j));
            float dx = p.x - q.x, dy = p.y - q.y, dz = p.z - q.z, d2 = dx * dx + dy * dy + dz * dz;
            if (d2 >= reach * reach || !accept(static_cast<size_t>(j), d2))
                continue;
            float cost = d2 + ShapeDifference(t, static_cast<size_t>(j), m);
            bool tie = found >= 0 && cost <= bestCost * 1.001f + 1e-6f;
            if (found < 0 || cost < bestCost || (tie && static_cast<size_t>(j) == preferred))
                bestCost = cost, found = j;
        }
    }
    return found;
}

// Last frame's instance this one is, by prediction or by the camera's movement (`shift`, when `camera`), or -1.
int Match(Track& t, const float* m, size_t index, bool camera, Vec shift)
{
    if (t.previous.empty())
        return -1;
    auto predicted = [&](size_t i) { return Predicted(t, i); };
    auto raw = [&](size_t i) { return Raw(t, i); };
    if (!t.predicted.built)
        Build(t.predicted, t.previous.size(), predicted);
    Vec here { m[12], m[13], m[14] };
    int j = Nearest(t, t.predicted, here, kReach, m, index, predicted,
                    [&](size_t i, float d2) { return Plausible(t, i, d2); });
    if (j >= 0 || !camera)
        return j;
    if (!t.raw.built)
        Build(t.raw, t.previous.size(), raw);
    return Nearest(t, t.raw, Vec { here.x - shift.x, here.y - shift.y, here.z - shift.z }, kCameraTolerance, m, index,
                   raw, [](size_t, float) { return true; });
}

// A draw's camera's movement since last frame (main thread, once per camera and frame); false when unknown.
struct CameraState
{
    int frame = -1;
    Vec position {}, previous {};
    bool hasPrevious = false;
};
std::unordered_map<void*, CameraState> g_cameras;

void* NativeOf(void* object);

bool CameraShift(void* camera, int frame, Vec& shift)
{
    void* native = NativeOf(camera);
    if (!native || !g.transformOf.found() || !g.positionOf.found())
        return false;
    CameraState& c = g_cameras[native];
    if (c.frame != frame)
    {
        void* transform = NativeOf(CallManaged<void*>(g.transformOf, camera));
        if (!transform)
            return false;
        Vec now {};
        CallManaged<void>(g.positionOf, transform, &now);
        c.hasPrevious = c.frame == frame - 1;
        c.previous = c.position, c.position = now, c.frame = frame;
    }
    if (!c.hasPrevious)
        return false;
    shift = { c.position.x - c.previous.x, c.position.y - c.previous.y, c.position.z - c.previous.z };
    return true;
}

void* NativeOf(void* object)
{
    return object ? *reinterpret_cast<void**>(static_cast<uint8_t*>(object) + g.cachedPtr) : nullptr;
}

// A managed string (Mono / IL2CPP: length at 0x10, UTF-16 from 0x14) as ASCII, for the log.
void StringAscii(void* s, char* out, size_t size)
{
    out[0] = 0;
    if (!s || size < 2)
        return;
    int n = *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(s) + 0x10);
    auto* chars = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(s) + 0x14);
    size_t i = 0;
    for (; i < static_cast<size_t>(n) && i + 1 < size; i++)
        out[i] = chars[i] < 128 ? static_cast<char>(chars[i]) : '?';
    out[i] = 0;
}

bool HasMotionPass(void* material)
{
    void* native = NativeOf(material);
    auto it = g_hasPass.find(native);
    if (it != g_hasPass.end())
        return it->second;
    bool has = CallManaged<int>(g.findPass, material, g.passName) >= 0;
    g_hasPass[native] = has;
    static int logged;
    if (logged < 24 && ++logged)
    {
        char name[96];
        StringAscii(g.getName.found() ? CallManaged<void*>(g.getName, material) : nullptr, name, sizeof name);
        Log("instance motion vectors: material \"%s\" %s", name,
            has ? "has a MotionVectors pass" : "has no MotionVectors pass, left as is");
    }
    return has;
}

void NewFrame(int frame)
{
    if (!g_stats.sinceFrame)
        g_stats.sinceFrame = frame;
    if (g_stats.draws && frame - g_stats.sinceFrame >= 600)
    {
        Log("instance motion vectors: %u draws, %u instances, %u matched to last frame (%.0f%%, %u by index, largest "
            "motion %.2f units) over %d frames; %u draws with materials lacking a MotionVectors pass",
            g_stats.draws, g_stats.instances, g_stats.matched,
            g_stats.instances ? 100.0 * g_stats.matched / g_stats.instances : 0.0, g_stats.byIndex, g_stats.largest,
            frame - g_stats.sinceFrame, g_stats.skippedMaterials);
        g_stats = { 0, 0, 0, 0, 0, frame, 0.0f };
        // Meshes and materials not drawn for a while (unloaded, or gone from view) drop their tracks.
        for (auto it = g_tracks.begin(); it != g_tracks.end();)
            it = frame - it->second.frame > 300 ? g_tracks.erase(it) : std::next(it);
    }
    g_frame = frame;
    g_arena[frame % 3].clear(); // handed to Unity two frames ago at the latest
}

void HookedRenderInstanced(uint8_t* rparams, void* mesh, int submesh, uint8_t* data, int32_t* layout, uint32_t count,
                           const MethodInfo* method)
{
    // A plain Matrix4x4 array (size 64, objectToWorld at 0, no previous matrix), and the option on.
    if (!g_opt.instanceMotionVectors || g_disabled || !rparams || !mesh || !data || !layout || count == 0 ||
        layout[0] != 64 || layout[1] != 0 || layout[2] != -1)
        return g.orig(rparams, mesh, submesh, data, layout, count, method);
    void* material = *reinterpret_cast<void**>(rparams + g.material);
    if (!material || !HasMotionPass(material))
    {
        g_stats.skippedMaterials++;
        return g.orig(rparams, mesh, submesh, data, layout, count, method);
    }
    int frame = CallManaged<int>(g.frameCount);
    if (frame != g_frame)
        NewFrame(frame);
    Track& t = g_tracks[{ NativeOf(mesh), NativeOf(material), submesh }];
    if (t.frame != frame)
    {
        if (t.frame == frame - 1)
            std::swap(t.previous, t.current), std::swap(t.previousMotion, t.currentMotion);
        else
            t.previous.clear(), t.previousMotion.clear(); // not drawn last frame: nothing to match
        t.current.clear(), t.currentMotion.clear();
        t.predicted.built = t.raw.built = false;
        t.frame = frame;
    }
    auto pairs = std::make_unique<uint8_t[]>(static_cast<size_t>(count) * 128);
    auto* in = reinterpret_cast<const Mat*>(data);
    auto* out = reinterpret_cast<Mat*>(pairs.get());
    size_t first = t.current.size(); // this draw's place among the track's instances this frame
    Vec shift {};
    void* camera = *reinterpret_cast<void**>(rparams + g.camera);
    bool cameraKnown = camera && CameraShift(camera, frame, shift);
    for (uint32_t i = 0; i < count; i++)
    {
        const float* m = in[i].m;
        size_t index = first + i;
        int j = Match(t, m, index, cameraKnown, shift);
        float indexD2 = index < t.previous.size() ? Distance2(Predicted(t, index), m) : 0.0f;
        if (j < 0 && index < t.previous.size() && indexD2 < kIndexReach * kIndexReach && Plausible(t, index, indexD2))
            j = static_cast<int>(index), g_stats.byIndex++;
        out[i * 2] = in[i];
        out[i * 2 + 1] = j >= 0 ? t.previous[j] : in[i];
        const float* p = t.previous.empty() || j < 0 ? m : t.previous[j].m;
        Vec motion { m[12] - p[12], m[13] - p[13], m[14] - p[14] };
        t.currentMotion.push_back({ motion, j >= 0 });
        g_stats.largest =
            (std::max)(g_stats.largest, sqrtf(motion.x * motion.x + motion.y * motion.y + motion.z * motion.z));
        g_stats.matched += j >= 0;
    }
    t.current.insert(t.current.end(), in, in + count);
    g_stats.draws++, g_stats.instances += count;
    int32_t pairLayout[4] = { 128, 0, 64, -1 }; // a plain matrix array has no rendering layer mask either
    *reinterpret_cast<int32_t*>(rparams + g.motionMode) = kMotionObject;
    uint8_t* handed = pairs.get();
    g_arena[frame % 3].push_back(std::move(pairs));
    static bool logged;
    if (!logged && (logged = true))
        Log("instance motion vectors: instanced draws get the previous frame's matrices (first: %u instances)", count);
    g.orig(rparams, mesh, submesh, handed, pairLayout, count, method);
}

} // namespace

// Main thread / install thread: Graphics.Internal_RenderMeshInstanced hooked when the pieces resolve.
void InstallInstanceMotion()
{
    void* graphics = FindClass("UnityEngine", "Graphics");
    const MethodInfo* internal =
        graphics ? il2cpp.methodFromName(graphics, "Internal_RenderMeshInstanced", 6) : nullptr;
    bool ok = internal && !IsStub(internal) && il2cpp.stringNew && il2cpp.gchandleNew;
    void* rparams = FindClass("UnityEngine", "RenderParams");
    g.motionMode = FieldOffset(rparams, "<motionVectorMode>k__BackingField", true, ok);
    g.material = FieldOffset(rparams, "<material>k__BackingField", true, ok);
    g.camera = FieldOffset(rparams, "<camera>k__BackingField", true, ok);
    g.cachedPtr = FieldOffset(FindClass("UnityEngine", "Object"), "m_CachedPtr", false, ok);
    g.frameCount = FindManaged("UnityEngine", "Time", "get_frameCount", 0, "UnityEngine.Time::get_frameCount");
    g.findPass = FindManaged("UnityEngine", "Material", "FindPass", 1, nullptr);
    g.getName = FindManaged("UnityEngine", "Object", "get_name", 0, nullptr);
    g.transformOf = FindManaged("UnityEngine", "Component", "get_transform", 0, nullptr);
    g.positionOf = FindManaged("UnityEngine", "Transform", "get_position_Injected", 2,
                               "UnityEngine.Transform::get_position_Injected");
    ok = ok && g.frameCount.found() && g.findPass.found();
    if (ok)
    {
        g.passName = il2cpp.stringNew("MotionVectors");
        ok = g.passName && il2cpp.gchandleNew(g.passName, false);
    }
    g.installed = ok && Hook(internal, reinterpret_cast<void*>(&HookedRenderInstanced), &g.orig);
    Log("instance motion vectors: %s%s", g.installed ? "available (InstanceMotionVectors)" : "unavailable",
        g.installed && !(g.transformOf.found() && g.positionOf.found())
            ? ", camera position unreadable: camera-attached backdrops not matched"
            : "");
}

bool InstanceMotionAvailable() { return g.installed; }
