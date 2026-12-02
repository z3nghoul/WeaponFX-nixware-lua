#include "engine.h"
#include "log.h"
#include "material.h"
#include "patch.h"
#include "../core/weapon_fx.h"

#include <Windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace Wfx {
namespace Engine {
namespace {

using WeaponFx::kTargets;
using WeaponFx::kWeapon;
using WeaponFx::kGloves;

// scenesystem!RenderObjects(?, ?, items, count, ?, passContext, ?). Its first
// 15 bytes (mov rax,rsp; two stores; push rbx/rsi/r15) have no RIP-relative
// operand, so they replay from the trampoline as they are.
constexpr short kSigRenderObjects[] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x48, 0x89, 0x48, 0x08, 0x53, 0x56, 0x41, 0x57,
    0x48, 0x81, 0xEC, -1, -1, -1, -1,
    0x49, 0x63, 0xF1, 0x49, 0x8B, 0xD8, 0x4C, 0x8B, 0xFA, 0x83, 0xFE, 0x01 };
constexpr size_t kPatchLen = 15;   // 14 for the jump, ending mid `push r15`, so one more

// Engine layouts (2026-10 builds). Every read is guarded; a field that moved
// reads as "not ours", and the call goes through untouched.
constexpr size_t kItemSobj = 0x18;      // scene object (one per model)
constexpr size_t kItemMat = 0x20;       // CMaterial2*
constexpr size_t kItemMat2 = 0x28;      // the resolved variant the draw takes its render state from
constexpr size_t kItemColor = 0x50;     // RGBA8 tint
constexpr size_t kMatParamBlock = 0x20;
constexpr size_t kParamShaderName = 0x30;
constexpr size_t kPassLflags = 0x48;    // pass context -> layer flags
constexpr size_t kPassViewBits = 0x480; // pass context -> view flags
constexpr uint64_t kViewIsViewmodel = 0x100;
constexpr uint32_t kLflagDepth = 0x1000000;
constexpr size_t kDefaultStride = 0x70;
constexpr int kMaxItems = 4096;         // a corrupt count is a refusal, not a walk off the array
constexpr char kWeaponShader[] = "csgo_weapon.vfx";
constexpr char kCharacterShader[] = "csgo_character.vfx";
// The gloves' materials and models live under .../arms/glove_<name>/ (base
// game, 2026-10). Arms and sleeves are csgo_character as well, in other
// folders. One that moved out of this folder is a glove no longer treated as
// one - the effect is gone from it, nothing else changes.
constexpr char kGloveFolder[] = "/arms/glove_";
constexpr uint32_t kMarkerColor = 0xFFFFFFFFu;

Detour g_Det;


bool g_Attached = false;
size_t g_Stride = kDefaultStride;
std::atomic<int> g_InHook{0};
std::atomic<int> g_Mode[kTargets] = {};   // Mode, per target (Off = 0)
std::atomic<unsigned> g_Calls{0}, g_WeaponItems{0}, g_GloveItems{0}, g_Stripped{0}, g_NoRoom{0};

// Scratch for the rewritten item lists. RenderObjects runs on several
// scenesystem workers at once; a slot is claimed per call and released when
// the original returns (it consumes the list before returning). An overlay
// call needs two lists at once, so it claims two.
constexpr int kScratchSlots = 8;
constexpr size_t kScratchBytes = 0x40000;
uint8_t* g_Scratch[kScratchSlots] = {};
std::atomic<uint32_t> g_ScratchBusy{0};

int ClaimScratch() {
    for (int i = 0; i < kScratchSlots; ++i) {
        const uint32_t bit = 1u << i;
        uint32_t cur = g_ScratchBusy.load(std::memory_order_relaxed);
        while (!(cur & bit)) {
            if (g_ScratchBusy.compare_exchange_weak(cur, cur | bit, std::memory_order_acquire)) {
                if (!g_Scratch[i])
                    g_Scratch[i] = (uint8_t*)VirtualAlloc(nullptr, kScratchBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                if (g_Scratch[i]) return i;
                g_ScratchBusy.fetch_and(~bit, std::memory_order_release);
                return -1;
            }
        }
    }
    return -1;
}
void ReleaseScratch(int i) {
    if (i >= 0) g_ScratchBusy.fetch_and(~(1u << i), std::memory_order_release);
}

bool ReadPtr(uintptr_t at, void** out) { return ReadMem(at, out, sizeof(*out)); }

// The material's shader, as a class: 1 csgo_weapon, 2 csgo_character, 0 other.
// Cached by material pointer (direct mapped, the low two bits carry the class;
// materials are heap objects, 16-aligned), so the string is read once per
// material, not per item per pass.
constexpr int kCacheSize = 512;
constexpr uintptr_t kClassBits = 3;
enum ShaderClass : uintptr_t { kOther = 0, kWeaponShaderClass = 1, kCharacterShaderClass = 2 };
std::atomic<uintptr_t> g_ShaderCache[kCacheSize];

// Cache slot of a pointer. Multiplicative, not the low bits: materials come
// 2 KB-aligned, and the arms, sleeve and glove of one model all fell into one
// slot by their low bits - each evicted the next, every item missed, every
// pass (2026-10-17, measured).
unsigned SlotOf(uintptr_t p, unsigned size) {
    return (unsigned)(((uint64_t)p * 0x9E3779B97F4A7C15ull) >> 40) % size;
}

// A verdict cached by material address outlives the material: the engine frees materials
// (a team swap, a new loadout, a map) and a new one may come at the same address - a glove's
// composite where a weapon's material was, and the glove was drawn as the weapon (2026-12-02,
// gloves with the weapon's effect after a swap to CT). Each entry also keeps the material's
// parameter block pointer, a heap object of its own made with the material; a hit whose block
// differs is a new material and is worked out again. The two words are not written together:
// a torn pair only costs a recompute (the verdict sits in the key word itself).
std::atomic<uintptr_t> g_ShaderStamp[kCacheSize];

uintptr_t MaterialStamp(void* mat) {
    void* block = nullptr;
    return ReadPtr((uintptr_t)mat + kMatParamBlock, &block) ? (uintptr_t)block : 0;
}

uintptr_t ShaderClassOf(void* mat) {
    if (!mat) return kOther;
    const uintptr_t key = (uintptr_t)mat;
    const unsigned at = SlotOf(key, kCacheSize);
    std::atomic<uintptr_t>& slot = g_ShaderCache[at];
    const uintptr_t c = slot.load(std::memory_order_acquire);
    const uintptr_t stamp = MaterialStamp(mat);
    if ((c & ~kClassBits) == key && stamp && g_ShaderStamp[at].load(std::memory_order_relaxed) == stamp)
        return c & kClassBits;
    void* block = (void*)stamp;
    void* name = nullptr;
    char buf[sizeof(kCharacterShader)] = {};
    uintptr_t cls = kOther;
    if (block && ReadPtr((uintptr_t)block + kParamShaderName, &name) && name &&
        ReadMem((uintptr_t)name, buf, sizeof(kWeaponShader))) {
        if (memcmp(buf, kWeaponShader, sizeof(kWeaponShader)) == 0) cls = kWeaponShaderClass;   // the terminator too
        else if (ReadMem((uintptr_t)name, buf, sizeof(kCharacterShader)) &&
                 memcmp(buf, kCharacterShader, sizeof(kCharacterShader)) == 0)
            cls = kCharacterShaderClass;
    }
    if (!(key & kClassBits) && stamp) {
        g_ShaderStamp[at].store(stamp, std::memory_order_relaxed);
        slot.store(key | cls, std::memory_order_release);
    }
    return cls;
}

// --- the model path ---------------------------------------------------------
// scene object -> +o1 -> (+o2 ->) "....vmdl". Found by scanning the first
// scene object asked about and remembered (2026-10: +0x110 -> +0xB8); a read
// that stops giving a .vmdl rescans, at most once a second.
uint32_t g_ModelO1 = 0;
std::atomic<int> g_ModelO2{-2};   // -2 not found yet, -1 the string is at +o1 itself
ULONGLONG g_ModelScanAt = 0;
SRWLOCK g_ScanLock = SRWLOCK_INIT;   // the offsets: one scanner at a time (several workers)

bool ReadVmdl(uintptr_t at, char* out, size_t cap) {
    void* s = nullptr;
    if (!ReadPtr(at, &s) || (uintptr_t)s < 0x10000) return false;
    if (!ReadMem((uintptr_t)s, out, cap - 1)) {
        // The string may end before the page does; read it byte by byte.
        size_t i = 0;
        for (; i + 1 < cap; ++i)
            if (!ReadMem((uintptr_t)s + i, out + i, 1) || !out[i]) break;
        out[i] = 0;
    }
    out[cap - 1] = 0;
    const size_t n = strnlen(out, cap);
    for (size_t i = 0; i < n; ++i)
        if (out[i] < 0x20 || out[i] > 0x7E) return false;
    return n > 5 && _stricmp(out + n - 5, ".vmdl") == 0;
}

bool ModelAt(void* sobj, uint32_t o1, int o2, char* out, size_t cap) {
    if (o2 < 0) return ReadVmdl((uintptr_t)sobj + o1, out, cap);
    void* p = nullptr;
    return ReadPtr((uintptr_t)sobj + o1, &p) && (uintptr_t)p >= 0x10000 && ReadVmdl((uintptr_t)p + (uint32_t)o2, out, cap);
}

bool FindModel(void* sobj, char* out, size_t cap) {
    const int o2 = g_ModelO2.load(std::memory_order_acquire);
    if (o2 != -2 && ModelAt(sobj, g_ModelO1, o2, out, cap)) return true;
    AcquireSRWLockExclusive(&g_ScanLock);
    const ULONGLONG now = GetTickCount64();
    bool found = false;
    if (now >= g_ModelScanAt) {
        g_ModelScanAt = now + 1000;
        for (uint32_t a = 0; a < 0x400 && !found; a += 8) {
            if (ModelAt(sobj, a, -1, out, cap)) {
                g_ModelO1 = a;
                g_ModelO2.store(-1, std::memory_order_release);
                found = true;
                break;
            }
            for (uint32_t b = 0; b < 0x100; b += 8)
                if (ModelAt(sobj, a, (int)b, out, cap)) {
                    g_ModelO1 = a;
                    g_ModelO2.store((int)b, std::memory_order_release);
                    Log("engine: model path at scene object +%#x -> +%#x (\"%s\")", a, b, out);
                    found = true;
                    break;
                }
        }
    }
    ReleaseSRWLockExclusive(&g_ScanLock);
    return found;
}

bool ItemModel(uintptr_t item, char* out, size_t cap) {
    void* sobj = nullptr;
    out[0] = 0;
    return ReadPtr(item + kItemSobj, &sobj) && sobj && FindModel(sobj, out, cap);
}

bool IsGloveModel(const char* path) {
    char low[sizeof(kGloveFolder)];
    const size_t n = strlen(path), k = sizeof(kGloveFolder) - 1;
    for (size_t i = 0; i + k <= n; ++i) {
        for (size_t j = 0; j < k; ++j) low[j] = (char)(path[i + j] | (path[i + j] >= 'A' && path[i + j] <= 'Z' ? 0x20 : 0));
        if (memcmp(low, kGloveFolder, k) == 0) return true;
    }
    return false;
}

// Is this csgo_character item a glove? Cached by material, with the verdict in
// the low bit (materials are 2 KB-aligned).
constexpr int kGloveCache = 256;
std::atomic<uintptr_t> g_GloveCache[kGloveCache];
std::atomic<uintptr_t> g_GloveStamp[kGloveCache];   // the material's parameter block, as in g_ShaderStamp
// Distinct csgo_character materials logged so far, so the log says once what
// each arm, sleeve and glove material is called - and does not grow per pass.
constexpr unsigned kMaxLoggedMaterials = 64;
std::atomic<unsigned> g_LoggedMaterials{0};

// The material's logical name through its vtable slot 0 (what the editor's
// world paint reads names with). A call into the engine: guarded, and made
// once per material on a cache miss.
bool MaterialName(void* mat, char* out, size_t cap) {
    out[0] = 0;
    void* vt = nullptr;
    void* fn = nullptr;
    if (!mat || !ReadPtr((uintptr_t)mat, &vt) || !vt || !ReadPtr((uintptr_t)vt, &fn) || !fn) return false;
    const char* name = nullptr;
    __try {
        name = ((const char*(__fastcall*)(void*))fn)(mat);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!name || !ReadMem((uintptr_t)name, out, 1)) return false;
    size_t i = 0;
    for (; i + 1 < cap; ++i)
        if (!ReadMem((uintptr_t)name + i, out + i, 1) || !out[i]) break;
    out[i] = 0;
    return i > 0;
}

// The first-person arms are one scene object of the agent's own model
// (agents/models/ctm_sas/ctm_sas.vmdl) with a material per part: the bare
// arm, the sleeve, the glove (2026-10-17). So a glove is told by its material,
// not its model: characters/models/shared/arms/glove_<name>/materials/...
// Gloves with a skin on are the other way round: a composite material
// (compmat_1.vmat) on a scene object of their own,
// agents/models/shared/arms/glove_sporty/glove_sporty.vmdl. Either names it.
// Which part of the viewmodel a csgo_character item is, told by its material: the
// bare arm (hands, "bare_arm_*"), the sleeve ("sleeve_*"), the glove (the glove
// folder, or a composite whose scene object's model is one). The cache keeps the
// verdict by material in the low bits of the key: 1 none, 2 gloves, 3 hands,
// 4 sleeves.
int CharacterTarget(uintptr_t item) {
    void* mat = nullptr;
    if (!ReadPtr(item + kItemMat, &mat) || !mat) return WeaponFx::kNone;
    const uintptr_t key = (uintptr_t)mat;
    const unsigned at = SlotOf(key, kGloveCache);
    std::atomic<uintptr_t>& slot = g_GloveCache[at];
    const uintptr_t c = slot.load(std::memory_order_acquire);
    const uintptr_t stamp = MaterialStamp(mat);
    if ((c & ~(uintptr_t)7) == key && (c & 7) != 0 && stamp && g_GloveStamp[at].load(std::memory_order_relaxed) == stamp)
        return (c & 7) == 1 ? WeaponFx::kNone : (int)(c & 7) - 1;
    char name[260];
    if (!MaterialName(mat, name, sizeof(name))) return WeaponFx::kNone;   // not cached: a material mid-teardown
    char model[260];
    const bool haveModel = ItemModel(item, model, sizeof(model));
    int target = WeaponFx::kNone;
    if (strstr(name, "bare_arm")) target = WeaponFx::kHands;
    else if (strstr(name, "sleeve")) target = WeaponFx::kSleeves;
    else if (IsGloveModel(name) || (haveModel && IsGloveModel(model))) target = kGloves;
    // A "not a glove" verdict is only kept when it is certain. A composite material
    // (compmat_N, the glove with a skin) is told by its scene object's model, and
    // that read fails for some items: the miss was cached for the material and
    // the glove was left out for good - or for as long as nobody re-evaluated it
    // (2026-11-20: one glove without the effect, a bit of it blinking).
    const bool composite = strstr(name, "compmat") != nullptr;
    if (stamp && (target != WeaponFx::kNone || haveModel || !composite)) {
        g_GloveStamp[at].store(stamp, std::memory_order_relaxed);
        slot.store((key & ~(uintptr_t)7) | (target == WeaponFx::kNone ? 1u : (uintptr_t)(target + 1)), std::memory_order_release);
    }
    if (g_LoggedMaterials.fetch_add(1, std::memory_order_relaxed) < kMaxLoggedMaterials) {
        static const char* const kPart[] = { "", " - gloves", " - hands", " - sleeves" };
        Log("engine: character material %s (%p, model %s)%s", name, mat, haveModel ? model : "?",
            target > 0 ? kPart[target] : "");
    }
    return target;
}

// A charm (keychain) hung on the weapon: a weapon-shader item of its own, with a target of its own.
bool IsCharmModel(const char* path) { return strstr(path, "/keychains/") || strstr(path, "/charms/"); }

// Whose the item is: kWeapon, kCharm, one of the character parts, or kNone. The model of
// a glove is read only when the gloves are wanted (`gloves`).
int ItemTarget(uintptr_t item, bool gloves) {
    void* mat = nullptr;
    if (!ReadPtr(item + kItemMat, &mat)) return WeaponFx::kNone;
    const uintptr_t cls = ShaderClassOf(mat);
    if (cls == kWeaponShaderClass) {
        char m[260];
        return ItemModel(item, m, sizeof(m)) && IsCharmModel(m) ? WeaponFx::kCharm : kWeapon;
    }
    // A charm with a shader of its own (2026-11-26: a flask with liquid inside, not csgo_weapon.vfx):
    // told by its model alone. Only viewmodel lists come here, so the model read is a few items a call.
    if (cls == kOther && mat) {
        char m[260];
        if (ItemModel(item, m, sizeof(m)) && IsCharmModel(m)) {
            static std::atomic<unsigned> s_logged{0};
            if (s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                void* block = nullptr;
                void* name = nullptr;
                char shader[64] = {};
                if (ReadPtr((uintptr_t)mat + kMatParamBlock, &block) && block &&
                    ReadPtr((uintptr_t)block + kParamShaderName, &name) && name)
                    ReadMem((uintptr_t)name, shader, sizeof(shader) - 1);
                shader[sizeof(shader) - 1] = 0;
                Log("engine: charm with its own shader %s, model %s (material %p)", shader[0] ? shader : "?", m, mat);
            }
            return WeaponFx::kCharm;
        }
    }
    if (cls == kCharacterShaderClass && gloves) return CharacterTarget(item);
    return WeaponFx::kNone;
}

// --- the model in hands, per target -----------------------------------------
char g_Model[kTargets][260] = {};
std::atomic<unsigned> g_ModelSeq[kTargets] = {};      // odd while g_Model is written
std::atomic<unsigned> g_ModelSerial[kTargets] = {};
SRWLOCK g_ModelWrite = SRWLOCK_INIT;                  // one writer at a time (several workers)
// The hands' and sleeves' own model (the agent's arms): their section is fixed ("hands"), but the
// skin colour WeaponFX works out for them is per model, so a change of agent is followed too.
char g_Agent[kTargets][260] = {};
std::atomic<unsigned> g_AgentSerial[kTargets] = {};

// `path` cut after the glove's own folder: ".../arms/glove_hardknuckle".
bool CutGloveFolder(char* path) {
    for (char* p = path; *p; ++p) *p = *p == '\\' ? '/' : *p;
    char* at = nullptr;
    for (char* p = path; *p && !at; ++p)
        if (_strnicmp(p, kGloveFolder, sizeof(kGloveFolder) - 1) == 0) at = p;
    if (!at) return false;
    char* end = strchr(at + sizeof(kGloveFolder) - 1, '/');   // the end of glove_<name>
    if (end) *end = 0;
    return true;
}

// The gloves' "model" for the settings: the glove's folder,
// "characters/models/shared/arms/glove_hardknuckle". From the material for
// stock gloves (their scene object is the agent's, the same for every glove),
// from the model for skinned ones (their material is a composite).
bool GloveFolder(uintptr_t item, char* out, size_t cap) {
    void* mat = nullptr;
    if (ReadPtr(item + kItemMat, &mat) && MaterialName(mat, out, cap) && CutGloveFolder(out)) return true;
    return ItemModel(item, out, cap) && CutGloveFolder(out);
}

// A model hung on the weapon - a name tag, a keychain, a charm - is drawn with the weapon's own
// shader, as its own scene object. Taken for "the weapon in hands" it made the weapon's section
// ([weapon_snip_ssg08]) flip to [nametag_module] and back (about 40% of the model notes in one log),
// so a weapon's own settings applied now and then.
bool IsAccessoryModel(const char* path) {
    return strstr(path, "/nametag/") || strstr(path, "/keychains/") || strstr(path, "/charms/") || strstr(path, "/stickers/");
}

void NoteModel(int target, uintptr_t item) {
    char path[260];
    if (target == WeaponFx::kHands || target == WeaponFx::kSleeves) {
        char agent[260];
        if (ItemModel(item, agent, sizeof(agent))) {
            AcquireSRWLockExclusive(&g_ModelWrite);
            if (strcmp(agent, g_Agent[target]) != 0) {
                strcpy_s(g_Agent[target], agent);
                g_AgentSerial[target].fetch_add(1, std::memory_order_relaxed);
            }
            ReleaseSRWLockExclusive(&g_ModelWrite);
        }
    }
    if (target == WeaponFx::kCharm) {
        // The charm's own model (weapons/keychains/.../kc_*.vmdl): its skin colour and the skin
        // logger go by it. Its settings are per weapon all the same (Config takes the weapon's).
        if (!ItemModel(item, path, sizeof(path))) return;
    } else if (target == WeaponFx::kHands || target == WeaponFx::kSleeves || target == WeaponFx::kAttach) {
        // No model of their own: one section ("hands", "sleeves", "attachments"), seen once.
        strcpy_s(path, target == WeaponFx::kHands ? "hands" : target == WeaponFx::kSleeves ? "sleeves" : "attachments");
    } else if (!(target == kGloves ? GloveFolder(item, path, sizeof(path)) : ItemModel(item, path, sizeof(path)))) {
        return;
    }
    AcquireSRWLockExclusive(&g_ModelWrite);
    if (strcmp(path, g_Model[target]) != 0) {
        g_ModelSeq[target].fetch_add(1, std::memory_order_acq_rel);
        strcpy_s(g_Model[target], path);
        g_ModelSeq[target].fetch_add(1, std::memory_order_acq_rel);
        g_ModelSerial[target].fetch_add(1, std::memory_order_relaxed);
        // Another weapon in hands: the charm is gone until its own item is seen again (a knife,
        // a weapon without one has none - it kept the last charm's model and colour).
        constexpr int kC = WeaponFx::kCharm;
        if (target == kWeapon && g_Model[kC][0]) {
            g_ModelSeq[kC].fetch_add(1, std::memory_order_acq_rel);
            g_Model[kC][0] = 0;
            g_ModelSeq[kC].fetch_add(1, std::memory_order_acq_rel);
            g_ModelSerial[kC].fetch_add(1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&g_ModelWrite);
}

// Every distinct model among the marked items, logged once: the weapon itself,
// its attachments, the gloves, and anything else that draws with those shaders
// in the viewmodel pass. Scene objects are remembered by pointer, so a model is
// read once per object, not per frame.
constexpr int kSeenObjects = 64;
void* g_SeenObj[kSeenObjects] = {};
int g_SeenCount = 0;

void NoteItemModels(uintptr_t base, int count, const int8_t* targets) {
    if (g_ModelO2.load(std::memory_order_relaxed) == -2 || g_SeenCount >= kSeenObjects) return;
    AcquireSRWLockExclusive(&g_ModelWrite);
    for (int i = 0; i < count && g_SeenCount < kSeenObjects; ++i) {
        if (targets[i] < 0) continue;
        const uintptr_t e = base + (size_t)i * g_Stride;
        void* sobj = nullptr;
        if (!ReadPtr(e + kItemSobj, &sobj) || !sobj) continue;
        bool seen = false;
        for (int k = 0; k < g_SeenCount && !seen; ++k) seen = g_SeenObj[k] == sobj;
        if (seen) continue;
        g_SeenObj[g_SeenCount++] = sobj;
        if (targets[i] != kWeapon && targets[i] != WeaponFx::kCharm) continue;   // one scene object for arms and gloves; their materials are logged
        char path[260];
        void* mat = nullptr;
        ReadPtr(e + kItemMat, &mat);
        Log("engine: %s item %d/%d model %s (scene object %p, material %p)", targets[i] == kWeapon ? "weapon" : "charm", i, count,
            ItemModel(e, path, sizeof(path)) ? path : "?", sobj, mat);
    }
    ReleaseSRWLockExclusive(&g_ModelWrite);
}

// --- the passes ---------------------------------------------------------------

// Per call: whose each item is. The list is walked several times; reading the
// verdict once keeps the glove model reads to one per item.
struct Classified {
    int8_t target[kMaxItems];
    int count[kTargets];
};

// The colour pass delivers the viewmodel as a run of count=1 calls, one thread
// per run, in an order that is not fixed (seen: Weapon, Hands, Sleeves, Gloves,
// Gloves; the code was once written for Sleeves, Gloves, Gloves, Weapon, Hands).
// The queue below holds a run back and draws it inside out at the run's last
// call. The last call is found from the length of the previous runs, never from
// a target: a run that is cut short or late is dropped, not drawn - its
// pointers belong to a pass that is over.
std::atomic<int> g_RunFirst{-1};     // target that opened the last run
std::atomic<int> g_RunLength{0};     // calls in the last complete run (0: not learnt yet)
thread_local int g_RunCount = 0;     // calls of the run in progress on this thread
thread_local LONGLONG g_LastCallTick = 0;
constexpr LONGLONG kRunGapMs = 4;    // a pause longer than this opens a new run
std::atomic<int> g_RunStable{0};     // consecutive runs of the same length
thread_local bool g_RunDefer = false;   // the run in progress on this thread is held back
constexpr int kRunSteady = 3;
std::atomic<bool> g_IterOn{false};    // the item-walk hook is in: items are put in order up front, no queue
std::atomic<unsigned> g_RunsFlushed{0}, g_RunsDropped{0}, g_RunsGap{0}, g_RunsRepeat{0}, g_RunLenChanges{0};
std::atomic<ULONGLONG> g_RunLogTick{0};

struct QueuedTarget {
    uint8_t raw[16 * 0x80];
    uint8_t marked[16 * 0x80];
    int count = 0;
    bool active = false;
    bool overlay = false;
    void* p1 = nullptr;
    void* p2 = nullptr;
    void* p5 = nullptr;
    void* L = nullptr;
    void* p7 = nullptr;
};
thread_local QueuedTarget g_Queued[kTargets];
thread_local int g_QueuedTotal = 0;

void FlushQueued(RenderObjectsFn orig, void** result) {
    constexpr int kOrder[5] = { WeaponFx::kHands, kGloves, WeaponFx::kSleeves, kWeapon, WeaponFx::kCharm };
    void* lastRes = nullptr;
    for (int t : kOrder) {
        QueuedTarget& q = g_Queued[t];
        if (q.count <= 0) continue;
        const int n = q.count;
        q.count = 0;
        if (!q.active) {
            lastRes = orig(q.p1, q.p2, q.raw, n, q.p5, q.L, q.p7);
        } else if (q.overlay) {
            orig(q.p1, q.p2, q.raw, n, q.p5, q.L, q.p7);
            lastRes = orig(q.p1, q.p2, q.marked, n, q.p5, q.L, q.p7);
        } else {
            lastRes = orig(q.p1, q.p2, q.marked, n, q.p5, q.L, q.p7);
        }
    }
    g_QueuedTotal = 0;
    if (result) *result = lastRes;
}

// Forget a held run without drawing it.
void DropQueued() {
    for (QueuedTarget& q : g_Queued) q.count = 0;
    g_QueuedTotal = 0;
}

bool StripMarked(RenderObjectsFn orig, void* p1, void* p2, void* items, int count, void* p5, void* L, void* p7,
                 const int8_t* strip, void** result) {
    const uintptr_t base = (uintptr_t)items;
    int n0 = 0;
    for (int i = 0; i < count; ++i) n0 += strip[i] ? 1 : 0;
    if (!n0) return false;
    g_Stripped.fetch_add((unsigned)n0, std::memory_order_relaxed);
    if (n0 == count) { *result = nullptr; return true; }
    if ((size_t)count * g_Stride > kScratchBytes) { g_NoRoom.fetch_add(1); return false; }
    const int slot = ClaimScratch();
    if (slot < 0) { g_NoRoom.fetch_add(1); return false; }
    uint8_t* out = g_Scratch[slot];
    size_t n = 0;
    for (int i = 0; i < count; ++i) {
        if (strip[i]) continue;
        if (!ReadMem(base + (size_t)i * g_Stride, out + n * g_Stride, g_Stride)) { ReleaseScratch(slot); return false; }
        ++n;
    }
    *result = orig(p1, p2, out, (int)n, p5, L, p7);
    ReleaseScratch(slot);
    return true;
}

// Copies `count` items into `out`, putting `marker[target]` on the ones whose
// target is in `which` and leaving the rest (unless `onlyWhich`). Returns the
// item count written, -1 on a failed read.
int BuildList(uintptr_t base, int count, const int8_t* targets, void* const* marker, unsigned which, bool onlyWhich,
              uint8_t* out) {
    int n = 0;
    for (int i = 0; i < count; ++i) {
        const int t = targets[i];
        const bool mark = t >= 0 && (which >> t & 1u);
        if (onlyWhich && !mark) continue;
        uint8_t* dst = out + (size_t)n * g_Stride;
        if (!ReadMem(base + (size_t)i * g_Stride, dst, g_Stride)) return -1;
        if (mark) {
            // Both material slots: +0x28 is the variant the draw takes its
            // render state from; the item's own would draw the marker with its
            // depth and blend.
            *(void**)(dst + kItemMat) = marker[t];
            *(void**)(dst + kItemMat2) = marker[t];
            *(uint32_t*)(dst + kItemColor) = kMarkerColor;
        }
        ++n;
    }
    return n;
}

// The viewmodel's colour pass with the markers on: the replace targets' items
// swapped for their marker in the engine's list in a single atomic orig() call
// so another worker thread's RenderObjects call (e.g. the weapon) never
// interleaves between the character pass's items.
bool MarkItems(RenderObjectsFn orig, void* p1, void* p2, void* items, int count, void* p5, void* L, void* p7,
               const int8_t* targets, void* const* marker, unsigned replace, unsigned overlay, void** result) {
    const uintptr_t base = (uintptr_t)items;
    if (!replace && !overlay) return false;
    if ((size_t)count * g_Stride > kScratchBytes) { g_NoRoom.fetch_add(1); return false; }
    int slotA = -1, slotB = -1;
    int nA = count, nB = 0;
    void* listA = items;
    if (replace) {
        slotA = ClaimScratch();
        if (slotA < 0) { g_NoRoom.fetch_add(1); return false; }
        nA = BuildList(base, count, targets, marker, replace, false, g_Scratch[slotA]);
        listA = g_Scratch[slotA];
    }
    if (overlay && nA >= 0) {
        slotB = ClaimScratch();
        if (slotB < 0) { g_NoRoom.fetch_add(1); ReleaseScratch(slotA); return false; }
        nB = BuildList(base, count, targets, marker, overlay, true, g_Scratch[slotB]);
    }
    if (nA < 0 || nB < 0) { ReleaseScratch(slotA); ReleaseScratch(slotB); return false; }
    *result = orig(p1, p2, listA, nA, p5, L, p7);
    if (nB > 0) orig(p1, p2, g_Scratch[slotB], nB, p5, L, p7);
    ReleaseScratch(slotA);
    ReleaseScratch(slotB);
    return true;
}

// The viewmodel is someone else's (spectating another player, the script says): no shader, no chams.
std::atomic<bool> g_ForeignViewmodel{false};
// The weapon in hands was first owned by someone else (picked up; the script compares its original
// owner with the local SteamID): the weapon and its charm stay as the game draws them, the hands,
// gloves and sleeves keep their settings.
std::atomic<bool> g_HeldForeign{false};

bool HandleImpl(RenderObjectsFn orig, void* p1, void* p2, void* items, int count, void* p5, void* L, void* p7,
                void** result) {
    uint64_t view = 0;
    uint32_t lflags = 0;
    if (!items || !L || count <= 0 || count > kMaxItems || !ReadMem((uintptr_t)L + kPassViewBits, &view, 8) ||
        !(view & kViewIsViewmodel) || !ReadMem((uintptr_t)L + kPassLflags, &lflags, 4))
        return false;
    if (g_ForeignViewmodel.load(std::memory_order_relaxed)) return false;   // someone else's: as the game draws it
    WeaponFx::SetViewmodelPass(true);   // cleared by the hook's guard when the call returns
    const bool heldForeign = g_HeldForeign.load(std::memory_order_relaxed);
    void* marker[kTargets] = {};
    Mode mode[kTargets] = {};
    unsigned on = 0;
    for (int t = 0; t < kTargets; ++t) {
        mode[t] = (Mode)g_Mode[t].load(std::memory_order_relaxed);
        if (heldForeign && (t == kWeapon || t == WeaponFx::kCharm)) mode[t] = Mode::Off;
        marker[t] = mode[t] == Mode::Off ? nullptr : Material::MarkerIfReady(t);
        if (marker[t]) on |= 1u << t;
    }
    // The gloves' model is followed whatever their mode: the settings are found
    // by it (a [glove_sporty] section can turn them on while [gloves] is off),
    // and the first glove seen is what lets the host create their marker. The
    // model read is cached per scene object, so this is one lookup per item.
    const bool wantGloves = true;
    g_Calls.fetch_add(1, std::memory_order_relaxed);
    // On the stack: 4 KB per list, far inside a worker's stack, and
    // nothing here recurses.
    Classified cl;
    for (int& n : cl.count) n = 0;
    const uintptr_t base = (uintptr_t)items;
    int first[kTargets];
    for (int& f : first) f = -1;
    for (int i = 0; i < count; ++i) {
        const int t = ItemTarget(base + (size_t)i * g_Stride, wantGloves);
        cl.target[i] = (int8_t)t;
        if (t >= 0) {
            ++cl.count[t];
            if (first[t] < 0) first[t] = i;
        }
    }
    {
        int any = 0;
        for (int n : cl.count) any += n;
        if (!any) return false;
    }
    if (lflags & kLflagDepth) {
        if (!on) return false;
        int8_t strip[kMaxItems];
        for (int i = 0; i < count; ++i) strip[i] = (int8_t)(cl.target[i] >= 0 && (on >> cl.target[i] & 1u));
        return StripMarked(orig, p1, p2, items, count, p5, L, p7, strip, result);
    }
    for (int t = 0; t < kTargets; ++t)
        if (first[t] >= 0) {
            // The weapon is the first item that is not an accessory of it; a call that holds only an
            // accessory (the viewmodel arrives one item at a time) leaves the model as it was.
            uintptr_t item = base + (size_t)first[t] * g_Stride;
            if (t == kWeapon) {
                item = 0;
                for (int i = first[t]; i < count && !item; ++i) {
                    if (cl.target[i] != kWeapon) continue;
                    char m[260];
                    const uintptr_t at = base + (size_t)i * g_Stride;
                    if (ItemModel(at, m, sizeof(m)) && !IsAccessoryModel(m)) item = at;
                }
            }
            if (item) NoteModel(t, item);
        }
    NoteItemModels(base, count, cl.target);
    if (!on) {
        if (g_QueuedTotal > 0) DropQueued();
        return false;
    }
    unsigned replace = 0, overlay = 0;
    for (int t = 0; t < kTargets; ++t) {
        if (!(on >> t & 1u) || !cl.count[t]) continue;
        const bool asReplace = mode[t] == Mode::Replace || WeaponFx::ReadsScene(t);
        (asReplace ? replace : overlay) |= 1u << t;
    }
    // The viewmodel items arrive as separate count=1 calls (see g_RunLength).
    // Queue them into the 4 target buckets and flush at the run's last call in
    // the physical inside-out order: Hands -> Gloves -> Sleeves -> Weapon.
    if (count == 1 && cl.target[0] >= 0 && g_Stride <= 0x80) {
        const int t = cl.target[0];
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        const bool gap = g_LastCallTick == 0 || (now.QuadPart - g_LastCallTick) * 1000 > freq.QuadPart * kRunGapMs;
        g_LastCallTick = now.QuadPart;
        const int runFirst = g_RunFirst.load(std::memory_order_relaxed);
        if (gap || (t == runFirst && t != kGloves && g_RunCount > 0)) {   // a new run begins
            (gap ? g_RunsGap : g_RunsRepeat).fetch_add(1, std::memory_order_relaxed);
            if (g_RunCount > 0) {
                if (g_RunLength.exchange(g_RunCount, std::memory_order_relaxed) != g_RunCount) {
                    g_RunLenChanges.fetch_add(1, std::memory_order_relaxed);
                    g_RunStable.store(0, std::memory_order_relaxed);
                } else if (g_RunStable.load(std::memory_order_relaxed) < 8) {
                    g_RunStable.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // Hold a run back only while the run length has been steady: a weapon
            // swap changes it, and a held run that then ends early is lost (the
            // viewmodel goes black for a frame). Unsteady runs are drawn at once,
            // in the engine's order; the length is still learnt from them.
            g_RunDefer = !g_IterOn.load(std::memory_order_relaxed) && g_RunStable.load(std::memory_order_relaxed) >= kRunSteady &&
                         g_RunLength.load(std::memory_order_relaxed) > 0;
            g_RunCount = 0;
            g_RunFirst.store(t, std::memory_order_relaxed);
            if (g_QueuedTotal > 0) {   // the old run was cut short
                DropQueued();
                g_RunsDropped.fetch_add(1, std::memory_order_relaxed);
            }
            const ULONGLONG tick = GetTickCount64();
            if (tick - g_RunLogTick.load(std::memory_order_relaxed) >= 2000) {
                g_RunLogTick.store(tick, std::memory_order_relaxed);
                Log("runs: flushed %u dropped %u | starts by gap %u by repeat %u | length %d (changed %u times) | thread %lu",
                    g_RunsFlushed.load(), g_RunsDropped.load(), g_RunsGap.load(), g_RunsRepeat.load(),
                    g_RunLength.load(), g_RunLenChanges.load(), GetCurrentThreadId());
            }
        }
        ++g_RunCount;
        QueuedTarget& q = g_Queued[t];
        if (g_RunDefer && q.count < 16 && ReadMem(base, q.raw + (size_t)q.count * g_Stride, g_Stride)) {
            uint8_t* m = q.marked + (size_t)q.count * g_Stride;
            memcpy(m, q.raw + (size_t)q.count * g_Stride, g_Stride);
            const bool isAct = (on >> t & 1u) != 0;
            if (isAct) {
                *(void**)(m + kItemMat) = marker[t];
                *(void**)(m + kItemMat2) = marker[t];
                *(uint32_t*)(m + kItemColor) = kMarkerColor;
                if (t == kWeapon) g_WeaponItems.fetch_add(1, std::memory_order_relaxed);
                if (t == kGloves) g_GloveItems.fetch_add(1, std::memory_order_relaxed);
            }
            q.active = isAct;
            q.overlay = isAct && mode[t] == Mode::Overlay && !WeaponFx::ReadsScene(t);
            q.p1 = p1; q.p2 = p2; q.p5 = p5; q.L = L; q.p7 = p7;
            ++q.count;
            ++g_QueuedTotal;
            const int runLength = g_RunLength.load(std::memory_order_relaxed);
            if (runLength > 0 && g_RunCount >= runLength) {
                g_RunsFlushed.fetch_add(1, std::memory_order_relaxed);
                FlushQueued(orig, result);
            } else {
                *result = nullptr;
            }
            return true;
        }
    }
    if (!replace && !overlay) return false;
    if ((replace | overlay) & (1u << kWeapon)) g_WeaponItems.fetch_add((unsigned)cl.count[kWeapon], std::memory_order_relaxed);
    if ((replace | overlay) & (1u << kGloves)) g_GloveItems.fetch_add((unsigned)cl.count[kGloves], std::memory_order_relaxed);
    return MarkItems(orig, p1, p2, items, count, p5, L, p7, cl.target, marker, replace, overlay, result);
}

// --- the local player's attachments ------------------------------------------
// The scene object of an entity's model holds the entity's handle (+0xC0, 2026-11-24
// build, found by comparing scene objects with the entities the cheat's API lists);
// its low 15 bits are the entity index. The script hands over the indices of what the
// local pawn owns (the weapons and grenades on its body, the one in its hand); those
// weapon-shader items, in a pass that is neither the viewmodel's nor a depth pass, are
// drawn with the weapon's marker; in third person the draw hook reads such a draw as
// the attachments' target. Everyone else's items have other indices and are untouched.
constexpr size_t kSobjEntity = 0xC0;
constexpr int kMaxAttach = 64;
std::atomic<uint32_t> g_AttachIdx[kMaxAttach] = {};
std::atomic<int> g_AttachN{0};
std::atomic<unsigned> g_AttachItems{0};

// The script hands over full entity handles (index | serial << 15): a scene object's handle must
// match all of it, so an entity that took over the index of a weapon the local player no longer
// owns (dropped, or the index reused) is not his. An older script hands over bare indices (<= 0x7FFF):
// those are matched by index alone.
bool IsAttachHandle(uint32_t handle) {
    const int n = g_AttachN.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        const uint32_t v = g_AttachIdx[i].load(std::memory_order_relaxed);
        if (v > 0x7FFF ? v == handle : v == (handle & 0x7FFF)) return true;
    }
    return false;
}


bool HandleAttach(RenderObjectsFn orig, void* p1, void* p2, void* items, int count, void* p5, void* L, void* p7,
                  void** result) {
    if (g_AttachN.load(std::memory_order_relaxed) <= 0) return false;
    const Mode am = (Mode)g_Mode[WeaponFx::kAttach].load(std::memory_order_relaxed);
    if (am == Mode::Off || !items || !L || count <= 0 || count > kMaxItems || g_Stride == 0 || g_Stride > 0x80) return false;
    uint64_t view = 0;
    uint32_t lflags = 0;
    if (!ReadMem((uintptr_t)L + kPassViewBits, &view, 8) || !ReadMem((uintptr_t)L + kPassLflags, &lflags, 4)) return false;
    if (view & kViewIsViewmodel) return false;
    if (!WeaponFx::InAttachmentPass()) return false;   // first person: the local body is not drawn
    if (!WeaponFx::Active(WeaponFx::kAttach)) return false;
    const bool depthPass = (lflags & kLflagDepth) != 0;
    if (depthPass && !(view & 1)) return false;   // another view's depth (a shadow map): as it is
    int8_t targets[kMaxItems];
    int found = 0;
    const uintptr_t base = (uintptr_t)items;
    uintptr_t firstItem = 0;
    for (int i = 0; i < count; ++i) {
        targets[i] = -1;
        const uintptr_t item = base + (size_t)i * g_Stride;
        void* mat = nullptr;
        void* sobj = nullptr;
        uint32_t handle = 0;
        // Any shader but the character's: the molotov's bottle and the healthshot are glass and liquid,
        // not csgo_weapon.vfx, and were left as they are (2026-11-26). Only the owner's weapons are listed.
        if (!ReadPtr(item + kItemMat, &mat) || !mat) continue;
        const uintptr_t cls = ShaderClassOf(mat);
        if (cls == kCharacterShaderClass) continue;
        if (!ReadPtr(item + kItemSobj, &sobj) || !sobj || !ReadMem((uintptr_t)sobj + kSobjEntity, &handle, 4)) continue;
        if (!IsAttachHandle(handle)) continue;
#ifndef WFX_PUBLIC
        if (cls != kWeaponShaderClass) {
            static std::atomic<unsigned> s_logged{0};
            if (s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                void* block = nullptr;
                void* name = nullptr;
                char shader[64] = {};
                if (ReadPtr((uintptr_t)mat + kMatParamBlock, &block) && block &&
                    ReadPtr((uintptr_t)block + kParamShaderName, &name) && name)
                    ReadMem((uintptr_t)name, shader, sizeof(shader) - 1);
                shader[sizeof(shader) - 1] = 0;
                char m[260];
                Log("engine: attachment with its own shader %s, model %s", shader[0] ? shader : "?",
                    ItemModel(item, m, sizeof(m)) ? m : "?");
            }
        }
#endif
        targets[i] = (int8_t)WeaponFx::kAttach;
        if (!found) firstItem = item;
        ++found;
    }
    if (!found) return false;
    NoteModel(WeaponFx::kAttach, firstItem);
    void* marker[kTargets] = {};
    marker[WeaponFx::kAttach] = Material::MarkerIfReady(WeaponFx::kAttach);
    if (!marker[WeaponFx::kAttach]) return false;   // nothing to draw them with: they stay as the engine has them
    if (depthPass) {
        // The attachments leave the world's depth pass, as the viewmodel's weapon does: their
        // own depth then comes from the marker's draws alone, so the colour pass finds it
        // equal. With the engine's depth in place the marker (another vertex shader, a hair
        // of difference) failed it in speckles.
        int8_t strip[kMaxItems];
        for (int i = 0; i < count; ++i) strip[i] = targets[i] >= 0 ? 1 : 0;
        return StripMarked(orig, p1, p2, items, count, p5, L, p7, strip, result);
    }
    const bool asReplace = am == Mode::Replace;
    const unsigned bit = 1u << WeaponFx::kAttach;
    g_AttachItems.fetch_add((unsigned)found, std::memory_order_relaxed);
    return MarkItems(orig, p1, p2, items, count, p5, L, p7, targets, marker, asReplace ? bit : 0, asReplace ? 0 : bit,
                     result);
}

// --- built-in chams --------------------------------------------------------------
// The charm in the viewmodel and the attachments in the world get a chams material and a tint
// on their items, in place, for the one call; the engine draws them as it draws any material
// (its own lighting, bloom, depth) and WeaponFX's draw side never sees them as its own. The
// depth passes keep the item as it is: the same geometry gives the same depth.
std::atomic<int> g_ChamsPreset[kTargets] = {};   // preset + 1; 0 off
std::atomic<uint32_t> g_ChamsRgba[kTargets] = {};

struct SwappedItem { uintptr_t item; void* mat; void* mat2; uint32_t color; };
constexpr int kMaxSwapped = 64;

// Puts the chams on this call's items of a chams target; returns how many were changed, with
// what they held in `saved` for RestoreChams.
// The world's passes the cheat menu's chams touch: the main view's (bit 0x2000000000000 of the
// pass's view bits, read off its item lists 2026-11-26). Another one (view bits 1 alone, lflags
// 0x00403800) keeps the item as it is.
constexpr uint64_t kViewMainScene = 0x2000000000000ull;

// A translucent attachment keeps its depth in the main view as the cheat menu's do: drawn there
// with the opaque material of the same look (Solid, Flat and Bloom: the opaque Flat; Latex and
// Metallic: their own). The others (Default, Glow, Wireframe) have no depth draw: -1.
// An item's +0x28 is not a material but a key: the hash of the render state of one of the
// material's variants, which says how the draw is set up (blend, depth, the translucent sort).
// Variants: an array at CMaterial2 +0x418, stride 0xA0, key at +0x28 (2026-11-26: the weapon's
// colour pass takes variant 1, its depth pass variant 2). The cheat menu's chams put the key of the
// same variant of their own material there; with the material's pointer in its place a
// translucent chams drew with the wrong state - darker instead of see-through, black at alpha 0.
constexpr size_t kMatVariants = 0x418;
constexpr size_t kVariantStride = 0xA0;
constexpr size_t kVariantKey = 0x28;
constexpr int kMaxVariants = 4;

bool VariantKey(void* mat, int index, uint64_t* key) {
    void* base = nullptr;
    return ReadPtr((uintptr_t)mat + kMatVariants, &base) && base &&
           ReadMem((uintptr_t)base + (size_t)index * kVariantStride + kVariantKey, key, sizeof(*key)) && *key;
}

// The key of `to`'s variant that matches the one `from` drew with (`fromKey`). When the old key is
// not among `from`'s variants, the variant the pass usually takes (colour 1, depth 2); when nothing
// reads, the material pointer as before.
uint64_t VariantKeyFor(void* to, void* from, uint64_t fromKey, bool depthPass) {
    int index = -1;
    for (int i = 0; i < kMaxVariants && index < 0; ++i) {
        uint64_t k = 0;
        if (VariantKey(from, i, &k) && k == fromKey) index = i;
    }
    if (index < 0) index = depthPass ? 2 : 1;
    uint64_t key = 0;
    return VariantKey(to, index, &key) ? key : (uint64_t)to;
}

int DepthPresetOf(int preset) {
    return preset >= 1 && preset <= 3 ? 2 : preset == 4 || preset == 6 ? preset : -1;
}

int ApplyChams(void* items, int count, void* L, SwappedItem* saved) {
    // Viewmodel: the weapon and its charm; the world: the attachments.
    int preset[kTargets];
    bool any = false;
    for (int t = 0; t < kTargets; ++t) {
        preset[t] = g_ChamsPreset[t].load(std::memory_order_relaxed) - 1;
        any = any || preset[t] >= 0;
    }
    if (!any || !items || !L || count <= 0 || count > kMaxItems || g_Stride == 0 || g_Stride > 0x80) return 0;
    uint64_t view = 0;
    uint32_t lflags = 0;
    if (!ReadMem((uintptr_t)L + kPassViewBits, &view, 8) || !ReadMem((uintptr_t)L + kPassLflags, &lflags, 4)) return 0;
    const bool vm = (view & kViewIsViewmodel) != 0;
    // Viewmodel chams are the weapon's and the charm's only: none on someone else's viewmodel or gun.
    if (vm && (g_ForeignViewmodel.load(std::memory_order_relaxed) || g_HeldForeign.load(std::memory_order_relaxed))) return 0;
    const bool depth = (lflags & kLflagDepth) != 0;
    if (vm ? (preset[kWeapon] < 0 && preset[WeaponFx::kCharm] < 0) : preset[WeaponFx::kAttach] < 0) return 0;
    if (!vm && (!(view & kViewMainScene) || !WeaponFx::InAttachmentPass() || g_AttachN.load(std::memory_order_relaxed) <= 0)) return 0;
    if (depth) {
        // Only the world's translucent attachments with a depth look (DepthPresetOf) come here.
        const int a = WeaponFx::kAttach;
        if (vm || preset[a] < 0 || (g_ChamsRgba[a].load(std::memory_order_relaxed) >> 24) == 255 || DepthPresetOf(preset[a]) < 0)
            return 0;
    }
    uint32_t rgba[kTargets] = {};
    void* mat[kTargets] = {};
    bool ready[kTargets] = {};
    for (int t = 0; t < kTargets; ++t) {
        if (preset[t] < 0) continue;
        rgba[t] = g_ChamsRgba[t].load(std::memory_order_relaxed);
        if (depth) {
            const int dp = DepthPresetOf(preset[t]);
            mat[t] = dp > 0 ? Material::ChamsIfReady(dp, rgba[t] | 0xFF000000u) : nullptr;
            ready[t] = mat[t] != nullptr;
            continue;
        }
        mat[t] = preset[t] > 0 ? Material::ChamsIfReady(preset[t], rgba[t]) : nullptr;
        ready[t] = preset[t] == 0 || mat[t];   // not made yet: the items stay as they are
    }
    int n = 0;
    const uintptr_t base = (uintptr_t)items;
    for (int i = 0; i < count && n < kMaxSwapped; ++i) {
        const uintptr_t item = base + (size_t)i * g_Stride;
        int t = WeaponFx::kAttach;
        if (vm) {
            t = ItemTarget(item, false);
            if (t != kWeapon && t != WeaponFx::kCharm) continue;
            if (!ready[t]) continue;
            // The settings follow the models, swapped or not (the weapon's: not an accessory of it).
            char m[260];
            if (t == WeaponFx::kCharm) NoteModel(t, item);
            else if (ItemModel(item, m, sizeof(m)) && !IsAccessoryModel(m)) NoteModel(t, item);
        } else {
            if (!ready[t]) continue;
            // Any shader: grenades on the belt are not csgo_weapon. Only the owner's entities are listed.
            void* sobj = nullptr;
            uint32_t handle = 0;
            if (!ReadPtr(item + kItemSobj, &sobj) || !sobj || !ReadMem((uintptr_t)sobj + kSobjEntity, &handle, 4)) continue;
            if (!IsAttachHandle(handle)) continue;
        }
        SwappedItem& s = saved[n];
        s.item = item;
        if (!ReadPtr(item + kItemMat, &s.mat) || !ReadPtr(item + kItemMat2, &s.mat2) ||
            !ReadMem(item + kItemColor, &s.color, sizeof(s.color)))
            continue;
        void* use = mat[t];
        if (!depth && preset[t] == 0 && (rgba[t] >> 24) < 255) {
            // Default, not opaque: a translucent copy of this item's own material (made on the render
            // thread; until it exists the item stays as it is).
            use = Material::ChamsCopyIfReady(s.mat);
            if (!use) {
                Material::RequestChamsCopy(s.mat);
                continue;
            }
        }
        if (use) {
            *(void**)(item + kItemMat) = use;
            *(uint64_t*)(item + kItemMat2) = VariantKeyFor(use, s.mat, (uint64_t)s.mat2, depth);
        }
        *(uint32_t*)(item + kItemColor) = rgba[t];
        ++n;
    }
    return n;
}

bool AnyTranslucentChams() {
    for (int t = 0; t < kTargets; ++t)
        if (g_ChamsPreset[t].load(std::memory_order_relaxed) > 0 && (g_ChamsRgba[t].load(std::memory_order_relaxed) >> 24) < 255)
            return true;
    return false;
}

// Translucent chams (a colour with alpha < 255): the cheat menu's own draw such an item in the
// colour pass only - it leaves the depth passes (read off the item lists 2026-11-26). Kept there,
// the item's own material drew an opaque black silhouette under the see-through colour. Writes the
// items that stay to `out` and returns their count; -1 when none is left out (the call as it is).
int ChamsStrip(void* items, int count, void* L, uint8_t* out) {
    bool trans[kTargets] = {};
    int preset[kTargets];
    bool any = false;
    for (int t = 0; t < kTargets; ++t) {
        preset[t] = g_ChamsPreset[t].load(std::memory_order_relaxed) - 1;
        trans[t] = preset[t] >= 0 && (g_ChamsRgba[t].load(std::memory_order_relaxed) >> 24) < 255;
        any = any || trans[t];
    }
    if (!any || !items || !L || count <= 0 || count > kMaxItems || g_Stride == 0 || g_Stride > 0x80 ||
        (size_t)count * g_Stride > kScratchBytes)
        return -1;
    uint64_t view = 0;
    uint32_t lflags = 0;
    if (!ReadMem((uintptr_t)L + kPassViewBits, &view, 8) || !ReadMem((uintptr_t)L + kPassLflags, &lflags, 4) ||
        !(lflags & kLflagDepth))
        return -1;
    const bool vm = (view & kViewIsViewmodel) != 0;
    if (vm && (g_ForeignViewmodel.load(std::memory_order_relaxed) || g_HeldForeign.load(std::memory_order_relaxed))) return -1;
    if (vm ? !trans[kWeapon] && !trans[WeaponFx::kCharm] : !trans[WeaponFx::kAttach]) return -1;
    // The world: the main view's depth only (another view's is a shadow map: the item stays in it).
    // Kept in the main depth, a translucent attachment stopped the world behind it from being drawn
    // (its colour then blended over an empty frame: black at alpha 0). The cheat menu's leave it out.
    if (!vm && (!(view & kViewMainScene) || !WeaponFx::InAttachmentPass() || g_AttachN.load(std::memory_order_relaxed) <= 0))
        return -1;
    const uintptr_t base = (uintptr_t)items;
    int n = 0;
    bool left = false;
    for (int i = 0; i < count; ++i) {
        const uintptr_t item = base + (size_t)i * g_Stride;
        int t = -1;
        if (vm) {
            t = ItemTarget(item, false);
        } else {
            void* sobj = nullptr;
            uint32_t handle = 0;
            if (ReadPtr(item + kItemSobj, &sobj) && sobj && ReadMem((uintptr_t)sobj + kSobjEntity, &handle, 4) &&
                IsAttachHandle(handle))
                t = WeaponFx::kAttach;
        }
        bool strip = t >= 0 && t < kTargets && trans[t] && (vm ? t == kWeapon || t == WeaponFx::kCharm : t == WeaponFx::kAttach);
        if (strip) {
            // Only once its colour draw has a material: until then the item stays whole.
            void* m = nullptr;
            if (preset[t] == 0) strip = ReadPtr(item + kItemMat, &m) && Material::ChamsCopyIfReady(m);
            else strip = Material::ChamsIfReady(preset[t], g_ChamsRgba[t].load(std::memory_order_relaxed)) != nullptr;
        }
        if (strip) {
            left = true;
            continue;
        }
        if (!ReadMem(item, out + (size_t)n * g_Stride, g_Stride)) return -1;
        ++n;
    }
    return left ? n : -1;
}

void RestoreChams(const SwappedItem* saved, int n) {
    for (int i = 0; i < n; ++i) {
        *(void**)(saved[i].item + kItemMat) = saved[i].mat;
        *(void**)(saved[i].item + kItemMat2) = saved[i].mat2;
        *(uint32_t*)(saved[i].item + kItemColor) = saved[i].color;
    }
}

void* __fastcall HkRenderObjects(void* p1, void* p2, void* items, int count, void* p5, void* L, void* p7) {
    struct Guard {
        Guard() {
            g_InHook.fetch_add(1, std::memory_order_acquire);
            WeaponFx::SetRenderObjectsPass(true);
        }
        ~Guard() {
            WeaponFx::SetViewmodelPass(false);
            WeaponFx::SetRenderObjectsPass(false);
            g_InHook.fetch_sub(1, std::memory_order_release);
        }
    } guard;
    // Translucent chams leave the depth passes: the rest of the call goes on with the shorter list.
    struct Scratch {
        int slot = -1;
        ~Scratch() { ReleaseScratch(slot); }
    } scratch;
    if (AnyTranslucentChams()) {
        scratch.slot = ClaimScratch();
        if (scratch.slot >= 0) {
            const int kept = ChamsStrip(items, count, L, g_Scratch[scratch.slot]);
            if (kept == 0) return nullptr;
            if (kept > 0) {
                items = g_Scratch[scratch.slot];
                count = kept;
            }
        }
    }
    SwappedItem swapped[kMaxSwapped];
    struct Restore {
        const SwappedItem* s; int n;
        ~Restore() { RestoreChams(s, n); }
    } restore{ swapped, ApplyChams(items, count, L, swapped) };
    const RenderObjectsFn orig = (RenderObjectsFn)g_Det.orig;
    void* r = nullptr;
    if (HandleImpl(orig, p1, p2, items, count, p5, L, p7, &r)) return r;
    if (HandleAttach(orig, p1, p2, items, count, p5, L, p7, &r)) return r;
    return orig(p1, p2, items, count, p5, L, p7);
}

// The item size, read back out of the function: the walk advances its pointer
// with `add r64, imm8`. Majority vote over the first 0x600 bytes; the default
// stands when nothing votes.
size_t DeriveStride(uintptr_t fn) {
    unsigned tally[0x100] = {};
    uint8_t code[0x604] = {};
    if (!ReadMem(fn, code, sizeof(code))) return 0;
    for (size_t o = 0; o < 0x600; ++o) {
        if ((code[o] == 0x48 || code[o] == 0x49) && code[o + 1] == 0x83 && code[o + 2] >= 0xC0 && code[o + 2] <= 0xC7) {
            const uint8_t imm = code[o + 3];
            if (imm >= 0x40 && imm <= 0xC0 && imm % 8 == 0) ++tally[imm];
        }
    }
    unsigned best = 0, votes = 0;
    for (unsigned i = 0; i < 0x100; ++i)
        if (tally[i] > votes) { votes = tally[i]; best = i; }
    return votes ? best : 0;
}


// --- the item walk -----------------------------------------------------------
// scenesystem walks a pass's item list (items of stride 0x70, in chunks of up
// to 256) and hands runs of items with the same material to RenderObjects, one
// call each: that is why the viewmodel comes as separate count=1 calls. The
// walk gets the whole list, so the viewmodel pass is put in order here, once,
// before the walk starts, and the calls then arrive in the order we want - no
// queue, no guess at where a run ends. (Found 2026-11-22 in scenesystem.dll:
// sub_f1a40 walks chunk lists, sub_ed390 a flat array; r8 = pass context in
// both.)
std::atomic<unsigned> g_Reordered{0};

// Items of the viewmodel's colour pass in the physical inside-out order:
// Hands, Gloves, Sleeves, Weapon. Items of no target keep their places; only
// the classified ones swap among theirs. `at` holds the items' addresses.
void ReorderItems(void* L, const uintptr_t* at, unsigned count) {
    constexpr unsigned kMaxReorder = 64;
    if (!L || count < 2 || count > kMaxReorder || g_Stride == 0 || g_Stride > 0x80) return;
    uint64_t view = 0;
    uint32_t lflags = 0;
    if (!ReadMem((uintptr_t)L + kPassViewBits, &view, 8) || !(view & kViewIsViewmodel) ||
        !ReadMem((uintptr_t)L + kPassLflags, &lflags, 4) || (lflags & kLflagDepth))
        return;
    bool any = false;
    // A target whose shader reads the scene (glass, black hole) is drawn after the
    // ones that do not, so what lies behind it - the weapon's handle in the
    // gloves' case - is already in the scene copy it samples. Among themselves
    // they keep the inside-out order.
    int bias[kTargets] = {};
    for (int t = 0; t < kTargets; ++t)
        if ((Mode)g_Mode[t].load(std::memory_order_relaxed) != Mode::Off && Material::MarkerIfReady(t)) {
            any = true;
            if (WeaponFx::ReadsScene(t)) bias[t] = 10;
        }
    if (!any) return;
    static const int kRank[kTargets] = { 3, 1, 0, 2, 4, 5 };   // by Target: weapon, gloves, hands, sleeves, attachments, charm
    unsigned idx[kMaxReorder];
    int rank[kMaxReorder];
    unsigned n = 0;
    for (unsigned i = 0; i < count; ++i) {
        const int t = ItemTarget(at[i], true);
        if (t >= 0 && t < kTargets) { idx[n] = i; rank[n] = kRank[t] + bias[t]; ++n; }
    }
    if (n < 2) return;
    bool sorted = true;
    for (unsigned k = 1; k < n; ++k) sorted = sorted && rank[k] >= rank[k - 1];
    if (sorted) return;
    unsigned ord[kMaxReorder];
    for (unsigned k = 0; k < n; ++k) {   // stable insertion sort of the positions by rank
        unsigned j = k;
        while (j > 0 && rank[ord[j - 1]] > rank[k]) { ord[j] = ord[j - 1]; --j; }
        ord[j] = k;
    }
    uint8_t buf[kMaxReorder * 0x80];
    for (unsigned k = 0; k < n; ++k)
        if (!ReadMem(at[idx[k]], buf + (size_t)k * g_Stride, g_Stride)) return;
    for (unsigned k = 0; k < n; ++k)
        memcpy((void*)at[idx[k]], buf + (size_t)ord[k] * g_Stride, g_Stride);
    const unsigned total = g_Reordered.fetch_add(1, std::memory_order_relaxed) + 1;
    if (total <= 20 || total % 600 == 0)
        Log("engine: viewmodel list put in order (%u items, %u of them classified), %u so far", count, n, total);
}


struct WalkGuard {
    WalkGuard() { g_InHook.fetch_add(1, std::memory_order_acquire); }
    ~WalkGuard() { g_InHook.fetch_sub(1, std::memory_order_release); }
};

// The sort of one chunk of items (scenesystem.dll sub_ed4c0: rdx = pass context,
// r8 = items, r9d = count; called by the chunk walk just before it walks the
// chunk). The walk's own sort puts the viewmodel in the engine's order, so the
// reorder has to come after it. The patch goes after the function's first
// `test r9d, r9d / je` (a relative branch cannot be replayed from a trampoline):
// at that point the registers and stack are the function's own.
constexpr short kSigSortChunk[] = {
    0x45, 0x85, 0xC9, 0x0F, 0x84, -1, -1, -1, -1, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x30,
    0x48, 0x8B, 0x82, 0x48, 0x0B, 0x00, 0x00, 0x49, 0x8B, 0xF0, 0x4C, 0x89, 0x74, 0x24, 0x58 };
constexpr size_t kSortSkip = 9;         // bytes of `test` + `je` before the patch
constexpr size_t kSortPatchLen = 14;    // push rbp / push rsi / push rdi / sub rsp, 30h / mov rax, [rdx+0B48h]
using SortChunkFn = uint64_t(__fastcall*)(void*, void*, void*, unsigned, void*, void*, void*, void*);
Detour g_DetSortChunk;

uint64_t __fastcall HkSortChunk(void* a1, void* L, void* items, unsigned count, void* a5, void* a6, void* a7, void* a8) {
    WalkGuard guard;
    const uint64_t r = ((SortChunkFn)g_DetSortChunk.orig)(a1, L, items, count, a5, a6, a7, a8);
    if (L && items && count >= 2 && count <= 64 && g_Stride != 0 && g_Stride <= 0x80) {
        uintptr_t at[64];
        for (unsigned i = 0; i < count; ++i) at[i] = (uintptr_t)items + (size_t)i * g_Stride;
        ReorderItems(L, at, count);
    }
    return r;
}

void InstallWalkHooks() {
    constexpr size_t kLen = sizeof(kSigSortChunk) / sizeof(kSigSortChunk[0]);
    int hits = 0;
    const uintptr_t base = FindUnique("scenesystem.dll", kSigSortChunk, kLen, &hits);
    if (!base) {
        Log("engine: chunk sort signature matched %d times (need 1) - the viewmodel keeps the call queue", hits);
        return;
    }
    const uintptr_t fn = base + kSortSkip;
    short expect[kSortPatchLen];
    for (size_t i = 0; i < kSortPatchLen; ++i) expect[i] = kSigSortChunk[kSortSkip + i];
    if (Wfx::Install(g_DetSortChunk, "ChunkSort", fn, expect, kSortPatchLen, -1, (void*)&HkSortChunk)) {
        g_IterOn.store(true, std::memory_order_relaxed);
        Log("engine: chunk sort %p hooked - the viewmodel is put in order after it", (void*)fn);
    }
}

} // namespace

bool Install() {
    if (g_Det.on) return true;
    constexpr size_t kSigLen = sizeof(kSigRenderObjects) / sizeof(kSigRenderObjects[0]);
    int hits = 0;
    uintptr_t fn = FindUnique("scenesystem.dll", kSigRenderObjects, kSigLen, &hits);
    bool overJmp = false;
    if (!fn) {
        // Zero hits is a game update - or another tool's detour already over
        // the prologue. The common one is a plain `E9 rel32` (the cheat's own
        // hook for its chams): the same signature with its first 5 bytes
        // replaced by E9 and a wildcard rel32 finds it, and we go on top of it.
        short alt[kSigLen];
        for (size_t i = 0; i < kSigLen; ++i) alt[i] = kSigRenderObjects[i];
        alt[0] = 0xE9;
        for (size_t i = 1; i < 5; ++i) alt[i] = -1;
        int altHits = 0;
        fn = FindUnique("scenesystem.dll", alt, kSigLen, &altHits);
        if (!fn) {
            Log("engine: RenderObjects signature matched %d times (need 1), with a jmp over it %d times - not hooked",
                hits, altHits);
            return false;
        }
        overJmp = true;
        Log("engine: RenderObjects already starts with a jmp (another tool's detour); going on top of it");
    }
    if (const size_t s = DeriveStride(fn)) g_Stride = s;
    Log("engine: RenderObjects %p, item stride %#zx", (void*)fn, g_Stride);
    if (!Material::Resolve()) return false;
    const bool ok = overJmp ? Wfx::InstallOverJmp(g_Det, "RenderObjects", fn, (void*)&HkRenderObjects)
                            : Wfx::Install(g_Det, "RenderObjects", fn, kSigRenderObjects, kPatchLen, -1, (void*)&HkRenderObjects);
    if (ok) InstallWalkHooks();
    return ok;
}

void Remove() {
    g_IterOn.store(false, std::memory_order_relaxed);
    Wfx::Remove(g_DetSortChunk);
    Wfx::Remove(g_Det);
    for (int i = 0; i < 500 && g_InHook.load(std::memory_order_acquire) > 0; ++i) Sleep(1);
}

bool Attach(size_t itemStride) {
    if (itemStride >= 0x40 && itemStride <= 0x100 && itemStride % 8 == 0) g_Stride = itemStride;
    if (!Material::Resolve()) return false;
    g_Attached = true;
    Log("engine: attached to the host's RenderObjects, item stride %#zx", g_Stride);
    return true;
}

bool Handle(RenderObjectsFn orig, void* p1, void* p2, void* items, int count, void* p5, void* L, void* p7,
            void** result) {
    if (!g_Attached || !orig) return false;
    SwappedItem swapped[kMaxSwapped];
    const int n = ApplyChams(items, count, L, swapped);
    if (n > 0) {
        // The chams are drawn here, so they can be taken off again after the call.
        void* r = nullptr;
        if (!HandleImpl(orig, p1, p2, items, count, p5, L, p7, &r) && !HandleAttach(orig, p1, p2, items, count, p5, L, p7, &r))
            r = orig(p1, p2, items, count, p5, L, p7);
        RestoreChams(swapped, n);
        if (result) *result = r;
        return true;
    }
    if (HandleImpl(orig, p1, p2, items, count, p5, L, p7, result)) return true;
    return HandleAttach(orig, p1, p2, items, count, p5, L, p7, result);
}


bool Wanted() {
    for (int t = 0; t < kTargets; ++t)
        if (g_Mode[t].load(std::memory_order_relaxed) != (int)Mode::Off) return true;
    return false;
}

void SetAttachments(const unsigned* indices, int n) {
    if (!indices || n < 0) n = 0;
    if (n > kMaxAttach) n = kMaxAttach;
    g_AttachN.store(0, std::memory_order_release);   // never read half a list
    for (int i = 0; i < n; ++i) g_AttachIdx[i].store(indices[i], std::memory_order_relaxed);
    g_AttachN.store(n, std::memory_order_release);
}

void SetMode(int target, Mode m) {
    if (target >= 0 && target < kTargets) g_Mode[target].store((int)m, std::memory_order_relaxed);
}
Mode GetMode(int target) {
    return target >= 0 && target < kTargets ? (Mode)g_Mode[target].load(std::memory_order_relaxed) : Mode::Off;
}

void SetViewmodelOwner(int own) {
    const bool foreign = own == 0, held = own == 2;
    if (g_ForeignViewmodel.exchange(foreign, std::memory_order_relaxed) != foreign)
        Log("engine: viewmodel %s", foreign ? "is someone else's (spectating) - left as it is" : "is the local player's again");
    if (g_HeldForeign.exchange(held, std::memory_order_relaxed) != held)
        Log("engine: weapon in hands %s", held ? "was first owned by someone else - no shader on it" : "is the local player's own");
}

bool HasAttachments() { return g_AttachN.load(std::memory_order_relaxed) > 0; }

void SetChams(int target, int preset, uint32_t rgba) {
    if (target < 0 || target >= kTargets) return;
    g_ChamsRgba[target].store(rgba, std::memory_order_relaxed);
    g_ChamsPreset[target].store(preset < 0 ? 0 : preset + 1, std::memory_order_relaxed);
}
int Chams(int target, uint32_t* rgba) {
    if (target < 0 || target >= kTargets) return -1;
    if (rgba) *rgba = g_ChamsRgba[target].load(std::memory_order_relaxed);
    return g_ChamsPreset[target].load(std::memory_order_relaxed) - 1;
}

void Model(int target, char* out, unsigned cap, unsigned* serial) {
    if (!out || !cap) return;
    out[0] = 0;
    if (target < 0 || target >= kTargets) return;
    for (int tries = 0; tries < 100; ++tries) {
        const unsigned s0 = g_ModelSeq[target].load(std::memory_order_acquire);
        if (s0 & 1) { YieldProcessor(); continue; }
        strncpy_s(out, cap, g_Model[target], _TRUNCATE);
        if (g_ModelSeq[target].load(std::memory_order_acquire) == s0) {
            if (serial) *serial = g_ModelSerial[target].load(std::memory_order_relaxed);
            return;
        }
    }
    out[0] = 0;
}

void Stats(unsigned* calls, unsigned* weaponItems, unsigned* stripped, unsigned* noRoom) {
    if (calls) *calls = g_Calls.load();
    if (weaponItems) *weaponItems = g_WeaponItems.load();
    if (stripped) *stripped = g_Stripped.load();
    if (noRoom) *noRoom = g_NoRoom.load();
}

unsigned GloveItems() { return g_GloveItems.load(); }

unsigned SkinSerial(int target) {
    if (target < 0 || target >= kTargets) return 0;
    if (target == WeaponFx::kHands || target == WeaponFx::kSleeves) return g_AgentSerial[target].load(std::memory_order_relaxed);
    return g_ModelSerial[target].load(std::memory_order_relaxed);
}

} // namespace Engine
} // namespace Wfx
