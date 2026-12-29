#include "weapon_fx.h"

#include <Windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>   // pD3DCompile, flags and D3D_COMPILE_STANDARD_FILE_INCLUDE; the DLL is loaded at run time
#include <d3d11shader.h>   // ID3D11ShaderReflection, to see whether a shader reads the scene copy
#include <wincodec.h>      // WIC, for mask textures (windowscodecs.lib)
#include <psapi.h>         // PROCESS_MEMORY_COUNTERS_EX; K32GetProcessMemoryInfo is in kernel32, no psapi.lib
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace WeaponFx {
namespace {

// A shader source past this is not a shader, it is the wrong file.
constexpr DWORD kMaxSourceBytes = 1u << 20;
// How often the watcher looks at the file's write time.
constexpr DWORD kWatchMs = 250;
// A replaced shader may still be in a draw the render thread is building:
// it loaded the pointer, we swap, it calls PSSetShader. Held this long before
// the last Release - far above one frame, and no fence is needed for it.
constexpr ULONGLONG kRetireMs = 2000;
constexpr int kGraveSlots = 32;
// Memory guard: the effect turns itself off when the game's private commit
// grows this far past what it was when the shader was loaded. The 2026-10-15
// leak added ~28 GB in about two minutes before Windows fell over; a map load
// adds well under this, so a false trip costs only "effect off" and a log line.
constexpr ULONGLONG kMaxGrowthBytes = 4ull << 30;
// Mask textures larger than this are refused rather than uploaded.
constexpr UINT kMaxTexSide = 8192;

// d3dcompiler_47's ID3D11ShaderReflection. Spelled out here because the header
// declares it with DEFINE_GUID, which would otherwise need dxguid.lib.
constexpr GUID kIidShaderReflection = { 0x8d536ca1, 0x0cca, 0x4956, { 0xa8, 0x37, 0x78, 0x69, 0x63, 0x75, 0x55, 0x84 } };
using D3DReflectFn = HRESULT(WINAPI*)(const void*, SIZE_T, REFIID, void**);

// Mirrors the cbuffer in shaders/weaponfx.hlsli; the static_assert
// below and the HLSL packing rules (float4 rows) keep them in step.
struct FxConstants {
    float time[4];     // seconds since Load, delta to the previous draw, draw counter, target
    float screen[4];   // viewport width, height, 1/width, 1/height
    float param[kParams][4];
    float frames[4];   // frame count (0: none), fps, 0, 0 - g_fxFrameInfo
};
static_assert(sizeof(FxConstants) % 16 == 0, "constant buffers are float4 rows");

ID3D11Device* g_Dev = nullptr;
LogFn g_Log = nullptr;
pD3DCompile g_Compile = nullptr;
D3DReflectFn g_Reflect = nullptr;
ID3D11Buffer* g_Cb = nullptr;

// One per target (weapon_fx.h Target): the shader file, its compiled PS, its
// textures and parameters. Everything else here - the copies, the viewmodel
// depth, the run tracking - is shared: both targets are drawn in the same
// viewmodel runs. Constant-initialised, so a manual map needs no CRT init.
constexpr size_t kPathCap = 1024;   // UTF-8
struct Program {
    std::atomic<ID3D11PixelShader*> ps{nullptr};
    // Whether the shader samples g_fxScene / g_fxDepth; each copy costs a
    // full-screen blit, so effects that do not look through do not pay.
    std::atomic<bool> usesScene{false};
    std::atomic<bool> usesDepth{false};
    std::atomic<bool> isBuiltin{false};
    // Mask textures, published for the render thread. Replaced ones are retired.
    std::atomic<ID3D11ShaderResourceView*> tex[kTextures] = {};
    std::atomic<float> param[kParams][4] = {};
    // SetFrames. The count rides with the view's publication: read after it.
    std::atomic<ID3D11ShaderResourceView*> frames{nullptr};
    std::atomic<uint32_t> frameCount{0};
    std::atomic<float> frameFps{0.0f};
    char path[kPathCap] = {};        // under g_CompileLock
    FILETIME pathTime = {};
    LARGE_INTEGER t0 = {};
    std::atomic<uint32_t> draws{0}, compiles{0}, failures{0};
};
Program g_Prog[kTargets];
const char* const kTargetName[kTargets] = { "weapon", "gloves", "hands", "sleeves", "attachments", "charm" };

bool ValidTarget(int t) { return t >= 0 && t < kTargets; }
// The shared machinery runs while any target has a shader; a copy is made
// when any of them reads it.
bool AnyActive() {
    for (const Program& p : g_Prog)
        if (p.ps.load(std::memory_order_relaxed)) return true;
    return false;
}
bool AnyScene() {
    for (const Program& p : g_Prog)
        if (p.ps.load(std::memory_order_relaxed) && p.usesScene.load(std::memory_order_relaxed)) return true;
    return false;
}
bool AnyDepth() {
    for (const Program& p : g_Prog)
        if (p.ps.load(std::memory_order_relaxed) && p.usesDepth.load(std::memory_order_relaxed)) return true;
    return false;
}
// out = src + dst * (1 - src.a): premultiplied over, so a shader's alpha is how
// much of what is under the weapon's pixel it covers.
ID3D11BlendState* g_Blend = nullptr;
// Multiplicative blend (out = src * dst) for built-in Default tint overlay.
ID3D11BlendState* g_MulBlend = nullptr;

// The scene behind the weapon and its depth, copied together. Render thread only.
//
// When: before the viewmodel pass, so the copy holds the world and none of the
// viewmodel - neither the hands nor the weapon's own first meshes. Copied at
// the weapon's first draw instead, the glass refracted the world but also
// whatever of the viewmodel was drawn before it (fingers, the blade's first
// meshes), and the knife never fully disappeared. On the main target the
// frame goes: depth prepass, enemies (the marker is on them too), world, then
// the viewmodel - one run of ~34 draws under one VS b1 (per-view constants).
// b1 is a different buffer every frame (a pool), so the run is found by its
// ordinal among b1 changes: the run with the most weapon draws last frame is
// copied at its first draw this frame. A wrong guess (the frame's structure
// changed) falls back to copying at the weapon draw, as before, for a frame.
//
// Where to: a few copies kept per kind, matched by the source's shape. The
// weapon is drawn into more than one target a frame (the main 2560x1440 one
// and a half-size 1280x720 effects pass), and with one texture per kind each
// switch recreated it - twice a frame. The replaced one went to the retire
// list, which filled in a fraction of a second and then leaked every one:
// 2026-10-15 cs2.exe reached 35.9 GB of commit in about two minutes, Windows
// ran out of virtual memory, DWM and every other app fell over and the PC
// rebooted. Slots are owned by the render thread alone, so a replaced slot is
// released on the spot: D3D11 holds its own reference to anything still bound,
// and the copies are never published to another thread.
struct CopySlot {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT w = 0, h = 0;
    DXGI_FORMAT src = DXGI_FORMAT_UNKNOWN, view = DXGI_FORMAT_UNKNOWN;
    uint32_t used = 0;             // g_Frame when last copied into
};
constexpr int kCopySlots = 3;      // targets the weapon is seen on per frame: main, half-size, one spare
// Two sets, one per frame parity: this frame's copies go into one, so the
// other still holds last frame's - the fallback a broken frame falls back to
// (g_PrevSceneSrv, t38). One extra screen-size texture.
CopySlot g_SceneSlots[2][kCopySlots];
int g_SceneParity = 0;             // the set this frame copies into; flipped in RollFrame
CopySlot g_DepthSlots[kCopySlots];
// The bisect's own (DebugDepthAt): in the shared slots the run-start copy
// of the same shape overwrote it before the weapon was drawn, and every index
// read as the run start.
CopySlot g_DbgDepthSlots[kCopySlots];
CopySlot g_DbgSceneSlots[kCopySlots];
#ifndef WFX_PUBLIC
// Skin colour, for the skin logger script only (WfxSkinCapture / WfxGetSkinTone; not in the
// public build, never fed to a shader). Off until the script asks for it: then every engine
// draw in the viewmodel run is looked at: the colour map
// it binds (an sRGB 2D map, the largest one bound; t14 on the weapon shader of build 2026-11-25)
// is remembered for its mesh (vertex buffer and draw arguments: the buffers are shared between
// meshes). Our overlay draw of a mesh comes right after the engine's own draw of it, and tells
// whose mesh it is (the weapon's, the gloves'). A target's set is every largest colour map drawn
// for it since its model came, in a fixed order (not the order the draws happened in). For each
// map the GPU makes a hue histogram once (every texel of a fixed mip about 64 wide, never a mip
// the game has not streamed in yet), read back a few frames later without a stall; the CPU adds
// the set's histograms up and takes the fullest hue. A histogram is made again only when the map
// itself changes (size, mips, the streamed-in mip) and once as a check, so the same skin gives the
// same colour wherever the player looks. Histograms are kept per colour map, so a weapon seen
// before has its colour from the first frame.
constexpr int kSkinMeshes = 48;
constexpr int kSkinSet = 8;                // colour maps a target's colour is worked out from
constexpr uint32_t kSkinGather = 2;
constexpr uint32_t kSkinRepick = 30;       // frames between looks for maps drawn since the lock
constexpr uint32_t kToneReadDelay = 2;     // frames before the readback is tried
constexpr uint32_t kToneRecheck = 150;     // a map's histogram is made once more this long after
uint64_t g_CurMesh = 0;                    // DrawInner: the mesh of the draw in flight

// 0 for a draw without arguments (Draw, DrawIndexed, indirect): its key would be the vertex buffer
// alone, and the buffers are pools shared with the world - such a key matched world draws, and the
// colour followed whatever the camera looked at (2026-11-26).
uint64_t MeshKey(const void* vb, const DrawIndexedArgs* a) {
    if (!vb || !a) return 0;
    uint64_t k = (uint64_t)(uintptr_t)vb;
    k ^= (uint64_t)a->indexCount * 0x9E3779B97F4A7C15ull ^ ((uint64_t)a->startIndex << 21) ^ ((uint64_t)(uint32_t)a->baseVertex << 42);
    return k;
}

// tick: when last noted (the least recent slot goes first); seen: the game frame of that;
// target: whose mesh our draws said it is (-1 not yet); area: the map's size.
// prevSeen: the frame it was drawn in before `seen` (a map drawn in one frame only is not trusted yet).
struct SkinMap { uint64_t mesh; ID3D11ShaderResourceView* srv; uint32_t tick, seen, prevSeen; int target; UINT area; int slot; };
SkinMap g_SkinMap[kSkinMeshes] = {};
struct SkinLock {
    ID3D11ShaderResourceView* srv[kSkinSet] = {};   // sorted, referenced
    int n = 0;
    bool locked = false;
    unsigned serial = ~0u;   // the model the set belongs to
    uint32_t since = 0;      // the frame that model came
    uint32_t lastPick = 0;   // the frame the set was last looked for
    uint32_t lastFrame = ~0u;// the frame the work below was last done (once a frame, not per draw)
    float tone[4] = {};      // the colour, w 1 when known
    int peak = -1;           // the hue bin the colour came from (kToneBins: none)
};
SkinLock g_SkinLock[kTargets];
std::atomic<unsigned> g_ModelSerial[kTargets] = {};   // SetModelSerial, from the host
std::atomic<bool> g_SkinCapture{false};                // SkinCapture: the logger script is running
// What SkinTone worked out, for SkinToneOf on the script's thread.
struct SkinShown { float rgb[3]; bool known; unsigned serial; int maps; };
SkinShown g_SkinShown[kTargets] = {};
SRWLOCK g_SkinShownLock = SRWLOCK_INIT;

// Hue histograms by colour map (referenced, so the key stays that map). 36 hue bins of 10 degrees
// and one neutral bin (white, grey); each bin holds the sum of colour * weight and the weight.
constexpr int kToneBins = 37;
constexpr int kNeutralBin = 36;
constexpr int kMapTones = 32;
// What a map's histogram was made from: when any of it changes, the histogram is made again.
struct MapSig { UINT w, h, mips, most, srvMips; float minLod; };
struct MapTone {
    ID3D11ShaderResourceView* key;
    MapSig sig;
    float hist[kToneBins][4];
    float area;               // the map's size, in 1024x1024s (a bigger map counts for more)
    bool ready;               // hist holds a histogram (maybe of an older sig while stale)
    bool stale;               // the sig changed: made again when there is room
    bool pending;             // the GPU pass ran, the readback is due
    uint32_t pendingFrame, doneFrame;
    int passes;               // histograms read back for this sig
    UINT mip;                 // the mip the histogram was made of (relative to the view)
    uint32_t tick;
    ID3D11Texture2D* staging;
};
MapTone g_MapTone[kMapTones] = {};
uint32_t g_MapToneTick = 0;   // MapTone::tick: when a map was last used (the least recent goes first)

bool IsColourMapFormat(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_BC7_UNORM_SRGB || f == DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC3_UNORM_SRGB ||
           f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

SkinMap* SkinSlotFor(uint64_t mesh, bool make) {
    for (SkinMap& m : g_SkinMap)
        if (m.srv && m.mesh == mesh) return &m;
    if (!make) return nullptr;
    SkinMap* slot = &g_SkinMap[0];
    for (SkinMap& m : g_SkinMap) {
        if (!m.srv) { slot = &m; break; }
        if (m.tick < slot->tick) slot = &m;
    }
    if (slot->srv) slot->srv->Release();
    *slot = SkinMap{};
    slot->target = -1;   // another mesh in this slot
    return slot;
}

// An engine draw in the viewmodel run: remember its colour map for its mesh.
void NoteSkinMap(ID3D11DeviceContext* c, uint64_t mesh, uint32_t frame, int target) {
    if (!mesh) return;
    // Where each shader keeps its material's maps (build 2026-11-25): the weapon shader in t0..t15
    // (its colour map is t14), the character shader (gloves, hands, sleeves) in t16..t47 (t18).
    // Only that range is looked at: the slots outside it hold the frame's own textures (lighting,
    // the sky...), which change with where the camera looks and must never give the colour.
    constexpr UINT kScan = 48;
    const bool weaponShader = target == kWeapon || target == kCharm;
    const int from = weaponShader ? 0 : 16;
    const int to = weaponShader ? 16 : (int)kScan;
    ID3D11ShaderResourceView* sv[kScan] = {};
    c->PSGetShaderResources(0, kScan, sv);
    // The FIRST colour map in the range, not the largest: a material declares its colour map first
    // (t14 weapon, t18 gloves, t19 hands), and a larger sRGB map further on (seen in t31 of the
    // hands, 1024x1024, made anew as the player walked about) is not the skin (2026-11-26).
    ID3D11ShaderResourceView* best = nullptr;
    UINT bestArea = 0;
    int bestSlot = -1;
    uint64_t srgbSlots = 0;   // every slot holding a colour map, for the log
    for (int i = from; i < to; ++i) {
        ID3D11ShaderResourceView* v = sv[i];
        if (!v) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
        v->GetDesc(&vd);
        if (vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) continue;
        ID3D11Resource* r = nullptr;
        v->GetResource(&r);
        ID3D11Texture2D* t2 = nullptr;
        D3D11_TEXTURE2D_DESC td = {};
        if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t2)) && t2) {
            t2->GetDesc(&td);
            t2->Release();
        }
        if (r) r->Release();
        if (!IsColourMapFormat(vd.Format)) continue;
        // A texture the game renders into is never the skin's: the SSG's scope lens binds the scope
        // picture (960x540, one mip) as its colour map, and it outweighed the real one (2026-11-26).
        if (td.BindFlags & D3D11_BIND_RENDER_TARGET) continue;
        srgbSlots |= 1ull << i;
        if (!best) { bestArea = td.Width * td.Height; best = v; bestSlot = i; }
    }
    static uint64_t s_loggedSlots[kTargets] = {};
    if (g_Log && ValidTarget(target) && srgbSlots != s_loggedSlots[target]) {
        s_loggedSlots[target] = srgbSlots;
        char line[160];
        _snprintf_s(line, sizeof(line), _TRUNCATE, "WeaponFX: colour maps of target %d in slots 0x%016llx, taken t%d (%u texels)",
                    target, (unsigned long long)srgbSlots, bestSlot, bestArea);
        g_Log(line);
    }
    if (best) {
        static uint32_t s_tick = 0;
        SkinMap* slot = SkinSlotFor(mesh, true);
        if (slot->srv != best) {
            best->AddRef();
            if (slot->srv) slot->srv->Release();
            slot->srv = best;
        }
        slot->mesh = mesh;
        slot->tick = ++s_tick;
        if (slot->seen != frame) {
            slot->prevSeen = slot->seen;
            slot->seen = frame;
        }
        slot->area = bestArea;
        slot->target = target;
        slot->slot = bestSlot;
    }
    for (ID3D11ShaderResourceView* v : sv)
        if (v) v->Release();
}

// Meshes our overlay draws were made of, with their target: the engine's own draw of one of them
// (in any later frame) is where that target's colour map is taken from.
constexpr int kOverlayMeshes = 64;
struct OverlayMesh { uint64_t mesh; int target; };
OverlayMesh g_OverlayMesh[kOverlayMeshes] = {};
int g_OverlayMeshNext = 0;

int OverlayTargetOf(uint64_t mesh) {
    for (const OverlayMesh& o : g_OverlayMesh)
        if (o.mesh == mesh) return o.target;
    return -1;
}

// Our draw of a mesh: it is `target`'s.
void LinkSkinMap(uint64_t mesh, int target) {
    if (!mesh) return;
    bool known = false;
    for (OverlayMesh& o : g_OverlayMesh)
        if (o.mesh == mesh) { o.target = target; known = true; break; }
    if (!known) {
        g_OverlayMesh[g_OverlayMeshNext] = { mesh, target };
        g_OverlayMeshNext = (g_OverlayMeshNext + 1) % kOverlayMeshes;
    }
    if (SkinMap* m = SkinSlotFor(mesh, false)) m->target = target;
}

void UnlockSkin(SkinLock& l) {
    for (ID3D11ShaderResourceView*& v : l.srv)
        if (v) { v->Release(); v = nullptr; }
    l.n = 0;
    l.locked = false;
    l.lastFrame = ~0u;
    l.peak = -1;
    l.tone[0] = l.tone[1] = l.tone[2] = l.tone[3] = 0.0f;
}

MapTone* MapToneFor(ID3D11ShaderResourceView* key, bool make) {
    if (!key) return nullptr;
    for (MapTone& m : g_MapTone)
        if (m.key == key) return &m;
    if (!make) return nullptr;
    MapTone* slot = &g_MapTone[0];
    for (MapTone& m : g_MapTone) {
        if (!m.key) { slot = &m; break; }
        if (m.pending) continue;   // its readback is still due: not this one
        if (slot->pending || m.tick < slot->tick) slot = &m;
    }
    if (slot->pending) return nullptr;   // every slot waits for a readback: next frame
    ID3D11Texture2D* staging = slot->staging;   // the same size for every map: kept
    if (slot->key) slot->key->Release();
    *slot = MapTone{};
    slot->staging = staging;
    slot->tick = ++g_MapToneTick;   // not 0: a new map is not the next one pushed out
    key->AddRef();
    slot->key = key;
    return slot;
}

bool MapSigOf(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v, MapSig& s) {
    s = MapSig{};
    D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
    v->GetDesc(&vd);
    if (vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return false;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (!r) return false;
    ID3D11Texture2D* t2 = nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    const bool ok = SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t2)) && t2;
    if (ok) {
        t2->GetDesc(&td);
        t2->Release();
        // The mips the game has streamed in so far: the ones below this are not to be read.
        s.minLod = c->GetResourceMinLOD(r);
    }
    r->Release();
    if (!ok || !td.Width || !td.Height || !td.MipLevels) return false;
    s.w = td.Width;
    s.h = td.Height;
    s.mips = td.MipLevels;
    s.most = vd.Texture2D.MostDetailedMip;
    if (s.most >= s.mips) return false;
    s.srvMips = vd.Texture2D.MipLevels == (UINT)-1 ? s.mips - s.most : vd.Texture2D.MipLevels;
    if (s.most + s.srvMips > s.mips) s.srvMips = s.mips - s.most;
    return s.srvMips > 0;
}

bool SameSig(const MapSig& a, const MapSig& b) {
    return a.w == b.w && a.h == b.h && a.mips == b.mips && a.most == b.most && a.srvMips == b.srvMips && a.minLod == b.minLod;
}

// The mip a histogram is made of, relative to the view: the first one no wider than 64, but never
// one finer than the game has streamed in.
UINT ToneMip(const MapSig& s) {
    UINT m = 0;
    while (m + 1 < s.srvMips && ((s.w > s.h ? s.w : s.h) >> (s.most + m)) > 64) ++m;
    const float minRel = s.minLod - (float)s.most;
    if (minRel > (float)m) m = (UINT)ceilf(minRel);
    if (m >= s.srvMips) m = s.srvMips - 1;
    return m;
}

// The GPU side: one pixel per bin, each going over every texel of the mip (at most 64x64 of them;
// a coarser grid when the map has no such mip) and adding up the ones that fall into its bin.
const char kToneHlsl[] = R"(
Texture2D g_map : register(t0);
cbuffer ToneArgs : register(b0) { uint g_mip; uint3 g_pad; };
float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
// A texel's bin: by its hue (36 bins of 10 degrees) or, with little colour, the neutral bin 36;
// its weight is its brightness (dark grey does not count; dark colour does, from a lower brightness).
float4 PSMain(float4 pos : SV_Position) : SV_Target {
    uint bin = (uint)pos.x;
    uint w, h, mips;
    g_map.GetDimensions(g_mip, w, h, mips);
    uint step = max(1u, (max(w, h) + 63u) / 64u);
    float4 acc = 0.0;
    for (uint y = 0; y < h; y += step) {
        for (uint x = 0; x < w; x += step) {
            float3 c = g_map.Load(int3(x, y, g_mip)).rgb;
            float hi = max(c.r, max(c.g, c.b));
            float lo = min(c.r, min(c.g, c.b));
            float sat = hi > 1e-4 ? (hi - lo) / hi : 0.0;
            // Dark paint still counts when it has colour (a deep blue is 0.2 bright); grey only when lit.
            float v = sat > 0.3 ? smoothstep(0.03, 0.2, hi) : smoothstep(0.08, 0.35, hi);
            uint b = 36u;
            if (sat > 0.3) {
                float d = hi - lo;
                float hue = hi == c.r ? (c.g - c.b) / d : (hi == c.g ? 2.0 + (c.b - c.r) / d : 4.0 + (c.r - c.g) / d);
                b = min((uint)floor(frac(hue / 6.0 + 1.0) * 36.0), 35u);
            }
            if (b == bin) acc += float4(c * v, v);
        }
    }
    return acc;
}
)";

ID3D11VertexShader* g_ToneVs = nullptr;
ID3D11PixelShader* g_TonePs = nullptr;
ID3D11Texture2D* g_ToneTex = nullptr;
ID3D11RenderTargetView* g_ToneRtv = nullptr;
ID3D11Buffer* g_ToneCb = nullptr;
ID3D11RasterizerState* g_ToneRs = nullptr;
ID3D11DepthStencilState* g_ToneDss = nullptr;
bool g_ToneBroken = false;
uint32_t g_ToneLastPass = ~0u;   // the frame the last histogram pass ran (one a frame)

void ToneRelease() {
    for (MapTone& m : g_MapTone) {
        if (m.key) m.key->Release();
        if (m.staging) m.staging->Release();
        m = MapTone{};
    }
    if (g_ToneVs) { g_ToneVs->Release(); g_ToneVs = nullptr; }
    if (g_TonePs) { g_TonePs->Release(); g_TonePs = nullptr; }
    if (g_ToneRtv) { g_ToneRtv->Release(); g_ToneRtv = nullptr; }
    if (g_ToneTex) { g_ToneTex->Release(); g_ToneTex = nullptr; }
    if (g_ToneCb) { g_ToneCb->Release(); g_ToneCb = nullptr; }
    if (g_ToneRs) { g_ToneRs->Release(); g_ToneRs = nullptr; }
    if (g_ToneDss) { g_ToneDss->Release(); g_ToneDss = nullptr; }
    g_ToneBroken = false;
    g_ToneLastPass = ~0u;
}

bool ToneStatic() {
    if (g_ToneVs && g_TonePs && g_ToneRtv && g_ToneCb && g_ToneRs && g_ToneDss) return true;
    if (g_ToneBroken || !g_Dev || !g_Compile) return false;
    bool ok = true;
    const char* entry[2] = { "VSMain", "PSMain" };
    const char* prof[2] = { "vs_5_0", "ps_5_0" };
    for (int i = 0; i < 2 && ok; ++i) {
        ID3DBlob* code = nullptr;
        ID3DBlob* err = nullptr;
        const HRESULT hr = g_Compile(kToneHlsl, sizeof(kToneHlsl) - 1, "skin tone", nullptr, nullptr, entry[i], prof[i],
                                     D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (FAILED(hr) || !code) {
            if (g_Log) g_Log("WeaponFX: skin tone - shader did not compile");
            ok = false;
        } else if (i == 0) {
            ok = SUCCEEDED(g_Dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_ToneVs));
        } else {
            ok = SUCCEEDED(g_Dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_TonePs));
        }
        if (code) code->Release();
        if (err) err->Release();
    }
    if (ok) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kToneBins;
        td.Height = 1;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ok = SUCCEEDED(g_Dev->CreateTexture2D(&td, nullptr, &g_ToneTex)) &&
             SUCCEEDED(g_Dev->CreateRenderTargetView(g_ToneTex, nullptr, &g_ToneRtv));
    }
    if (ok) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ok = SUCCEEDED(g_Dev->CreateBuffer(&bd, nullptr, &g_ToneCb));
    }
    if (ok) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ok = SUCCEEDED(g_Dev->CreateRasterizerState(&rd, &g_ToneRs));
    }
    if (ok) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = FALSE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ok = SUCCEEDED(g_Dev->CreateDepthStencilState(&dd, &g_ToneDss));
    }
    if (!ok) {
        ToneRelease();
        g_ToneBroken = true;
    }
    return ok;
}

bool g_ToneInside = false;   // our own draw: the draw hooks pass it through (see Draw)

// Makes `m`'s histogram on the GPU and copies it for readback. All state it touches is put back
// as it was.
bool ToneHist(ID3D11DeviceContext* c, MapTone& m, uint32_t frame) {
    if (!ToneStatic()) return false;
    if (!m.staging) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kToneBins;
        td.Height = 1;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_Dev->CreateTexture2D(&td, nullptr, &m.staging))) return false;
    }
    const UINT mip = ToneMip(m.sig);
    const UINT args[4] = { mip, 0, 0, 0 };
    c->UpdateSubresource(g_ToneCb, 0, nullptr, args, 0, 0);

    ID3D11RenderTargetView* sRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* sDsv = nullptr;
    D3D11_VIEWPORT sVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT sNvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11VertexShader* sVs = nullptr;
    ID3D11PixelShader* sPs = nullptr;
    ID3D11GeometryShader* sGs = nullptr;
    ID3D11HullShader* sHs = nullptr;
    ID3D11DomainShader* sDs = nullptr;
    ID3D11InputLayout* sIl = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY sTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11BlendState* sBs = nullptr;
    float sBf[4] = {};
    UINT sSm = 0, sRef = 0;
    ID3D11DepthStencilState* sDss = nullptr;
    ID3D11RasterizerState* sRs = nullptr;
    ID3D11ShaderResourceView* sSrv = nullptr;
    ID3D11Buffer* sCb = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, sRtv, &sDsv);
    c->RSGetViewports(&sNvp, sVp);
    c->VSGetShader(&sVs, nullptr, nullptr);
    c->PSGetShader(&sPs, nullptr, nullptr);
    c->GSGetShader(&sGs, nullptr, nullptr);
    c->HSGetShader(&sHs, nullptr, nullptr);
    c->DSGetShader(&sDs, nullptr, nullptr);
    c->IAGetInputLayout(&sIl);
    c->IAGetPrimitiveTopology(&sTopo);
    c->OMGetBlendState(&sBs, sBf, &sSm);
    c->OMGetDepthStencilState(&sDss, &sRef);
    c->RSGetState(&sRs);
    c->PSGetShaderResources(0, 1, &sSrv);
    c->PSGetConstantBuffers(0, 1, &sCb);

    c->OMSetRenderTargets(1, &g_ToneRtv, nullptr);
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)kToneBins, 1.0f, 0.0f, 1.0f };
    c->RSSetViewports(1, &vp);
    c->VSSetShader(g_ToneVs, nullptr, 0);
    c->PSSetShader(g_TonePs, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0);
    c->HSSetShader(nullptr, nullptr, 0);
    c->DSSetShader(nullptr, nullptr, 0);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    c->OMSetDepthStencilState(g_ToneDss, 0);
    c->RSSetState(g_ToneRs);
    c->PSSetShaderResources(0, 1, &m.key);
    c->PSSetConstantBuffers(0, 1, &g_ToneCb);
    g_ToneInside = true;
    c->Draw(3, 0);
    g_ToneInside = false;
    c->CopyResource(m.staging, g_ToneTex);
    m.pending = true;
    m.pendingFrame = frame;
    m.mip = mip;
    g_ToneLastPass = frame;

    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, sRtv, sDsv);
    if (sNvp) c->RSSetViewports(sNvp, sVp);
    c->VSSetShader(sVs, nullptr, 0);
    c->PSSetShader(sPs, nullptr, 0);
    c->GSSetShader(sGs, nullptr, 0);
    c->HSSetShader(sHs, nullptr, 0);
    c->DSSetShader(sDs, nullptr, 0);
    c->IASetInputLayout(sIl);
    c->IASetPrimitiveTopology(sTopo);
    c->OMSetBlendState(sBs, sBf, sSm);
    c->OMSetDepthStencilState(sDss, sRef);
    c->RSSetState(sRs);
    c->PSSetShaderResources(0, 1, &sSrv);
    c->PSSetConstantBuffers(0, 1, &sCb);
    for (ID3D11RenderTargetView* v : sRtv) if (v) v->Release();
    if (sDsv) sDsv->Release();
    if (sVs) sVs->Release();
    if (sPs) sPs->Release();
    if (sGs) sGs->Release();
    if (sHs) sHs->Release();
    if (sDs) sDs->Release();
    if (sIl) sIl->Release();
    if (sBs) sBs->Release();
    if (sDss) sDss->Release();
    if (sRs) sRs->Release();
    if (sSrv) sSrv->Release();
    if (sCb) sCb->Release();
    return true;
}

// The readback, when due: never waits for the GPU (DO_NOT_WAIT), tried again next time if busy.
void ToneHistRead(ID3D11DeviceContext* c, MapTone& m, uint32_t frame) {
    if (!m.pending || !m.staging) return;
    if (frame - m.pendingFrame < kToneReadDelay) return;
    D3D11_MAPPED_SUBRESOURCE mp = {};
    const HRESULT hr = c->Map(m.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mp);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
    m.pending = false;
    if (FAILED(hr) || !mp.pData) return;
    const float* v = (const float*)mp.pData;
    for (int b = 0; b < kToneBins; ++b)
        for (int k = 0; k < 4; ++k) m.hist[b][k] = v[b * 4 + k];
    c->Unmap(m.staging, 0);
    m.ready = true;
    if (m.passes++ == 0) m.doneFrame = frame;
}

// `target`'s set: its largest colour maps (every map of the largest size) among the meshes noted
// from `since` on, sorted, at most kSkinSet - which draws came first does not matter. `strict`:
// only meshes drawn in two frames since then. At a swap the next weapon is drawn a frame before
// its model is known, and its map joined the old one's set for that frame (2026-11-26: the AWP's
// last colour mixed with the knife's or the USP's); a set already made takes no map that new.
int PickSkinSet(int target, uint32_t since, ID3D11ShaderResourceView** set, bool strict) {
    auto ok = [&](const SkinMap& m) {
        if (!m.srv || m.target != target || (int32_t)(m.seen - since) < 0) return false;
        return !strict || (m.prevSeen != m.seen && (int32_t)(m.prevSeen - since) >= 0);
    };
    UINT top = 0;
    for (const SkinMap& m : g_SkinMap)
        if (ok(m) && m.area > top) top = m.area;
    if (!top) return 0;
    ID3D11ShaderResourceView* all[kSkinMeshes];
    int n = 0;
    for (const SkinMap& m : g_SkinMap) {
        if (!ok(m) || m.area != top) continue;
        bool dup = false;
        for (int k = 0; k < n && !dup; ++k) dup = all[k] == m.srv;
        if (!dup) all[n++] = m.srv;
    }
    for (int i = 1; i < n; ++i)
        for (int j = i; j > 0 && (uintptr_t)all[j] < (uintptr_t)all[j - 1]; --j) {
            ID3D11ShaderResourceView* t = all[j]; all[j] = all[j - 1]; all[j - 1] = t;
        }
    if (n > kSkinSet) n = kSkinSet;
    for (int k = 0; k < n; ++k) set[k] = all[k];
    return n;
}

void AdoptSkinSet(SkinLock& l, ID3D11ShaderResourceView* const* set, int n) {
    bool same = n == l.n;
    for (int k = 0; k < n && same; ++k) same = set[k] == l.srv[k];
    if (same) return;
    for (int k = 0; k < n; ++k) set[k]->AddRef();
    for (int k = 0; k < l.n; ++k) l.srv[k]->Release();
    for (int k = 0; k < kSkinSet; ++k) l.srv[k] = k < n ? set[k] : nullptr;
    l.n = n;
}

// Looks at the set's maps again: a map that changed (streamed in further, made anew) gets its
// histogram made again.
void RefreshSigs(ID3D11DeviceContext* c, SkinLock& l) {
    for (int k = 0; k < l.n; ++k) {
        MapTone* m = MapToneFor(l.srv[k], true);
        if (!m) continue;
        m->tick = ++g_MapToneTick;
        MapSig s;
        if (!MapSigOf(c, l.srv[k], s)) continue;
        if (!m->ready && !m->pending && !m->passes) {   // new: no histogram of anything yet
            m->sig = s;
            m->area = (float)s.w * (float)s.h / (1024.0f * 1024.0f);
            continue;
        }
        if (!SameSig(s, m->sig)) {
            m->sig = s;
            m->area = (float)s.w * (float)s.h / (1024.0f * 1024.0f);
            m->stale = true;
            m->passes = 0;
        }
    }
}

// At most one histogram pass a frame, for the first map of the set that needs one.
void ScheduleHists(ID3D11DeviceContext* c, SkinLock& l, uint32_t frame) {
    if (g_ToneLastPass == frame) return;
    for (int k = 0; k < l.n; ++k) {
        MapTone* m = MapToneFor(l.srv[k], false);
        if (!m || m->pending || !m->sig.w) continue;
        const bool due = !m->ready || m->stale || (m->passes == 1 && frame - m->doneFrame >= kToneRecheck);
        if (!due) continue;
        if (ToneHist(c, *m, frame)) m->stale = false;
        m->tick = ++g_MapToneTick;
        return;
    }
}

// The set's colour from its maps' histograms: 1 a colour, 0 the maps have none, -1 not every map
// has a histogram yet. A hue counts with its two neighbours on each side (50 degrees, close to a
// colour as the eye sees it); the fullest hue wins (grey only for a skin with next to no colour). No memory of an earlier winner: the colour then
// depended on which map came first (an AWP whose skin was still being made kept the green of its
// other material on the next deploy, 2026-11-26) - the same set always gives the same colour.
int CombineTone(SkinLock& l, float* rgb, int* peakOut) {
    if (!l.n) return -1;
    double h[kToneBins][4] = {};
    for (int k = 0; k < l.n; ++k) {
        const MapTone* m = MapToneFor(l.srv[k], false);
        if (m && !m->sig.w && !m->ready) continue;   // a view it cannot read: left out
        if (!m || !m->ready) return -1;
        const double a = m->area > 0.0f ? m->area : 1.0;
        for (int b = 0; b < kToneBins; ++b)
            for (int j = 0; j < 4; ++j) h[b][j] += (double)m->hist[b][j] * a;
    }
    double s[kToneBins] = {};
    for (int b = 0; b < kNeutralBin; ++b)
        for (int d = -2; d <= 2; ++d) s[b] += h[(b + d + kNeutralBin) % kNeutralBin][3];
    s[kNeutralBin] = h[kNeutralBin][3];
    // Colour before grey: a skin's texture holds the whole model's layout, and its unpainted metal
    // and plastic (grey) often outweigh the paint (AWP Medusa: grey 700 against blue 120). The
    // fullest hue wins whenever coloured texels are at least kChromaShare of the weight; grey only
    // when the skin has next to no colour (P250 Sand Dune-like: 4%).
    constexpr double kChromaShare = 0.12;
    double total = 0.0;
    for (int b = 0; b < kToneBins; ++b) total += h[b][3];
    if (total <= 1e-6) return 0;
    const double chroma = total - h[kNeutralBin][3];
    int best = kNeutralBin;
    if (chroma >= kChromaShare * total) {
        best = 0;
        for (int b = 1; b < kNeutralBin; ++b)
            if (s[b] > s[best]) best = b;
    }
    if (s[best] <= 1e-6) return 0;
    double sum[4] = {};
    if (best == kNeutralBin) {
        for (int j = 0; j < 4; ++j) sum[j] = h[kNeutralBin][j];
    } else {
        for (int d = -2; d <= 2; ++d)
            for (int j = 0; j < 4; ++j) sum[j] += h[(best + d + kNeutralBin) % kNeutralBin][j];
    }
    if (sum[3] <= 1e-9) return 0;
    for (int j = 0; j < 3; ++j) rgb[j] = (float)(sum[j] / sum[3]);
    *peakOut = best;
    return 1;
}

// `target`'s colour for the shader (w 1 when known), gathering its maps on the way. The work is
// done once a frame; the other draws of that frame take its result.
void SkinTone(ID3D11DeviceContext* c, uint32_t frame, int target, float* out) {
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (!ValidTarget(target)) return;
    SkinLock& l = g_SkinLock[target];
    const unsigned serial = g_ModelSerial[target].load(std::memory_order_relaxed);
    if (serial != l.serial) {
        UnlockSkin(l);
        l.serial = serial;
        l.since = frame;
    }
    if (l.lastFrame != frame) {
        l.lastFrame = frame;
        ID3D11ShaderResourceView* set[kSkinSet];
        if (!l.locked) {
            const int n = PickSkinSet(target, l.since, set, l.n > 0);
            if (n) {
                AdoptSkinSet(l, set, n);
                if (frame - l.since >= kSkinGather) {
                    l.locked = true;
                    l.lastPick = frame;
                    RefreshSigs(c, l);
                }
            }
        } else if (frame - l.lastPick >= kSkinRepick) {
            l.lastPick = frame;
            const int n = PickSkinSet(target, l.since, set, l.n > 0);
            if (n) AdoptSkinSet(l, set, n);
            RefreshSigs(c, l);
        }
        for (MapTone& m : g_MapTone)
            if (m.pending) ToneHistRead(c, m, frame);
        if (l.locked) ScheduleHists(c, l, frame);
        float rgb[3] = {};
        int peak = -1;
        const int r = CombineTone(l, rgb, &peak);
        if (r >= 0) {
            const bool changed = l.tone[3] < 0.5f || l.peak != (r ? peak : kToneBins) ||
                                 fabsf(l.tone[0] - rgb[0]) + fabsf(l.tone[1] - rgb[1]) + fabsf(l.tone[2] - rgb[2]) > 0.02f;
            l.tone[0] = rgb[0];
            l.tone[1] = rgb[1];
            l.tone[2] = rgb[2];
            l.tone[3] = 1.0f;   // known, even when the maps have no colour (then 0: the picked colour stays)
            l.peak = r ? peak : kToneBins;
            if (changed && g_Log) {
                char line[512];
                _snprintf_s(line, sizeof(line), _TRUNCATE,
                            "WeaponFX: skin colour of target %d (model %u): %.4f %.4f %.4f (bin %d of %d maps)%s",
                            target, l.serial, l.tone[0], l.tone[1], l.tone[2], r ? peak : -1, l.n,
                            r ? "" : " (no colour in its maps)");
                g_Log(line);
                // Every map of the set: which one it is, what it was read at, and its three fullest bins.
                for (int k = 0; k < l.n; ++k) {
                    int from = -1;
                    for (const SkinMap& sm : g_SkinMap)
                        if (sm.srv == l.srv[k]) { from = sm.slot; break; }
                    const MapTone* m = MapToneFor(l.srv[k], false);
                    if (!m) continue;
                    int top[3] = { -1, -1, -1 };
                    for (int b = 0; b < kToneBins; ++b) {
                        const float w = m->hist[b][3];
                        for (int t = 0; t < 3; ++t) {
                            if (top[t] < 0 || w > m->hist[top[t]][3]) {
                                for (int u = 2; u > t; --u) top[u] = top[u - 1];
                                top[t] = b;
                                break;
                            }
                        }
                    }
                    char bins[160] = {};
                    int at = 0;
                    for (int t = 0; t < 3 && top[t] >= 0; ++t) {
                        const float* hb = m->hist[top[t]];
                        const float w = hb[3] > 1e-6f ? hb[3] : 1.0f;
                        const int put = _snprintf_s(bins + at, sizeof(bins) - at, _TRUNCATE, " | bin %d w %.1f rgb %.3f %.3f %.3f",
                                                    top[t], hb[3], hb[0] / w, hb[1] / w, hb[2] / w);
                        if (put < 0) break;
                        at += put;
                    }
                    _snprintf_s(line, sizeof(line), _TRUNCATE,
                                "WeaponFX:   map %p in t%d: %ux%u mips %u (view %u+%u), minlod %.2f, read at mip %u, passes %d%s",
                                (void*)l.srv[k], from, m->sig.w, m->sig.h, m->sig.mips, m->sig.most, m->sig.srvMips,
                                m->sig.minLod, m->mip, m->passes, bins);
                    g_Log(line);
                }
            }
        }
    }
    // TEMPORARY diagnostics (2026-11-26, charm without a colour): why a target has none yet.
    if (l.tone[3] < 0.5f && g_Log) {
        static ULONGLONG s_next[kTargets] = {};
        const ULONGLONG now = GetTickCount64();
        if (now >= s_next[target]) {
            s_next[target] = now + 1000;
            int mapsSeen = 0, mapsSince = 0;
            for (const SkinMap& sm : g_SkinMap)
                if (sm.srv && sm.target == target) {
                    ++mapsSeen;
                    if ((int32_t)(sm.seen - l.since) >= 0) ++mapsSince;
                }
            char line[512];
            int len = _snprintf_s(line, sizeof(line), _TRUNCATE,
                                  "WeaponFX: SKINDBG target %d serial %u since %u frame %u locked %d set %d | maps of it %d, since %d |",
                                  target, l.serial, l.since, frame, (int)l.locked, l.n, mapsSeen, mapsSince);
            for (int k = 0; k < l.n && len > 0 && len < (int)sizeof(line) - 64; ++k) {
                const MapTone* m = MapToneFor(l.srv[k], false);
                len += _snprintf_s(line + len, sizeof(line) - len, _TRUNCATE, " [%p w%u ready%d pend%d pass%d]", (void*)l.srv[k],
                                   m ? m->sig.w : 0, m ? (int)m->ready : -1, m ? (int)m->pending : -1, m ? m->passes : -1);
            }
            g_Log(line);
        }
    }
    for (int k = 0; k < 4; ++k) out[k] = l.tone[k];
    AcquireSRWLockExclusive(&g_SkinShownLock);
    SkinShown& sh = g_SkinShown[target];
    for (int k = 0; k < 3; ++k) sh.rgb[k] = l.tone[k];
    sh.known = l.tone[3] > 0.5f;
    sh.serial = l.serial;
    sh.maps = l.n;
    ReleaseSRWLockExclusive(&g_SkinShownLock);
}

void ReleaseSkinMaps() {
    for (SkinLock& l : g_SkinLock) {
        UnlockSkin(l);
        l.serial = ~0u;
    }
    for (SkinMap& m : g_SkinMap) {
        if (m.srv) m.srv->Release();
        m = SkinMap{};
    }
    ToneRelease();
}
#else
bool g_ToneInside = false;   // no skin tone pass in the public build
#endif
ID3D11ShaderResourceView* g_DbgSceneSrv = nullptr;
// The copies the next weapon draw binds (point into the slots, not owning).
ID3D11Texture2D* g_SceneTex = nullptr;
ID3D11ShaderResourceView* g_SceneSrv = nullptr;
ID3D11Texture2D* g_DepthTex = nullptr;
ID3D11ShaderResourceView* g_DepthSrv = nullptr;
bool g_DepthReady = false;         // the last copy included depth
uint32_t g_DepthClearFrame = 0xFFFFFFFFu;
uint32_t g_WritesSinceClear = 0;
// The first viewmodel run's copies, held (own reference) for the later
// viewmodel runs of the frame: copies of other targets are taken in between
// and move g_SceneSrv, and the gloves run then read a half-size copy - black
// in the P2000's grip (2026-10-15). Render thread only.
ID3D11ShaderResourceView* g_VmSceneSrv = nullptr;
ID3D11ShaderResourceView* g_VmDepthSrv = nullptr;
uint32_t g_VmSceneFrame = ~0u;     // frame g_VmSceneSrv was copied in
// Last frame's good copy (held), bound as t38: SceneAt() reads it where this
// frame's copy is pure black - whatever made it black.
ID3D11ShaderResourceView* g_PrevSceneSrv = nullptr;
// A frame whose viewmodel was not found (no copy, the weapon past the
// predicted run) draws with the last good copy instead of none - black was
// what every past miss looked like (the blinks of 2026-10-16). Older than
// this, it is too far behind the camera and the frame stays without
// (fail closed: a weapon switch, a respawn). ~25 ms at 300 fps, 130 at 60.
constexpr uint32_t kStaleCopyFrames = 8;
bool g_EnsureStale = false;        // the last EnsureCopies fell back to an old copy
uint32_t g_CoveredFrame = ~0u;
std::atomic<uint32_t> g_CoveredFrames{0};   // frames drawn with the fallback, all time
uint32_t g_CoveredWindow = 0;                // the same, since the last blink-watch line
bool g_VmDepthCopied = false;   // depth-writing draws on the main depth since its last clear   // frame whose depth was copied at a clear (BeforeClearDepth)
// Fuse: a copy texture created more often than this per second means targets
// change shape faster than the slots cover. Copies then stop (effects read
// black) until the next Load, with one log line - never a creation per frame.
constexpr uint32_t kMaxCreatesPerSecond = 8;
ULONGLONG g_CreateWindowAt = 0;
uint32_t g_CreatesInWindow = 0;
std::atomic<bool> g_CopiesTripped{false};
std::atomic<uint32_t> g_CopyCreates{0};
uint32_t g_SceneFrame = 0xFFFFFFFFu;
uint32_t g_OtherDraws = 0;
std::atomic<uint32_t> g_Frame{0};
std::atomic<uint32_t> g_SceneCopies{0}, g_SceneSkips{0}, g_DepthCopies{0}, g_DepthSkips{0};

// Runs of draws under one VS b1, per frame. Render thread only.
constexpr int kMaxRuns = 64;       // ~10 on the main target, a few hundred draws in all
ID3D11DeviceContext* g_TrackCtx = nullptr;   // the context the weapon is drawn on; compared, never called
const void* g_RunB1 = nullptr;     // compared, never dereferenced
int g_Run = -1;
uint16_t g_RunWeapon[kMaxRuns] = {};
uint16_t g_RunWrites[kMaxRuns] = {};   // other draws with a colour target that write depth: the hands
uint16_t g_RunNoZ[kMaxRuns] = {};      // weapon draws without a depth test (other overlay passes test EQUAL)
// Width of the colour target the run's weapon draws went to. The weapon is
// drawn again into half-size passes; with one draw each, the half-size run
// tied the real one and won every other frame - the prepass drop and the
// copies then followed the wrong target and the see-through blinked black
// (2026-10-16).
uint32_t g_RunRtW[kMaxRuns] = {};
// The viewmodel runs predicted from last frame (bit per run) - there can be
// two: the weapon with its sleeves, then a clear of the main depth, then the
// gloves (and, with some weapons, part of the weapon). The copy is taken at the
// first one; our depth is prepared afresh at each.
uint64_t g_VmRuns = 0;   // relative to the copied run: bit 0 is it, bit k the k-th run after it
// Viewmodel runs whose scene was copied at their first draw of the weapon's
// buffers this frame. That is the moment that has the hands (through the
// P2000's grip the palm shows - at the run's start its colour is not drawn
// yet and the world behind it never is: black) and not yet the engine's own
// passes of the weapon, which with replace on are the marker's black. Once
// per run: a hand drawn between the weapon's meshes would bring the marker in.
// Frame whose scene copy is taken: once, before the first draw of the weapon
// in hands on the main colour target - the engine's own passes of it included.
uint32_t g_SceneDoneFrame = ~0u;
// Later viewmodel runs that took a fresh copy this frame. A marked piece drawn
// among the gloves, after them (one draw in a run after the knife's), read the
// copy taken before the gloves and painted the black behind them over the
// glove (2026-10-16). Each later run copies again before its first marked draw.
uint64_t g_LateRunsCopied = 0;
// The marker material's pixel shader, as bound on our marked draws (Begin).
// In replace mode the engine also draws the weapon's own passes with
// it - the marker's black, no depth test - and once our pass stopped covering
// everything (it now hides behind the fingers) that black showed in the
// P2000's grip. Those passes are dropped in viewmodel runs; with replace off
// they carry the skin's own shader and stay. Compared, never called.
const void* g_MarkerPs = nullptr;
std::atomic<uint32_t> g_MarkerPassSkips{0};
static_assert(kMaxRuns <= 64, "g_VmRuns is one bit per run");
// Debug (DebugDepthAt(n)): the main depth copied right before the n-th
// draw of the frame (counted on the weapon's context) and shown as t37 instead
// of the run copy - a bisect for whoever writes depth under the weapon.
std::atomic<int> g_DbgDepthAt{-1};
int g_DbgDrawIdx = 0;
// DebugDepthAt(-2): one frame's scene copies and our draws, in order.
// 1 armed (next frame), 2 recording, 0 off.
int g_Trace = 0;
std::atomic<bool> g_TraceWanted{false};
int g_DbgDrawsLastFrame = 0;
ID3D11ShaderResourceView* g_DbgDepthSrv = nullptr;
const void* g_DbgDepthDsv = nullptr;
int g_PredictedRun = -1;
int g_CopiedRun = -1;              // the run whose start was copied this frame
uint32_t g_TrackFrame = 0xFFFFFFFFu;

// The viewmodel weapon's meshes (vertex buffer + draw key), learnt from its
// marked draws in the copied run; last frame's set picks its draws out of this
// frame's depth prepass and unmarked skin passes. Keyed by both VB0 and the
// draw's (IndexCount, StartIndex, BaseVertex) key so that glove meshes sharing
// the same Source 2 vertex buffer pool are never mistaken for weapon meshes.
constexpr int kMaxVmVbs = 32;      // a weapon has 5..11 meshes
struct VmMesh { const void* vb; uint64_t key; };
VmMesh g_VmVb[2][kMaxVmVbs] = {};
int g_VmVbCount[2] = {};
int g_VmVbCur = 0;                 // the set being collected; the other one is used
// The same, from the copied run only: what fires the scene copy.
VmMesh g_HandVb[2][kMaxVmVbs] = {};
int g_HandVbCount[2] = {};
const void* g_MainDsv = nullptr;   // depth target bound at the viewmodel run's start
// Colour target bound there. The weapon's buffers are drawn into other targets
// inside the viewmodel runs too (a 2560x1440 R32, half- and quarter-size
// passes); a copy of one of those replaced the scene and the see-through
// weapon read black - "the shadow" (2026-10-15).
const void* g_MainRt = nullptr;
uint32_t g_AttachLastFrame = 0;   // the last frame an attachment was drawn (third person)
// Frames in a row without a viewmodel start. The start is only taken on
// g_MainRt, so a wrong one learnt once (another program's view drawing a
// marked weapon - a 3D preview window of another tool) locked it out for good. Past
// kRelearnFrames the targets are forgotten and learnt again.
constexpr uint32_t kRelearnFrames = 30;

// How the viewmodel's start is found: the first draw on the screen target
// that tests and writes depth after a stencil-only clear of the main depth.
// The engine clears that stencil after the world, and the viewmodel's first
// hand is the next such draw (a dump of the frame's targets and draws, five frames, 2026-10-16). It is an
// event, not a guess. What it replaced - the run index or the b1 pointer
// predicted from last frame - landed in the world when a weapon switch, a
// turn or a shot changed the run layout; the whole world then went to our
// viewmodel depth and the screen blinked. Measured before the switch: 13274
// frames of switches, knife, shots and turns, the event's run matched the
// run of the first marked draw without a depth test every time; the guess
// missed 253 times in the same span.
//
// Still compared every frame with that marked draw ("event start" counters,
// a WRONG line in the log): a game update that moves the clear shows there
// first. Frames without the event (the targets not learnt yet, the first
// frame) start at the first marked draw instead - the fallback in BeforeDraw.
uint32_t g_StencilClearFrame = ~0u;
int g_ShadowRun = -1, g_ShadowDraw = -1;   // this frame's event start
int g_TruthRun = -1, g_TruthDraw = -1;     // this frame's first marked no-Z draw on the screen target
uint32_t g_ShadowAgree = 0, g_ShadowWrong = 0, g_ShadowNone = 0;
std::atomic<uint32_t> g_ShadowAgreeAll{0}, g_ShadowWrongAll{0}, g_ShadowNoneAll{0};
ULONGLONG g_ShadowLogAt = 0, g_ShadowWrongLogAt = 0;
// The world first. A stencil-only clear of the main depth also comes early in
// some frames (2 of 7929: the start fired at #147 with the weapon at #555,
// and the world after it would have gone to our viewmodel depth). The event
// is taken only once at least half as many draws went to the screen target
// as last frame had before its start.
uint32_t g_MainDraws = 0;          // draws on the screen target this frame, before the start
uint32_t g_MainDrawsAtStart = 0;   // the same count at last frame's start
std::atomic<uint32_t> g_EventsEarly{0};
ULONGLONG g_EarlyLogAt = 0;
uint32_t g_FramesNoStart = 0;
// How the screen target is learnt (and learnt again): over a frame, the widest
// target a marked draw without a depth test went to, with its depth target.
// The weapon is drawn into half- and quarter-size passes too; the screen is
// the widest. Taken over at the frame's end when no target is known.
const void* g_CandRt = nullptr;
const void* g_CandDsv = nullptr;
uint32_t g_CandW = 0;
std::atomic<uint32_t> g_Relearns{0};
std::atomic<uint32_t> g_PrepassSkips{0};

// Viewmodel depth (see SetViewmodelDepth). Render thread only, except the
// switch. The main depth is cleared by the engine right after the viewmodel
// run, so leaving the hands out of it costs nothing later in the frame.
std::atomic<bool> g_VmDepthOn{true};
std::atomic<unsigned> g_Glow8bitSkips{0};   // marked draws left to the engine: 8-bit target (the glow source)
std::atomic<unsigned> g_VmDepthSkipped{0};  // depth-test-off draws in the run left on the main depth
ID3D11Texture2D* g_VmDepthTex = nullptr;
ID3D11DepthStencilView* g_VmDsv = nullptr;
D3D11_TEXTURE2D_DESC g_VmDepthDesc = {};
DXGI_FORMAT g_VmDsvFormat = DXGI_FORMAT_UNKNOWN;
uint32_t g_VmDepthFrame = 0xFFFFFFFFu;
int g_VmDepthRun = -1;             // the run g_VmDepthFrame's preparation was for
// Made at the game's own stencil clear, ahead of the viewmodel (see
// BeforeClearDepth): a clear placed among the game's draws waits there for the
// GPU to finish what came before it - 0.5 ms a frame measured, where the
// clear itself is nothing. Next to the game's clear that wait is already paid.
bool g_VmDepthEarly = false;
const void* g_VmDepthSrc = nullptr;   // the main depth our buffer was shaped after; compared only
// Our viewmodel depth is reset when the engine clears the main depth, not at
// every run: a run boundary can fall inside the weapon's own draws (a shot or
// a turn adds a run), and a reset there cleared the depth of the meshes drawn
// before it - the next ones landed over them, the weapon "turned inside out"
// for a frame (2026-10-16, Scout with galaxy). Counted: kept across a run.
uint32_t g_MainDepthClears = 0;    // depth clears of the main depth so far (render thread)
// The game's stencil-only clear of the main depth right before the viewmodel:
// its value, and the depth clear generation it came after. While both still
// hold, the main stencil is exactly that value, and the viewmodel depth is
// cleared to it instead of copied - the copy of a 2560x1440 D24S8 target,
// decompressed for it, cost 0.86 ms of GPU a frame, six times the plasma
// shader (2026-10-16). Otherwise (a late start, no event) it is copied.
uint8_t g_StencilClearValue = 0;
uint32_t g_StencilClearGen = ~0u;
std::atomic<uint32_t> g_VmDepthCleared{0}, g_VmDepthCopiedAll{0}, g_VmDepthEarlyAll{0};
// Why a viewmodel depth was copied rather than cleared: no stencil event this
// frame, or a depth clear of the main depth came between it and the run.
std::atomic<uint32_t> g_CopyNoEvent{0}, g_CopyClearBetween{0};
uint32_t g_ClearsLogged = 0;   // one-shot trace of what came between (render thread)
// The last depth clear of the main depth: its flags and stencil value, and the
// draws since that may have written its stencil. Render thread.
unsigned g_LastMainClearFlags = 0;
uint8_t g_LastMainClearStencil = 0;
uint32_t g_StencilWritesSinceClear = 0;
// The main depth's whole stencil is one known value: a clear with
// D3D11_CLEAR_STENCIL set it and no draw has written stencil since. Then our
// viewmodel depth is a clear to (far, that value) - exactly what the copy
// would give, since the copy's depth is cleared after it anyway. The game
// (2026-10-17) clears depth and stencil to 0 after its stencil-only clear and
// draws the world's depth with no stencil writes, so the old rule - "no depth
// clear after the stencil event" - never held and every frame copied
// 2560x1440 D24S8: -100 fps with a screen capture sharing the GPU.
bool g_MainStencilKnown = false;
uint8_t g_MainStencilValue = 0;
uint8_t g_VmClearedStencil = 0;   // the stencil our early clear wrote
uint32_t g_VmDepthClearGen = ~0u;  // g_MainDepthClears at the last preparation
std::atomic<uint32_t> g_VmDepthKeptAcrossRun{0};
bool g_VmDepthReady = false;       // prepared for g_VmDepthFrame
ID3D11DepthStencilState* g_DsPre = nullptr;   // depth-only pass: LESS_EQUAL, write, no stencil
ID3D11DepthStencilState* g_DsFx = nullptr;    // our colour pass: LESS_EQUAL, no write, no stencil
std::atomic<uint32_t> g_VmDepthDraws{0}, g_VmDepthPre{0}, g_VmDepthFails{0};
std::atomic<unsigned> g_DebugBits{0};   // dev build: 8 traces one frame of draws at load
// What the viewmodel draws that got our depth-only pass were: depth test off,
// or on with this comparison (index = D3D11_COMPARISON_FUNC, 1..8).
std::atomic<uint32_t> g_PreNoTest{0}, g_PreFunc[9] = {};
uint32_t g_VmTraceFrame = ~0u;   // the frame kDbgTraceVm logs (render thread)
int g_VmTraceLines = 0;

SRWLOCK g_CompileLock = SRWLOCK_INIT;   // Load and the watcher both compile

struct Grave { IUnknown* obj; ULONGLONG at; };
Grave g_Grave[kGraveSlots] = {};
SRWLOCK g_GraveLock = SRWLOCK_INIT;   // the watcher, Load and the render thread all retire

HANDLE g_Stop = nullptr;
HANDLE g_Watcher = nullptr;

LARGE_INTEGER g_Freq = {};
std::atomic<int64_t> g_LastTick{0};

void Logf(const char* fmt, ...) {
    if (!g_Log) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(line, sizeof(line), _TRUNCATE, fmt, ap);
    va_end(ap);
    g_Log(line);
}

// Releases graves older than kRetireMs; `all` at shutdown, when no draw runs.
void BuryLocked(bool all) {
    const ULONGLONG now = GetTickCount64();
    for (Grave& g : g_Grave) {
        if (g.obj && (all || now - g.at >= kRetireMs)) { g.obj->Release(); g.obj = nullptr; }
    }
}

void Bury(bool all) {
    AcquireSRWLockExclusive(&g_GraveLock);
    BuryLocked(all);
    ReleaseSRWLockExclusive(&g_GraveLock);
}

std::atomic<uint32_t> g_GraveEvictions{0};

void Retire(IUnknown* obj) {
    if (!obj) return;
    AcquireSRWLockExclusive(&g_GraveLock);
    // Release happens off the render thread (the watcher buries): a Release that
    // frees a texture is not something to do in the middle of a draw.
    Grave* oldest = nullptr;
    for (Grave& g : g_Grave) {
        if (!g.obj) { g = { obj, GetTickCount64() }; ReleaseSRWLockExclusive(&g_GraveLock); return; }
        if (!oldest || g.at < oldest->at) oldest = &g;
    }
    // Full: the oldest goes now. Leaking instead is what took the whole PC
    // down on 2026-10-15 (see CopySlot); an early Release of something a frame
    // or more old is the far smaller risk.
    oldest->obj->Release();
    *oldest = { obj, GetTickCount64() };
    ReleaseSRWLockExclusive(&g_GraveLock);
    if (g_GraveEvictions.fetch_add(1, std::memory_order_relaxed) == 0)
        Logf("WeaponFX: retire list full - the oldest object released early (counted in the report)");
}

// Does the compiled shader read `name`? Unknown (no reflection) counts as yes:
// a needless copy costs time, a missing one costs a wrong picture.
bool ShaderReads(const void* code, SIZE_T len, const char* name) {
    if (!g_Reflect) return true;
    ID3D11ShaderReflection* r = nullptr;
    if (FAILED(g_Reflect(code, len, kIidShaderReflection, (void**)&r)) || !r) return true;
    D3D11_SHADER_INPUT_BIND_DESC d = {};
    const bool used = SUCCEEDED(r->GetResourceBindingDescByName(name, &d));
    r->Release();
    return used;
}

// Paths come in as UTF-8 (weapon_fx.h) and go to Windows as UTF-16: the
// ANSI calls would read them through the system code page.
bool WidePath(const char* utf8, wchar_t* out, int cap) {
    out[0] = 0;
    if (!utf8 || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, out, cap)) {
        out[0] = 0;
        return false;
    }
    return true;
}

// Zero on failure; `out` holds a NUL-terminated copy the caller frees.
bool ReadSource(const char* path, char** out, DWORD* len, FILETIME* when) {
    *out = nullptr;
    *len = 0;
    wchar_t wpath[MAX_PATH];
    if (!WidePath(path, wpath, MAX_PATH)) return false;
    HANDLE f = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart <= kMaxSourceBytes &&
              GetFileTime(f, nullptr, nullptr, when);
    char* buf = ok ? (char*)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size.QuadPart + 1) : nullptr;
    DWORD got = 0;
    ok = buf && ReadFile(f, buf, (DWORD)size.QuadPart, &got, nullptr) && got == (DWORD)size.QuadPart;
    CloseHandle(f);
    if (!ok) {
        if (buf) HeapFree(GetProcessHeap(), 0, buf);
        return false;
    }
    buf[got] = 0;
    *out = buf;
    *len = got;
    return true;
}

// #include "x.hlsli" from the shader's own folder, through ReadSource. The
// compiler's standard handler opens files by ANSI path, which loses a folder
// with letters outside the system code page. Nested includes resolve against
// the shader's folder too, not the including file's.
class FolderInclude : public ID3DInclude {
public:
    explicit FolderInclude(const char* shaderPath) {
        strncpy_s(m_Dir, shaderPath, _TRUNCATE);
        char* cut = nullptr;
        for (char* p = m_Dir; *p; ++p)
            if (*p == '\\' || *p == '/') cut = p;
        if (cut) cut[1] = 0;
        else m_Dir[0] = 0;
    }
    HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID* data, UINT* bytes) override {
        *data = nullptr;
        *bytes = 0;
        if (!name || !*name) return E_FAIL;
        char path[kPathCap];
        const bool absolute = (name[0] && name[1] == ':') || (name[0] == '\\' && name[1] == '\\');
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s%s", absolute ? "" : m_Dir, name);
        char* src = nullptr;
        DWORD len = 0;
        FILETIME when = {};
        if (!ReadSource(path, &src, &len, &when)) return E_FAIL;
        *data = src;
        *bytes = len;
        return S_OK;
    }
    HRESULT __stdcall Close(LPCVOID data) override {
        if (data) HeapFree(GetProcessHeap(), 0, (void*)data);
        return S_OK;
    }

private:
    char m_Dir[kPathCap];
};

// The compiler's last word per target, for a host that shows it (the editor's
// status reply): the log alone made a typo look like "the effect does nothing".
// Under g_CompileLock.
char g_Error[kTargets][1024] = {};

// Embedded built-in chams shader ("builtin:nixware") - zero .hlsl files needed.
// param0.xyz = RGB (0..1), param0.w = preset (0 Default, 1 Solid, 2 Flat,
// 3 Bloom, 4 Latex, 5 Glow, 6 Metallic, 7 Wireframe, 8 Wireframe black base),
// param1.x = alpha (0..1).
constexpr char kBuiltinNixwareHlsl[] = R"HLSL(
struct PSIn {
    float3 pos : TEXCOORD0;
    float3 nrm : TEXCOORD1;
    float4 uv  : TEXCOORD2;
    centroid float4 col : TEXCOORD4;
    nointerpolation uint id : TEXCOORD12;
    float4 svpos : SV_Position;
    bool front : SV_IsFrontFace;
};
TextureCubeArray g_envCubes : register(t10);
SamplerState     g_linear   : register(s0);
cbuffer WeaponFx : register(b13) {
    float4 g_fxTime;
    float4 g_fxScreen;
    float4 g_fxParam[4];
    float4 g_fxFrameInfo;
};
float4 main(PSIn i) : SV_Target {
    float3 col = g_fxParam[0].xyz;
    int mode = (int)round(g_fxParam[0].w);
    float a = saturate(g_fxParam[1].x);
    if (mode == 8) return float4(0.0, 0.0, 0.0, 1.0);
    if (mode == 7) return float4(col * a, a);
    if (mode == 0) return float4(lerp(float3(1.0, 1.0, 1.0), col, a), 1.0);
    if (mode == 2) return float4(col * a, a);
    if (mode == 3) return float4(col * 11.0 * a, a);
    float3 N = normalize(i.nrm);
    float3 V = normalize(i.pos);
    float3 L = normalize(float3(0.2, 0.3, 0.9));
    float ndl = saturate(dot(N, L));
    float fr = pow(1.0 - saturate(dot(N, -V)), 2.5);
    if (mode == 1) return float4(col * (0.25 + 0.75 * ndl) * a, a);
    if (mode == 4) {
        float3 R = reflect(V, N);
        float3 env = min(g_envCubes.SampleLevel(g_linear, float4(R, 0.0), 1.5).rgb, 2.2);
        float sky = smoothstep(-0.08, 0.50, R.z);
        float3 hemi = lerp(float3(0.04, 0.05, 0.06), float3(1.35, 1.45, 1.55), sky);
        float3 ref = lerp(env * 1.8, hemi, 0.72);
        float3 c = col * (0.28 + 0.68 * ndl) + ref * (0.14 + 0.82 * fr) * 0.78;
        return float4(c * a, a);
    }
    if (mode == 5) {
        float rim = pow(1.0 - saturate(dot(N, -V)), 2.6);
        if (a >= 0.995) return float4(col * (0.01 + rim * 2.4), 1.0);
        float outA = saturate(rim * a);
        return float4(col * rim * 2.4 * a, outA);
    }
    if (mode == 6) {
        float3 R = reflect(V, N);
        float3 env = min(g_envCubes.SampleLevel(g_linear, float4(R, 0.0), 1.5).rgb, 2.5);
        float sky = smoothstep(-0.15, 0.45, R.z);
        float3 hemi = lerp(float3(0.06, 0.07, 0.08), float3(1.45, 1.50, 1.55), sky);
        float3 ref = lerp(env * 2.4, hemi, 0.72);
        float3 c = ref * lerp(col, float3(1.0, 1.0, 1.0), fr * 0.35);
        return float4(c * a, a);
    }
    return float4(col * a, a);
}
)HLSL";

// --- compiled shader cache and background warm-up --------------------------------
// A weapon swap that needs another shader (Advanced mode: a shader per weapon) used to compile it
// there and then - from 40 ms to 6 s - and the old weapon's effect stayed on the new weapon until
// it was done. Compiled shaders are kept by (path, file time); a swap to a cached one is a pointer
// exchange. The script names the shaders its profiles use (Precompile) and the watcher thread
// compiles them in the background, outside g_CompileLock, so a swap never waits behind it.
struct CachedShader {
    char path[kPathCap];
    FILETIME time;
    ID3D11PixelShader* ps;
    bool scene, depth;
};
constexpr int kCacheMax = 48;
CachedShader g_Cache[kCacheMax] = {};
int g_CacheN = 0;
SRWLOCK g_CacheLock = SRWLOCK_INIT;

void NormPath(const char* in, char* out, size_t cap) {
    size_t i = 0;
    for (; in[i] && i + 1 < cap; ++i) out[i] = in[i] == '/' ? '\\' : in[i];
    out[i] = 0;
}

// The cached PS for the file as it is now, with a reference for the caller; nullptr when absent or out of date.
ID3D11PixelShader* CacheGet(const char* path, const FILETIME& when, bool* scene, bool* depth) {
    char key[kPathCap];
    NormPath(path, key, sizeof(key));
    ID3D11PixelShader* out = nullptr;
    AcquireSRWLockShared(&g_CacheLock);
    for (int i = 0; i < g_CacheN && !out; ++i) {
        if (_stricmp(g_Cache[i].path, key) != 0 || CompareFileTime(&g_Cache[i].time, &when) != 0) continue;
        out = g_Cache[i].ps;
        if (out) out->AddRef();
        *scene = g_Cache[i].scene;
        *depth = g_Cache[i].depth;
    }
    ReleaseSRWLockShared(&g_CacheLock);
    return out;
}

void CachePut(const char* path, const FILETIME& when, ID3D11PixelShader* ps, bool scene, bool depth) {
    char key[kPathCap];
    NormPath(path, key, sizeof(key));
    ps->AddRef();
    ID3D11PixelShader* old = nullptr;
    AcquireSRWLockExclusive(&g_CacheLock);
    int slot = -1;
    for (int i = 0; i < g_CacheN && slot < 0; ++i)
        if (_stricmp(g_Cache[i].path, key) == 0) slot = i;
    if (slot < 0) slot = g_CacheN < kCacheMax ? g_CacheN++ : 0;   // full: the first entry goes
    old = g_Cache[slot].ps;
    strcpy_s(g_Cache[slot].path, key);
    g_Cache[slot].time = when;
    g_Cache[slot].ps = ps;
    g_Cache[slot].scene = scene;
    g_Cache[slot].depth = depth;
    ReleaseSRWLockExclusive(&g_CacheLock);
    if (old) old->Release();
}

void CacheClear() {
    AcquireSRWLockExclusive(&g_CacheLock);
    for (int i = 0; i < g_CacheN; ++i) {
        if (g_Cache[i].ps) g_Cache[i].ps->Release();
        g_Cache[i] = CachedShader();
    }
    g_CacheN = 0;
    ReleaseSRWLockExclusive(&g_CacheLock);
}

// Caller holds g_CompileLock exclusively. A failed compile leaves the current
// shader in place: a typo mid-edit must not blank the weapon.
bool CompileLocked(int t) {
    Program& p = g_Prog[t];
    const bool isBuiltin = strcmp(p.path, "builtin:nixware") == 0;
    char* src = nullptr;
    DWORD len = 0;
    FILETIME when = {};
    const char* compileSrc = nullptr;
    if (isBuiltin) {
        compileSrc = kBuiltinNixwareHlsl;
        len = (DWORD)(sizeof(kBuiltinNixwareHlsl) - 1);
    } else {
        if (!ReadSource(p.path, &src, &len, &when)) {
            Logf("WeaponFX: %s - cannot read %s", kTargetName[t], p.path);
            _snprintf_s(g_Error[t], sizeof(g_Error[t]), _TRUNCATE, "cannot read %s", p.path);
            return false;
        }
        p.pathTime = when;   // a broken save is not retried until the next save
        compileSrc = src;
        // Compiled before (a swap to a shader the warm-up or an earlier swap built): no compile at all.
        bool cScene = false, cDepth = false;
        if (ID3D11PixelShader* cached = CacheGet(p.path, when, &cScene, &cDepth)) {
            HeapFree(GetProcessHeap(), 0, src);
            p.usesScene.store(cScene, std::memory_order_release);
            p.usesDepth.store(cDepth, std::memory_order_release);
            p.isBuiltin.store(false, std::memory_order_release);
            Retire(p.ps.exchange(cached, std::memory_order_acq_rel));
            p.compiles.fetch_add(1, std::memory_order_relaxed);
            g_Error[t][0] = 0;
            Logf("WeaponFX: %s - %s from the cache", kTargetName[t], p.path);
            return true;
        }
    }

    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    FolderInclude includes(p.path);
    const HRESULT hr = g_Compile(compileSrc, len, p.path, nullptr, isBuiltin ? nullptr : &includes, "main", "ps_5_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (src) HeapFree(GetProcessHeap(), 0, src);
    if (FAILED(hr) || !code) {
        p.failures.fetch_add(1, std::memory_order_relaxed);
        const char* msg = err ? (const char*)err->GetBufferPointer() : "(no message)";
        Logf("WeaponFX: %s - %s did not compile, keeping the previous shader:\n%s", kTargetName[t], p.path, msg);
        strncpy_s(g_Error[t], msg, _TRUNCATE);
        if (err) err->Release();
        if (code) code->Release();
        return false;
    }
    if (err) err->Release();
    ID3D11PixelShader* ps = nullptr;
    const HRESULT hc = g_Dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps);
    const bool usesScene = !isBuiltin && ShaderReads(code->GetBufferPointer(), code->GetBufferSize(), "g_fxScene");
    const bool usesDepth = !isBuiltin && ShaderReads(code->GetBufferPointer(), code->GetBufferSize(), "g_fxDepth");
    code->Release();
    if (ps && !isBuiltin) CachePut(p.path, p.pathTime, ps, usesScene, usesDepth);
    if (FAILED(hc) || !ps) {
        p.failures.fetch_add(1, std::memory_order_relaxed);
        Logf("WeaponFX: %s - CreatePixelShader failed (0x%08X)", kTargetName[t], (unsigned)hc);
        _snprintf_s(g_Error[t], sizeof(g_Error[t]), _TRUNCATE, "CreatePixelShader failed (0x%08X)", (unsigned)hc);
        return false;
    }
    // The flag before the shader: a draw that sees the new shader must not see
    // the old "no scene" and skip the copy it reads.
    p.usesScene.store(usesScene, std::memory_order_release);
    p.usesDepth.store(usesDepth, std::memory_order_release);
    p.isBuiltin.store(isBuiltin, std::memory_order_release);
    Retire(p.ps.exchange(ps, std::memory_order_acq_rel));
    p.compiles.fetch_add(1, std::memory_order_relaxed);
    g_Error[t][0] = 0;
    Logf("WeaponFX: %s - %s compiled%s%s", kTargetName[t], p.path, usesScene ? " (reads the scene)" : "",
         usesDepth ? " (reads depth)" : "");
    return true;
}


// The warm-up queue: shader files the script wants compiled ahead of use.
constexpr int kPrewarmMax = 32;
char g_PrewarmQ[kPrewarmMax][kPathCap] = {};
int g_PrewarmN = 0;
// Progress of the current batch (PrewarmProgress): files queued since the queue was last idle,
// files finished of them, and the one compiling now. Under g_PrewarmLock.
int g_PrewarmTotal = 0, g_PrewarmDone = 0;
char g_PrewarmNow[kPathCap] = {};
SRWLOCK g_PrewarmLock = SRWLOCK_INIT;

// Compiles one file into the cache, unless it is there already.
void PrewarmCompile(const char* path) {
    char* src = nullptr;
    DWORD len = 0;
    FILETIME when = {};
    if (!ReadSource(path, &src, &len, &when)) return;
    bool scene = false, depth = false;
    if (ID3D11PixelShader* have = CacheGet(path, when, &scene, &depth)) {
        have->Release();
        HeapFree(GetProcessHeap(), 0, src);
        return;
    }
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    FolderInclude includes(path);
    const HRESULT hr = g_Compile(src, len, path, nullptr, &includes, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    HeapFree(GetProcessHeap(), 0, src);
    if (err) err->Release();
    if (FAILED(hr) || !code) {
        if (code) code->Release();
        return;   // the real load reports the error
    }
    ID3D11PixelShader* ps = nullptr;
    if (SUCCEEDED(g_Dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps)) && ps) {
        scene = ShaderReads(code->GetBufferPointer(), code->GetBufferSize(), "g_fxScene");
        depth = ShaderReads(code->GetBufferPointer(), code->GetBufferSize(), "g_fxDepth");
        CachePut(path, when, ps, scene, depth);
        ps->Release();
        Logf("WeaponFX: warmed up %s", path);
    }
    code->Release();
}

// Compiles one queued file into the cache, outside g_CompileLock. True when it did something.
// At the lowest thread priority: a warm-up is never urgent, and a compile takes a core for up
// to seconds - at normal priority the game's own threads lost to it (frames dropped while
// the shaders warmed up after a load).
bool PrewarmOne() {
    if (!g_Dev || !g_Compile) return false;
    char path[kPathCap];
    AcquireSRWLockExclusive(&g_PrewarmLock);
    if (g_PrewarmN <= 0) {
        ReleaseSRWLockExclusive(&g_PrewarmLock);
        return false;
    }
    strcpy_s(path, g_PrewarmQ[0]);
    for (int i = 1; i < g_PrewarmN; ++i) strcpy_s(g_PrewarmQ[i - 1], g_PrewarmQ[i]);
    --g_PrewarmN;
    strcpy_s(g_PrewarmNow, path);
    ReleaseSRWLockExclusive(&g_PrewarmLock);

    HANDLE self = GetCurrentThread();
    const int prio = GetThreadPriority(self);
    SetThreadPriority(self, THREAD_PRIORITY_LOWEST);
    PrewarmCompile(path);
    if (prio != THREAD_PRIORITY_ERROR_RETURN) SetThreadPriority(self, prio);

    AcquireSRWLockExclusive(&g_PrewarmLock);
    ++g_PrewarmDone;
    g_PrewarmNow[0] = 0;
    ReleaseSRWLockExclusive(&g_PrewarmLock);
    return true;
}

// Zero when the counters cannot be read - the guard then stays quiet rather
// than tripping on garbage.
ULONGLONG PrivateBytes() {
    PROCESS_MEMORY_COUNTERS_EX pm = {};
    pm.cb = sizeof(pm);
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm))) return 0;
    return pm.PrivateUsage;
}

ULONGLONG g_MemBase = 0;           // private bytes at the last Load (under g_CompileLock)
std::atomic<bool> g_MemTripped{false};

// Under g_CompileLock. Watches the whole process, not just our objects: a leak
// anywhere while the effect runs is reason enough to stop it, and it is the
// one guard that also covers a churn path nobody has thought of yet.
// Both targets go off together: the leak it guards against is in the shared
// copies, not in one shader.
void MemGuardLocked() {
    bool loaded = false;
    for (const Program& p : g_Prog) loaded = loaded || p.path[0];
    if (!loaded || !g_MemBase) return;
    const ULONGLONG now = PrivateBytes();
    if (!now || now <= g_MemBase + kMaxGrowthBytes) return;
    for (Program& p : g_Prog) {
        p.path[0] = 0;
        Retire(p.ps.exchange(nullptr, std::memory_order_acq_rel));
    }
    g_CopiesTripped.store(true, std::memory_order_relaxed);
    g_MemTripped.store(true, std::memory_order_relaxed);
    Logf("WeaponFX: OFF by the memory guard - game private memory %.2f GB, %.2f GB when loaded (limit +%.0f GB)",
         now / 1073741824.0, g_MemBase / 1073741824.0, kMaxGrowthBytes / 1073741824.0);
}

const void* ResourceOf(ID3D11View* v);   // defined with the draw tracking below

// --- sky pass ----------------------------------------------------------------------
// Procedural planets and stars over the sky pixels of the HDR scene (shaders/sky.hlsl).
// Drawn once a frame at the stencil-only clear of the main depth: the world is in
// the colour target and the depth (far plane = 1.0 in the sky), the viewmodel and the
// post effects are still ahead. One full-screen triangle at z = 1 with a LESS_EQUAL
// depth test and no depth write, premultiplied alpha. The camera is read by the pixel
// shader from the engine's view buffer, still bound at PS b1.
constexpr int kSkyFloats = 208;             // 52 float4: see sky.hlsl
float g_SkyData[kSkyFloats] = {};
SRWLOCK g_SkyDataLock = SRWLOCK_INIT;
SRWLOCK g_SkyShaderLock = SRWLOCK_INIT;     // the shaders are swapped by the watcher
ID3D11VertexShader* g_SkyVs = nullptr;
ID3D11PixelShader* g_SkyPs = nullptr;
ID3D11Buffer* g_SkyCb = nullptr;
ID3D11DepthStencilState* g_SkyDss[2] = {};  // 0: LESS_EQUAL at the far plane, 1: no depth test (debug)
ID3D11BlendState* g_SkyBlend = nullptr;
ID3D11RasterizerState* g_SkyRs = nullptr;
char g_SkyPath[MAX_PATH] = {};
FILETIME g_SkyPathTime = {};
std::atomic<bool> g_SkyOn{false};           // shaders named, host data says "draw"
bool g_SkyInside = false;                   // our own draw is in flight: the draw hooks leave it alone
uint32_t g_SkyFrame = ~0u;
LARGE_INTEGER g_SkyT0 = {};
uint32_t g_SkyDrawn = 0, g_SkyNotBound = 0, g_SkyEarly = 0, g_SkyCalls = 0, g_SkyStencilClears = 0, g_SkyOffTick = 0;
unsigned g_SkyLastWrites = 0;
ULONGLONG g_SkyLogAt = 0;

bool SkyStatic() {
    if (g_SkyCb && g_SkyBlend && g_SkyRs && g_SkyDss[0] && g_SkyDss[1]) return true;
    if (!g_Dev) return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = kSkyFloats * 4;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (!g_SkyCb && FAILED(g_Dev->CreateBuffer(&bd, nullptr, &g_SkyCb))) { Logf("WeaponFX: sky - constant buffer failed"); return false; }
    if (!g_SkyBlend) {
        D3D11_BLEND_DESC bl = {};
        D3D11_RENDER_TARGET_BLEND_DESC& rt = bl.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D11_BLEND_ONE;
        rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(g_Dev->CreateBlendState(&bl, &g_SkyBlend))) { Logf("WeaponFX: sky - blend state failed"); return false; }
    }
    if (!g_SkyRs) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(g_Dev->CreateRasterizerState(&rd, &g_SkyRs))) { Logf("WeaponFX: sky - rasterizer state failed"); return false; }
    }
    for (int i = 0; i < 2; ++i) {
        if (g_SkyDss[i]) continue;
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = i == 0 ? TRUE : FALSE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        if (FAILED(g_Dev->CreateDepthStencilState(&dd, &g_SkyDss[i]))) { Logf("WeaponFX: sky - depth state failed"); return false; }
    }
    return true;
}

// Compiles VSMain and PSMain of the sky file and swaps them in. A failure keeps the
// previous pair. Called with g_CompileLock held (SkyLoad and the watcher).
bool SkyCompileLocked() {
    if (!g_Dev || !g_Compile || !g_SkyPath[0]) return false;
    char* src = nullptr;
    DWORD len = 0;
    FILETIME when = {};
    if (!ReadSource(g_SkyPath, &src, &len, &when)) { Logf("WeaponFX: sky - cannot read %s", g_SkyPath); return false; }
    g_SkyPathTime = when;
    ID3DBlob* blob[2] = {};
    const char* entry[2] = { "VSMain", "PSMain" };
    const char* prof[2] = { "vs_5_0", "ps_5_0" };
    bool ok = true;
    for (int i = 0; i < 2 && ok; ++i) {
        ID3DBlob* err = nullptr;
        FolderInclude includes(g_SkyPath);
        const HRESULT hr = g_Compile(src, len, g_SkyPath, nullptr, &includes, entry[i], prof[i], D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                     &blob[i], &err);
        if (FAILED(hr) || !blob[i]) {
            Logf("WeaponFX: sky - %s did not compile (%s), keeping the previous shader:\n%s", g_SkyPath, entry[i],
                 err ? (const char*)err->GetBufferPointer() : "(no message)");
            ok = false;
        }
        if (err) err->Release();
    }
    HeapFree(GetProcessHeap(), 0, src);
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    if (ok) {
        ok = SUCCEEDED(g_Dev->CreateVertexShader(blob[0]->GetBufferPointer(), blob[0]->GetBufferSize(), nullptr, &vs)) &&
             SUCCEEDED(g_Dev->CreatePixelShader(blob[1]->GetBufferPointer(), blob[1]->GetBufferSize(), nullptr, &ps));
        if (!ok) Logf("WeaponFX: sky - creating the shaders failed");
    }
    for (ID3DBlob* b : blob) if (b) b->Release();
    if (!ok) {
        if (vs) vs->Release();
        if (ps) ps->Release();
        return false;
    }
    AcquireSRWLockExclusive(&g_SkyShaderLock);
    ID3D11VertexShader* oldVs = g_SkyVs;
    ID3D11PixelShader* oldPs = g_SkyPs;
    g_SkyVs = vs;
    g_SkyPs = ps;
    ReleaseSRWLockExclusive(&g_SkyShaderLock);
    Retire(oldVs);
    Retire(oldPs);
    Logf("WeaponFX: sky - %s compiled", g_SkyPath);
    return true;
}

void SkyRelease() {
    g_SkyOn.store(false);
    AcquireSRWLockExclusive(&g_SkyShaderLock);
    if (g_SkyVs) { g_SkyVs->Release(); g_SkyVs = nullptr; }
    if (g_SkyPs) { g_SkyPs->Release(); g_SkyPs = nullptr; }
    ReleaseSRWLockExclusive(&g_SkyShaderLock);
    if (g_SkyCb) { g_SkyCb->Release(); g_SkyCb = nullptr; }
    if (g_SkyBlend) { g_SkyBlend->Release(); g_SkyBlend = nullptr; }
    if (g_SkyRs) { g_SkyRs->Release(); g_SkyRs = nullptr; }
    for (ID3D11DepthStencilState*& d : g_SkyDss) if (d) { d->Release(); d = nullptr; }
}

void SkyLog(const char* why) {
    const ULONGLONG nowT = GetTickCount64();
    if (nowT < g_SkyLogAt) return;
    g_SkyLogAt = nowT + 2000;
    Logf("WeaponFX: sky - %s | stencil clears seen %u (hook passes %u), drawn %u, not the screen's pair %u, world not in %u (writes %u)",
         why, g_SkyStencilClears, g_SkyCalls, g_SkyDrawn, g_SkyNotBound, g_SkyEarly, g_SkyLastWrites);
    g_SkyDrawn = g_SkyNotBound = g_SkyEarly = g_SkyCalls = g_SkyStencilClears = 0;
}

void SkyDraw(ID3D11DeviceContext* c) {
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    ++g_SkyCalls;
    g_SkyLastWrites = g_WritesSinceClear;
    if (g_SkyFrame == frame) return;
    // The world must be in: the full clear of the main depth resets this counter, and
    // the world is ~130 depth-writing draws after it. A stencil clear before that is a
    // different pass.
    if (g_WritesSinceClear < 20) { ++g_SkyEarly; SkyLog("world not in"); return; }
    // Drawn into the pair bound now, which has to be the screen's.
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(1, &rtv, &dsv);
    const bool bound = rtv && dsv && g_MainRt && g_MainDsv && ResourceOf(rtv) == g_MainRt && ResourceOf(dsv) == g_MainDsv;
    if (rtv) rtv->Release();
    if (dsv) dsv->Release();
    if (!bound) { ++g_SkyNotBound; SkyLog("bound pair is not the screen's"); return; }
    if (!SkyStatic()) return;

    float data[kSkyFloats];
    AcquireSRWLockShared(&g_SkyDataLock);
    memcpy(data, g_SkyData, sizeof(data));
    ReleaseSRWLockShared(&g_SkyDataLock);
    if (data[1] < 0.5f && data[2] < 0.5f) return;   // no planets and no debug view

    D3D11_VIEWPORT vp = {};
    UINT nvp = 1;
    c->RSGetViewports(&nvp, &vp);
    if (!nvp || vp.Width < 1.0f || vp.Height < 1.0f) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_SkyT0.QuadPart) g_SkyT0 = now;
    data[0] = (float)((double)(now.QuadPart - g_SkyT0.QuadPart) / (g_Freq.QuadPart ? (double)g_Freq.QuadPart : 1.0));
    data[4] = vp.Width; data[5] = vp.Height; data[6] = 1.0f / vp.Width; data[7] = 1.0f / vp.Height;
    const int depthMode = data[14] > 0.5f ? 1 : 0;

    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(c->Map(g_SkyCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData) return;
    memcpy(m.pData, data, sizeof(data));
    c->Unmap(g_SkyCb, 0);

    AcquireSRWLockShared(&g_SkyShaderLock);
    ID3D11VertexShader* vs = g_SkyVs;
    ID3D11PixelShader* ps = g_SkyPs;
    if (vs) vs->AddRef();
    if (ps) ps->AddRef();
    ReleaseSRWLockShared(&g_SkyShaderLock);
    if (!vs || !ps) { if (vs) vs->Release(); if (ps) ps->Release(); return; }

    // Our state in, theirs back after.
    ID3D11VertexShader* sVs = nullptr;
    ID3D11PixelShader* sPs = nullptr;
    ID3D11InputLayout* sIl = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY sTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11BlendState* sBs = nullptr;
    float sBf[4] = {};
    UINT sSm = 0, sRef = 0, sCbFirst = 0, sCbNum = 0;
    ID3D11DepthStencilState* sDs = nullptr;
    ID3D11RasterizerState* sRs = nullptr;
    ID3D11Buffer* sCb = nullptr;
    c->VSGetShader(&sVs, nullptr, nullptr);
    c->PSGetShader(&sPs, nullptr, nullptr);
    c->IAGetInputLayout(&sIl);
    c->IAGetPrimitiveTopology(&sTopo);
    c->OMGetBlendState(&sBs, sBf, &sSm);
    c->OMGetDepthStencilState(&sDs, &sRef);
    c->RSGetState(&sRs);
    ID3D11DeviceContext1* c1 = nullptr;
    const bool sliced = SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) && c1;
    if (sliced) c1->PSGetConstantBuffers1(kCbSlot, 1, &sCb, &sCbFirst, &sCbNum);
    else        c->PSGetConstantBuffers(kCbSlot, 1, &sCb);

    c->VSSetShader(vs, nullptr, 0);
    c->PSSetShader(ps, nullptr, 0);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->OMSetBlendState(g_SkyBlend, nullptr, 0xFFFFFFFFu);
    c->OMSetDepthStencilState(g_SkyDss[depthMode], 0);
    c->RSSetState(g_SkyRs);
    c->PSSetConstantBuffers(kCbSlot, 1, &g_SkyCb);
    g_SkyInside = true;
    c->Draw(3, 0);
    g_SkyInside = false;

    c->VSSetShader(sVs, nullptr, 0);
    c->PSSetShader(sPs, nullptr, 0);
    c->IASetInputLayout(sIl);
    c->IASetPrimitiveTopology(sTopo);
    c->OMSetBlendState(sBs, sBf, sSm);
    c->OMSetDepthStencilState(sDs, sRef);
    c->RSSetState(sRs);
    if (sliced && sCb) c1->PSSetConstantBuffers1(kCbSlot, 1, &sCb, &sCbFirst, &sCbNum);
    else               c->PSSetConstantBuffers(kCbSlot, 1, &sCb);
    if (c1) c1->Release();
    if (sVs) sVs->Release();
    if (sPs) sPs->Release();
    if (sIl) sIl->Release();
    if (sBs) sBs->Release();
    if (sDs) sDs->Release();
    if (sRs) sRs->Release();
    if (sCb) sCb->Release();
    vs->Release();
    ps->Release();

    g_SkyFrame = frame;
    ++g_SkyDrawn;
    char why[96];
    _snprintf_s(why, sizeof(why), _TRUNCATE, "drawing, viewport %.0fx%.0f, depth mode %d", vp.Width, vp.Height, depthMode);
    SkyLog(why);
}

DWORD WINAPI WatchThread(void*) {
    while (WaitForSingleObject(g_Stop, kWatchMs) == WAIT_TIMEOUT) {
        PrewarmOne();   // one queued shader per round, outside the lock
        AcquireSRWLockExclusive(&g_CompileLock);
        Bury(false);
        MemGuardLocked();
        for (int t = 0; t < kTargets; ++t) {
            Program& p = g_Prog[t];
            if (!p.path[0] || strncmp(p.path, "builtin:", 8) == 0) continue;
            WIN32_FILE_ATTRIBUTE_DATA a = {};
            wchar_t w[MAX_PATH];
            if (WidePath(p.path, w, MAX_PATH) && GetFileAttributesExW(w, GetFileExInfoStandard, &a) &&
                CompareFileTime(&a.ftLastWriteTime, &p.pathTime) != 0)
                CompileLocked(t);
        }
        if (g_SkyPath[0]) {
            WIN32_FILE_ATTRIBUTE_DATA a = {};
            wchar_t w[MAX_PATH];
            if (WidePath(g_SkyPath, w, MAX_PATH) && GetFileAttributesExW(w, GetFileExInfoStandard, &a) &&
                CompareFileTime(&a.ftLastWriteTime, &g_SkyPathTime) != 0)
                SkyCompileLocked();
        }
        ReleaseSRWLockExclusive(&g_CompileLock);
    }
    return 0;
}

// Every texture we make per target goes through here. False once the fuse is
// out: past kMaxCreatesPerSecond the targets change shape faster than our
// caches cover, and creating on regardless is the 2026-10-15 leak.
bool CreationAllowed(const char* what) {
    if (g_CopiesTripped.load(std::memory_order_relaxed)) return false;
    const ULONGLONG now = GetTickCount64();
    if (now - g_CreateWindowAt >= 1000) { g_CreateWindowAt = now; g_CreatesInWindow = 0; }
    if (++g_CreatesInWindow > kMaxCreatesPerSecond) {
        g_CopiesTripped.store(true, std::memory_order_relaxed);
        Logf("WeaponFX: copies OFF - %s textures recreated %u times in a second (targets change shape); "
             "reload the shader to retry", what, g_CreatesInWindow);
        return false;
    }
    return true;
}

// The slot holding copies of a source of this shape; creates one (in a free or
// the least recently used slot) when none does. Null when creation failed or
// the fuse is out.
CopySlot* SlotFor(CopySlot* slots, UINT w, UINT h, DXGI_FORMAT src, DXGI_FORMAT texFmt, DXGI_FORMAT view, UINT bind,
                  const char* what) {
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    for (int k = 0; k < kCopySlots; ++k) {
        CopySlot& sl = slots[k];
        if (sl.tex && sl.w == w && sl.h == h && sl.src == src && sl.view == view) { sl.used = frame; return &sl; }
    }
    if (!CreationAllowed(what)) return nullptr;
    CopySlot* pick = nullptr;
    for (int k = 0; k < kCopySlots; ++k)
        if (!slots[k].tex) { pick = &slots[k]; break; }
    if (!pick) {
        pick = &slots[0];
        for (int k = 1; k < kCopySlots; ++k)
            if (slots[k].used < pick->used) pick = &slots[k];
    }
    // Render thread only, never published: released directly (see CopySlot).
    if (pick->srv) pick->srv->Release();
    if (pick->tex) pick->tex->Release();
    *pick = CopySlot{};
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = texFmt;
    td.SampleDesc = { 1, 0 };
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind;
    D3D11_SHADER_RESOURCE_VIEW_DESC srd = {};
    srd.Format = view;
    srd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srd.Texture2D.MipLevels = 1;
    if (FAILED(g_Dev->CreateTexture2D(&td, nullptr, &pick->tex)) || !pick->tex ||
        FAILED(g_Dev->CreateShaderResourceView(pick->tex, &srd, &pick->srv)) || !pick->srv) {
        if (pick->tex) { pick->tex->Release(); pick->tex = nullptr; }
        return nullptr;
    }
    pick->w = w;
    pick->h = h;
    pick->src = src;
    pick->view = view;
    pick->used = frame;
    g_CopyCreates.fetch_add(1, std::memory_order_relaxed);
    Logf("WeaponFX: %s copy %ux%u format %d (view %d) in slot %d", what, w, h, (int)src, (int)view,
         (int)(pick - slots));
    return pick;
}

void ReleaseSlots(CopySlot* slots) {
    for (int k = 0; k < kCopySlots; ++k) {
        if (slots[k].srv) slots[k].srv->Release();
        if (slots[k].tex) slots[k].tex->Release();
        slots[k] = CopySlot{};
    }
}

// GPU cost watch: timestamps around every weapon draw we handle (our pass
// and its depth pass), summed per frame on the GPU's clock, read back a few
// frames later without stalling, logged as ms per frame every 5 s. It tells
// "the effect is heavy" from "something else costs frames" with a number.
constexpr int kTimerRing = 4;            // frames in flight before a readback
constexpr int kTimerPairs = 48;          // weapon draws timed per frame; the rest are not
// What a pair timed: the weapon draw (ours, its depth pass, and a copy it
// had to make first), or a copy made at another draw (the hands, the scene
// before the weapon). Pairs do not nest: a copy inside a timed draw is the
// draw's.
// kTimeIdle: an empty pair right before each copy. It reads ~0 while a lone
// depth clear reads 0.5 ms, at our first viewmodel draw and next to the game's
// own stencil clear alike (2026-10-16): the driver waits for the GPU to go idle
// before a clear or a copy, and the pair takes in the game's work still in
// flight. So the copies figure is an upper bound, not their cost; the copy it
// replaced read 0.86 ms, and the difference is the real saving.
enum TimerWhat : uint8_t { kTimeDraw, kTimeCopy, kTimeIdle, kTimeKinds };
struct TimerFrame {
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* ts[kTimerPairs * 2] = {};
    uint8_t what[kTimerPairs] = {};
    int pairs = 0;
    bool open = false, pending = false;
};
TimerFrame g_Timer[kTimerRing];
int g_TimerCur = 0;
bool g_TimerBroken = false;
bool g_TimerNested = false;               // a pair is open
double g_TimerMsSum[kTimeKinds] = {};
uint32_t g_TimerFrames = 0, g_TimerDrawsSum = 0, g_TimerDupsSum = 0;
ULONGLONG g_TimerNext = 0;

// Weapon draws that repeat the previous one exactly: same geometry buffers and
// offsets, same index buffer, same VS constant buffers, same arguments (the
// host's key). The engine issues some meshes twice; counted, not skipped.
struct DrawSig { const void* p[8]; UINT off[4]; uint64_t key; };
DrawSig g_LastSig = {};
uint32_t g_LastSigFrame = ~0u;
uint32_t g_FrameDups = 0;

DrawSig SigOf(ID3D11DeviceContext* c, uint64_t key) {
    DrawSig d = {};
    ID3D11Buffer* vb[3] = {};
    UINT stride[3] = {}, off[3] = {};
    c->IAGetVertexBuffers(0, 3, vb, stride, off);
    for (int k = 0; k < 3; ++k) { d.p[k] = vb[k]; d.off[k] = off[k]; if (vb[k]) vb[k]->Release(); }
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN;
    c->IAGetIndexBuffer(&ib, &f, &d.off[3]);
    d.p[3] = ib;
    if (ib) ib->Release();
    ID3D11Buffer* cb[4] = {};
    c->VSGetConstantBuffers(0, 4, cb);
    for (int k = 0; k < 4; ++k) { d.p[4 + k] = cb[k]; if (cb[k]) cb[k]->Release(); }
    d.key = key;
    return d;
}

void TimerReleaseAll() {
    for (TimerFrame& t : g_Timer) {
        if (t.disjoint) t.disjoint->Release();
        for (ID3D11Query*& q : t.ts) { if (q) q->Release(); q = nullptr; }
        t = TimerFrame{};
    }
}

bool TimerMake(TimerFrame& t) {
    if (t.disjoint) return true;
    D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
    if (FAILED(g_Dev->CreateQuery(&qd, &t.disjoint))) return false;
    qd.Query = D3D11_QUERY_TIMESTAMP;
    for (ID3D11Query*& q : t.ts)
        if (FAILED(g_Dev->CreateQuery(&qd, &q))) return false;
    return true;
}

// Around one weapon draw. -1 = not timed (this frame's set full or not read
// back yet, or the timer is broken).
int TimerOpen(ID3D11DeviceContext* c, TimerWhat what) {
    if (g_DebugBits.load(std::memory_order_relaxed) & kDbgNoTimers) return -1;
    if (g_TimerBroken || g_TimerNested || c != g_TrackCtx) return -1;
    TimerFrame& t = g_Timer[g_TimerCur];
    if (t.pending) return -1;
    if (!t.open) {
        if (!TimerMake(t)) { g_TimerBroken = true; TimerReleaseAll(); Logf("WeaponFX: GPU timer unavailable"); return -1; }
        c->Begin(t.disjoint);
        t.open = true;
        t.pairs = 0;
    }
    if (t.pairs >= kTimerPairs) return -1;
    c->End(t.ts[t.pairs * 2]);
    t.what[t.pairs] = what;
    g_TimerNested = true;
    return t.pairs++;
}

void TimerClose(ID3D11DeviceContext* c, int idx) {
    if (idx < 0) return;
    c->End(g_Timer[g_TimerCur].ts[idx * 2 + 1]);
    g_TimerNested = false;
}

// Around a copy; closes on scope exit, so an early return still closes it.
struct TimedCopy {
    ID3D11DeviceContext* c;
    int idx;
    explicit TimedCopy(ID3D11DeviceContext* ctx) : c(ctx), idx(-1) {
        TimerClose(c, TimerOpen(c, kTimeIdle));
        idx = TimerOpen(c, kTimeCopy);
    }
    ~TimedCopy() { TimerClose(c, idx); }
};

// At the frame boundary: close this frame's set, read back what is ready.
void TimerFrameEnd(ID3D11DeviceContext* c) {
    if (g_TimerBroken || !c) return;
    TimerFrame& cur = g_Timer[g_TimerCur];
    if (cur.open) {
        c->End(cur.disjoint);
        cur.open = false;
        cur.pending = true;
        g_TimerDupsSum += g_FrameDups;
    }
    g_FrameDups = 0;
    g_TimerCur = (g_TimerCur + 1) % kTimerRing;
    for (TimerFrame& t : g_Timer) {
        if (!t.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        if (c->GetData(t.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        t.pending = false;
        if (dj.Disjoint || !dj.Frequency) continue;
        uint64_t ticks[kTimeKinds] = {};
        uint32_t draws = 0;
        bool ok = true;
        for (int k = 0; k < t.pairs && ok; ++k) {
            UINT64 a = 0, b = 0;
            ok = c->GetData(t.ts[k * 2], &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                 c->GetData(t.ts[k * 2 + 1], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
            if (ok && b > a) ticks[t.what[k]] += b - a;
            if (t.what[k] == kTimeDraw) ++draws;
        }
        if (!ok) continue;
        for (int k = 0; k < kTimeKinds; ++k) g_TimerMsSum[k] += (double)ticks[k] * 1000.0 / (double)dj.Frequency;
        g_TimerDrawsSum += draws;
        ++g_TimerFrames;
    }
    const ULONGLONG now = GetTickCount64();
    if (now >= g_TimerNext && g_TimerFrames) {
        g_TimerNext = now + 5000;
        Logf("WeaponFX: GPU cost - weapon draws %.3f ms/frame (%.1f draws/frame, exact repeats of the previous draw %.1f/frame), "
             "copies at other draws %.3f ms/frame (an empty pair before each %.3f), over %u frames",
             g_TimerMsSum[kTimeDraw] / g_TimerFrames, (double)g_TimerDrawsSum / g_TimerFrames,
             (double)g_TimerDupsSum / g_TimerFrames, g_TimerMsSum[kTimeCopy] / g_TimerFrames,
             g_TimerMsSum[kTimeIdle] / g_TimerFrames, g_TimerFrames);
        for (double& m : g_TimerMsSum) m = 0.0;
        g_TimerFrames = g_TimerDrawsSum = g_TimerDupsSum = 0;
    }
}

// Copies the bound render target into a scene slot. False (and the old copy
// kept) when the target is of a shape we do not copy - the effect then reads
// black or stale.
// `from`: a target to copy instead of the bound one (the bisect's, by address).
bool CopyScene(ID3D11DeviceContext* c, CopySlot* slots = nullptr, ID3D11Resource* from = nullptr) {
    if (!slots) slots = g_SceneSlots[g_SceneParity];
    D3D11_RENDER_TARGET_VIEW_DESC vd = {};
    ID3D11Resource* res = nullptr;
    if (from) {
        from->AddRef();
        res = from;
    } else {
        ID3D11RenderTargetView* rtv = nullptr;
        c->OMGetRenderTargets(1, &rtv, nullptr);
        if (!rtv) { g_SceneSkips.fetch_add(1, std::memory_order_relaxed); return false; }
        rtv->GetDesc(&vd);
        rtv->GetResource(&res);
        rtv->Release();
    }
    ID3D11Texture2D* src = nullptr;
    if (res) { res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&src); res->Release(); }
    if (!src) { g_SceneSkips.fetch_add(1, std::memory_order_relaxed); return false; }
    D3D11_TEXTURE2D_DESC sd = {};
    src->GetDesc(&sd);
    if (from) vd.Format = sd.Format;
    // One mip, one slice: what a screen target is. Anything else is a target we
    // do not understand, and copying part of it would be the wrong picture.
    if (sd.MipLevels != 1 || sd.ArraySize != 1 || vd.Format == DXGI_FORMAT_UNKNOWN) {
        src->Release();
        g_SceneSkips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    CopySlot* sl = SlotFor(slots, sd.Width, sd.Height, sd.Format, sd.Format, vd.Format,
                           D3D11_BIND_SHADER_RESOURCE, "scene");
    if (!sl) {
        src->Release();
        g_SceneSkips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    {
        TimedCopy tc(c);
        if (sd.SampleDesc.Count > 1) c->ResolveSubresource(sl->tex, 0, src, 0, vd.Format);
        else                         c->CopyResource(sl->tex, src);
    }
    src->Release();
    g_SceneTex = sl->tex;
    g_SceneSrv = sl->srv;
    g_SceneCopies.fetch_add(1, std::memory_order_relaxed);
    if (g_Trace == 2)
        Logf("WeaponFX: trace #%d run %d scene copy of %p %ux%u fmt %d into view %p", g_DbgDrawIdx - 1, g_Run, (void*)src, sd.Width,
             sd.Height, (int)sd.Format, (void*)sl->srv);
    return true;
}

// A depth format's typeless family (what our copy is made as - CopyResource
// needs the same family, and a depth format cannot be a shader resource) and
// the view that reads its depth. UNKNOWN for anything else.
void DepthFormats(DXGI_FORMAT f, DXGI_FORMAT* tex, DXGI_FORMAT* view) {
    switch (f) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
        *tex = DXGI_FORMAT_R24G8_TYPELESS; *view = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; return;
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS:
        *tex = DXGI_FORMAT_R32_TYPELESS; *view = DXGI_FORMAT_R32_FLOAT; return;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS:
        *tex = DXGI_FORMAT_R32G8X24_TYPELESS; *view = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; return;
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
        *tex = DXGI_FORMAT_R16_TYPELESS; *view = DXGI_FORMAT_R16_UNORM; return;
    default:
        *tex = *view = DXGI_FORMAT_UNKNOWN; return;
    }
}

// Copies the bound depth target into g_DepthTex. Multisampled depth cannot be
// resolved by the API and is skipped - the effect then sees no depth.
bool CopyDepthFrom(ID3D11DepthStencilView* dsv, ID3D11DeviceContext* c, CopySlot* slots = g_DepthSlots) {
    if (!dsv) { g_DepthSkips.fetch_add(1, std::memory_order_relaxed); return false; }
    ID3D11Resource* res = nullptr;
    dsv->GetResource(&res);
    ID3D11Texture2D* src = nullptr;
    if (res) { res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&src); res->Release(); }
    if (!src) { g_DepthSkips.fetch_add(1, std::memory_order_relaxed); return false; }
    D3D11_TEXTURE2D_DESC sd = {};
    src->GetDesc(&sd);
    DXGI_FORMAT texFmt, viewFmt;
    DepthFormats(sd.Format, &texFmt, &viewFmt);
    if (sd.MipLevels != 1 || sd.ArraySize != 1 || sd.SampleDesc.Count != 1 || texFmt == DXGI_FORMAT_UNKNOWN) {
        src->Release();
        g_DepthSkips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // A depth-stencil binding as well, though it is never bound as one:
    // copying out of a depth target into a plain texture is not something
    // every driver does.
    CopySlot* sl = SlotFor(slots, sd.Width, sd.Height, sd.Format, texFmt, viewFmt,
                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, "depth");
    if (!sl) {
        src->Release();
        g_DepthSkips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    {
        TimedCopy tc(c);
        c->CopyResource(sl->tex, src);
    }
    src->Release();
    g_DepthTex = sl->tex;
    g_DepthSrv = sl->srv;
    g_DepthCopies.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// What BeforeDraw asks of the bound state, asked once per draw: the same
// target, depth target and vertex buffer were read two to four times on each
// of ~400 draws a frame, each read a runtime call plus reference counts
// (2026-10-16, the CPU cost line). Open only inside BeforeDraw, which sets no
// state; Draw changes the targets for its passes, so it reads them fresh.
// Keyed by the context: a deferred one passes straight through. Render thread
// only, as the run tracking it serves.
enum : unsigned { kSnapRt = 1, kSnapDsv = 2, kSnapVb = 4, kSnapDs = 8 };
struct DrawSnap {
    ID3D11DeviceContext* ctx = nullptr;   // nullptr = closed
    unsigned have = 0;
    const void* rt = nullptr;
    const void* dsv = nullptr;
    const void* vb0 = nullptr;
    bool tested = false;
    unsigned ds = 0;   // DsBits of the bound state
};
DrawSnap g_Snap;

// What a depth-stencil state does, by its pointer. The objects are immutable,
// so the description is read once per state instead of on every draw (two
// runtime calls and a reference count each, ~600 draws a frame). A slot whose
// state was freed and its address reused would answer wrongly; the game keeps
// its states for the session, and a wrong answer costs one frame's counters.
enum : unsigned { kDsPresent = 1, kDsTest = 2, kDsWrite = 4, kDsStencilWrite = 8 };
constexpr int kDsCache = 64;
struct DsSlot { const void* state; unsigned bits; };
DsSlot g_DsCache[kDsCache] = {};
int g_DsCacheNext = 0;
std::atomic<uint32_t> g_DsCacheMisses{0};

unsigned DsBitsOf(const D3D11_DEPTH_STENCIL_DESC& dd) {
    unsigned b = kDsPresent;
    if (dd.DepthEnable) b |= kDsTest;
    if (dd.DepthEnable && dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL) b |= kDsWrite;
    const D3D11_DEPTH_STENCILOP_DESC& f = dd.FrontFace;
    const D3D11_DEPTH_STENCILOP_DESC& k = dd.BackFace;
    if (dd.StencilEnable && dd.StencilWriteMask &&
        (f.StencilPassOp != D3D11_STENCIL_OP_KEEP || f.StencilFailOp != D3D11_STENCIL_OP_KEEP ||
         f.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP || k.StencilPassOp != D3D11_STENCIL_OP_KEEP ||
         k.StencilFailOp != D3D11_STENCIL_OP_KEEP || k.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP))
        b |= kDsStencilWrite;
    return b;
}

struct SnapScope {
    explicit SnapScope(ID3D11DeviceContext* c) { g_Snap.ctx = c; g_Snap.have = 0; }
    ~SnapScope() { g_Snap.ctx = nullptr; }
};

bool SnapHas(ID3D11DeviceContext* c, unsigned bit) { return g_Snap.ctx == c && (g_Snap.have & bit); }

const void* BoundVb0(ID3D11DeviceContext* c) {
    if (SnapHas(c, kSnapVb)) return g_Snap.vb0;
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, offset = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
    if (vb) vb->Release();   // only the address is kept
    if (g_Snap.ctx == c) { g_Snap.vb0 = vb; g_Snap.have |= kSnapVb; }
    return vb;
}

// A view's resource, by the view's pointer: views are immutable too, and the
// GetResource and Release pair is half of what reading a bound target costs.
// Same reuse caveat as the state cache. Render thread.
constexpr int kViewCache = 32;
struct ViewSlot { const void* view; const void* res; };
ViewSlot g_ViewCache[kViewCache] = {};
int g_ViewCacheNext = 0;

const void* ResourceOf(ID3D11View* v) {
    if (!v) return nullptr;
    for (const ViewSlot& e : g_ViewCache)
        if (e.view == v) return e.res;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (r) r->Release();   // compared only
    g_ViewCache[g_ViewCacheNext] = { v, r };
    g_ViewCacheNext = (g_ViewCacheNext + 1) % kViewCache;
    return r;
}

// The bound depth-stencil state's kDs* bits, 0 with none bound. Render thread.
unsigned DsBits(ID3D11DeviceContext* c) {
    if (SnapHas(c, kSnapDs)) return g_Snap.ds;
    ID3D11DepthStencilState* ds = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&ds, &ref);
    unsigned bits = 0;
    if (ds) {
        ds->Release();   // only the address is kept, as a key
        for (const DsSlot& e : g_DsCache)
            if (e.state == ds) { bits = e.bits; break; }
        if (!bits) {
            D3D11_DEPTH_STENCIL_DESC dd = {};
            ds->GetDesc(&dd);
            bits = DsBitsOf(dd);
            g_DsCache[g_DsCacheNext] = { ds, bits };
            g_DsCacheNext = (g_DsCacheNext + 1) % kDsCache;
            g_DsCacheMisses.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (g_Snap.ctx == c) { g_Snap.ds = bits; g_Snap.tested = (bits & kDsTest) != 0; g_Snap.have |= kSnapDs; }
    return bits;
}

const void* BoundDsvResource(ID3D11DeviceContext* c) {
    if (SnapHas(c, kSnapDsv)) return g_Snap.dsv;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(0, nullptr, &dsv);
    const void* r = ResourceOf(dsv);
    if (dsv) dsv->Release();
    if (g_Snap.ctx == c) { g_Snap.dsv = r; g_Snap.have |= kSnapDsv; }
    return r;
}

const void* BoundRtResource(ID3D11DeviceContext* c) {
    if (SnapHas(c, kSnapRt)) return g_Snap.rt;
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    const void* r = ResourceOf(rtv);
    if (rtv) rtv->Release();
    if (g_Snap.ctx == c) { g_Snap.rt = r; g_Snap.have |= kSnapRt; }
    return r;
}

uint32_t RtWidth(ID3D11DeviceContext* c) {
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return 0;
    ID3D11Resource* r = nullptr;
    rtv->GetResource(&r);
    rtv->Release();
    ID3D11Texture2D* t = nullptr;
    if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t); r->Release(); }
    if (!t) return 0;
    D3D11_TEXTURE2D_DESC d = {};
    t->GetDesc(&d);
    t->Release();
    return d.Width;
}

bool InSet(const VmMesh* set, int n, const void* vb, uint64_t key) {
    if (!vb || !key) return false;
    for (int k = 0; k < n; ++k)
        if (set[k].vb == vb && set[k].key == key) return true;
    return false;
}

bool CopyDepth(ID3D11DeviceContext* c) {
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(0, nullptr, &dsv);
    const bool ok = CopyDepthFrom(dsv, c);
    if (dsv) dsv->Release();
    return ok;
}

// Both copies, whichever the shader reads, and the bookkeeping after.
std::atomic<uint32_t> g_CopyEvents{0};

void Hold(ID3D11ShaderResourceView*& held, ID3D11ShaderResourceView* v) {
    if (held == v) return;
    if (v) v->AddRef();
    if (held) held->Release();
    held = v;
}

void CopyNow(ID3D11DeviceContext* c, uint32_t frame) {
    g_CopyEvents.fetch_add(1, std::memory_order_relaxed);
    // The scene copy is not taken here: the hands' pieces drawn in this run
    // before the weapon would be missing from it, and the see-through weapon
    // in front of them showed the black behind them (the world is never drawn
    // there - the hands are in the depth prepass). CopyBeforeWeapon takes it.
    // At the run's start, unless the main depth was cleared and nothing wrote
    // it since: then it holds only the far plane, and the copy taken at that
    // clear (the world's depth) stays.
    if (g_DepthClearFrame != frame || g_WritesSinceClear)
        g_DepthReady = AnyDepth() && CopyDepth(c);
    g_SceneFrame = frame;
}

// No per-run list from last frame here: turning right adds two runs before
// the viewmodel and moves the later ones, and in that one frame last frame's
// list missed the weapon - 3 black frames in 5 s of turning, all at the
// switch (ring, 2026-10-16). Everything from the copied run on is the
// viewmodel's.
bool InVmRun(uint32_t frame) {
    return g_TrackFrame == frame && g_CopiedRun >= 0 && g_Run >= g_CopiedRun && g_Run < kMaxRuns &&
           g_SceneFrame == frame;
}

// Blink watch: frames where a screen-size weapon draw under a scene reader
// had no copy of this frame. "outside" - not in a viewmodel run (the
// prediction missed); "stale" - in one, but no copy was taken yet this frame,
// so the texture still held last frame's late copy. One line per second when
// either is non-zero. Render thread.
uint32_t g_BlinkFrame = ~0u, g_BlinkFrames = 0, g_BlinkOutside = 0, g_BlinkStale = 0;
// Frames where the weapon in hands reached the depth prepass and we dropped
// it - the engine side missed taking it out of the depth pass that frame. A miss we do not catch leaves the
// world undrawn under the weapon: a black frame.
uint32_t g_FramePrepassDrops = 0, g_PrepassFrames = 0;
int g_BlinkLastRun = -1, g_BlinkLastPredicted = -1;
ULONGLONG g_BlinkNext = 0;

// covered: the viewmodel was missed, and the draw got the last good copy
// (EnsureCopies) - still counted as "outside", so a miss stays visible in
// the log even when the picture no longer shows it.
void NoteWeaponDraw(ID3D11DeviceContext* c, bool copies, bool covered) {
    if (!g_MainRt || BoundRtResource(c) != g_MainRt) return;
    // Marked draws before the viewmodel are other weapons; they read no copy by design.
    if (g_PredictedRun < 0 || g_Run < g_PredictedRun) return;
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    const bool fresh = g_BlinkFrame != frame;
    if (fresh) { g_BlinkFrame = frame; ++g_BlinkFrames; }
    if (covered && g_CoveredFrame != frame) {
        g_CoveredFrame = frame;
        ++g_CoveredWindow;
        g_CoveredFrames.fetch_add(1, std::memory_order_relaxed);
    }
    static uint32_t s_markedFrame = ~0u;
    if (s_markedFrame != frame) {
        if (!copies || covered) { ++g_BlinkOutside; s_markedFrame = frame; g_BlinkLastRun = g_Run; g_BlinkLastPredicted = g_PredictedRun; }
        else if (g_SceneDoneFrame != frame) { ++g_BlinkStale; s_markedFrame = frame; g_BlinkLastRun = g_Run; g_BlinkLastPredicted = g_PredictedRun; }
    }
    const ULONGLONG now = GetTickCount64();
    if (now < g_BlinkNext) return;
    g_BlinkNext = now + 1000;
    if (g_BlinkOutside || g_BlinkStale || g_PrepassFrames)
        Logf("WeaponFX: blink watch - %u frames, outside the viewmodel run %u (covered by the last good copy %u), stale copy %u, weapon in the prepass %u (last: run %d, predicted %d)",
             g_BlinkFrames, g_BlinkOutside, g_CoveredWindow, g_BlinkStale, g_PrepassFrames, g_BlinkLastRun, g_BlinkLastPredicted);
    g_BlinkFrames = g_BlinkOutside = g_BlinkStale = g_PrepassFrames = g_CoveredWindow = 0;
}


// --- frame ring (debug: FrameRing on|off|dump) -------------------------------
// The last ~5 s of the scene copy the weapon read, 160x90 each, on the GPU:
// the full copy goes into mip 0 of a mipped texture, GenerateMips, and mip 4
// lands in one slice of an array. Made once on "on", freed on "off" and in
// Shutdown - nothing is created per frame. "dump" (done at the next present,
// on the render thread) maps the ring once, writes the frames whose weapon
// area turns black and their neighbours as .ppm, and a .csv of every frame,
// to the folder given by SetDumpDir.
constexpr UINT kRingW = 160, kRingH = 90, kRingSlices = 1536;   // 5 s at 300 fps
constexpr UINT kRingMip = 4;                                     // 2560 / 16 = 160
struct RingMeta { uint32_t frame; int run, predicted, copiedRun; uint32_t copyDraw, ourDraw; bool copies, fresh; };
ID3D11Texture2D* g_RingTex = nullptr;    // kRingSlices x kRingW x kRingH
ID3D11Texture2D* g_RingMipTex = nullptr; // the source size with kRingMip+1 levels
ID3D11ShaderResourceView* g_RingMipSrv = nullptr;
UINT g_RingSrcW = 0, g_RingSrcH = 0;
DXGI_FORMAT g_RingFmt = DXGI_FORMAT_UNKNOWN;
RingMeta g_RingMeta[kRingSlices] = {};
uint32_t g_RingHead = 0, g_RingCount = 0, g_RingLastFrame = ~0u;
std::atomic<int> g_RingState{0};
std::atomic<uint32_t> g_LateStarts{0};
std::atomic<uint32_t> g_VbOnlyRefused{0};   // fallback starts refused: the weapon's vertex buffer, no mark
uint32_t g_VbOnlyFrame = ~0u;               // counted once per frame
ULONGLONG g_VbOnlyLogAt = 0;                // logged once per second
ULONGLONG g_LateLogAt = 0;   // viewmodel starts by the fallback (see BeforeDraw)   // 0 off, 1 on, 2 dump wanted
uint32_t g_LastCopyDraw = 0;       // draw index of this frame's scene copy

void RingRelease() {
    if (g_RingMipSrv) { g_RingMipSrv->Release(); g_RingMipSrv = nullptr; }
    if (g_RingMipTex) { g_RingMipTex->Release(); g_RingMipTex = nullptr; }
    if (g_RingTex) { g_RingTex->Release(); g_RingTex = nullptr; }
    g_RingSrcW = g_RingSrcH = 0;
    g_RingFmt = DXGI_FORMAT_UNKNOWN;
    g_RingHead = g_RingCount = 0;
}

// The mip texture for one source shape; the ring keeps the format of the
// first source. False (and nothing recorded) for anything else.
bool RingPrepare(const D3D11_TEXTURE2D_DESC& sd) {
    if (g_RingMipTex && sd.Width == g_RingSrcW && sd.Height == g_RingSrcH && sd.Format == g_RingFmt) return true;
    if (g_RingTex && sd.Format != g_RingFmt) return false;
    if (sd.Width < (kRingW << kRingMip) || sd.Height < (kRingH << kRingMip)) return false;
    if (g_RingMipSrv) { g_RingMipSrv->Release(); g_RingMipSrv = nullptr; }
    if (g_RingMipTex) { g_RingMipTex->Release(); g_RingMipTex = nullptr; }
    D3D11_TEXTURE2D_DESC md = {};
    md.Width = sd.Width;
    md.Height = sd.Height;
    md.MipLevels = kRingMip + 1;
    md.ArraySize = 1;
    md.Format = sd.Format;
    md.SampleDesc.Count = 1;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    md.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(g_Dev->CreateTexture2D(&md, nullptr, &g_RingMipTex)) || !g_RingMipTex ||
        FAILED(g_Dev->CreateShaderResourceView(g_RingMipTex, nullptr, &g_RingMipSrv)) || !g_RingMipSrv) {
        Logf("WeaponFX: ring - mip texture %ux%u format %d failed", sd.Width, sd.Height, (int)sd.Format);
        RingRelease();
        g_RingState.store(0);
        return false;
    }
    if (!g_RingTex) {
        D3D11_TEXTURE2D_DESC rd = {};
        rd.Width = kRingW;
        rd.Height = kRingH;
        rd.MipLevels = 1;
        rd.ArraySize = kRingSlices;
        rd.Format = sd.Format;
        rd.SampleDesc.Count = 1;
        rd.Usage = D3D11_USAGE_DEFAULT;
        rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_Dev->CreateTexture2D(&rd, nullptr, &g_RingTex)) || !g_RingTex) {
            Logf("WeaponFX: ring - %u slices failed", kRingSlices);
            RingRelease();
            g_RingState.store(0);
            return false;
        }
        Logf("WeaponFX: ring - %u frames of %ux%u, format %d", kRingSlices, kRingW, kRingH, (int)sd.Format);
    }
    g_RingSrcW = sd.Width;
    g_RingSrcH = sd.Height;
    g_RingFmt = sd.Format;
    return true;
}

// Once a frame, at the first screen-size weapon draw: what the copy holds.
void RingRecord(ID3D11DeviceContext* c, ID3D11ShaderResourceView* scene, const RingMeta& meta) {
    if (g_RingState.load(std::memory_order_relaxed) != 1 || g_RingLastFrame == meta.frame) return;
    g_RingLastFrame = meta.frame;
    const uint32_t slot = g_RingHead;
    g_RingMeta[slot] = meta;
    g_RingHead = (g_RingHead + 1) % kRingSlices;
    if (g_RingCount < kRingSlices) ++g_RingCount;
    if (!scene) return;   // no copy bound: the meta says so, the slice keeps old pixels
    ID3D11Resource* r = nullptr;
    scene->GetResource(&r);
    ID3D11Texture2D* t = nullptr;
    if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t); r->Release(); }
    if (!t) return;
    D3D11_TEXTURE2D_DESC sd = {};
    t->GetDesc(&sd);
    if (sd.SampleDesc.Count == 1 && sd.MipLevels == 1 && RingPrepare(sd)) {
        c->CopySubresourceRegion(g_RingMipTex, 0, 0, 0, 0, t, 0, nullptr);
        c->GenerateMips(g_RingMipSrv);
        c->CopySubresourceRegion(g_RingTex, D3D11CalcSubresource(0, slot, 1), 0, 0, 0, g_RingMipTex, kRingMip, nullptr);
    }
    t->Release();
}

// R11G11B10_FLOAT channel: no sign, 5-bit exponent, `mant`-bit mantissa.
float UnpackSmallFloat(uint32_t v, int mant) {
    const uint32_t e = (v >> mant) & 31, m = v & ((1u << mant) - 1);
    if (e == 0) return (float)m / (float)(1u << mant) / 16384.0f;
    if (e == 31) return 65504.0f;
    return ldexpf(1.0f + (float)m / (float)(1u << mant), (int)e - 15);
}

uint8_t ToByte(float x) {
    x = x / (1.0f + x);   // a plain tone curve: the copy is HDR
    x = x < 0 ? 0 : (x > 1 ? 1 : x);
    return (uint8_t)(powf(x, 1.0f / 2.2f) * 255.0f + 0.5f);
}

char g_DumpDir[MAX_PATH] = {};   // control thread writes it before a dump is asked for

void RingDump(ID3D11DeviceContext* c) {
    if (!g_RingTex || !g_RingCount) { Logf("WeaponFX: ring - nothing recorded"); return; }
    if (g_RingFmt != DXGI_FORMAT_R11G11B10_FLOAT && g_RingFmt != DXGI_FORMAT_R8G8B8A8_UNORM) {
        Logf("WeaponFX: ring - format %d not decoded", (int)g_RingFmt);
        return;
    }
    D3D11_TEXTURE2D_DESC sd = {};
    g_RingTex->GetDesc(&sd);
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_Dev->CreateTexture2D(&sd, nullptr, &st)) || !st) { Logf("WeaponFX: ring - staging failed"); return; }
    c->CopyResource(st, g_RingTex);
    // The host's folder: a manual-mapped module has no path of its own to go by.
    const char* dir = g_DumpDir;
    wchar_t wdir[MAX_PATH];
    if (WidePath(dir, wdir, MAX_PATH)) CreateDirectoryW(wdir, nullptr);
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\frames.csv", dir);
    FILE* csv = nullptr;
    wchar_t wcsv[MAX_PATH];
    if (!WidePath(path, wcsv, MAX_PATH) || _wfopen_s(&csv, wcsv, L"w") != 0) csv = nullptr;
    if (csv) fprintf(csv, "order,frame,run,predicted,copiedRun,copyDraw,ourDraw,copies,fresh,blackPct\n");
    static float s_black[kRingSlices];
    static uint8_t s_rgb[kRingW * kRingH * 3];
    const uint32_t first = (g_RingHead + kRingSlices - g_RingCount) % kRingSlices;
    // Pass 1: how black the weapon's part of the picture (right half, lower
    // two thirds) is in each frame.
    for (uint32_t i = 0; i < g_RingCount; ++i) {
        const uint32_t slot = (first + i) % kRingSlices;
        D3D11_MAPPED_SUBRESOURCE m = {};
        s_black[i] = -1.0f;
        if (FAILED(c->Map(st, D3D11CalcSubresource(0, slot, 1), D3D11_MAP_READ, 0, &m)) || !m.pData) continue;
        uint32_t black = 0, n = 0;
        for (UINT y = kRingH / 3; y < kRingH; ++y) {
            const uint32_t* row = (const uint32_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
            for (UINT x = kRingW / 2; x < kRingW; ++x, ++n) {
                const uint32_t v = g_RingFmt == DXGI_FORMAT_R11G11B10_FLOAT ? row[x] : (row[x] & 0x00FFFFFFu);
                if (v == 0) ++black;
            }
        }
        c->Unmap(st, D3D11CalcSubresource(0, slot, 1));
        s_black[i] = n ? 100.0f * (float)black / (float)n : 0.0f;
        const RingMeta& mt = g_RingMeta[slot];
        if (csv)
            fprintf(csv, "%u,%u,%d,%d,%d,%u,%u,%d,%d,%.1f\n", i, mt.frame, mt.run, mt.predicted, mt.copiedRun, mt.copyDraw,
                    mt.ourDraw, (int)mt.copies, (int)mt.fresh, s_black[i]);
    }
    if (csv) fclose(csv);
    // Pass 2: frames clearly blacker than both neighbours, two frames around
    // each; at most 40 files.
    int written = 0, spikes = 0;
    for (uint32_t i = 0; i < g_RingCount && written < 40; ++i) {
        const float b = s_black[i];
        const float prev = i ? s_black[i - 1] : b, next = i + 1 < g_RingCount ? s_black[i + 1] : b;
        if (b < 0 || b < prev + 10.0f || b < next + 10.0f) continue;
        ++spikes;
        for (uint32_t j = i >= 2 ? i - 2 : 0; j <= i + 2 && j < g_RingCount && written < 40; ++j) {
            const uint32_t slot = (first + j) % kRingSlices;
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (FAILED(c->Map(st, D3D11CalcSubresource(0, slot, 1), D3D11_MAP_READ, 0, &m)) || !m.pData) continue;
            for (UINT y = 0; y < kRingH; ++y) {
                const uint32_t* row = (const uint32_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
                for (UINT x = 0; x < kRingW; ++x) {
                    const uint32_t v = row[x];
                    uint8_t* o = s_rgb + (y * kRingW + x) * 3;
                    if (g_RingFmt == DXGI_FORMAT_R11G11B10_FLOAT) {
                        o[0] = ToByte(UnpackSmallFloat(v & 0x7FF, 6));
                        o[1] = ToByte(UnpackSmallFloat((v >> 11) & 0x7FF, 6));
                        o[2] = ToByte(UnpackSmallFloat((v >> 22) & 0x3FF, 5));
                    } else {
                        o[0] = (uint8_t)v;
                        o[1] = (uint8_t)(v >> 8);
                        o[2] = (uint8_t)(v >> 16);
                    }
                }
            }
            c->Unmap(st, D3D11CalcSubresource(0, slot, 1));
            snprintf(path, sizeof(path), "%s\\f%04u_%s_b%.0f.ppm", dir, j, j == i ? "SPIKE" : "near", s_black[j]);
            FILE* f = nullptr;
            wchar_t wppm[MAX_PATH];
            if (WidePath(path, wppm, MAX_PATH) && _wfopen_s(&f, wppm, L"wb") == 0 && f) {
                fprintf(f, "P6\n%u %u\n255\n", kRingW, kRingH);
                fwrite(s_rgb, 1, sizeof(s_rgb), f);
                fclose(f);
                ++written;
            }
        }
    }
    st->Release();
    Logf("WeaponFX: ring dumped - %u frames, %d black spikes, %d images, %s", g_RingCount, spikes, written, dir);
}

// A later viewmodel run's own copy, before its first draw from the marked
// buffers - the engine's draw of the same mesh included: with the weapon kept
// (overlay mode) the engine draws its skin right before our pass, and a
// copy taken between them showed the skin through the see-through window.
void CopyLateRun(ID3D11DeviceContext* c, uint32_t frame) {
    if (g_CopiedRun < 0 || g_Run <= g_CopiedRun || g_Run >= kMaxRuns || !InVmRun(frame)) return;
    if ((g_LateRunsCopied >> g_Run & 1) || !AnyScene()) return;
    if (BoundRtResource(c) != g_MainRt) return;
    g_LateRunsCopied |= 1ull << g_Run;
    if (CopyScene(c)) { Hold(g_VmSceneSrv, g_SceneSrv); g_VmSceneFrame = frame; }
}

// Before a draw from the weapon's buffers (ours or the engine's): the frame's
// scene copy, if this is the first such draw on the main colour target. The
// engine's own passes of the knife can come in a run before the one with our
// marked draws (the inspect-like hold, 2026-10-15); a copy at our run's start
// then held the engine's black knife and the see-through showed it.
void CopyBeforeWeapon(ID3D11DeviceContext* c, uint32_t frame, int target = kWeapon) {
    static uint32_t s_doneFrame = ~0u;
    static unsigned s_doneTargets = 0;
    if (s_doneFrame != frame) {
        s_doneFrame = frame;
        s_doneTargets = 0;
    }
    const unsigned bit = (target >= 0 && target < kTargets) ? (1u << target) : 1u;
    if ((s_doneTargets & bit) || !AnyScene()) return;
    if (!g_MainRt || BoundRtResource(c) != g_MainRt) return;
    // Once StartViewmodel has fired (g_CopiedRun >= 0), we are definitively
    // inside the viewmodel pass; before it, g_PredictedRun prevents a third-person
    // world model from firing the copy mid-world. On a sharp camera turn new
    // world runs can push g_CopiedRun above last frame's g_PredictedRun, or
    // conversely fewer world runs can put g_CopiedRun below g_PredictedRun;
    // either way, once g_CopiedRun >= 0 the viewmodel has started.
    if (g_CopiedRun < 0 && (g_PredictedRun < 0 || g_Run < g_PredictedRun)) return;
    // And not before an EQUAL-tested draw. The run guess can still land a
    // step early on a sharp camera turn (runs appear and go), and the same
    // weapon mesh is drawn with the world too - tested EQUAL against the
    // prepass (2026-10-16: a black frame every few seconds while turning).
    // The weapon in hands is drawn without a test (our pass, the engine's
    // marker passes) or LESS_EQUAL (its skin with the weapon kept, which the
    // copy must come before).
    {
        ID3D11DepthStencilState* ds = nullptr;
        UINT ref = 0;
        c->OMGetDepthStencilState(&ds, &ref);
        D3D11_DEPTH_STENCIL_DESC dd = {};
        if (ds) { ds->GetDesc(&dd); ds->Release(); }
        if (!ds || (dd.DepthEnable && dd.DepthFunc == D3D11_COMPARISON_EQUAL)) return;
    }
    if (!CopyScene(c)) return;
    g_LastCopyDraw = (uint32_t)(g_DbgDrawIdx - 1);
    s_doneTargets |= bit;
    g_SceneDoneFrame = frame;
    Hold(g_VmSceneSrv, g_SceneSrv);
    g_VmSceneFrame = frame;
}

// At a weapon draw: the viewmodel run's copies, or false - no copy at all.
// Marked draws outside the viewmodel (a knife on the ground, the holstered
// pistol on our body, the half- and quarter-size passes) used to copy their
// own target. That is five or six target shapes a frame against three slots:
// the slots evicted each other every frame, the fuse went out within a second
// and the effect blinked (2026-10-15). Those draws read no scene now - a
// see-through effect there shows black, which nobody looks at.
bool EnsureCopies(ID3D11DeviceContext* c) {
    g_EnsureStale = false;
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    if (!g_MainRt || BoundRtResource(c) != g_MainRt) return false;
    if (!InVmRun(frame)) {
        if ((g_CopiedRun < 0 && (g_PredictedRun < 0 || g_Run < g_PredictedRun)) || !g_VmSceneSrv) return false;
        if (frame - g_VmSceneFrame > kStaleCopyFrames) return false;
        g_EnsureStale = true;
    }
    g_SceneSrv = g_VmSceneSrv;
    g_DepthSrv = g_VmDepthSrv;
    g_DepthReady = g_VmDepthCopied;
    return true;
}

// Closes the previous frame's run table. Viewmodel runs: weapon draws without a
// depth test (our no-Z marker; other overlay passes test EQUAL). The one
// with the most of them is the weapon in hands, and it and every no-Z run
// after it are the viewmodel: the knife is drawn in one run and the hands in
// a later one (2026-10-15 - "no-Z and hand depth writes in one run" picked a
// one-draw run after the knife, and the knife read no scene: black). What did
// not hold up before: "most weapon draws" counting the EQUAL passes too, and
// "last run with weapon draws" (a knife on the ground is marked as well).
void ClearDeferredAttach();

void RollFrame(uint32_t frame) {
    ClearDeferredAttach();
    // The weapon's mesh sets are collected from its marked draws only. With the
    // weapon effect off nothing refills them, and the set that was learnt before
    // stayed for good: the weapon's own draws were then taken for the effect's
    // passes (no depth of its own, parts of the gun gone, its insides showing)
    // for as long as any other target had a shader. Forget them while it is off.
    if (!g_Prog[kWeapon].ps.load(std::memory_order_relaxed) && !g_Prog[kCharm].ps.load(std::memory_order_relaxed)) {
        g_VmVbCount[0] = g_VmVbCount[1] = 0;
        g_HandVbCount[0] = g_HandVbCount[1] = 0;
    }
    if (g_FramePrepassDrops) ++g_PrepassFrames;
    g_FramePrepassDrops = 0;
    int best = -1, lastWeapon = -1;
    uint64_t runs = 0;
    for (int r = 0; r <= g_Run && r < kMaxRuns; ++r) {
        if (!g_RunWeapon[r]) continue;
        lastWeapon = r;
        if (!g_RunNoZ[r]) continue;
        // The widest target first (the screen, not a half-size pass), then
        // the most no-Z draws.
        if (best < 0 || g_RunRtW[r] > g_RunRtW[best] ||
            (g_RunRtW[r] == g_RunRtW[best] && g_RunNoZ[r] > g_RunNoZ[best]))
            best = r;
    }
    if (best >= 0)
        for (int r = best; r <= g_Run && r < kMaxRuns; ++r)
            if (g_RunNoZ[r]) runs |= 1ull << r;
    if (best < 0 && lastWeapon >= 0) { best = lastWeapon; runs = 1ull << best; }
    if (g_Trace == 2)
        for (int r = 0; r <= g_Run && r < kMaxRuns; ++r)
            if (g_RunWeapon[r])
                Logf("WeaponFX: trace run %d: weapon draws %u, no-Z %u, depth writes %u, width %u%s", r, g_RunWeapon[r], g_RunNoZ[r],
                     g_RunWrites[r], g_RunRtW[r], (runs >> r & 1) ? (r == best ? " <- viewmodel, copied" : " <- viewmodel") : "");
    if (best >= 0) g_VmRuns = runs >> best;
    if (best >= 0) g_PredictedRun = best;
    if (g_TruthRun >= 0) {
        if (g_ShadowRun == g_TruthRun) { ++g_ShadowAgree; g_ShadowAgreeAll.fetch_add(1, std::memory_order_relaxed); }
        else if (g_ShadowRun < 0)      { ++g_ShadowNone;  g_ShadowNoneAll.fetch_add(1, std::memory_order_relaxed); }
        else {
            ++g_ShadowWrong;
            g_ShadowWrongAll.fetch_add(1, std::memory_order_relaxed);
            const ULONGLONG now = GetTickCount64();
            if (now >= g_ShadowWrongLogAt) {
                g_ShadowWrongLogAt = now + 250;
                Logf("WeaponFX: event start WRONG - event run %d at #%d, first marked draw run %d at #%d (of %d), stencil clear %s",
                     g_ShadowRun, g_ShadowDraw, g_TruthRun, g_TruthDraw, g_DbgDrawIdx,
                     g_StencilClearFrame == g_TrackFrame ? "seen" : "not seen");
            }
        }
    }
    {
        const ULONGLONG now = GetTickCount64();
        if (now >= g_ShadowLogAt && (g_ShadowAgree || g_ShadowWrong || g_ShadowNone)) {
            g_ShadowLogAt = now + 1000;
            if (g_ShadowWrong || g_ShadowNone)
                Logf("WeaponFX: event start - agree %u, wrong %u, none %u", g_ShadowAgree, g_ShadowWrong, g_ShadowNone);
            g_ShadowAgree = g_ShadowWrong = g_ShadowNone = 0;
        }
    }
    g_ShadowRun = g_ShadowDraw = g_TruthRun = g_TruthDraw = -1;
    g_DbgDrawsLastFrame = g_DbgDrawIdx;
    g_DbgDrawIdx = 0;
    if (!g_MainRt && g_CandRt) {
        g_MainRt = g_CandRt;
        g_MainDsv = g_CandDsv;
        Logf("WeaponFX: screen target learnt - %p, %u wide, depth %p", g_MainRt, g_CandW, g_MainDsv);
    }
    g_CandRt = g_CandDsv = nullptr;
    g_CandW = 0;
    g_MainDraws = 0;
    if (g_CopiedRun >= 0) g_FramesNoStart = 0;
    else if (g_Frame.load(std::memory_order_relaxed) - g_AttachLastFrame < 120u && g_AttachLastFrame != 0) {
        // Third person: there is no viewmodel, so "no viewmodel for N frames" is the normal state, and
        // the attachments are drawn against the screen target. Nulling it once in ~30 frames left
        // that frame without the event that draws the deferred attachments (they vanished for a
        // frame). Taken over from the frame's candidate instead, never dropped.
        if (g_CandRt && g_CandDsv) { g_MainRt = g_CandRt; g_MainDsv = g_CandDsv; }
        g_FramesNoStart = 0;
    } else if (++g_FramesNoStart > kRelearnFrames && (g_MainRt || g_MainDsv)) {
        g_MainRt = nullptr;
        g_MainDsv = nullptr;
        g_FramesNoStart = 0;
        g_Relearns.fetch_add(1, std::memory_order_relaxed);
        Logf("WeaponFX: no viewmodel for %u frames - the screen target is learnt again", kRelearnFrames);
    }
    g_LateRunsCopied = 0;
    // The frame that ends here is "last frame" from now on: its copy stays in
    // its slots, and this frame copies into the other set.
    Hold(g_PrevSceneSrv, g_VmSceneFrame == g_TrackFrame ? g_VmSceneSrv : nullptr);
    g_SceneParity ^= 1;
    g_Trace = g_Trace == 1 ? 2 : 0;
    if (g_TraceWanted.exchange(false)) g_Trace = 1;
    memset(g_RunWeapon, 0, sizeof(g_RunWeapon));
    memset(g_RunWrites, 0, sizeof(g_RunWrites));
    memset(g_RunNoZ, 0, sizeof(g_RunNoZ));
    memset(g_RunRtW, 0, sizeof(g_RunRtW));
    // The set collected last frame becomes the one this frame's prepass uses.
    // An empty one (no viewmodel run copied) keeps the old: a frame without
    // the copy must not let the weapon back into the prepass for a frame.
    if (g_VmVbCount[g_VmVbCur]) {
        g_VmVbCur ^= 1;
        g_VmVbCount[g_VmVbCur] = 0;
        g_HandVbCount[g_VmVbCur] = 0;
    }
    g_Run = -1;
    g_RunB1 = nullptr;
    g_CopiedRun = -1;
    g_TrackFrame = frame;
}

// Decodes an image file to RGBA8 with WIC. Zero on failure; the caller frees
// `*pixels` with HeapFree.
bool DecodeImage(const char* path, uint8_t** pixels, UINT* w, UINT* h) {
    *pixels = nullptr;
    *w = *h = 0;
    wchar_t wpath[MAX_PATH];
    if (!WidePath(path, wpath, MAX_PATH)) return false;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICFormatConverter* cv = nullptr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                         __uuidof(IWICImagingFactory), (void**)&f)) && f &&
              SUCCEEDED(f->CreateDecoderFromFilename(wpath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                     &dec)) &&
              SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(w, h)) && *w && *h &&
              *w <= kMaxTexSide && *h <= kMaxTexSide && SUCCEEDED(f->CreateFormatConverter(&cv)) &&
              SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom));
    if (ok) {
        const UINT stride = *w * 4;
        *pixels = (uint8_t*)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)stride * *h);
        ok = *pixels && SUCCEEDED(cv->CopyPixels(nullptr, stride, stride * *h, *pixels));
    }
    if (cv) cv->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (f) f->Release();
    if (SUCCEEDED(co)) CoUninitialize();
    if (!ok) {
        if (*pixels) HeapFree(GetProcessHeap(), 0, *pixels);
        *pixels = nullptr;
        *w = *h = 0;
    }
    return ok;
}

// Whether a colour target is bound. The weapon is also drawn into the shadow
// maps (depth only, with the marker material); those draws are left alone:
// our pixel shader would change nothing there, and counted as the weapon they
// won the "most weapon draws" vote - cascades draw it many times - so the
// copy went to a shadow pass and the viewmodel fell back to copying at its own
// draw, the pistol already in the picture.
bool HasColorTarget(ID3D11DeviceContext* c) {
    if (SnapHas(c, kSnapRt)) return g_Snap.rt != nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return false;
    rtv->Release();
    return true;
}

ID3D11ShaderResourceView* g_EnvCubeSrv = nullptr;
uint32_t g_EnvCubeFrame = ~0u;

bool IsCubeArraySrv(ID3D11ShaderResourceView* v) {
    if (!v) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    v->GetDesc(&d);
    return d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
}

void ReleaseVmDepth() {
    if (g_VmDsv) { g_VmDsv->Release(); g_VmDsv = nullptr; }
    if (g_VmDepthTex) { g_VmDepthTex->Release(); g_VmDepthTex = nullptr; }
    g_VmDepthDesc = {};
    g_VmDsvFormat = DXGI_FORMAT_UNKNOWN;
    g_VmDepthReady = false;
    g_VmDepthEarly = false;
    g_VmDepthSrc = nullptr;
}

// The main depth still has the shape our buffer was made for: the same
// resource, and - in case a new one took a freed one's address - the same
// size and format. A mismatched depth target makes the run's draws fail.
bool VmDepthFits(ID3D11DepthStencilView* dsv, const void* res) {
    if (!g_VmDsv || res != g_VmDepthSrc) return false;
    ID3D11Resource* r = nullptr;
    dsv->GetResource(&r);
    ID3D11Texture2D* t = nullptr;
    if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t); r->Release(); }
    if (!t) return false;
    D3D11_TEXTURE2D_DESC d = {};
    t->GetDesc(&d);
    t->Release();
    return d.Width == g_VmDepthDesc.Width && d.Height == g_VmDepthDesc.Height && d.Format == g_VmDepthDesc.Format &&
           d.SampleDesc.Count == g_VmDepthDesc.SampleDesc.Count;
}

// Once per frame, at the viewmodel run's first draw on the main depth: our
// depth buffer of the same shape, with the main one's stencil (the hands test
// the stencil the prepass marked) and depth cleared to the far plane. False
// leaves the frame to the engine's own depth.
// A depth buffer of ours shaped like `src`'s texture, holding its stencil and
// cleared depth: (re)made when the shape changes, then copied and cleared.
// Shared by the viewmodel depth and the one for weapon draws on another depth
// target, each with its own texture - one texture for both shapes was the
// rebuild ping-pong that tripped the creation fuse (2026-10-16).
bool FillDepthLike(ID3D11DeviceContext* c, ID3D11DepthStencilView* srcDsv, ID3D11Texture2D*& tex,
                   ID3D11DepthStencilView*& dsv, D3D11_TEXTURE2D_DESC& desc, DXGI_FORMAT& viewFmt, const char* what,
                   bool keepDepth, int clearStencil = -1) {
    ID3D11Resource* r = nullptr;
    srcDsv->GetResource(&r);
    ID3D11Texture2D* src = nullptr;
    if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&src); r->Release(); }
    if (!src) return false;
    D3D11_TEXTURE2D_DESC sd = {};
    src->GetDesc(&sd);
    D3D11_DEPTH_STENCIL_VIEW_DESC vd = {};
    srcDsv->GetDesc(&vd);
    if (!dsv || desc.Width != sd.Width || desc.Height != sd.Height || desc.Format != sd.Format ||
        desc.SampleDesc.Count != sd.SampleDesc.Count || viewFmt != vd.Format) {
        if (dsv) { dsv->Release(); dsv = nullptr; }
        if (tex) { tex->Release(); tex = nullptr; }
        desc = {};
        viewFmt = DXGI_FORMAT_UNKNOWN;
        if (sd.ArraySize != 1 || sd.MipLevels != 1 || !CreationAllowed(what)) { src->Release(); return false; }
        D3D11_TEXTURE2D_DESC td = sd;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL;   // CopyResource needs the format, not the bindings
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        vd.Flags = 0;
        if (FAILED(g_Dev->CreateTexture2D(&td, nullptr, &tex)) || !tex ||
            FAILED(g_Dev->CreateDepthStencilView(tex, &vd, &dsv)) || !dsv) {
            if (dsv) { dsv->Release(); dsv = nullptr; }
            if (tex) { tex->Release(); tex = nullptr; }
            src->Release();
            g_VmDepthFails.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        desc = sd;
        viewFmt = vd.Format;
        g_CopyCreates.fetch_add(1, std::memory_order_relaxed);
        Logf("WeaponFX: %s %ux%u format %d (view %d)", what, sd.Width, sd.Height, (int)sd.Format, (int)vd.Format);
    }
    {
        TimedCopy tc(c);
        if (clearStencil >= 0) {
            c->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, (UINT8)clearStencil);
        } else {
            c->CopyResource(tex, src);
            if (!keepDepth) c->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
        }
    }
    src->Release();
    return true;
}

// A frame whose viewmodel was started late, at the weapon's own marked draw:
// the hands are already in the main depth by then, and not in a cleared
// buffer - the knife went over the fingers on such frames (2026-10-16, a
// stencil event refused as too early). That frame's viewmodel depth is a copy
// of the main depth as it is; the viewmodel's depth sits in front of the
// world's, so the world in it hides nothing of the weapon.
uint32_t g_LateStartFrame = ~0u;
bool g_VmDepthKept = false;           // the current preparation is such a copy
std::atomic<uint32_t> g_VmDepthLateKept{0};

bool PrepareVmDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* mainDsv, uint32_t frame) {
    const bool late = g_LateStartFrame == frame;
    // An early clear stays good through later depth clears of the main depth
    // as long as its stencil is still the value we cleared ours to.
    const bool earlyValid = g_VmDepthEarly && g_MainStencilKnown && g_MainStencilValue == g_VmClearedStencil;
    if (g_VmDepthFrame == frame && (g_VmDepthClearGen == g_MainDepthClears || earlyValid) && (!late || g_VmDepthKept)) {
        if (g_VmDepthEarly) { g_VmDepthEarly = false; g_VmDepthRun = g_Run; g_VmDepthClearGen = g_MainDepthClears; }
        if (g_VmDepthRun != g_Run) { g_VmDepthRun = g_Run; g_VmDepthKeptAcrossRun.fetch_add(1, std::memory_order_relaxed); }
        return g_VmDepthReady;
    }
    g_VmDepthFrame = frame;
    g_VmDepthRun = g_Run;
    g_VmDepthClearGen = g_MainDepthClears;
    g_VmDepthEarly = false;
    g_VmDepthKept = late;
    const bool known = !late && g_MainStencilKnown;
    if (known) g_StencilClearValue = g_MainStencilValue;
    if (!late && !known) {
        (g_StencilClearFrame != frame ? g_CopyNoEvent : g_CopyClearBetween).fetch_add(1, std::memory_order_relaxed);
        if (g_ClearsLogged < 3) {
            ++g_ClearsLogged;
            Logf("WeaponFX: viewmodel depth copied - frame %u, event frame %u, depth clears %u at the event, %u now, run %d; "
                 "last clear flags %u stencil %u (event stencil %u), since it depth writes %u, stencil writes %u",
                 frame, g_StencilClearFrame, g_StencilClearGen, g_MainDepthClears, g_Run, g_LastMainClearFlags,
                 g_LastMainClearStencil, g_StencilClearValue, g_WritesSinceClear, g_StencilWritesSinceClear);
        }
    }
    g_VmDepthReady = FillDepthLike(c, mainDsv, g_VmDepthTex, g_VmDsv, g_VmDepthDesc, g_VmDsvFormat, "viewmodel depth", late,
                                   known ? (int)g_StencilClearValue : -1);
    if (g_VmDepthReady)
        (late ? g_VmDepthLateKept : known ? g_VmDepthCleared : g_VmDepthCopiedAll).fetch_add(1, std::memory_order_relaxed);
    ID3D11Resource* r = nullptr;
    mainDsv->GetResource(&r);
    if (r) r->Release();
    g_VmDepthSrc = g_VmDepthReady ? r : nullptr;
    return g_VmDepthReady;
}

// Weapon draws on the screen target but with another depth target bound
// (1510x849 viewport against a 2560 screen, 1-4 frames a second, 2026-10-16 -
// most likely the game's FSR "balanced" pass, 59%): they went out with the
// marker's no depth test and the weapon turned inside out. They get a depth
// buffer of their own, once per frame per target - a copy of that target's
// depth as it is, not cleared: the hands of that pass are drawn into it
// before the weapon, and a cleared copy put the knife over the fingers.
ID3D11Texture2D* g_OtherDepthTex = nullptr;
ID3D11DepthStencilView* g_OtherDsv = nullptr;
D3D11_TEXTURE2D_DESC g_OtherDepthDesc = {};
DXGI_FORMAT g_OtherDsvFormat = DXGI_FORMAT_UNKNOWN;
uint32_t g_OtherDepthFrame = ~0u;
const void* g_OtherDepthSrc = nullptr;   // compared only
const void* g_OtherDepthLogged = nullptr;
ULONGLONG g_MissMainLogAt = 0;
bool g_OtherDepthReady = false;
std::atomic<uint32_t> g_OtherDepthDraws{0};

bool PrepareOtherDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, const void* res, uint32_t frame) {
    if (g_OtherDepthFrame == frame && g_OtherDepthSrc == res) return g_OtherDepthReady;
    g_OtherDepthFrame = frame;
    g_OtherDepthSrc = res;
    // The main depth here is a frame whose viewmodel start was not found:
    // logged at most once a second, to line up with a blink the user saw.
    const ULONGLONG now = GetTickCount64();
    if (g_OtherDepthLogged != res || (res == g_MainDsv && now >= g_MissMainLogAt)) {
        g_OtherDepthLogged = res;
        if (res == g_MainDsv) g_MissMainLogAt = now + 1000;
        D3D11_VIEWPORT vp = {};
        UINT nvp = 1;
        c->RSGetViewports(&nvp, &vp);
        Logf("WeaponFX: weapon drawn %s %p, viewport %.0fx%.0f at %.0f,%.0f - given a copy of it",
             res == g_MainDsv ? "outside the viewmodel run, on the main depth" : "with another depth target", res,
             vp.Width, vp.Height, vp.TopLeftX, vp.TopLeftY);
    }
    g_OtherDepthReady = FillDepthLike(c, dsv, g_OtherDepthTex, g_OtherDsv, g_OtherDepthDesc, g_OtherDsvFormat, "other depth", true);
    return g_OtherDepthReady;
}

void ReleaseOtherDepth() {
    if (g_OtherDsv) { g_OtherDsv->Release(); g_OtherDsv = nullptr; }
    if (g_OtherDepthTex) { g_OtherDepthTex->Release(); g_OtherDepthTex = nullptr; }
    g_OtherDepthDesc = {};
    g_OtherDsvFormat = DXGI_FORMAT_UNKNOWN;
    g_OtherDepthFrame = ~0u;
    g_OtherDepthSrc = nullptr;
    g_OtherDepthReady = false;
}

// The draw belongs to the viewmodel run copied this frame and targets the
// main depth. *mainDsv gets a reference when true.
bool InViewmodelRun(ID3D11DeviceContext* c, ID3D11DepthStencilView** mainDsv) {
    *mainDsv = nullptr;
    if (!g_VmDepthOn.load(std::memory_order_relaxed) || !g_DsPre || !g_DsFx) return false;
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    if (c != g_TrackCtx || !InVmRun(frame) || !g_MainDsv) return false;
    // The viewmodel draws into the screen target (or into none, its depth
    // pass). After it, with the main depth still bound, the game draws ~70
    // depth-test-off 2D quads into another target every frame (the HUD,
    // 2026-10-17 trace); taken for the viewmodel they each got our depth
    // rebinding and a depth-only pass - ~0.25 ms a frame for nothing.
    if (HasColorTarget(c) && (!g_MainRt || BoundRtResource(c) != g_MainRt)) return false;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(0, nullptr, &dsv);
    if (!dsv) return false;
    ID3D11Resource* r = nullptr;
    dsv->GetResource(&r);
    if (r) r->Release();
    if (r != g_MainDsv || !PrepareVmDepth(c, dsv, frame)) { dsv->Release(); return false; }
    *mainDsv = dsv;
    return true;
}

std::atomic<uint32_t> g_MissDepthDraws{0};
std::atomic<uint32_t> g_MissMainDepthDraws{0};   // of them on the main depth (no viewmodel start that frame)

// The weapon's depth-only pass, with no pixel shader: no target is bound, so
// the marker's shader would only be run for nothing - drivers may skip it,
// none has to. Safe for the marked draw alone: the marker material does no
// alpha test (host/material.cpp), so there is nothing it would have discarded
// that now lands in depth. Other draws keep their shader - theirs may clip.
void IssueDepthOnly(ID3D11DeviceContext* c, IssueFn issue, void* ctx) {
    ID3D11PixelShader* ps = nullptr;
    c->PSGetShader(&ps, nullptr, nullptr);
    c->PSSetShader(nullptr, nullptr, 0);
    issue(ctx);
    c->PSSetShader(ps, nullptr, 0);
    if (ps) ps->Release();
}

// The depth of the weapon's own skin pass (overlay mode), laid into our depth before any of our
// glow is drawn. A weapon can come in several parts (the R8's frame and its cylinder), each drawn as
// skin, then glow: what a part hides of the one before is painted over by its skin. But the parts are
// recorded on separate threads, and in 5 to 15% of the frames both skins come first and the glows
// after - the glow of the R8's rounds then shone through the cylinder for that frame (2026-12-29).
// Pushed back a hair: the skin's vertex shader and the marker's need not land on the same depth, and
// with the skin's in front our pass failed LESS_EQUAL on its own surface (2026-10-15, the P2000's
// grip). Only a hair: the viewmodel's depth range is 0..0.1, a bias of 2000 let the rounds through
// again. The skin keeps its pixel shader, which may clip.
void PrimeSkinDepth(ID3D11DeviceContext* c, IssueFn issue, void* ctx) {
    ID3D11RasterizerState* rs = nullptr;
    c->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd = {};
    if (rs) {
        rs->GetDesc(&rd);
    } else {
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_BACK;
        rd.DepthClipEnable = TRUE;
    }
    rd.DepthBias = 16;
    rd.DepthBiasClamp = 0.0f;
    rd.SlopeScaledDepthBias = 1.0f;
    ID3D11RasterizerState* pushed = nullptr;   // d3d11 hands back the same object for the same description
    if (SUCCEEDED(g_Dev->CreateRasterizerState(&rd, &pushed)) && pushed) {
        c->OMSetRenderTargets(0, nullptr, g_VmDsv);
        c->OMSetDepthStencilState(g_DsPre, 0);
        c->RSSetState(pushed);
        issue(ctx);
        c->RSSetState(rs);
        pushed->Release();
    }
    if (rs) rs->Release();
}

// A weapon draw outside the viewmodel run this frame (the start was not found)
// with an opaque effect: the marker material has no depth test, so without
// this its far side lands on top of its near side - the weapon "turns inside
// out" for that frame (2026-10-16, plasma and others, now and then). It gets
// a copy of the depth target it is drawn with, as it is, then a depth-only
// pass, then our colour pass against it. As is, not cleared: the hands were
// drawn into that depth before the weapon, and our cleared viewmodel depth
// put the knife over the fingers on such frames (2026-10-16, the stencil event
// refused as too early - a frame with half last frame's screen draws before
// it). The viewmodel's depth sits in front of the world's, as in the game,
// so the world in the copy does not hide the weapon.
// False: nothing done, the caller draws as before.
// Why a weapon draw went out without our depth (the inside-out risk), for the
// depth watch line. Index into kNoDepthWhy.
enum NoDepthWhy { kWhyOff, kWhyScene, kWhyNotScreen, kWhyNotMainDepth, kWhyPrepare, kWhyCount };
const char* const kNoDepthWhy[kWhyCount] = { "depth off or no shader", "scene reader (by design)", "another colour target",
                                             "another depth target", "depth buffer not prepared" };

bool DrawMissedWeapon(ID3D11DeviceContext* c, int target, IssueFn issue, void* ctx, bool* on, int* why) {
    *on = false;
    *why = kWhyOff;
    if (!g_VmDepthOn.load(std::memory_order_relaxed) || !g_DsPre || !g_DsFx ||
        !g_Prog[target].ps.load(std::memory_order_acquire))
        return false;
    if (ReadsScene(target)) { *why = kWhyScene; return false; }
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
    auto release = [&]() {
        for (ID3D11RenderTargetView* v : rtv)
            if (v) v->Release();
        if (dsv) dsv->Release();
    };
    // The screen and its depth only. Anything else that reaches here (a
    // smaller target, a shadow map) would make PrepareVmDepth rebuild the
    // buffer in its shape, and the next viewmodel run rebuild it back: a
    // muzzle flash taken for the weapon did exactly that at 640x360 against
    // 2560x1440, tripped the creation fuse, and left the weapon without depth
    // until the next shader load (2026-10-16).
    ID3D11Resource* rt = nullptr;
    ID3D11Resource* ds0 = nullptr;
    if (rtv[0]) rtv[0]->GetResource(&rt);
    if (dsv) dsv->GetResource(&ds0);
    if (rt) rt->Release();     // compared only
    if (ds0) ds0->Release();
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    *why = !rt || !g_MainRt || rt != g_MainRt ? kWhyNotScreen : !ds0 ? kWhyNotMainDepth : kWhyPrepare;
    ID3D11DepthStencilView* ours = nullptr;
    if (*why == kWhyPrepare) {
        if (PrepareOtherDepth(c, dsv, ds0, frame)) {
            ours = g_OtherDsv;
            (ds0 == g_MainDsv ? g_MissMainDepthDraws : g_OtherDepthDraws).fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!ours) {
        release();
        return false;
    }
    ID3D11DepthStencilState* ds = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&ds, &ref);
    c->OMSetRenderTargets(0, nullptr, ours);
    c->OMSetDepthStencilState(g_DsPre, 0);
    IssueDepthOnly(c, issue, ctx);
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, ours);
    Bound fx;
    *on = Begin(c, target, fx);
    c->OMSetDepthStencilState(g_DsFx, 0);
    issue(ctx);
    End(c, fx);
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
    c->OMSetDepthStencilState(ds, ref);
    if (ds) ds->Release();
    release();
    g_MissDepthDraws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// One of the local player's attachments (third person), drawn with its marker. Its depth
// goes into the MAIN depth - a depth-only pass tested against the world (behind a wall it
// fails, in front it writes), then our colour pass at the same depth - because the engine's
// own pass of it, which would have left it there, was taken out of the depth pass (the
// marker's vertex shader is not the engine's, and its depth did not match that one's). What
// the game draws later and tests against the depth - water, glass, smoke - then stays behind
// it instead of painting over it. Nothing to do without a colour target (a shadow map).
// A rasterizer state like the engine's with a depth bias toward the camera: an attachment
// sits flush against the body (a weapon on a backpack, a grenade on a belt) and parts of it
// lie a hair behind the body's surface; the engine draws them with its own bias, the marker
// has none, and the depth test against the body cut those parts out. Cached per source state.
CopySlot g_AttachSceneSlots[kCopySlots];
CopySlot g_AttachDepthSlots[kCopySlots];
ID3D11ShaderResourceView* g_AttachSceneSrv = nullptr;
ID3D11ShaderResourceView* g_AttachDepthSrv = nullptr;
uint32_t g_AttachCopyFrame = ~0u;
const void* g_AttachCopyRt = nullptr;

// Deferred replay for scene-reading attachment shaders (liquid_glass, prism_crystal, etc.).
constexpr int kMaxDeferredAttach = 32;
constexpr int kDefVbs = 4;
constexpr int kDefCbs = 14;
constexpr int kDefSrvs = 16;

struct DeferredAttach {
    DrawIndexedArgs args = {};
    ID3D11InputLayout* il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOff = 0;
    ID3D11Buffer* vb[kDefVbs] = {};
    UINT vbStride[kDefVbs] = {}, vbOff[kDefVbs] = {};
    ID3D11VertexShader* vs = nullptr;
    ID3D11Buffer* vsCb[kDefCbs] = {};
    UINT vsCbFirst[kDefCbs] = {}, vsCbNum[kDefCbs] = {};
    bool vsCbSliced = false;
    ID3D11ShaderResourceView* vsSrv[kDefSrvs] = {};
    ID3D11Buffer* psCb[kDefCbs] = {};
    UINT psCbFirst[kDefCbs] = {}, psCbNum[kDefCbs] = {};
    bool psCbSliced = false;
    ID3D11RasterizerState* rs = nullptr;
    D3D11_VIEWPORT vp = {};
    UINT nvp = 0;
    D3D11_RECT sc = {};
    UINT nsc = 0;
};

DeferredAttach g_DefAttach[kMaxDeferredAttach];
int g_DefAttachN = 0;
ID3D11RenderTargetView* g_DefAttachRtv = nullptr;
uint32_t g_DefAttachFrame = ~0u;

void ReleaseDeferredItem(DeferredAttach& d) {
    if (d.il) { d.il->Release(); d.il = nullptr; }
    if (d.ib) { d.ib->Release(); d.ib = nullptr; }
    for (int i = 0; i < kDefVbs; ++i)
        if (d.vb[i]) { d.vb[i]->Release(); d.vb[i] = nullptr; }
    if (d.vs) { d.vs->Release(); d.vs = nullptr; }
    for (int i = 0; i < kDefCbs; ++i) {
        if (d.vsCb[i]) { d.vsCb[i]->Release(); d.vsCb[i] = nullptr; }
        if (d.psCb[i]) { d.psCb[i]->Release(); d.psCb[i] = nullptr; }
    }
    for (int i = 0; i < kDefSrvs; ++i)
        if (d.vsSrv[i]) { d.vsSrv[i]->Release(); d.vsSrv[i] = nullptr; }
    if (d.rs) { d.rs->Release(); d.rs = nullptr; }
    d = {};
}

void ClearDeferredAttach() {
    for (int i = 0; i < g_DefAttachN; ++i) ReleaseDeferredItem(g_DefAttach[i]);
    g_DefAttachN = 0;
    if (g_DefAttachRtv) { g_DefAttachRtv->Release(); g_DefAttachRtv = nullptr; }
    g_DefAttachFrame = ~0u;
}

void CapturePipeline(ID3D11DeviceContext* c, DeferredAttach& d) {
    d = {};
    c->IAGetInputLayout(&d.il);
    c->IAGetPrimitiveTopology(&d.topo);
    c->IAGetIndexBuffer(&d.ib, &d.ibFmt, &d.ibOff);
    c->IAGetVertexBuffers(0, kDefVbs, d.vb, d.vbStride, d.vbOff);
    c->VSGetShader(&d.vs, nullptr, nullptr);
    c->VSGetShaderResources(0, kDefSrvs, d.vsSrv);
    ID3D11DeviceContext1* c1 = nullptr;
    if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) && c1) {
        c1->VSGetConstantBuffers1(0, kDefCbs, d.vsCb, d.vsCbFirst, d.vsCbNum);
        c1->PSGetConstantBuffers1(0, kDefCbs, d.psCb, d.psCbFirst, d.psCbNum);
        c1->Release();
        d.vsCbSliced = true;
        d.psCbSliced = true;
    } else {
        c->VSGetConstantBuffers(0, kDefCbs, d.vsCb);
        c->PSGetConstantBuffers(0, kDefCbs, d.psCb);
    }
    c->RSGetState(&d.rs);
    d.nvp = 1;
    c->RSGetViewports(&d.nvp, &d.vp);
    d.nsc = 1;
    c->RSGetScissorRects(&d.nsc, &d.sc);
}

void ApplyPipeline(ID3D11DeviceContext* c, const DeferredAttach& d) {
    c->IASetInputLayout(d.il);
    c->IASetPrimitiveTopology(d.topo);
    c->IASetIndexBuffer(d.ib, d.ibFmt, d.ibOff);
    c->IASetVertexBuffers(0, kDefVbs, d.vb, d.vbStride, d.vbOff);
    c->VSSetShader(d.vs, nullptr, 0);
    c->VSSetShaderResources(0, kDefSrvs, d.vsSrv);
    ID3D11DeviceContext1* c1 = nullptr;
    if ((d.vsCbSliced || d.psCbSliced) &&
        SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) && c1) {
        if (d.vsCbSliced) c1->VSSetConstantBuffers1(0, kDefCbs, d.vsCb, d.vsCbFirst, d.vsCbNum);
        else              c->VSSetConstantBuffers(0, kDefCbs, d.vsCb);
        if (d.psCbSliced) c1->PSSetConstantBuffers1(0, kDefCbs, d.psCb, d.psCbFirst, d.psCbNum);
        else              c->PSSetConstantBuffers(0, kDefCbs, d.psCb);
        c1->Release();
    } else {
        c->VSSetConstantBuffers(0, kDefCbs, d.vsCb);
        c->PSSetConstantBuffers(0, kDefCbs, d.psCb);
    }
    c->RSSetState(d.rs);
    if (d.nvp) c->RSSetViewports(d.nvp, &d.vp);
    if (d.nsc) c->RSSetScissorRects(d.nsc, &d.sc);
}

void FlushDeferredAttach(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, uint32_t frame) {
    if (g_DefAttachN <= 0 || !g_DefAttachRtv || !dsv || !g_DsPre || !g_DsFx ||
        !g_Prog[kAttach].ps.load(std::memory_order_acquire)) {
        ClearDeferredAttach();
        return;
    }
    DeferredAttach savedPipe;
    CapturePipeline(c, savedPipe);
    ID3D11RenderTargetView* savedRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* savedDsv = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtv, &savedDsv);
    ID3D11DepthStencilState* savedDs = nullptr;
    UINT savedRef = 0;
    c->OMGetDepthStencilState(&savedDs, &savedRef);
    ID3D11PixelShader* savedPs = nullptr;
    c->PSGetShader(&savedPs, nullptr, nullptr);

    g_SkyInside = true;
    const bool wantsScene = g_Prog[kAttach].usesScene.load(std::memory_order_acquire);
    const bool wantsDepth = g_Prog[kAttach].usesDepth.load(std::memory_order_acquire);
    g_AttachCopyFrame = frame;
    g_AttachCopyRt = ResourceOf(g_DefAttachRtv);
    g_AttachSceneSrv = nullptr;
    g_AttachDepthSrv = nullptr;
    c->OMSetRenderTargets(1, &g_DefAttachRtv, dsv);
    if (wantsScene) {
        ID3D11Texture2D* sTex = g_SceneTex;
        ID3D11ShaderResourceView* sSrv = g_SceneSrv;
        if (CopyScene(c, g_AttachSceneSlots)) g_AttachSceneSrv = g_SceneSrv;
        g_SceneTex = sTex;
        g_SceneSrv = sSrv;
    }
    if (wantsDepth) {
        ID3D11Texture2D* sTex = g_DepthTex;
        ID3D11ShaderResourceView* sSrv = g_DepthSrv;
        if (CopyDepthFrom(dsv, c, g_AttachDepthSlots)) g_AttachDepthSrv = g_DepthSrv;
        g_DepthTex = sTex;
        g_DepthSrv = sSrv;
    }
    for (int i = 0; i < g_DefAttachN; ++i) {
        const DeferredAttach& d = g_DefAttach[i];
        ApplyPipeline(c, d);
        c->OMSetRenderTargets(0, nullptr, dsv);
        c->OMSetDepthStencilState(g_DsPre, 0);
        c->PSSetShader(nullptr, nullptr, 0);
        c->DrawIndexedInstanced(d.args.indexCount, d.args.instanceCount, d.args.startIndex, d.args.baseVertex,
                                d.args.startInstance);
        c->OMSetRenderTargets(1, &g_DefAttachRtv, dsv);
        Bound fx;
        const bool on = Begin(c, kAttach, fx);
        if (on) {
            c->OMSetDepthStencilState(g_DsFx, 0);
            c->DrawIndexedInstanced(d.args.indexCount, d.args.instanceCount, d.args.startIndex, d.args.baseVertex,
                                    d.args.startInstance);
        }
        End(c, fx);
    }
    g_SkyInside = false;

    ApplyPipeline(c, savedPipe);
    ReleaseDeferredItem(savedPipe);
    c->PSSetShader(savedPs, nullptr, 0);
    if (savedPs) savedPs->Release();
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtv, savedDsv);
    c->OMSetDepthStencilState(savedDs, savedRef);
    for (ID3D11RenderTargetView* v : savedRtv)
        if (v) v->Release();
    if (savedDsv) savedDsv->Release();
    if (savedDs) savedDs->Release();
    ClearDeferredAttach();
}

ID3D11RasterizerState* g_WireRs = nullptr;

ID3D11RasterizerState* WireframeState() {
    if (g_WireRs) return g_WireRs;
    if (!g_Dev) return nullptr;
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_WIREFRAME;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.DepthBias = -50;
    rd.SlopeScaledDepthBias = -1.0f;
    if (FAILED(g_Dev->CreateRasterizerState(&rd, &g_WireRs))) g_WireRs = nullptr;
    return g_WireRs;
}

bool DrawAttachment(ID3D11DeviceContext* c, int target, IssueFn issue, void* ctx, bool* on,
                    const DrawIndexedArgs* diArgs) {
    *on = false;
    if (!g_DsPre || !g_DsFx || !g_Prog[target].ps.load(std::memory_order_acquire)) return false;
    g_AttachLastFrame = g_Frame.load(std::memory_order_relaxed);
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
    auto release = [&]() {
        for (ID3D11RenderTargetView* v : rtv)
            if (v) v->Release();
        if (dsv) dsv->Release();
    };
    if (!rtv[0] || !dsv) {
        release();
        return false;
    }
    const bool wantsScene = g_Prog[target].usesScene.load(std::memory_order_acquire);
    const bool wantsDepth = g_Prog[target].usesDepth.load(std::memory_order_acquire);
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    const void* rtRes = ResourceOf(rtv[0]);
    // The screen target as last known: g_MainRt is cleared now and then (about once in 30 frames)
    // and relearnt only later in the frame; with it null the attachments of that frame were
    // drawn at once, before the body, and read a copy with black where the body stands.
    static const void* s_lastMainRt = nullptr;
    if (g_MainRt) s_lastMainRt = g_MainRt;
    const void* mainRt = g_MainRt ? g_MainRt : s_lastMainRt;
    if (wantsScene && diArgs && mainRt && rtRes == mainRt && g_DefAttachN < kMaxDeferredAttach) {
        if (g_DefAttachFrame != frame) ClearDeferredAttach();
        DeferredAttach& slot = g_DefAttach[g_DefAttachN++];
        CapturePipeline(c, slot);
        slot.args = *diArgs;
        if (!g_DefAttachRtv) { g_DefAttachRtv = rtv[0]; g_DefAttachRtv->AddRef(); }
        g_DefAttachFrame = frame;
        release();
        *on = true;
        return true;
    }
    if (wantsScene || wantsDepth) {
        if (g_AttachCopyFrame != frame || g_AttachCopyRt != rtRes) {
            g_AttachCopyFrame = frame;
            g_AttachCopyRt = rtRes;
            g_AttachSceneSrv = nullptr;
            g_AttachDepthSrv = nullptr;
            if (wantsScene) {
                ID3D11Texture2D* savedTex = g_SceneTex;
                ID3D11ShaderResourceView* savedSrv = g_SceneSrv;
                if (CopyScene(c, g_AttachSceneSlots)) g_AttachSceneSrv = g_SceneSrv;
                g_SceneTex = savedTex;
                g_SceneSrv = savedSrv;
            }
            if (wantsDepth) {
                ID3D11Texture2D* savedTex = g_DepthTex;
                ID3D11ShaderResourceView* savedSrv = g_DepthSrv;
                if (CopyDepthFrom(dsv, c, g_AttachDepthSlots)) g_AttachDepthSrv = g_DepthSrv;
                g_DepthTex = savedTex;
                g_DepthSrv = savedSrv;
            }
        }
    }
    ID3D11DepthStencilState* ds = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&ds, &ref);
    const bool isWire = g_Prog[target].isBuiltin.load(std::memory_order_relaxed) &&
                        g_Prog[target].param[0][3].load(std::memory_order_relaxed) >= 6.5f;
    const float wireAlpha = isWire ? g_Prog[target].param[1][0].load(std::memory_order_relaxed) : 1.0f;
    if (isWire) {
        ID3D11RasterizerState* savedRs = nullptr;
        c->RSGetState(&savedRs);
        if (wireAlpha >= 0.995f) {
            c->OMSetRenderTargets(0, nullptr, dsv);
            c->OMSetDepthStencilState(g_DsPre, 0);
            IssueDepthOnly(c, issue, ctx);
            c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
            g_Prog[target].param[0][3].store(8.0f, std::memory_order_relaxed);
            Bound fxBase;
            const bool baseOn = Begin(c, target, fxBase);
            c->OMSetDepthStencilState(g_DsFx, 0);
            if (baseOn) issue(ctx);
            End(c, fxBase);
            g_Prog[target].param[0][3].store(7.0f, std::memory_order_relaxed);
        }
        if (ID3D11RasterizerState* wrs = WireframeState()) c->RSSetState(wrs);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
        Bound fx;
        *on = Begin(c, target, fx);
        c->OMSetDepthStencilState(g_DsFx, 0);
        issue(ctx);
        End(c, fx);
        c->RSSetState(savedRs);
        if (savedRs) savedRs->Release();
    } else {
        c->OMSetRenderTargets(0, nullptr, dsv);
        c->OMSetDepthStencilState(g_DsPre, 0);
        IssueDepthOnly(c, issue, ctx);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
        Bound fx;
        *on = Begin(c, target, fx);
        c->OMSetDepthStencilState(g_DsFx, 0);
        issue(ctx);
        End(c, fx);
    }
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
    c->OMSetDepthStencilState(ds, ref);
    if (ds) ds->Release();
    release();
    return true;
}

// Depth watch: frames where a weapon draw with our effect went out with no
// depth test of ours, by reason - the frames the weapon can turn inside out.
// Only draws on a screen-wide target count (a weapon in a reflection or a
// small pass is not the one in hands). One line a second when non-zero.
uint32_t g_NoDepthFrame = ~0u, g_NoDepthFrames[kWhyCount] = {};
ULONGLONG g_NoDepthNext = 0;
std::atomic<uint32_t> g_NoDepthAll{0};

void NoteNoDepth(ID3D11DeviceContext* c, int why) {
    D3D11_VIEWPORT vp = {};
    UINT nvp = 1;
    c->RSGetViewports(&nvp, &vp);
    static float s_widest = 0.0f;   // the widest viewport a weapon draw had: the screen
    if (!nvp) return;
    if (vp.Width > s_widest) s_widest = vp.Width;
    if (vp.Width < s_widest * 0.9f) return;
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    if (g_NoDepthFrame != frame) {
        g_NoDepthFrame = frame;
        ++g_NoDepthFrames[why];
        if (why != kWhyScene) g_NoDepthAll.fetch_add(1, std::memory_order_relaxed);
    }
    const ULONGLONG now = GetTickCount64();
    if (now < g_NoDepthNext) return;
    g_NoDepthNext = now + 1000;
    char line[512];
    int n = 0;
    for (int k = 0; k < kWhyCount; ++k)
        if (k != kWhyScene && g_NoDepthFrames[k])
            n += _snprintf_s(line + n, sizeof(line) - n, _TRUNCATE, "%s%s %u", n ? ", " : "", kNoDepthWhy[k], g_NoDepthFrames[k]);
    if (n) Logf("WeaponFX: depth watch - weapon frames without our depth: %s (run %d, predicted %d, viewport %.0fx%.0f)", line,
                g_Run, g_PredictedRun, vp.Width, vp.Height);
    memset(g_NoDepthFrames, 0, sizeof(g_NoDepthFrames));
}

} // namespace

bool Init(ID3D11Device* dev, LogFn log) {
    if (g_Dev) return true;
    if (!dev) return false;
    g_Log = log;
    // d3dcompiler_47 ships with Windows 10+; loaded rather than linked so the
    // module carries no import a machine might lack.
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    g_Compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    g_Reflect = dc ? (D3DReflectFn)GetProcAddress(dc, "D3DReflect") : nullptr;
    if (!g_Compile) { Logf("WeaponFX: d3dcompiler_47.dll / D3DCompile not available"); return false; }

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(FxConstants);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_Cb)) || !g_Cb) { Logf("WeaponFX: constant buffer failed"); return false; }
    D3D11_BLEND_DESC bl = {};
    D3D11_RENDER_TARGET_BLEND_DESC& rt = bl.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_ONE;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bl, &g_Blend)) || !g_Blend) {
        Logf("WeaponFX: blend state failed");
        g_Cb->Release(); g_Cb = nullptr;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    // No depth states = no viewmodel depth; the effect itself still works.
    if (FAILED(dev->CreateDepthStencilState(&dsd, &g_DsPre))) g_DsPre = nullptr;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(dev->CreateDepthStencilState(&dsd, &g_DsFx))) g_DsFx = nullptr;
    if (!g_DsPre || !g_DsFx) Logf("WeaponFX: depth states failed - viewmodel depth off");

    g_Stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_Watcher = g_Stop ? CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr) : nullptr;
    if (!g_Watcher) {
        Logf("WeaponFX: watcher thread failed");
        if (g_Stop) { CloseHandle(g_Stop); g_Stop = nullptr; }
        g_Cb->Release(); g_Cb = nullptr;
        g_Blend->Release(); g_Blend = nullptr;
        if (g_DsPre) { g_DsPre->Release(); g_DsPre = nullptr; }
        if (g_DsFx) { g_DsFx->Release(); g_DsFx = nullptr; }
        return false;
    }
    QueryPerformanceFrequency(&g_Freq);
    for (Program& p : g_Prog) QueryPerformanceCounter(&p.t0);
#ifdef WFX_PUBLIC
    g_DebugBits.fetch_or(kDbgNoTimers, std::memory_order_relaxed);
#endif
    dev->AddRef();
    g_Dev = dev;
    return true;
}

void Shutdown() {
    if (!g_Dev) return;
    SetEvent(g_Stop);
    WaitForSingleObject(g_Watcher, INFINITE);
    CloseHandle(g_Watcher); g_Watcher = nullptr;
    CloseHandle(g_Stop); g_Stop = nullptr;
    CacheClear();
    g_PrewarmN = 0;
    g_PrewarmTotal = g_PrewarmDone = 0;
    g_PrewarmNow[0] = 0;
    for (Program& p : g_Prog) {
        if (ID3D11PixelShader* ps = p.ps.exchange(nullptr)) ps->Release();
        for (auto& t : p.tex)
            if (ID3D11ShaderResourceView* v = t.exchange(nullptr)) v->Release();
        if (ID3D11ShaderResourceView* v = p.frames.exchange(nullptr)) v->Release();
        p.frameCount.store(0);
        p.path[0] = 0;
    }
    Hold(g_VmSceneSrv, nullptr);
    Hold(g_VmDepthSrv, nullptr);
    Hold(g_PrevSceneSrv, nullptr);
    Hold(g_EnvCubeSrv, nullptr);
    g_EnvCubeFrame = ~0u;
    g_VmSceneFrame = ~0u;
    Hold(g_DbgDepthSrv, nullptr);
    g_VmDepthCopied = false;
    ReleaseSlots(g_SceneSlots[0]);
    ReleaseSlots(g_SceneSlots[1]);
    ReleaseSlots(g_DepthSlots);
    ReleaseSlots(g_DbgDepthSlots);
    ReleaseSlots(g_DbgSceneSlots);
#ifndef WFX_PUBLIC
    ReleaseSkinMaps();
#endif
    ReleaseSlots(g_AttachSceneSlots);
    ReleaseSlots(g_AttachDepthSlots);
    ClearDeferredAttach();
    if (g_WireRs) { g_WireRs->Release(); g_WireRs = nullptr; }
    g_AttachSceneSrv = nullptr;
    g_AttachDepthSrv = nullptr;
    g_AttachCopyFrame = ~0u;
    g_AttachCopyRt = nullptr;
    Hold(g_DbgSceneSrv, nullptr);
    ReleaseOtherDepth();
    ReleaseVmDepth();
    TimerReleaseAll();
    g_TimerBroken = false;
    RingRelease();
    g_RingState.store(0);
    g_VmDepthFrame = 0xFFFFFFFFu;
    if (g_DsPre) { g_DsPre->Release(); g_DsPre = nullptr; }
    if (g_DsFx) { g_DsFx->Release(); g_DsFx = nullptr; }
    g_SceneTex = nullptr;
    g_SceneSrv = nullptr;
    g_DepthTex = nullptr;
    g_DepthSrv = nullptr;
    g_DepthReady = false;
    g_SceneFrame = 0xFFFFFFFFu;
    g_TrackCtx = nullptr;
    g_TrackFrame = 0xFFFFFFFFu;
    g_PredictedRun = -1;
    g_VmVbCount[0] = g_VmVbCount[1] = 0;
    g_HandVbCount[0] = g_HandVbCount[1] = 0;
    g_MainDsv = nullptr;
    g_MainRt = nullptr;
    Bury(true);
    SkyRelease();
    if (g_Cb) { g_Cb->Release(); g_Cb = nullptr; }
    if (g_Blend) { g_Blend->Release(); g_Blend = nullptr; }
    if (g_MulBlend) { g_MulBlend->Release(); g_MulBlend = nullptr; }
    g_Dev->Release();
    g_Dev = nullptr;
}

#ifndef WFX_PUBLIC
void SetModelSerial(int target, unsigned serial) {
    if (ValidTarget(target)) g_ModelSerial[target].store(serial, std::memory_order_relaxed);
}

void SkinCapture(bool on) { g_SkinCapture.store(on, std::memory_order_relaxed); }

bool SkinToneOf(int target, float* rgb, unsigned* serial, int* maps) {
    if (!ValidTarget(target)) return false;
    AcquireSRWLockShared(&g_SkinShownLock);
    const SkinShown sh = g_SkinShown[target];
    ReleaseSRWLockShared(&g_SkinShownLock);
    if (rgb) for (int k = 0; k < 3; ++k) rgb[k] = sh.rgb[k];
    if (serial) *serial = sh.serial;
    if (maps) *maps = sh.maps;
    return sh.known;
}
#endif

void Precompile(const char* path) {
    if (!path || !*path || strlen(path) >= kPathCap || strncmp(path, "builtin:", 8) == 0) return;
    AcquireSRWLockExclusive(&g_PrewarmLock);
    bool dup = false;
    for (int i = 0; i < g_PrewarmN && !dup; ++i) dup = _stricmp(g_PrewarmQ[i], path) == 0;
    if (!dup && g_PrewarmN < kPrewarmMax) {
        // A new batch when the last one is over: the progress counts from zero again.
        if (g_PrewarmN == 0 && g_PrewarmDone >= g_PrewarmTotal) g_PrewarmTotal = g_PrewarmDone = 0;
        strcpy_s(g_PrewarmQ[g_PrewarmN++], path);
        ++g_PrewarmTotal;
    }
    ReleaseSRWLockExclusive(&g_PrewarmLock);
}

int PrewarmProgress(int* done, int* total, char* name, unsigned cap) {
    AcquireSRWLockShared(&g_PrewarmLock);
    const int d = g_PrewarmDone, t = g_PrewarmTotal;
    if (name && cap) strncpy_s(name, cap, g_PrewarmNow, _TRUNCATE);
    ReleaseSRWLockShared(&g_PrewarmLock);
    if (done) *done = d;
    if (total) *total = t;
    return t > d ? t - d : 0;
}

bool Load(int target, const char* path) {
    if (!g_Dev || !ValidTarget(target)) return false;
    Program& p = g_Prog[target];
    AcquireSRWLockExclusive(&g_CompileLock);
    bool ok = true;
    if (!path || !*path) {
        p.path[0] = 0;
        g_Error[target][0] = 0;
        Retire(p.ps.exchange(nullptr, std::memory_order_acq_rel));
        Logf("WeaponFX: %s off", kTargetName[target]);
    } else if (strlen(path) >= sizeof(p.path)) {
        Logf("WeaponFX: %s - path too long", kTargetName[target]);
        strncpy_s(g_Error[target], "path too long", _TRUNCATE);
        ok = false;
    } else {
        strcpy_s(p.path, path);
        g_CopiesTripped.store(false, std::memory_order_relaxed);
        g_MemTripped.store(false, std::memory_order_relaxed);
        g_MemBase = PrivateBytes();
        ok = CompileLocked(target);
        if (ok) { QueryPerformanceCounter(&p.t0); p.draws = 0; }
    }
    ReleaseSRWLockExclusive(&g_CompileLock);
    return ok;
}

bool SkyLoad(const char* path) {
    if (!g_Dev) return false;
    AcquireSRWLockExclusive(&g_CompileLock);
    bool ok = true;
    if (!path || !*path) {
        g_SkyPath[0] = 0;
        g_SkyOn.store(false);
        Logf("WeaponFX: sky off");
    } else if (strlen(path) >= sizeof(g_SkyPath)) {
        Logf("WeaponFX: sky - path too long");
        ok = false;
    } else {
        strcpy_s(g_SkyPath, path);
        ok = SkyStatic() && SkyCompileLocked();
    }
    ReleaseSRWLockExclusive(&g_CompileLock);
    return ok;
}

void SkySet(const float* data, int floats) {
    if (!data || floats <= 0) return;
    AcquireSRWLockExclusive(&g_SkyDataLock);
    memcpy(g_SkyData, data, (size_t)(floats < kSkyFloats ? floats : kSkyFloats) * sizeof(float));
    ReleaseSRWLockExclusive(&g_SkyDataLock);
    g_SkyOn.store(g_SkyPath[0] != 0 && (g_SkyData[1] > 0.5f || g_SkyData[2] > 0.5f), std::memory_order_relaxed);
}

bool Active() { return AnyActive(); }
bool Active(int target) { return ValidTarget(target) && g_Prog[target].ps.load(std::memory_order_acquire) != nullptr; }
bool ReadsScene(int t) { return ValidTarget(t) && g_Prog[t].usesScene.load(std::memory_order_relaxed); }
bool AnySceneActive() { return AnyScene(); }

void LastError(int target, char* out, unsigned cap) {
    if (!out || !cap) return;
    out[0] = 0;
    if (!ValidTarget(target)) return;
    AcquireSRWLockShared(&g_CompileLock);
    strncpy_s(out, cap, g_Error[target], _TRUNCATE);
    ReleaseSRWLockShared(&g_CompileLock);
}

void NewFrame() {
    TimerFrameEnd(g_TrackCtx);
    const uint32_t frame = g_Frame.fetch_add(1, std::memory_order_relaxed) + 1;
    // The pointer caches forget everything now and then: a target or state
    // the game freed (a resolution change) and whose address went to another
    // object is answered wrongly for two seconds at most, not for the session.
    if ((frame & 127) == 0) {
        memset(g_ViewCache, 0, sizeof(g_ViewCache));
        memset(g_DsCache, 0, sizeof(g_DsCache));
    }
    // The present is on the render thread, the one that owns the context.
    const int ring = g_RingState.load(std::memory_order_relaxed);
    if (ring == 2 && g_TrackCtx) {
        RingDump(g_TrackCtx);
        g_RingState.store(1);
    } else if (ring == 0 && g_RingTex) {
        RingRelease();
        Logf("WeaponFX: ring freed");
    }
}

void FrameRing(int op) {
    if (op == 0) { g_RingState.store(0); Logf("WeaponFX: ring off"); return; }
    if (op == 1) { g_RingState.store(1); Logf("WeaponFX: ring recording"); return; }
    if (g_RingState.load() == 0) { Logf("WeaponFX: ring is off - nothing to dump"); return; }
    if (!g_DumpDir[0]) { Logf("WeaponFX: ring - no dump folder set (SetDumpDir)"); return; }
    g_RingState.store(2);
}

void SetDumpDir(const char* dir) {
    strncpy_s(g_DumpDir, dir ? dir : "", _TRUNCATE);
}
// The bisect copy: the main depth as it stands now (before the draw or clear
// numbered g_DbgDepthAt). One log line per second says what sat there.
void DbgCopyAt(ID3D11DeviceContext* c, ID3D11DepthStencilView* clearing) {
    ID3D11DepthStencilView* dsv = clearing;
    if (!dsv) c->OMGetRenderTargets(0, nullptr, &dsv);
    else dsv->AddRef();
    if (!dsv) return;
    ID3D11Resource* r = nullptr;
    dsv->GetResource(&r);
    if (r) r->Release();
    if (CopyDepthFrom(dsv, c, g_DbgDepthSlots)) { Hold(g_DbgDepthSrv, g_DepthSrv); g_DbgDepthDsv = r; }
    if (g_MainRt && CopyScene(c, g_DbgSceneSlots, (ID3D11Resource*)g_MainRt)) Hold(g_DbgSceneSrv, g_SceneSrv);
    dsv->Release();
    static ULONGLONG s_next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now >= s_next) {
        s_next = now + 1000;
        ID3D11Buffer* vb = nullptr;
        UINT st = 0, of = 0;
        c->IAGetVertexBuffers(0, 1, &vb, &st, &of);
        if (vb) vb->Release();
        Logf("WeaponFX: debug depth copy at #%d: %s dsv %p vb %p run %d", g_DbgDrawIdx - 1,
             clearing ? "before a clear" : "before a draw", r, (void*)vb, g_Run);
    }
}

// The viewmodel run starts at the current draw: its copies and targets.
void StartViewmodel(ID3D11DeviceContext* c, uint32_t frame) {
    g_MainDrawsAtStart = g_MainDraws;
    g_PredictedRun = g_Run;
    CopyNow(c, frame);
    g_CopiedRun = g_Run;
    g_MainDsv = BoundDsvResource(c);
    g_MainRt = BoundRtResource(c);
    Hold(g_VmDepthSrv, g_DepthReady ? g_DepthSrv : nullptr);
    g_VmDepthCopied = g_DepthReady;
}

// Debug (DebugMissEvery(n)): every n-th frame the viewmodel is not found -
// what a detection that broke after a game update would do - to see what the
// fallback (EnsureCopies) makes of it. 0 = off.
std::atomic<int> g_DbgMissEvery{0};
bool DbgMiss(uint32_t frame) {
    const int n = g_DbgMissEvery.load(std::memory_order_relaxed);
    return n > 0 && frame % (uint32_t)n == 0;
}

bool DepthTested(ID3D11DeviceContext* c) { return (DsBits(c) & kDsTest) != 0; }

bool BeforeDraw(ID3D11DeviceContext* c, int target, uint64_t key) {
    if (g_SkyInside || g_ToneInside) return false;   // our own draws (the sky, the skin tone)
    if (!AnyActive()) return false;
    if (!AnyScene() && !AnyDepth() && !g_VmDepthOn.load(std::memory_order_relaxed)) return false;
    if (target == kAttach) {
        if (HasColorTarget(c)) {
            g_TrackCtx = c;
            if (!g_MainRt || !g_MainDsv) {
                const uint32_t w = RtWidth(c);
                if (w > g_CandW) {
                    g_CandW = w;
                    g_CandRt = BoundRtResource(c);
                    g_CandDsv = BoundDsvResource(c);
                }
            }
        }
        if (c == g_TrackCtx) {
            const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
            if (g_TrackFrame != frame) RollFrame(frame);
            if (g_DbgDepthAt.load(std::memory_order_relaxed) == g_DbgDrawIdx++) DbgCopyAt(c, nullptr);
            if (g_MainRt && BoundRtResource(c) == g_MainRt && g_CopiedRun < 0) ++g_MainDraws;
            if (g_MainDsv && BoundDsvResource(c) == g_MainDsv) ++g_WritesSinceClear;
        }
        return false;
    }
    // Everything below is the shared pipeline: the gloves' draws are marked
    // draws of the viewmodel run like the weapon's.
    bool weapon = ValidTarget(target);
    if (weapon && !HasColorTarget(c)) weapon = false;
    if (weapon) g_TrackCtx = c;
    // Deferred contexts record out of order with the immediate one; their
    // draws would only scramble the run count.
    if (c != g_TrackCtx) return false;
    SnapScope snap(c);
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    if (g_TrackFrame != frame) RollFrame(frame);
    if (!weapon && g_EnvCubeFrame != frame && g_MainRt && BoundRtResource(c) == g_MainRt) {
        ID3D11ShaderResourceView* s10 = nullptr;
        c->PSGetShaderResources(10, 1, &s10);
        if (s10) {
            if (IsCubeArraySrv(s10)) {
                Hold(g_EnvCubeSrv, s10);
                g_EnvCubeFrame = frame;
            }
            s10->Release();
        }
    }
    if (g_DbgDepthAt.load(std::memory_order_relaxed) == g_DbgDrawIdx++) DbgCopyAt(c, nullptr);
    ID3D11Buffer* b1 = nullptr;
    c->VSGetConstantBuffers(1, 1, &b1);
    if (b1) b1->Release();   // only the address is kept, for comparison
    if (g_Run < 0 || b1 != g_RunB1) {
        g_RunB1 = b1;
        if (g_Run < kMaxRuns - 1) ++g_Run;
    }
    if (g_MainRt && BoundRtResource(c) == g_MainRt) {
        if (g_ShadowRun < 0 && g_StencilClearFrame == frame && g_MainDsv && BoundDsvResource(c) == g_MainDsv) {
            if ((DsBits(c) & kDsWrite) || (weapon && !DepthTested(c))) {
                if (!weapon && g_MainDraws * 2 < g_MainDrawsAtStart) {
                    // Too early: the world is still to come. The next stencil
                    // clear (or the marked draw, below) starts it instead.
                    g_StencilClearFrame = ~0u;
                    g_EventsEarly.fetch_add(1, std::memory_order_relaxed);
                    const ULONGLONG now = GetTickCount64();
                    if (now >= g_EarlyLogAt) {
                        g_EarlyLogAt = now + 1000;
                        Logf("WeaponFX: stencil event refused at #%d - %u screen draws so far, %u last frame",
                             g_DbgDrawIdx - 1, g_MainDraws, g_MainDrawsAtStart);
                    }
                } else {
                    g_ShadowRun = g_Run;
                    g_ShadowDraw = g_DbgDrawIdx - 1;
                    if (g_CopiedRun < 0 && !DbgMiss(frame)) StartViewmodel(c, frame);
                }
            }
        }
        if (g_CopiedRun < 0) ++g_MainDraws;
        if (weapon && g_TruthRun < 0 && !DepthTested(c)) {
            g_TruthRun = g_Run;
            g_TruthDraw = g_DbgDrawIdx - 1;
        }
    }
    if (weapon && !DepthTested(c)) {
        const uint32_t w = RtWidth(c);
        if (w > g_CandW) {
            g_CandW = w;
            g_CandRt = BoundRtResource(c);
            g_CandDsv = BoundDsvResource(c);
        }
    }
    // The fallback: no start this frame (no stencil event, or the targets
    // not learnt yet), yet here is the weapon in hands - drawn without a depth
    // test on the screen target, ours or the engine's pass of it. Without it
    // such a frame has no copy at all: the black blink while turning
    // (2026-10-16). It starts late: the hand pieces drawn before the weapon
    // are in the main depth only, so that frame's viewmodel depth is a copy of
    // it as it is (g_LateStartFrame, PrepareVmDepth).
    //
    // A marked draw only. The weapon's vertex buffer is a pool the world is
    // drawn from too (the set holds one buffer), and a match on it alone
    // started the viewmodel at a world draw on a weapon switch: everything
    // after it went to our viewmodel depth and the whole screen blinked
    // (2026-10-16). Such matches are counted and logged, never started on.
    // The cost: with the weapon kept (replace off) a fallback frame copies
    // after the engine's skin pass, and that one frame shows the skin.
    if (g_CopiedRun < 0 && !DbgMiss(frame) && g_MainRt && BoundRtResource(c) == g_MainRt && !DepthTested(c)) {
        const int set = g_VmVbCur ^ 1;
        if (weapon) {
            const ULONGLONG now = GetTickCount64();
            if (now >= g_LateLogAt) {
                g_LateLogAt = now + 1000;
                Logf("WeaponFX: late viewmodel start at a marked draw #%d of ~%d, run %d (stencil event this frame: %s)",
                     g_DbgDrawIdx - 1, g_DbgDrawsLastFrame, g_Run, g_StencilClearFrame == frame ? "seen" : "none");
            }
            g_LateStartFrame = frame;
            StartViewmodel(c, frame);
            g_LateStarts.fetch_add(1, std::memory_order_relaxed);
        } else if (g_VmVbCount[set] && InSet(g_VmVb[set], g_VmVbCount[set], BoundVb0(c), key) &&
                   g_VbOnlyFrame != frame) {
            g_VbOnlyFrame = frame;
            g_VbOnlyRefused.fetch_add(1, std::memory_order_relaxed);
            const ULONGLONG now = GetTickCount64();
            if (now >= g_VbOnlyLogAt) {
                g_VbOnlyLogAt = now + 1000;
                Logf("WeaponFX: refused a viewmodel start on the weapon's vertex buffer alone at #%d of ~%d, run %d",
                     g_DbgDrawIdx - 1, g_DbgDrawsLastFrame, g_Run);
            }
        }
    }
    if (weapon) {
        // Once the viewmodel has started (g_CopiedRun >= 0) or we are at/past
        // the predicted run, take the scene copy right before any target that
        // actually reads the scene (so opaque sleeves/gloves/hands drawn first
        // do not lock the scene copy before they are drawn).
        if (ReadsScene(target)) {
            if (g_CopiedRun >= 0 || (g_PredictedRun >= 0 && g_Run >= g_PredictedRun))
                CopyBeforeWeapon(c, frame, target);
            CopyLateRun(c, frame);
        }
        if (g_RunWeapon[g_Run] < 0xFFFF) ++g_RunWeapon[g_Run];
        {
            const unsigned dsb = DsBits(c);
            if ((dsb & kDsPresent) && !(dsb & kDsTest) && g_RunNoZ[g_Run] < 0xFFFF) ++g_RunNoZ[g_Run];
            if (!g_RunRtW[g_Run]) g_RunRtW[g_Run] = RtWidth(c);
        }
        // Learn the weapon's own meshes with their exact draw key
        // (VB0 + IndexCount/StartIndex/BaseVertex), so an unmarked pass of that
        // same mesh (its depth prepass) is matched without colliding with the
        // unmarked base skin pass of an overlay-mode character target.
        // The charm's meshes too: its own engine passes are the weapon's kind (same shader).
        if ((target == kWeapon || target == kCharm) && key && g_CopiedRun >= 0 && g_Run >= g_CopiedRun && (g_VmRuns >> (g_Run - g_CopiedRun) & 1)) {
            const void* vb = BoundVb0(c);
            int& n = g_VmVbCount[g_VmVbCur];
            if (vb && n < kMaxVmVbs && !InSet(g_VmVb[g_VmVbCur], n, vb, key)) g_VmVb[g_VmVbCur][n++] = { vb, key };
            int& h = g_HandVbCount[g_VmVbCur];
            if (vb && g_Run == g_CopiedRun && h < kMaxVmVbs && !InSet(g_HandVb[g_VmVbCur], h, vb, key)) g_HandVb[g_VmVbCur][h++] = { vb, key };
        }
        return false;
    }
    ++g_OtherDraws;
    {
        const int set = g_VmVbCur ^ 1;
        const bool hasColor = HasColorTarget(c);
        if (hasColor && g_VmVbCount[set] && InSet(g_VmVb[set], g_VmVbCount[set], BoundVb0(c), key)) {
            if (g_MarkerPs && InVmRun(frame)) {
                ID3D11PixelShader* ps = nullptr;
                c->PSGetShader(&ps, nullptr, nullptr);
                if (ps) ps->Release();
                if (ps == g_MarkerPs) { g_MarkerPassSkips.fetch_add(1, std::memory_order_relaxed); return true; }
            }
        }
    }
    {
        const unsigned dsb = DsBits(c);
        if (dsb & kDsWrite) {
            if (g_RunWrites[g_Run] < 0xFFFF && HasColorTarget(c)) ++g_RunWrites[g_Run];
            if (g_MainDsv && BoundDsvResource(c) == g_MainDsv) ++g_WritesSinceClear;
        }
        if ((dsb & kDsStencilWrite) && g_MainDsv && BoundDsvResource(c) == g_MainDsv) {
            ++g_StencilWritesSinceClear;
            g_MainStencilKnown = false;
        }
    }
    // The prepass draw of the weapon in hands: its exact mesh (VB0 + key), no
    // colour target, the main depth. Shadow maps are other depth targets and keep it.
    // Only before the viewmodel starts (g_CopiedRun < 0): inside the viewmodel
    // runs the game also issues depth-only draws for the hands/gloves, and
    // dropping them here left the gloves without depth.
    // Not in third person: the world model of the weapon is the same mesh, and dropping its prepass for
    // the ~30 frames until the targets were learnt again drew its chams wrong (Wireframe solid, Glow
    // behind the body) right after the switch from first person (2026-12-02).
    const int used = g_VmVbCur ^ 1;
    if (g_CopiedRun >= 0 || !g_VmVbCount[used] || !g_MainDsv || InAttachmentPass()) return false;
    if (!InSet(g_VmVb[used], g_VmVbCount[used], BoundVb0(c), key)) return false;
    if (HasColorTarget(c) || BoundDsvResource(c) != g_MainDsv) return false;
    g_PrepassSkips.fetch_add(1, std::memory_order_relaxed);
    ++g_FramePrepassDrops;
    return true;
}

// Our viewmodel depth cleared to (far, `stencil`) next to a clear of the main
// depth, ahead of the viewmodel run; PrepareVmDepth takes it while the main
// stencil stays that value.
void EarlyVmClear(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, const void* res, uint32_t frame, uint8_t stencil) {
    if (!g_VmDepthOn.load(std::memory_order_relaxed) || !VmDepthFits(dsv, res)) return;
    {
        TimedCopy tc(c);
        c->ClearDepthStencilView(g_VmDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, stencil);
    }
    g_VmDepthFrame = frame;
    g_VmDepthClearGen = g_MainDepthClears;
    g_VmClearedStencil = stencil;
    g_VmDepthReady = true;
    g_VmDepthEarly = true;
    g_VmDepthEarlyAll.fetch_add(1, std::memory_order_relaxed);
}

void BeforeClearDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, unsigned flags, uint8_t stencil) {
    // Clears count in the bisect, as they do in a dump of the frame's draws.
    if (dsv && c == g_TrackCtx && g_DbgDepthAt.load(std::memory_order_relaxed) == g_DbgDrawIdx++ &&
        (flags & D3D11_CLEAR_DEPTH))
        DbgCopyAt(c, dsv);
    if (!(flags & D3D11_CLEAR_DEPTH)) {
        // The sky pass, whether or not a weapon effect is on (the screen target
        // is learnt from the weapon's marked draws, so some weapon effect must be).
        if (g_SkyOn.load(std::memory_order_relaxed)) {
            ++g_SkyStencilClears;
            if (dsv && c == g_TrackCtx && g_MainDsv && !g_SkyInside && ResourceOf(dsv) == g_MainDsv) SkyDraw(c);
            else SkyLog(!dsv ? "no dsv" : c != g_TrackCtx ? "not the tracked context" : !g_MainDsv ? "screen depth not learnt" : "clear is another depth buffer");
        }
        // Stencil only: the shadow start's event.
        if (dsv && c == g_TrackCtx && g_MainDsv && AnyActive()) {
            ID3D11Resource* r = nullptr;
            dsv->GetResource(&r);
            if (r) r->Release();
            const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
            if (g_TrackFrame != frame) RollFrame(frame);
            if (r == g_MainDsv) {
                g_StencilClearFrame = frame;
                g_StencilClearValue = stencil;
                g_StencilClearGen = g_MainDepthClears;
                if (flags & D3D11_CLEAR_STENCIL) {
                    g_MainStencilKnown = true;
                    g_MainStencilValue = stencil;
                }
                if (g_DefAttachN > 0 && g_DefAttachFrame == frame && g_WritesSinceClear >= 20)
                    FlushDeferredAttach(c, dsv, frame);
                EarlyVmClear(c, dsv, r, frame, stencil);
            }
        }
        return;
    }
    if (dsv && c == g_TrackCtx && g_MainDsv) {
        ID3D11Resource* r = nullptr;
        dsv->GetResource(&r);
        if (r) r->Release();
        if (r == g_MainDsv) {
            ++g_MainDepthClears;
            g_LastMainClearFlags = flags;
            g_LastMainClearStencil = stencil;
            g_StencilWritesSinceClear = 0;
            if (flags & D3D11_CLEAR_STENCIL) {
                g_MainStencilKnown = true;
                g_MainStencilValue = stencil;
            }
            // Ours next to the game's own clear, where the GPU wait a clear
            // brings is already paid - only after this frame's stencil event:
            // the depth clears before it are other passes' (BeforeClearDepth
            // header), and a clear of ours there would be wasted.
            const uint32_t now = g_Frame.load(std::memory_order_relaxed);
            if (g_MainStencilKnown && g_StencilClearFrame == now) EarlyVmClear(c, dsv, r, now, g_MainStencilValue);
        }
    }
    if (!dsv || !AnyDepth()) return;
    if (c != g_TrackCtx || !g_MainDsv) return;
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    if (g_TrackFrame != frame) RollFrame(frame);
    // Only before the viewmodel run: each such clear overwrites the copy, so
    // the last one before the run - the one after the world - is what stays.
    if (g_PredictedRun < 0 || g_Run >= g_PredictedRun) return;
    ID3D11Resource* r = nullptr;
    dsv->GetResource(&r);
    if (r) r->Release();
    if (r != g_MainDsv) return;
    g_WritesSinceClear = 0;
    if (CopyDepthFrom(dsv, c)) {
        g_DepthReady = true;
        g_DepthClearFrame = frame;
    }
}

bool LoadTexture(int target, int index, const char* path) {
    if (!g_Dev || !ValidTarget(target) || index < 0 || index >= kTextures) return false;
    std::atomic<ID3D11ShaderResourceView*>& slot = g_Prog[target].tex[index];
    const char* who = kTargetName[target];
    if (!path || !*path) {
        Retire(slot.exchange(nullptr, std::memory_order_acq_rel));
        Logf("WeaponFX: %s texture %d off", who, index);
        return true;
    }
    uint8_t* px = nullptr;
    UINT w = 0, h = 0;
    if (!DecodeImage(path, &px, &w, &h)) { Logf("WeaponFX: %s texture %d - cannot decode %s", who, index, path); return false; }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    // Linear, not sRGB: these are masks and data first. A colour picture read
    // through one comes out a little light, which is the cheaper mistake.
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = { 1, 0 };
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { px, w * 4, 0 };
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    const bool ok = SUCCEEDED(g_Dev->CreateTexture2D(&td, &init, &tex)) && tex &&
                    SUCCEEDED(g_Dev->CreateShaderResourceView(tex, nullptr, &srv)) && srv;
    HeapFree(GetProcessHeap(), 0, px);
    if (tex) tex->Release();   // the view holds it
    if (!ok) { Logf("WeaponFX: %s texture %d - upload failed (%ux%u)", who, index, w, h); return false; }
    Retire(slot.exchange(srv, std::memory_order_acq_rel));
    Logf("WeaponFX: %s texture %d = %s (%ux%u)", who, index, path, w, h);
    return true;
}

void SetParam(int target, int index, float x, float y, float z, float w) {
    if (!ValidTarget(target) || index < 0 || index >= kParams) return;
    std::atomic<float>* p = g_Prog[target].param[index];
    p[0].store(x, std::memory_order_relaxed);
    p[1].store(y, std::memory_order_relaxed);
    p[2].store(z, std::memory_order_relaxed);
    p[3].store(w, std::memory_order_relaxed);
}

bool SetFrames(int target, ID3D11ShaderResourceView* frames, float fps) {
    if (!ValidTarget(target)) return false;
    Program& prog = g_Prog[target];
    uint32_t count = 0;
    if (frames) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
        frames->GetDesc(&d);
        // A plain 2D view would bind and sample as garbage behind a
        // Texture2DArray declaration with no error anywhere.
        if (d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DARRAY || d.Texture2DArray.ArraySize == 0 ||
            !(fps > 0.0f && fps <= 1000.0f)) {
            Logf("WeaponFX: %s frames refused (not a texture array, or fps %.3f)", kTargetName[target], fps);
            return false;
        }
        count = d.Texture2DArray.ArraySize;
        frames->AddRef();
    }
    // Count first to zero, then the view, then the count: a draw between the
    // stores sees either no frames or a view with a count that fits it.
    prog.frameCount.store(0, std::memory_order_release);
    prog.frameFps.store(fps, std::memory_order_relaxed);
    Retire(prog.frames.exchange(frames, std::memory_order_acq_rel));
    prog.frameCount.store(count, std::memory_order_release);
    Logf("WeaponFX: %s frames %s (%u at %.2f fps)", kTargetName[target], frames ? "set" : "off", count, fps);
    return true;
}

bool Begin(ID3D11DeviceContext* c, int target, Bound& saved) {
    saved = {};
    if (!ValidTarget(target)) return false;
    Program& prog = g_Prog[target];
    ID3D11PixelShader* ours = prog.ps.load(std::memory_order_acquire);
    if (!ours || !g_Cb || !HasColorTarget(c)) return false;

    FxConstants k = {};
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const int64_t prev = g_LastTick.exchange(now.QuadPart, std::memory_order_relaxed);
    const double freq = g_Freq.QuadPart ? (double)g_Freq.QuadPart : 1.0;
    k.time[0] = (float)((double)(now.QuadPart - prog.t0.QuadPart) / freq);
    k.time[1] = prev ? (float)((double)(now.QuadPart - prev) / freq) : 0.0f;
    k.time[2] = (float)prog.draws.fetch_add(1, std::memory_order_relaxed);
    k.time[3] = (float)target;   // IsGloves() in weaponfx.hlsli
    D3D11_VIEWPORT vp = {};
    UINT nvp = 1;
    c->RSGetViewports(&nvp, &vp);
    if (nvp && vp.Width > 0.0f && vp.Height > 0.0f) {
        k.screen[0] = vp.Width;
        k.screen[1] = vp.Height;
        k.screen[2] = 1.0f / vp.Width;
        k.screen[3] = 1.0f / vp.Height;
    }
    for (int i = 0; i < kParams; ++i)
        for (int j = 0; j < 4; ++j) k.param[i][j] = prog.param[i][j].load(std::memory_order_relaxed);
#ifndef WFX_PUBLIC
    if (target != kAttach && g_SkinCapture.load(std::memory_order_relaxed)) {
        LinkSkinMap(g_CurMesh, target);
        float tone[4];
        SkinTone(c, g_Frame.load(std::memory_order_relaxed), target, tone);
    }
#endif
    ID3D11ShaderResourceView* frameView = prog.frames.load(std::memory_order_acquire);
    const uint32_t frameCount = prog.frameCount.load(std::memory_order_acquire);
    if (frameView && frameCount) {
        k.frames[0] = (float)frameCount;
        k.frames[1] = prog.frameFps.load(std::memory_order_relaxed);
    } else {
        frameView = nullptr;
    }

    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(c->Map(g_Cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData) return false;
    memcpy(m.pData, &k, sizeof(k));
    c->Unmap(g_Cb, 0);

    // Before our shader is bound: the copy has to hold what was under the
    // weapon, not the weapon.
    ID3D11ShaderResourceView* views[kViews] = {};
    const bool scene = prog.usesScene.load(std::memory_order_acquire);
    const bool depth = prog.usesDepth.load(std::memory_order_acquire);
    if (target == kAttach) {
        if (scene && g_AttachSceneSrv) {
            views[0] = g_AttachSceneSrv;
            views[2 + kTextures] = g_AttachSceneSrv;
        }
        for (int i = 0; i < kTextures; ++i) views[1 + i] = prog.tex[i].load(std::memory_order_acquire);
        views[kFramesView] = frameView;
        if (depth && g_AttachDepthSrv) views[1 + kTextures] = g_AttachDepthSrv;
    } else {
        const bool copies = (scene || depth) && EnsureCopies(c);
        if (scene && !copies) {   // TEMPORARY diagnostics (2026-11-20): a scene reader with no copy
            static ULONGLONG s_next = 0;
            const ULONGLONG nowT = GetTickCount64();
            if (nowT >= s_next) {
                s_next = nowT + 500;
                Logf("WeaponFX: NO SCENE COPY for target %d - run %d predicted %d copiedRun %d inVmRun %d mainRt %d frame %u sceneDone %u vmSceneFrame %u",
                     target, g_Run, g_PredictedRun, g_CopiedRun, (int)InVmRun(g_Frame.load(std::memory_order_relaxed)),
                     (int)(g_MainRt && BoundRtResource(c) == g_MainRt), g_Frame.load(std::memory_order_relaxed), g_SceneDoneFrame,
                     g_VmSceneFrame);
            }
        }
        if (scene && copies) views[0] = g_SceneSrv;
        if (scene && copies) views[2 + kTextures] = g_PrevSceneSrv;
        if (scene) NoteWeaponDraw(c, copies, copies && g_EnsureStale);
        if (scene && g_RingState.load(std::memory_order_relaxed) == 1 && g_MainRt && BoundRtResource(c) == g_MainRt &&
            g_PredictedRun >= 0 && g_Run >= g_PredictedRun) {
            const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
            const RingMeta mt = { frame, g_Run, g_PredictedRun, g_CopiedRun, g_LastCopyDraw, (uint32_t)(g_DbgDrawIdx - 1),
                                  copies, g_SceneDoneFrame == frame };
            RingRecord(c, copies ? g_SceneSrv : nullptr, mt);
        }
        if (g_Trace == 2)
            Logf("WeaponFX: trace #%d run %d our draw, copies %d, rt %p, scene view %p", g_DbgDrawIdx - 1, g_Run, (int)copies,
                 BoundRtResource(c), (void*)(copies ? g_SceneSrv : nullptr));
        for (int i = 0; i < kTextures; ++i) views[1 + i] = prog.tex[i].load(std::memory_order_acquire);
        views[kFramesView] = frameView;
        if (depth && copies && g_DepthReady) views[1 + kTextures] = g_DepthSrv;
        if (depth && g_DbgDepthAt.load(std::memory_order_relaxed) >= 0 && g_DbgDepthSrv) views[1 + kTextures] = g_DbgDepthSrv;
        if (scene && g_DbgDepthAt.load(std::memory_order_relaxed) >= 0 && g_DbgSceneSrv) views[0] = g_DbgSceneSrv;
    }

    c->PSGetShader(&saved.ps, nullptr, nullptr);
    if (saved.ps && target != kAttach) g_MarkerPs = saved.ps;
    // The slice, where the context has the 11.1 interface (Windows 8+: always).
    ID3D11DeviceContext1* c1 = nullptr;
    if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) && c1) {
        c1->PSGetConstantBuffers1(kCbSlot, 1, &saved.cb, &saved.cbFirst, &saved.cbNum);
        c1->Release();
        saved.cbSliced = true;
    } else {
        c->PSGetConstantBuffers(kCbSlot, 1, &saved.cb);
    }
    c->PSGetShaderResources(kSceneSlot, kViews, saved.srv);
    c->PSGetShaderResources(10, 1, &saved.envSrv);
    if (IsCubeArraySrv(saved.envSrv)) {
        Hold(g_EnvCubeSrv, saved.envSrv);
    } else if (g_EnvCubeSrv) {
        c->PSSetShaderResources(10, 1, &g_EnvCubeSrv);
        saved.envReplaced = true;
    }
    c->OMGetBlendState(&saved.blend, saved.blendFactor, &saved.sampleMask);
    c->PSSetShader(ours, nullptr, 0);
    c->PSSetConstantBuffers(kCbSlot, 1, &g_Cb);
    c->PSSetShaderResources(kSceneSlot, kViews, views);
    ID3D11BlendState* useBlend = g_Blend;
    if (prog.isBuiltin.load(std::memory_order_relaxed) && prog.param[0][3].load(std::memory_order_relaxed) < 0.5f) {
        if (!g_MulBlend && g_Dev) {
            D3D11_BLEND_DESC mb = {};
            D3D11_RENDER_TARGET_BLEND_DESC& rt = mb.RenderTarget[0];
            rt.BlendEnable = TRUE;
            rt.SrcBlend = D3D11_BLEND_DEST_COLOR;
            rt.DestBlend = D3D11_BLEND_ZERO;
            rt.BlendOp = D3D11_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
            rt.DestBlendAlpha = D3D11_BLEND_ONE;
            rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
            rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            if (FAILED(g_Dev->CreateBlendState(&mb, &g_MulBlend))) g_MulBlend = nullptr;
        }
        if (g_MulBlend) useBlend = g_MulBlend;
    }
    c->OMSetBlendState(useBlend, nullptr, 0xFFFFFFFFu);
    saved.on = true;
    return true;
}

void End(ID3D11DeviceContext* c, Bound& saved) {
    if (!saved.on) return;
    c->PSSetShader(saved.ps, nullptr, 0);
    ID3D11DeviceContext1* c1 = nullptr;
    if (saved.cbSliced && saved.cb && SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) && c1) {
        c1->PSSetConstantBuffers1(kCbSlot, 1, &saved.cb, &saved.cbFirst, &saved.cbNum);
        c1->Release();
    } else {
        c->PSSetConstantBuffers(kCbSlot, 1, &saved.cb);
    }
    c->PSSetShaderResources(kSceneSlot, kViews, saved.srv);
    if (saved.envReplaced) c->PSSetShaderResources(10, 1, &saved.envSrv);
    c->OMSetBlendState(saved.blend, saved.blendFactor, saved.sampleMask);
    if (saved.ps) saved.ps->Release();
    if (saved.cb) saved.cb->Release();
    if (saved.blend) saved.blend->Release();
    if (saved.envSrv) saved.envSrv->Release();
    for (ID3D11ShaderResourceView*& v : saved.srv)
        if (v) v->Release();
    saved = {};
}

namespace {
bool DrawInner(ID3D11DeviceContext* c, int target, IssueFn issue, void* ctx, uint64_t key,
               const DrawIndexedArgs* diArgs);
}

bool Draw(ID3D11DeviceContext* c, int target, IssueFn issue, void* ctx, uint64_t key,
          const DrawIndexedArgs* diArgs) {
    if (g_SkyInside || g_ToneInside) { issue(ctx); return false; }
    if (!ValidTarget(target) || !g_Prog[target].ps.load(std::memory_order_relaxed) || c != g_TrackCtx)
        return DrawInner(c, target, issue, ctx, key, diArgs);
    const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
    const DrawSig sig = SigOf(c, key);
    if (key && g_LastSigFrame == frame && memcmp(&sig, &g_LastSig, sizeof(sig)) == 0) ++g_FrameDups;
    g_LastSig = sig;
    g_LastSigFrame = frame;
    const int t = TimerOpen(c, kTimeDraw);
    const bool on = DrawInner(c, target, issue, ctx, key, diArgs);
    TimerClose(c, t);
    return on;
}

namespace {
thread_local bool g_InVmPass = false;   // SetViewmodelPass
thread_local bool g_InRoPass = false;   // SetRenderObjectsPass
std::atomic<bool> g_ThirdPerson{false};   // SetThirdPerson

bool DrawInner(ID3D11DeviceContext* c, int target, IssueFn issue, void* ctx, uint64_t key,
               const DrawIndexedArgs* diArgs) {
#ifndef WFX_PUBLIC
    g_CurMesh = g_SkinCapture.load(std::memory_order_relaxed) ? MeshKey(BoundVb0(c), diArgs) : 0;
    // The engine's own draw of a mesh we overlay (the weapon's, the gloves', the hands'): its colour
    // map, for that target's skin colour. Before any path below: not all of them take the same one.
    // Only in the viewmodel run: a world draw that happens to share a key never gives the colour.
    if (g_CurMesh && !ValidTarget(target) && HasColorTarget(c) && InVmRun(g_Frame.load(std::memory_order_relaxed))) {
        const int owner = OverlayTargetOf(g_CurMesh);
        if (owner >= 0) NoteSkinMap(c, g_CurMesh, g_Frame.load(std::memory_order_relaxed), owner);
    }
#else
    (void)diArgs;
#endif
    // A marked draw whose target has no shader (the gloves marked while their
    // shader failed to load) is issued as the engine's own, not with ours.
    bool weapon = ValidTarget(target) && g_Prog[target].ps.load(std::memory_order_relaxed);
    // Never into an 8-bit RGBA target. The viewmodel's items go through more than
    // one pass of the engine, and one of them (seen 2026-11-20 on build 2000948:
    // R8G8B8A8_TYPELESS, 1600x900, one target, PS of the character shader) is the
    // source of the glow outline. Marked draws of the hands there were replaced
    // by our shader as well, and the glow of every model - the cheat's included -
    // came out in our colours (the effect's rim colour, round every enemy). The
    // screen's own colour target is floating point (R11G11B10 here).
    if (weapon) {
        static const void* s_rt = nullptr;
        static bool s_8bit = false;
        const void* rt = BoundRtResource(c);
        if (rt != s_rt) {
            s_rt = rt;
            s_8bit = false;
            ID3D11Texture2D* t2 = nullptr;
            if (rt && SUCCEEDED(((ID3D11Resource*)rt)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t2)) && t2) {
                D3D11_TEXTURE2D_DESC td = {};
                t2->GetDesc(&td);
                t2->Release();
                s_8bit = td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || td.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                         td.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            }
        }
        if (s_8bit) {
            g_Glow8bitSkips.fetch_add(1, std::memory_order_relaxed);
            weapon = false;
        }
    }
    Bound fx;
    if (target == kAttach) {
        if (weapon) {
            bool drawn = false;
            if (DrawAttachment(c, target, issue, ctx, &drawn, diArgs)) return drawn;
        }
        issue(ctx);
        return false;
    }
    ID3D11DepthStencilView* mainDsv = nullptr;
    // A draw that is not ours and not made inside a viewmodel RenderObjects call
    // is none of the viewmodel's, wherever the run counter stands: the cheat's
    // enemy chams and glow come after the viewmodel starts and were pointed at
    // our depth, losing the world behind walls and the stencil of the glow.
    if ((!weapon && g_InRoPass && !g_InVmPass) || !InViewmodelRun(c, &mainDsv)) {
        bool drawn = false;
        int why = kWhyOff;
        if (weapon && DrawMissedWeapon(c, target, issue, ctx, &drawn, &why)) return drawn;
        const bool on = weapon && Begin(c, target, fx);
        if (on) NoteNoDepth(c, why);
        issue(ctx);
        End(c, fx);
        return on;
    }
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* none = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &none);
    if (none) none->Release();   // mainDsv already holds it
    ID3D11DepthStencilState* ds = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&ds, &ref);
    D3D11_DEPTH_STENCIL_DESC dd = {};
    if (ds) ds->GetDesc(&dd);
    // A draw that tests and writes depth itself (the hands) lays its own depth
    // down; the rest - the weapon's passes, ours, anything without a write -
    // get a depth-only pass first, so what is drawn later still finds them.
    const bool writes = ds && dd.DepthEnable && dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
    // Not the engine's own passes of the weapon (its exact meshes, unmarked): they
    // write no depth in the game either, and their depth lands a hair in front
    // of ours - our draw then failed LESS_EQUAL on its own surface and the
    // marker's black showed through in the P2000's grip (2026-10-15).
    const int used = g_VmVbCur ^ 1;
    const bool weaponPass = !weapon && InSet(g_VmVb[used], g_VmVbCount[used], BoundVb0(c), key);
    // Not for the weapon under an effect that reads the scene. With the
    // weapon's own depth in our buffer the see-through came out black under
    // the weapon (2026-10-15: the separate pass and a depth write in our
    // colour pass both did it, the engine's passes under a depth test did not
    // help; the cause was not pinned down). A see-through weapon shows the
    // scene on its far side anyway; the fingers still hide it - they are
    // drawn first and write depth. Opaque effects keep the pass: without it
    // their far side shows through the near one.
    // A draw that does not test depth is none of the viewmodel's (its hands and
    // weapon test and write it). Seen 2026-11-20 on build 2000948: ~4 full-screen
    // quads a frame in the run, depth test off, STENCIL test on. The cheat's
    // behind-wall chams are composited by passes like these against the main
    // depth's stencil; taken for the viewmodel they were pointed at our depth,
    // whose stencil is not the main one, and drew nothing. They run as the
    // engine had it.
    // Nor is a blended draw made outside a viewmodel RenderObjects call: the world's
    // own passes that run between the viewmodel's start and its end (a projected
    // shadow or decal - seen on de_cbble with the night mode on: a dark quad on the
    // floor, visible through walls) were pointed at our cleared depth and lost the
    // world's.
    bool blended = false;
    if (!weapon && !weaponPass && !g_InVmPass) {
        ID3D11BlendState* bs0 = nullptr;
        float bf0[4];
        UINT sm0 = 0;
        c->OMGetBlendState(&bs0, bf0, &sm0);
        if (bs0) {
            D3D11_BLEND_DESC bd0 = {};
            bs0->GetDesc(&bd0);
            bs0->Release();
            blended = bd0.RenderTarget[0].BlendEnable != 0;
        }
    }
    if (!weapon && !weaponPass && (!(ds && dd.DepthEnable) || blended)) {
        issue(ctx);
        for (ID3D11RenderTargetView* v : rtv)
            if (v) v->Release();
        if (ds) ds->Release();
        mainDsv->Release();
        g_VmDepthSkipped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const bool selfDepth = weapon;
    const bool noPre = (g_DebugBits.load(std::memory_order_relaxed) & kDbgNoVmPrepass) && !weapon;
    {
        const uint32_t frame = g_Frame.load(std::memory_order_relaxed);
        if ((g_DebugBits.load(std::memory_order_relaxed) & kDbgTraceVm) && g_VmTraceFrame == ~0u) {
            g_VmTraceFrame = frame;
            g_VmTraceLines = 0;
        }
        if (g_VmTraceFrame == frame && g_VmTraceLines < 160) {
            ++g_VmTraceLines;
            D3D11_VIEWPORT vp = {};
            UINT nvp = 1;
            c->RSGetViewports(&nvp, &vp);
            ID3D11PixelShader* ps = nullptr;
            c->PSGetShader(&ps, nullptr, nullptr);
            if (ps) ps->Release();
            ID3D11BlendState* bs = nullptr;
            float bf[4];
            UINT sm = 0;
            c->OMGetBlendState(&bs, bf, &sm);
            D3D11_BLEND_DESC bd = {};
            if (bs) { bs->GetDesc(&bd); bs->Release(); }
            int nrt = 0;
            for (ID3D11RenderTargetView* v : rtv) nrt += v ? 1 : 0;
            Logf("WeaponFX: vm #%d run %d target %d ds %d z %d w %d func %d st %d ref %u | rt %d main %d vp %.0fx%.0f "
                 "ps %p blend %d vb %p",
                 g_VmTraceLines, g_Run, target, ds ? 1 : 0, (int)dd.DepthEnable, (int)dd.DepthWriteMask, (int)dd.DepthFunc,
                 (int)dd.StencilEnable, ref, nrt, rtv[0] && BoundRtResource(c) == g_MainRt ? 1 : 0, vp.Width, vp.Height,
                 (void*)ps, (int)bd.RenderTarget[0].BlendEnable, (void*)BoundVb0(c));
        } else if (g_VmTraceFrame != ~0u && g_VmTraceFrame != frame) {
            g_VmTraceFrame = ~0u;
            g_DebugBits.fetch_and(~(unsigned)kDbgTraceVm, std::memory_order_relaxed);
        }
    }
    // Everything in the viewmodel run is drawn into the MAIN depth-stencil, as the game
    // does, never into a buffer of our own (bisected 2026-11-20 on build 2000948).
    // Since we draw into `mainDsv` directly (not a separate `g_VmDsv`), any unmarked
    // draw (`!weapon && !weaponPass`) must simply execute with its own D3D11 state:
    // issuing a synthetic depth-only `g_DsPre` pass into `mainDsv` before non-writing
    // draws (such as Nixware's chams passes or EQUAL-tested passes) corrupted `mainDsv`
    // and made all chams and shaders flicker!
    if (!weapon && !weaponPass && g_VmDsv) {
        c->OMSetRenderTargets(0, nullptr, g_VmDsv);
        c->OMSetDepthStencilState(g_DsPre, 0);
        IssueDepthOnly(c, issue, ctx);
        // The colour is the engine's own, in the main depth and stencil: the cheat's
        // enemy glow reads them after the viewmodel, and with the colour pass pointed
        // at our buffer the main ones lacked what the engine writes there and the glow
        // came out as a haze over the whole enemy. Our buffer gets the depth only, which
        // is all the weapon (drawn against it) needs of the hands.
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, mainDsv);
        c->OMSetDepthStencilState(ds, ref);
        issue(ctx);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, mainDsv);
        c->OMSetDepthStencilState(ds, ref);
        for (ID3D11RenderTargetView* v : rtv)
            if (v) v->Release();
        if (ds) ds->Release();
        mainDsv->Release();
        g_VmDepthDraws.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (weaponPass && g_VmDsv && g_Prog[kWeapon].ps.load(std::memory_order_relaxed) &&
        !g_Prog[kWeapon].usesScene.load(std::memory_order_relaxed))
        PrimeSkinDepth(c, issue, ctx);   // the targets and the depth state are set again below
    if (selfDepth && !noPre) {
        ID3D11DepthStencilView* targetDsv = g_VmDsv ? g_VmDsv : mainDsv;
        c->OMSetRenderTargets(0, nullptr, targetDsv);
        c->OMSetDepthStencilState(g_DsPre, 0);
        IssueDepthOnly(c, issue, ctx);
        g_VmDepthPre.fetch_add(1, std::memory_order_relaxed);
        // The gloves, hands or sleeves under our shader also into the MAIN depth, as the
        // engine's own draw of them would: the weapon's own passes (an overlay weapon, or
        // none under an effect) are drawn in the main depth, and with these only in ours
        // the whole grip came out over the gloves' fingers (2026-11-26, Glock with edge
        // glow, gloves with galaxy). Not the weapon or its charm: their depth only ever goes
        // into ours (see weaponPass - the P2000's grip).
        if (g_VmDsv && (target == kGloves || target == kHands || target == kSleeves)) {
            c->OMSetRenderTargets(0, nullptr, mainDsv);
            IssueDepthOnly(c, issue, ctx);
        }
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, targetDsv);
    } else {
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, mainDsv);
    }
    const bool isWire = weapon && ValidTarget(target) &&
                        g_Prog[target].isBuiltin.load(std::memory_order_relaxed) &&
                        g_Prog[target].param[0][3].load(std::memory_order_relaxed) >= 6.5f;
    const float wireAlpha = isWire ? g_Prog[target].param[1][0].load(std::memory_order_relaxed) : 1.0f;
    bool on = false;
    if (isWire) {
        ID3D11RasterizerState* savedRs = nullptr;
        c->RSGetState(&savedRs);
        if (wireAlpha >= 0.995f) {
            g_Prog[target].param[0][3].store(8.0f, std::memory_order_relaxed);
            Bound fxBase;
            const bool baseOn = Begin(c, target, fxBase);
            c->OMSetDepthStencilState(baseOn ? g_DsFx : ds, baseOn ? 0 : ref);
            if (baseOn) issue(ctx);
            End(c, fxBase);
            g_Prog[target].param[0][3].store(7.0f, std::memory_order_relaxed);
        }
        if (ID3D11RasterizerState* wrs = WireframeState()) c->RSSetState(wrs);
        on = Begin(c, target, fx);
        c->OMSetDepthStencilState(on ? g_DsFx : ds, on ? 0 : ref);
        issue(ctx);
        End(c, fx);
        c->RSSetState(savedRs);
        if (savedRs) savedRs->Release();
    } else {
        on = weapon && Begin(c, target, fx);
        // Only when the weapon's own effect reads the scene (see the comment on weaponPass):
        // with any target counted, a see-through shader on the hands took the depth from the
        // weapon's own passes, and an overlay weapon (drawn by those passes) turned inside out.
        const Program& wp = g_Prog[kWeapon];
        const bool quiet = weaponPass && writes && wp.ps.load(std::memory_order_relaxed) &&
                           wp.usesScene.load(std::memory_order_relaxed);
        c->OMSetDepthStencilState(on || quiet ? g_DsFx : ds, on || quiet ? 0 : ref);
        issue(ctx);
        End(c, fx);
    }
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, mainDsv);
    c->OMSetDepthStencilState(ds, ref);
    for (ID3D11RenderTargetView* v : rtv)
        if (v) v->Release();
    if (ds) ds->Release();
    mainDsv->Release();
    g_VmDepthDraws.fetch_add(1, std::memory_order_relaxed);
    return on;
}

} // namespace

void SetDebugBits(unsigned bits) {
    g_DebugBits.store(bits, std::memory_order_relaxed);
    Logf("WeaponFX: debug bits 0x%X", bits);
}
unsigned DebugBits() { return g_DebugBits.load(std::memory_order_relaxed); }

void SetViewmodelPass(bool on) { g_InVmPass = on; }
void SetRenderObjectsPass(bool on) { g_InRoPass = on; }
void SetThirdPerson(bool on) { g_ThirdPerson.store(on, std::memory_order_relaxed); }
bool InAttachmentPass() { return g_ThirdPerson.load(std::memory_order_relaxed); }

void SetViewmodelDepth(bool on) {
    g_VmDepthOn.store(on, std::memory_order_relaxed);
    Logf("WeaponFX: viewmodel depth %s", on ? "on" : "off");
}

uint32_t Copies() { return g_CopyEvents.load(std::memory_order_relaxed); }

void DebugDepthAt(int drawIndex) {
    if (drawIndex == -2) { g_TraceWanted.store(true); Logf("WeaponFX: tracing one frame"); return; }
    g_DbgDepthAt.store(drawIndex, std::memory_order_relaxed);
    Logf("WeaponFX: debug depth at draw %d of %d last frame (dsv %p)", drawIndex, g_DbgDrawsLastFrame, g_DbgDepthDsv);
}
int CurrentRun() { return g_Run; }

void DebugMissEvery(int n) {
    g_DbgMissEvery.store(n > 0 ? n : 0, std::memory_order_relaxed);
    Logf("WeaponFX: viewmodel missed on purpose every %d frames%s", n, n > 0 ? "" : " (off)");
}

// Three lines: the host's log cuts a line at 512 characters, and one line
// lost its tail - the detection counters - exactly when they were needed.
void Report() {
    AcquireSRWLockShared(&g_CompileLock);
    for (int t = 0; t < kTargets; ++t) {
        const Program& p = g_Prog[t];
        int texs = 0;
        for (const auto& x : p.tex) texs += x.load() ? 1 : 0;
        Logf("WeaponFX: %s - %s | shader %s%s%s | compiles %u, failures %u | draws %u | textures %d", kTargetName[t],
             p.path[0] ? p.path : "(no file)", p.ps.load() ? "bound" : "none", p.usesScene.load() ? " (reads the scene)" : "",
             p.usesDepth.load() ? " (reads depth)" : "", p.compiles.load(), p.failures.load(), p.draws.load(), texs);
    }
    ReleaseSRWLockShared(&g_CompileLock);
    Logf("WeaponFX: scene copies %u, skipped %u | depth copies %u, skipped %u | copy textures made %u%s, retire evictions %u",
         g_SceneCopies.load(), g_SceneSkips.load(), g_DepthCopies.load(), g_DepthSkips.load(), g_CopyCreates.load(),
         g_MemTripped.load() ? " (MEMORY GUARD OFF)" : g_CopiesTripped.load() ? " (FUSE OUT)" : "", g_GraveEvictions.load());
    Logf("WeaponFX: viewmodel start - by the stencil event: agree %u, wrong %u, none %u, refused early %u | "
         "late (at a marked draw) %u, refused on the buffer alone %u | frames covered by the last good copy %u | "
         "screen target relearnt %u | viewmodel run %d",
         g_ShadowAgreeAll.load(), g_ShadowWrongAll.load(), g_ShadowNoneAll.load(), g_EventsEarly.load(),
         g_LateStarts.load(), g_VbOnlyRefused.load(), g_CoveredFrames.load(), g_Relearns.load(), g_PredictedRun);
    Logf("WeaponFX: prepass draws dropped %u (weapon buffers %d), marker passes dropped %u | "
         "viewmodel depth %s: draws %u, depth passes %u, failures %u, weapon draws outside the run %u, kept across a run %u",
         g_PrepassSkips.load(), g_VmVbCount[g_VmVbCur ^ 1], g_MarkerPassSkips.load(),
         g_VmDepthOn.load() ? "on" : "off", g_VmDepthDraws.load(), g_VmDepthPre.load(), g_VmDepthFails.load(),
         g_MissDepthDraws.load(), g_VmDepthKeptAcrossRun.load());
    Logf("WeaponFX: weapon draws on another depth target, given a depth of their own %u; on the main depth with no viewmodel start %u",
         g_OtherDepthDraws.load(), g_MissMainDepthDraws.load());
    Logf("WeaponFX: viewmodel depth made at the game's stencil clear %u, by a clear at the first draw %u, by a copy %u, "
         "kept as it is for a late start %u",
         g_VmDepthEarlyAll.load(), g_VmDepthCleared.load(), g_VmDepthCopiedAll.load(), g_VmDepthLateKept.load());
    Logf("WeaponFX: viewmodel depth copies - no stencil event that frame %u, a depth clear between it and the run %u",
         g_CopyNoEvent.load(), g_CopyClearBetween.load());
    Logf("WeaponFX: depth-only passes before non-writing viewmodel draws - test off %u, by func never %u less %u "
         "equal %u less_equal %u greater %u not_equal %u greater_equal %u always %u",
         g_PreNoTest.load(), g_PreFunc[1].load(), g_PreFunc[2].load(), g_PreFunc[3].load(), g_PreFunc[4].load(),
         g_PreFunc[5].load(), g_PreFunc[6].load(), g_PreFunc[7].load(), g_PreFunc[8].load());
    Logf("WeaponFX: weapon frames without our depth (not scene readers) %u", g_NoDepthAll.load());
}

} // namespace WeaponFx
