#include "material.h"
#include "log.h"
#include "patch.h"
#include "../core/weapon_fx.h"

#include <Windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace Wfx {
namespace Material {
namespace {

using WeaponFx::kTargets;

// The markers: csgo_unlitgeneric with every depth feature off (the weapon has
// to stay out of the depth passes, or the world behind it is never drawn) and
// a texture nothing else in a match uses - one texture per target, because the
// D3D side tells the weapon's draws from the gloves' by which view is bound.
// %s is the texture, twice.
const char kMarkerKv3Fmt[] =
    "<!-- kv3 encoding:text:version{e21c7f3c-8a33-41c5-9977-a76d3a32aa0d} "
    "format:generic:version{7412167c-06e9-4698-aff2-e63eb59037e7} -->\n"
    "{\n"
    "\tshader = \"csgo_unlitgeneric.vfx\"\n"
    "\tF_TWOTEXTURE = 1\n"
    "\tF_DISABLE_Z_BUFFERING = 1\n"
    "\tF_DISABLE_Z_PREPASS = 1\n"
    "\tF_DISABLE_Z_WRITE = 1\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 0.0]\n"
    "\tg_tColor = resource:\"%s\"\n"
    "\tg_tColor2 = resource:\"%s\"\n"
    "}\n";
// The textures, as the resource system names them. Nothing in a match loads
// them, so each is asked for before its material is made; without that the
// material comes out with the engine's error texture. Two dev textures of the
// base game **[fragile: a map that drew with one would get that target's
// effect on its surfaces]**.
const char* const kMarkerTexture[kTargets] = {
    "materials/dev/black_grid_8_color_tga_dd8b6813.vtex",     // the weapon
    "materials/dev/gray_grid_8_color_tga_2bcb1c0a.vtex",      // the gloves
    "materials/dev/reflectivity_50b_color_tga_a4535897.vtex", // the hands
    "materials/dev/reflectivity_90_color_tga_e6243a0e.vtex",  // the sleeves
    "materials/dev/black_grid_8_color_tga_dd8b6813.vtex",     // the attachments (paired with gray_grid_8 in g_tColor2)
    "materials/dev/reflectivity_50b_color_tga_a4535897.vtex", // the charm (paired with reflectivity_90 in g_tColor2)
};
const char* const kMarkerTexture2[kTargets] = {
    "materials/dev/black_grid_8_color_tga_dd8b6813.vtex",     // the weapon
    "materials/dev/gray_grid_8_color_tga_2bcb1c0a.vtex",      // the gloves
    "materials/dev/reflectivity_50b_color_tga_a4535897.vtex", // the hands
    "materials/dev/reflectivity_90_color_tga_e6243a0e.vtex",  // the sleeves
    "materials/dev/gray_grid_8_color_tga_2bcb1c0a.vtex",      // the attachments
    "materials/dev/reflectivity_90_color_tga_e6243a0e.vtex",  // the charm
};
constexpr ULONGLONG kLoadWaitMs = 500;   // the request is not blocking; give it a moment
constexpr char kMarkerParam[] = "g_tColor";
constexpr char kMarkerParam2[] = "g_tColor2";

// materialsystem2!CreateMaterial(this-less, CStrongHandle* out, name, kv3, flags, flags).
constexpr short kSigCreateMaterial[] = {
    0x48, 0x89, 0x5C, 0x24, -1, 0x48, 0x89, 0x6C, 0x24, -1, 0x48, 0x89, 0x74, 0x24, -1,
    0x48, 0x89, 0x7C, 0x24, -1, 0x41, 0x56, 0x48, 0x81, 0xEC, -1, -1, -1, -1, 0x48, 0x8B, 0x05,
    -1, -1, -1, -1, 0x48, 0x8B, 0xF2 };
// tier0: a call to the KV3 text loader, followed by `mov ecx,[rsp+34h]; movzx ebx,al`.
constexpr short kSigLoadKv3Call[] = { 0xE8, -1, -1, -1, -1, 0x8B, 0x4C, 0x24, 0x34, 0x0F, 0xB6, 0xD8 };

using CreateMaterialFn = long long(__fastcall*)(void*, void*, const char*, void*, unsigned, unsigned);
using LoadKv3Fn = bool(__fastcall*)(void* kv, void* err, void* buf, void* id, void*, void*, void*, void*, const char*);
using UtlBufferInitFn = void(__fastcall*)(void* self, int growSize, int initSize, int flags);
using UtlBufferPutStringFn = void(__fastcall*)(void* self, const char* s);
using UtlBufferEnsureFn = void(__fastcall*)(void* self, int size);

CreateMaterialFn g_Create = nullptr;
LoadKv3Fn g_LoadKv3 = nullptr;
UtlBufferInitFn g_BufInit = nullptr;
UtlBufferPutStringFn g_BufPut = nullptr;
UtlBufferEnsureFn g_BufEnsure = nullptr;

// Layouts (engine builds of 2026-10). Each read is guarded; a moved field
// reads as "no marker", which leaves the weapon to the engine - never a wrong
// draw.
constexpr size_t kUtlBufferBytes = 0x80;       // CUtlBuffer, opaque, on our stack
constexpr size_t kKv3Bytes = 0x1100;           // KeyValues3 root, zeroed, type set below
constexpr uint64_t kKv3TableType = 0x1805;     // KV3 type "table" in the root's first word
constexpr size_t kMatParamCount = 0x18;        // CMaterial2 -> u32 parameter count
constexpr size_t kMatParamBlock = 0x20;        // CMaterial2 -> parameter records
constexpr size_t kParamStride = 0x40;
constexpr size_t kParamName = 0x28;            // record -> const char*
constexpr size_t kParamTexBinding = 0x10;      // texture record -> resource binding
constexpr size_t kTexObjViewA = 0x10;          // texture object -> SRV (linear)
constexpr size_t kTexObjViewB = 0x18;          // texture object -> SRV (sRGB)
constexpr size_t kBindingRefCount = 0x20;      // ResourceBinding -> int32 owners
constexpr uint32_t kRefCountSane = 0x1000000;
constexpr uint32_t kMaxParams = 512;

struct Kv3Id { const char* name; uint64_t a, b; };

std::atomic<void*> g_Marker[kTargets] = {};
bool g_Tried[kTargets] = {};
ULONGLONG g_CreateAt[kTargets] = {};   // 0: the texture not requested yet

// IResourceSystem (resourcesystem.dll, by interface name), slot 22: preload a
// list of resources (ResourceLoadRequest_t).
constexpr char kResVersion[] = "ResourceSystem013";
constexpr size_t kResPreloadSlot = 0xB0;
using ResPreloadFn = void(__fastcall*)(void*, void*);
using CreateInterfaceFn = void*(__cdecl*)(const char*, int*);

bool CallPreload(void* rs, ResPreloadFn fn, const char* path) {
    __try {
        const char* paths[1] = { path };
        uint8_t req[0x40] = {};
        *(uint32_t*)(req + 0x00) = 1;              // count
        *(const char***)(req + 0x08) = paths;      // paths
        req[0x10] = 0;                             // no blocking: this runs inside Present
        req[0x11] = 1;                             // load flag
        req[0x20] = 0xFF;                          // behaviour
        fn(rs, req);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void RequestTexture(const char* texture) {
    HMODULE m = GetModuleHandleW(L"resourcesystem.dll");
    const CreateInterfaceFn create = m ? (CreateInterfaceFn)GetProcAddress(m, "CreateInterface") : nullptr;
    void* rs = nullptr;
    __try {
        rs = create ? create(kResVersion, nullptr) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        rs = nullptr;
    }
    void* vt = nullptr;
    void* fn = nullptr;
    if (!rs || !ReadMem((uintptr_t)rs, &vt, sizeof(vt)) || !vt || !ReadMem((uintptr_t)vt + kResPreloadSlot, &fn, sizeof(fn)) || !fn) {
        Log("material: %s not found - the marker may come out with the error texture", kResVersion);
        return;
    }
    if (!CallPreload(rs, (ResPreloadFn)fn, texture)) Log("material: preload of %s faulted", texture);
}

bool ReadPtr(uintptr_t at, void** out) { return ReadMem(at, out, sizeof(*out)); }

void* LoadKv3(const char* text) {
    void* kv = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, kKv3Bytes);
    if (!kv) return nullptr;
    *(uint64_t*)kv = kKv3TableType;
    uint8_t buf[kUtlBufferBytes] = {};
    const int len = (int)strlen(text) + 16;
    g_BufInit(buf, 0, len, 1);
    if (g_BufEnsure) g_BufEnsure(buf, len);
    g_BufPut(buf, text);
    Kv3Id id = { "generic", 0x41B818518343427EULL, 0xB5F447C23C0CDF8CULL };
    if (!g_LoadKv3(kv, nullptr, buf, &id, nullptr, nullptr, nullptr, nullptr, "")) {
        // The root stays allocated: the engine may already point into it.
        Log("material: KV3 text rejected");
        return nullptr;
    }
    // Owned by the material from here on; never freed (one per load).
    return kv;
}

// CreateMaterial does not take a reference for the handle it writes; with
// zero owners the resource system may purge a material we keep drawing with.
// One reference of ours, never released: the material lives for the process.
void TakeReference(void* binding) {
    uint32_t n = 0;
    if (!ReadMem((uintptr_t)binding + kBindingRefCount, &n, sizeof(n)) || n >= kRefCountSane) return;
    InterlockedIncrement((volatile LONG*)((uintptr_t)binding + kBindingRefCount));
}

} // namespace

bool Resolve() {
    if (g_Create && g_LoadKv3) return true;
    int hits = 0;
    const uintptr_t create = FindUnique("materialsystem2.dll", kSigCreateMaterial,
                                        sizeof(kSigCreateMaterial) / sizeof(kSigCreateMaterial[0]), &hits);
    if (!create) { Log("material: CreateMaterial signature matched %d times (need 1)", hits); return false; }
    const uintptr_t call = FindUnique("tier0.dll", kSigLoadKv3Call, sizeof(kSigLoadKv3Call) / sizeof(kSigLoadKv3Call[0]),
                                      &hits);
    if (!call) { Log("material: KV3 loader call matched %d times (need 1)", hits); return false; }
    int32_t rel = 0;
    memcpy(&rel, (const void*)(call + 1), sizeof(rel));
    HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    g_BufInit = (UtlBufferInitFn)GetProcAddress(t0, "??0CUtlBuffer@@QEAA@HHW4BufferFlags_t@0@@Z");
    g_BufPut = (UtlBufferPutStringFn)GetProcAddress(t0, "?PutString@CUtlBuffer@@QEAAXPEBD@Z");
    g_BufEnsure = (UtlBufferEnsureFn)GetProcAddress(t0, "?EnsureCapacity@CUtlBuffer@@QEAA_NH@Z");
    if (!g_BufEnsure) g_BufEnsure = (UtlBufferEnsureFn)GetProcAddress(t0, "?EnsureCapacity@CUtlBuffer@@QEAAXH@Z");
    if (!g_BufInit || !g_BufPut) { Log("material: tier0 CUtlBuffer exports missing"); return false; }
    g_LoadKv3 = (LoadKv3Fn)(call + 5 + (intptr_t)rel);
    g_Create = (CreateMaterialFn)create;
    Log("material: CreateMaterial %p, KV3 loader %p", (void*)create, (void*)g_LoadKv3);
    return true;
}

void* Marker(int target) {
    if (target < 0 || target >= kTargets || !kMarkerTexture[target]) return nullptr;
    if (void* m = g_Marker[target].load(std::memory_order_acquire)) return m;
    if (g_Tried[target]) return nullptr;
    if (!g_CreateAt[target]) {
        RequestTexture(kMarkerTexture[target]);
        if (kMarkerTexture2[target] && strcmp(kMarkerTexture2[target], kMarkerTexture[target]) != 0)
            RequestTexture(kMarkerTexture2[target]);
        g_CreateAt[target] = GetTickCount64() + kLoadWaitMs;
        return nullptr;
    }
    if (GetTickCount64() < g_CreateAt[target]) return nullptr;
    g_Tried[target] = true;   // one attempt per load: a failure is logged, not retried every frame
    if (!Resolve()) return nullptr;
    char text[sizeof(kMarkerKv3Fmt) + 256];
    _snprintf_s(text, sizeof(text), _TRUNCATE, kMarkerKv3Fmt, kMarkerTexture[target],
                kMarkerTexture2[target] ? kMarkerTexture2[target] : kMarkerTexture[target]);
    void* kv = LoadKv3(text);
    if (!kv) return nullptr;
    // A name per load: a second load in the same game session must not get
    // the first one's (possibly purged) resource back.
    char name[96];
    _snprintf_s(name, sizeof(name), _TRUNCATE, "materials/weaponfx/marker%d_%llx.vmat", target,
                (unsigned long long)GetTickCount64());
    void* binding = nullptr;   // CStrongHandle: one pointer, to the resource binding
    __try {
        g_Create(nullptr, &binding, name, kv, 0, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("material: CreateMaterial faulted");
        return nullptr;
    }
    void* mat = nullptr;
    if (!binding || !ReadPtr((uintptr_t)binding, &mat) || !mat) { Log("material: CreateMaterial returned nothing"); return nullptr; }
    TakeReference(binding);
    g_Marker[target].store(mat, std::memory_order_release);
    Log("material: marker %s = %p (%s)", name, mat, kMarkerTexture[target]);
    return mat;
}

void* MarkerIfReady(int target) {
    return target >= 0 && target < kTargets ? g_Marker[target].load(std::memory_order_acquire) : nullptr;
}

// --- built-in chams ------------------------------------------------------------
// Matched against the cheat menu's own chams (2026-11-26): their materials were read off the
// viewmodel's item list (shader, parameters, textures) and are rebuilt here with the same
// values, so the engine draws them the same way with the same lighting. The colour is the
// item's tint, as theirs; only tools_wireframe ignores it and takes the colour in the material.
namespace {

constexpr char kKv3Head[] =
    "<!-- kv3 encoding:text:version{e21c7f3c-8a33-41c5-9977-a76d3a32aa0d} "
    "format:generic:version{7412167c-06e9-4698-aff2-e63eb59037e7} -->\n";
constexpr char kTexWhite[] = "materials/dev/primary_white_color_tga_21186c76.vtex";
const char* const kChamsTextures[] = {
    kTexWhite,
    "materials/default/default_normal_tga_7652cb.vtex",
    "materials/default/default_normal_tga_b3f4ec4c.vtex",
    "materials/default/default_normal_tga_1b833b2a.vtex",
    "materials/default/default_ao_tga_79a2e0d0.vtex",
    "materials/default/default_metal_tga_8fbc2820.vtex",
};
constexpr int kPresets = 8;   // 0 Default (no material) .. 7 Wireframe
const char* const kChamsBody[kPresets] = {
    nullptr,
    // 1 Solid: generic, lit, the roughness read from a normal map (as theirs).
    "\tshader = \"generic.vfx\"\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_tNormal = resource:\"materials/default/default_normal_tga_7652cb.vtex\"\n"
    "\tg_tRoughness = resource:\"materials/default/default_normal_tga_b3f4ec4c.vtex\"\n"
    "\tF_RENDER_BACKFACES = 1\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 1.0]\n",
    // 2 Flat: unlit.
    "\tshader = \"csgo_unlitgeneric.vfx\"\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tF_RENDER_BACKFACES = 1\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 1.0]\n",
    // 3 Bloom: a solid colour nine times over, for the game's bloom.
    "\tshader = \"solidcolor.vfx\"\n"
    "\tF_DISABLE_STENCIL_WRITE = 1\n"
    "\tg_vColorTint = [9.0, 9.0, 9.0, 9.0]\n",
    // 4 Latex: csgo_complex, not metal.
    "\tshader = \"csgo_complex.vfx\"\n"
    "\tF_TRANSLUCENT = 0\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 1.0]\n"
    "\tg_bFogEnabled = 0\n"
    "\tg_flMetalness = 0.0\n"
    "\tg_tMetalness = resource:\"materials/default/default_metal_tga_8fbc2820.vtex\"\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_tAmbientOcclusion = resource:\"materials/default/default_ao_tga_79a2e0d0.vtex\"\n"
    "\tg_tNormal = resource:\"materials/default/default_normal_tga_1b833b2a.vtex\"\n",
    // 5 Glow: csgo_effects, additive, a fresnel rim.
    "\tshader = \"csgo_effects.vfx\"\n"
    "\tF_DISABLE_Z_BUFFERING = 0\n"
    "\tF_RENDER_BACKFACES = 0\n"
    "\tF_ADDITIVE_BLEND = 1\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_flColorBoost = 2.0\n"
    "\tg_flOpacityScale = 1.0\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 0.0]\n"
    "\tg_vFlatOverlayColor = [1.0, 1.0, 1.0, 0.0]\n"
    "\tg_flFresnelMin = 1.0\n"
    "\tg_flFresnelMax = 0.0\n"
    "\tg_flFresnelExponent = 0.2\n"
    "\tg_flFresnelFalloff = 1.0\n"
    "\tg_tMask1 = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_tMask2 = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_tMask3 = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n",
    // 6 Metallic: csgo_complex, all metal.
    "\tshader = \"csgo_complex.vfx\"\n"
    "\tF_DISABLE_Z_BUFFERING = 0\n"
    "\tF_TRANSLUCENT = 0\n"
    "\tg_bFogEnabled = 0\n"
    "\tg_flMetalness = 1.0\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 1.0]\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_tAmbientOcclusion = resource:\"materials/default/default_ao_tga_79a2e0d0.vtex\"\n"
    "\tg_tNormal = resource:\"materials/default/default_normal_tga_1b833b2a.vtex\"\n",
    // 7 Wireframe: built per colour (kWireFmt).
    nullptr,
};
// With a colour that is not opaque (alpha < 255) their chams switch materials, as read off the
// item list at alpha 50% and 1%: Solid, Flat and Bloom all become one translucent unlit material;
// Latex and Metallic the same csgo_complex with F_TRANSLUCENT; Glow stays as it is (the tint's
// alpha does it); Wireframe gets F_TRANSLUCENT with the alpha in its colour; Default becomes a copy
// of the item's own material (see MakeCopy).
constexpr char kTransUnlit[] =
    "\tshader = \"csgo_unlitgeneric.vfx\"\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tF_BLEND_MODE = 1\n"
    "\tF_TRANSLUCENT = 1\n"
    "\tF_RENDER_BACKFACES = 1\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 1.0]\n";
const char* const kChamsBodyTrans[kPresets] = {
    nullptr,
    kTransUnlit,
    kTransUnlit,
    kTransUnlit,
    "\tshader = \"csgo_complex.vfx\"\n"
    "\tF_TRANSLUCENT = 1\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 1.0]\n"
    "\tg_bFogEnabled = 0\n"
    "\tg_flMetalness = 0.0\n"
    "\tg_tMetalness = resource:\"materials/default/default_metal_tga_8fbc2820.vtex\"\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_tAmbientOcclusion = resource:\"materials/default/default_ao_tga_79a2e0d0.vtex\"\n"
    "\tg_tNormal = resource:\"materials/default/default_normal_tga_1b833b2a.vtex\"\n",
    nullptr,   // Glow: the opaque one
    "\tshader = \"csgo_complex.vfx\"\n"
    "\tF_DISABLE_Z_BUFFERING = 0\n"
    "\tF_TRANSLUCENT = 1\n"
    "\tg_bFogEnabled = 0\n"
    "\tg_flMetalness = 1.0\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 1.0]\n"
    "\tg_tColor = resource:\"materials/dev/primary_white_color_tga_21186c76.vtex\"\n"
    "\tg_tAmbientOcclusion = resource:\"materials/default/default_ao_tga_79a2e0d0.vtex\"\n"
    "\tg_tNormal = resource:\"materials/default/default_normal_tga_1b833b2a.vtex\"\n",
    nullptr,
};
// Solid, Flat and Bloom share one translucent material: the slot it is kept in.
int TransSlot(int preset) { return preset == 2 || preset == 3 ? 1 : preset; }

// %s: the translucency line or nothing; %g x4: the colour, 0..1 as the menu has it (sRGB).
constexpr char kWireFmt[] =
    "\tshader = \"tools_wireframe.vfx\"\n"
    "\tF_WIREFRAME = 1\n"
    "\tF_NO_ZTEST = 0\n"
    "\tF_NO_CULLING = 1\n"
    "%s"
    "\tg_LineThickness = 1.0\n"
    "\tg_DepthBiasAmount = 0.005\n"
    "\tg_OverrideColorFactor = 1.0\n"
    "\tg_vOverrideColor = [%g, %g, %g, %g]\n"
    "\tg_bIgnoreTintAlpha = 1\n"
    "\tg_flAlphaTestReference = 0.3\n";

// Default with a translucent colour: the item's own material copied onto csgo_vertexlitgeneric,
// translucent, no specular, keeping its colour map (%s) and occlusion map (%s: the whole line).
constexpr char kCopyFmt[] =
    "\tshader = \"csgo_vertexlitgeneric.vfx\"\n"
    "\tF_SPECULAR_DIRECT = 0\n"
    "\tF_SPECULAR_INDIRECT = 0\n"
    "\tF_TRANSLUCENT = 1\n"
    "\tg_tColor = resource:\"%s\"\n"
    "%s"
    "\tg_flOpacityScale = 1.0\n"
    "\tg_flModelTintAmount = 1.0\n"
    "\tg_vColorTint = [1.0, 1.0, 1.0, 0.0]\n"
    "\tg_bFogEnabled = 0\n"
    "\tg_flAmbientOcclusionScale = 0.0\n";

std::atomic<void*> g_ChamsMat[2][kPresets] = {};   // [translucent][preset]
bool g_ChamsTried[2][kPresets] = {};
ULONGLONG g_ChamsTexAt = 0;   // 0: the textures not requested yet

// Wireframe, one per colour: a few kept, the oldest slot reused. A material is never freed (the
// marker's rule), so a new one is made at most every kWireEveryMs while the colour is dragged.
constexpr int kWireSlots = 8;
struct WireSlot { std::atomic<uint32_t> rgba{0}; std::atomic<void*> mat{nullptr}; };
WireSlot g_Wire[kWireSlots];
int g_WireNext = 0;
ULONGLONG g_WireLastAt = 0;
constexpr ULONGLONG kWireEveryMs = 250;
unsigned g_ChamsSerial = 0;

// Default's copies, one per source material: asked for by the workers (src set, mat null), made by
// the render thread. A slot is never reused once taken (materials live for the process).
constexpr int kCopySlots = 48;
struct CopySlot { std::atomic<void*> src{nullptr}; std::atomic<void*> mat{nullptr}; bool tried = false; };
CopySlot g_Copy[kCopySlots];
SRWLOCK g_CopyLock = SRWLOCK_INIT;   // claiming a free slot

void* CreateFromText(const char* body, const char* what) {
    if (!Resolve()) return nullptr;
    char text[2048];
    _snprintf_s(text, sizeof(text), _TRUNCATE, "%s{\n%s}\n", kKv3Head, body);
    void* kv = LoadKv3(text);
    if (!kv) return nullptr;
    char name[96];
    _snprintf_s(name, sizeof(name), _TRUNCATE, "materials/weaponfx/chams_%s_%u_%llx.vmat", what, ++g_ChamsSerial,
                (unsigned long long)GetTickCount64());
    void* binding = nullptr;
    __try {
        g_Create(nullptr, &binding, name, kv, 0, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("material: CreateMaterial faulted (%s)", what);
        return nullptr;
    }
    void* mat = nullptr;
    if (!binding || !ReadPtr((uintptr_t)binding, &mat) || !mat) {
        Log("material: CreateMaterial returned nothing (%s)", what);
        return nullptr;
    }
    TakeReference(binding);
    Log("material: chams %s = %p", name, mat);
    return mat;
}

// The textures the chams read: asked for once, then a moment for them to arrive.
bool ChamsTexturesReady() {
    if (!g_ChamsTexAt) {
        for (const char* t : kChamsTextures) RequestTexture(t);
        g_ChamsTexAt = GetTickCount64() + kLoadWaitMs;
        return false;
    }
    return GetTickCount64() >= g_ChamsTexAt;
}

void* WireIfReady(uint32_t rgba) {
    for (WireSlot& s : g_Wire) {
        void* m = s.mat.load(std::memory_order_acquire);
        if (m && s.rgba.load(std::memory_order_relaxed) == rgba) return m;
    }
    return nullptr;
}

// A printable C string at p (guarded); "" when there is none.
void ReadName(const void* p, char* out, size_t cap) {
    out[0] = 0;
    if ((uintptr_t)p < 0x10000 || (uintptr_t)p > 0x00007FFFFFFFFFFFull) return;
    size_t i = 0;
    for (; i + 1 < cap; ++i) {
        if (!ReadMem((uintptr_t)p + i, out + i, 1) || !out[i]) break;
        if ((unsigned char)out[i] < 0x20 || (unsigned char)out[i] > 0x7E) { i = 0; break; }
    }
    out[i] = 0;
}

// The resource name of `mat`'s texture parameter `param` (record name at kParamName, binding at
// kParamTexBinding, binding -> +8 -> name; read off the engine 2026-11-26). False when it has none.
bool TextureName(void* mat, const char* param, char* out, size_t cap) {
    out[0] = 0;
    uint32_t count = 0;
    void* block = nullptr;
    if (!ReadMem((uintptr_t)mat + kMatParamCount, &count, sizeof(count)) || !ReadPtr((uintptr_t)mat + kMatParamBlock, &block) ||
        !block)
        return false;
    if (count > kMaxParams) count = kMaxParams;
    for (uint32_t i = 0; i < count; ++i) {
        const uintptr_t rec = (uintptr_t)block + (size_t)i * kParamStride;
        void* np = nullptr;
        char name[48];
        if (!ReadPtr(rec + kParamName, &np)) continue;
        ReadName(np, name, sizeof(name));
        if (strcmp(name, param) != 0) continue;
        void* binding = nullptr;
        void* info = nullptr;
        void* str = nullptr;
        if (!ReadPtr(rec + kParamTexBinding, &binding) || !binding || !ReadPtr((uintptr_t)binding + 8, &info) || !info ||
            !ReadPtr((uintptr_t)info, &str))
            return false;
        ReadName(str, out, cap);
        return out[0] != 0;
    }
    return false;
}

void* MakeCopy(void* src) {
    char color[160], ao[160], aoLine[220] = "";
    if (!TextureName(src, "g_tColor", color, sizeof(color))) {
        Log("material: chams copy of %p - no colour texture to copy", src);
        return nullptr;
    }
    if (TextureName(src, "g_tAmbientOcclusion", ao, sizeof(ao)))
        _snprintf_s(aoLine, sizeof(aoLine), _TRUNCATE, "\tg_tAmbientOcclusion = resource:\"%s\"\n", ao);
    char body[1024];
    _snprintf_s(body, sizeof(body), _TRUNCATE, kCopyFmt, color, aoLine);
    Log("material: chams copy of %p from %s", src, color);
    return CreateFromText(body, "copy");
}

} // namespace

void* ChamsIfReady(int preset, uint32_t rgba) {
    if (preset <= 0 || preset >= kPresets) return nullptr;
    if (preset == 7) return WireIfReady(rgba);
    const bool trans = (rgba >> 24) < 255 && kChamsBodyTrans[preset];
    return g_ChamsMat[trans][trans ? TransSlot(preset) : preset].load(std::memory_order_acquire);
}

void* Chams(int preset, uint32_t rgba) {
    if (preset <= 0 || preset >= kPresets) return nullptr;
    if (void* m = ChamsIfReady(preset, rgba)) return m;
    if (!ChamsTexturesReady()) return nullptr;
    if (preset == 7) {
        const ULONGLONG now = GetTickCount64();
        if (now - g_WireLastAt < kWireEveryMs) return nullptr;
        g_WireLastAt = now;
        char body[1024];
        _snprintf_s(body, sizeof(body), _TRUNCATE, kWireFmt, (rgba >> 24) < 255 ? "\tF_TRANSLUCENT = 1\n" : "",
                    (rgba & 0xFF) / 255.0, (rgba >> 8 & 0xFF) / 255.0, (rgba >> 16 & 0xFF) / 255.0,
                    (rgba >> 24 & 0xFF) / 255.0);
        void* m = CreateFromText(body, "wireframe");
        if (!m) return nullptr;
        WireSlot& s = g_Wire[g_WireNext];
        g_WireNext = (g_WireNext + 1) % kWireSlots;
        s.mat.store(nullptr, std::memory_order_release);   // never a new colour with the old material
        s.rgba.store(rgba, std::memory_order_relaxed);
        s.mat.store(m, std::memory_order_release);
        return m;
    }
    const bool trans = (rgba >> 24) < 255 && kChamsBodyTrans[preset];
    const int slot = trans ? TransSlot(preset) : preset;
    if (g_ChamsTried[trans][slot]) return nullptr;
    g_ChamsTried[trans][slot] = true;   // one attempt per load, as the markers
    static const char* const kWhat[kPresets] = { "", "solid", "flat", "bloom", "latex", "glow", "metallic", "" };
    static const char* const kWhatTrans[kPresets] = { "", "translucent", "", "", "latex_translucent", "",
                                                      "metallic_translucent", "" };
    void* m = CreateFromText(trans ? kChamsBodyTrans[slot] : kChamsBody[slot], trans ? kWhatTrans[slot] : kWhat[slot]);
    if (m) g_ChamsMat[trans][slot].store(m, std::memory_order_release);
    return m;
}

void* ChamsCopyIfReady(void* src) {
    if (!src) return nullptr;
    for (CopySlot& c : g_Copy)
        if (c.src.load(std::memory_order_acquire) == src) return c.mat.load(std::memory_order_acquire);
    return nullptr;
}

void RequestChamsCopy(void* src) {
    if (!src) return;
    AcquireSRWLockExclusive(&g_CopyLock);
    bool have = false;
    CopySlot* slot = nullptr;
    for (CopySlot& c : g_Copy) {
        void* s = c.src.load(std::memory_order_relaxed);
        if (s == src) have = true;
        if (!s && !slot) slot = &c;
    }
    if (!have && slot) slot->src.store(src, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_CopyLock);
}

void ServiceChamsCopies() {
    if (!ChamsTexturesReady()) return;
    for (CopySlot& c : g_Copy) {
        void* src = c.src.load(std::memory_order_acquire);
        if (!src || c.tried || c.mat.load(std::memory_order_relaxed)) continue;
        c.tried = true;   // one attempt per source
        if (void* m = MakeCopy(src)) c.mat.store(m, std::memory_order_release);
        return;   // one a frame
    }
}

namespace {

void MarkerViewsForParam(int target, const char* param, size_t paramBytes, ID3D11ShaderResourceView** a,
                         ID3D11ShaderResourceView** b) {
    *a = *b = nullptr;
    void* mat = MarkerIfReady(target);
    if (!mat) return;
    uint32_t count = 0;
    void* block = nullptr;
    if (!ReadMem((uintptr_t)mat + kMatParamCount, &count, sizeof(count)) || !ReadPtr((uintptr_t)mat + kMatParamBlock, &block) ||
        !block)
        return;
    if (count > kMaxParams) count = kMaxParams;
    for (uint32_t i = 0; i < count; ++i) {
        const uintptr_t rec = (uintptr_t)block + (size_t)i * kParamStride;
        void* np = nullptr;
        char name[32] = {};
        if (paramBytes > sizeof(name)) return;
        if (!ReadPtr(rec + kParamName, &np) || !np || !ReadMem((uintptr_t)np, name, paramBytes)) continue;
        if (memcmp(name, param, paramBytes) != 0) continue;   // includes the terminator
        void* binding = nullptr;
        void* tex = nullptr;
        void* va = nullptr;
        void* vb = nullptr;
        if (!ReadPtr(rec + kParamTexBinding, &binding) || !binding || !ReadPtr((uintptr_t)binding, &tex) || !tex) return;
        ReadPtr((uintptr_t)tex + kTexObjViewA, &va);
        ReadPtr((uintptr_t)tex + kTexObjViewB, &vb);
        *a = (ID3D11ShaderResourceView*)va;
        *b = (ID3D11ShaderResourceView*)vb;
        return;
    }
}

} // namespace

void MarkerViews(int target, ID3D11ShaderResourceView** a, ID3D11ShaderResourceView** b) {
    MarkerViewsForParam(target, kMarkerParam, sizeof(kMarkerParam), a, b);
}

void MarkerViews2(int target, ID3D11ShaderResourceView** a, ID3D11ShaderResourceView** b) {
    MarkerViewsForParam(target, kMarkerParam2, sizeof(kMarkerParam2), a, b);
}

} // namespace Material
} // namespace Wfx
