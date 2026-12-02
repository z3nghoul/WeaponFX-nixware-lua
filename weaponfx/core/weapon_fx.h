#pragma once

// WeaponFX: our own HLSL pixel shader on the weapon in hands.
//
// The core knows nothing of the game: it depends on d3d11 and Win32 only, and
// the host (host/) hands in a log sink and the device. The host owns the draw
// interception and tells the core, per draw, whose it is: the weapon's, the
// gloves', or neither.
//
// Two targets, each with its own shader file, textures and parameters (a
// "program"): the weapon in hands and the gloves. They share everything else -
// the scene copy, the viewmodel run tracking, the viewmodel depth - because
// both are drawn in the same viewmodel runs of one frame.
//
// Threads: Init/Shutdown/Load/SetParam on any one control thread; Begin/End
// on whatever thread issues the draw. A watcher thread of our own recompiles
// the file when it changes on disk.

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11PixelShader;
struct ID3D11Buffer;
struct ID3D11ShaderResourceView;
struct ID3D11BlendState;
struct ID3D11DepthStencilState;
struct ID3D11DepthStencilView;

namespace WeaponFx {

using LogFn = void (*)(const char* line);

// Whose a draw is. kNone: not ours to paint (still counted by the pipeline).
// The weapon, the gloves, the hands (the bare arm: skin) and the sleeves - the same four
// parts the cheat's own viewmodel chams tell apart.
// kAttach: the local player's own attachments on the body (the grenades on the belt, the
// holstered pistol, the weapon on the back and in the hand) in the world view. It has no
// marker of its own: its items carry the weapon's marker, and the draws made inside the
// third-person flag (SetThirdPerson) are told apart by that.
// kCharm: the charm (keychain) hung on the weapon in hands - a weapon-shader item of its own,
// with a marker of its own (a pair of textures, like kAttach), drawn like the weapon.
enum Target : int { kNone = -1, kWeapon = 0, kGloves = 1, kHands = 2, kSleeves = 3, kAttach = 4, kCharm = 5 };
constexpr int kTargets = 6;

// Our constant buffer's register. The engine's weapon PS uses b0..b5; the
// top slot is the one least likely to collide with a future combo. Restored
// after every draw, so a collision costs a wrong-looking weapon, not state.
constexpr unsigned kCbSlot = 13;
constexpr int kParams = 4;   // float4 g_fxParam[kParams]
// Our textures, far above the engine's (it uses t0..t15 on the weapon):
// t32 g_fxScene - the scene behind the weapon; t33..t36 g_fxTex0..3 - files;
// t37 g_fxDepth - the scene's depth at the same moment; t38 g_fxScenePrev -
// last frame's g_fxScene, the fallback SceneAt() reads. The copies are
// made only for a shader that reads them. t39 g_fxFrames - an animation's
// frames, a texture array the host hands over (SetFrames).
constexpr unsigned kSceneSlot = 32;
constexpr int kTextures = 4;
constexpr int kFramesView = 1 + kTextures + 2;   // index of t39 in the views
constexpr int kViews = kFramesView + 1;          // t32..t39

bool Init(ID3D11Device* dev, LogFn log);
// Stops the watcher, unbinds nothing (End always restores), releases all.
// The host must have stopped calling Begin/End first.
void Shutdown();

// Compile `path` (an .hlsl with `float4 main(PSIn) : SV_Target`; #include is
// resolved next to it) and use it for `target`'s draws from the next one. Kept
// and watched: a save on disk recompiles; a broken save keeps the last good
// shader and logs the compiler's message. nullptr or "" = off.
// `path` is UTF-8, as every path here.
bool Load(int target, const char* path);
// Asks for `path` (absolute, as Load gets it) to be compiled in the background and kept, so a later Load of
// it (a weapon swap to a shader of its own) costs nothing. Any thread; a file that does not compile is
// left for Load to report.
void Precompile(const char* path);
#ifndef WFX_PUBLIC
// The host's counter of `target`'s model (the weapon in hands, the gloves), once a frame: when
// it changes, that target's skin colour is worked out anew (only while SkinCapture is on).
void SetModelSerial(int target, unsigned serial);
// The skin logger script: on, the main colour of each target's skin is worked out (a target is
// looked at only while one of our shaders draws it); off, none of it costs anything.
void SkinCapture(bool on);
// `target`'s skin colour as last worked out: true when known. `serial` is the model it belongs
// to (SetModelSerial), `maps` how many colour maps it came from.
bool SkinToneOf(int target, float* rgb, unsigned* serial, int* maps);
#endif
// The warm-up's progress: files of the current batch finished and queued in all, and the one
// compiling now (empty between files). Returns how many are left (0: idle).
int PrewarmProgress(int* done, int* total, char* name, unsigned cap);
bool Active();               // any target has a shader
bool Active(int target);
bool ReadsScene(int target); // whether `target`'s shader samples g_fxScene
// The last compile or read failure of `target`'s file, "" after a good compile.
void LastError(int target, char* out, unsigned cap);

// The host's frame boundary (its present hook).
void NewFrame();
// Every draw the host intercepts, BEFORE it runs, with whether it is the
// weapon's. This is how the scene copy is taken before the viewmodel pass
// (hands and all), not just before the weapon's own draw: the viewmodel is
// one run of draws under one VS per-view buffer (b1), and the run that held
// the weapon last frame is copied at its first draw this frame. Same thread
// as the draws; cheap when no shader reads the scene.
//
// Returns true when the host must NOT issue this draw: the weapon in hands
// drawn into the main depth prepass. The engine puts the viewmodel there, so
// the world behind it fails the depth test and is never drawn - the pixels
// keep last frame's weapon, and a see-through effect has nothing to show.
// Without it the world fills in behind; the viewmodel's own colour draws do
// not need it (they test LESS_EQUAL or not at all). Also true for the
// engine's own passes of the weapon drawn with the marker material inside the
// viewmodel runs (replace mode): only its black, which our pass no longer
// covers where the weapon is behind the fingers.
// `target`: whose draw it is (kNone for everything that is not marked).
// `key`: the draw's geometry signature (index count, start index, base vertex),
// used to tell a weapon mesh apart from a glove mesh that shares the same
// Source 2 vertex buffer pool.
bool BeforeDraw(ID3D11DeviceContext* c, int target, uint64_t key = 0);
// Every ClearDepthStencilView, BEFORE it runs, with its D3D11_CLEAR_* flags.
// The engine clears the main depth between the world and the viewmodel run, so
// the world's depth has to be copied here - at the run's start it is already
// the far plane. A stencil-only clear of the main depth comes right before the
// viewmodel (see the shadow start in weapon_fx.cpp).
// `stencil`: the value the clear writes, kept for the viewmodel depth (it is
// cleared to it instead of copied).
void BeforeClearDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, unsigned flags, uint8_t stencil);
// Load an image (PNG/JPG/BMP..., via WIC) into `target`'s g_fxTex<index>,
// linear RGBA8, one mip. nullptr or "" clears it. Control thread.
bool LoadTexture(int target, int index, const char* path);
void SetParam(int target, int index, float x, float y, float z, float w);

// Sky pass: procedural planets over the sky pixels (shaders/sky.hlsl). SkyLoad
// names the shader file ("" = off) and recompiles it on every save. SkySet hands over
// the sky constants, up to 208 floats (52 float4, layout in sky.hlsl); the pass draws
// while the first row's planet count or debug field is non-zero. Any thread. The
// screen target is learnt from the weapon's draws, so some weapon effect has to be on.
bool SkyLoad(const char* path);
void SkySet(const float* data, int floats);
// An animation for `target`: `frames` is a Texture2DArray view, one slice per
// frame, played at `fps` from the shader's start (g_fxFrames / g_fxFrameInfo
// in weaponfx.hlsli). WeaponFX takes its own reference; nullptr clears. Any
// thread. The host made the view on the device WeaponFX runs on; a device
// change (Shutdown) drops it.
bool SetFrames(int target, ID3D11ShaderResourceView* frames, float fps);

// The host's original draw call, with the arguments it intercepted. Draw may
// call it twice (a depth-only pass first), so it must not have side effects
// beyond the draw.
using IssueFn = void (*)(void* ctx);
struct DrawIndexedArgs {
    unsigned indexCount;
    unsigned instanceCount;
    unsigned startIndex;
    int baseVertex;
    unsigned startInstance;
};
// Issues a draw BeforeDraw let through: with `target`'s shader when it is a
// marked one (Begin/End around it), and inside the viewmodel run against our
// viewmodel depth (SetViewmodelDepth). True when our shader drew it.
// `key`: the draw's own arguments mixed into one number by the host (0 = none),
// only to tell an exact repeat of the previous weapon draw in the GPU cost line.
bool Draw(ID3D11DeviceContext* c, int target, IssueFn issue, void* ctx, uint64_t key = 0,
          const DrawIndexedArgs* diArgs = nullptr);
// Viewmodel depth (on by default). The see-through setup takes the weapon out
// of the engine's depth passes and draws it without a depth test, so it lands
// on top of the fingers and of its own far side. With this on, every draw of
// the viewmodel run that targets the main depth goes to a depth buffer of our
// own instead - cleared at the run's start, so it holds the hands and the
// weapon only - with a depth-only pass first: hands and weapon hide each
// other in any draw order, and the world (not in it) never hides them. An
// effect that reads the scene gets no pass of the weapon's own (it turned the
// see-through black): the fingers, drawn first, still hide it.
void SetViewmodelDepth(bool on);
// The calling thread is inside a RenderObjects call of the viewmodel (set by
// the engine hook, cleared when it returns). Only draws made there are the
// viewmodel's; any other draw in the same frame - the cheat's chams and glow
// of enemies above all - is left on its own depth and state.
void SetViewmodelPass(bool on);
// The calling thread is inside a RenderObjects call (any layer). A draw made
// there that is not the viewmodel's belongs to the world or to another tool's
// pass (enemy chams, glow): it keeps its own depth and state. Draws made
// outside every RenderObjects call (the weapon's other paths) are treated as
// the viewmodel's while its run lasts.
void SetRenderObjectsPass(bool on);
// The camera is in third person (set by the script, every frame). The draws are not made
// inside the RenderObjects call that marked them (they run after it returns), so a draw
// cannot be tied to the call: instead, in third person there is no viewmodel, and a draw
// with the weapon's marker is one of the local player's attachments (kAttach's).
void SetThirdPerson(bool on);
bool InAttachmentPass();

// Saved engine state between Begin and End.
struct Bound {
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* cb = nullptr;
    // The engine binds its constant buffers with PSSetConstantBuffers1: a slice
    // (offset and size, in 16-byte constants) of a big shared buffer. The plain
    // Get/Set pair drops the slice, and putting the buffer back whole left every
    // later pass that does not rebind the slot reading from the start of it
    // (the cheat's glow came out in our shader's colours).
    unsigned cbFirst = 0, cbNum = 0;
    bool cbSliced = false;
    ID3D11ShaderResourceView* srv[kViews] = {};
    ID3D11ShaderResourceView* envSrv = nullptr;
    bool envReplaced = false;
    ID3D11BlendState* blend = nullptr;
    float blendFactor[4] = {};
    unsigned sampleMask = 0;
    bool on = false;
};
// Binds `target`'s PS, constant buffer, textures and a premultiplied-alpha blend
// (out = ours.rgb + under * (1 - ours.a)), remembering theirs: an effect that
// returns alpha 1 replaces the weapon, alpha 0 leaves what is under it.
// Returns false (and touches nothing) when no shader is loaded or no colour
// target is bound (the weapon's shadow-map draws).
bool Begin(ID3D11DeviceContext* c, int target, Bound& saved);
void End(ID3D11DeviceContext* c, Bound& saved);

// How many scene/depth copies were made so far - lets a host mark in its own
// draw log where they happened.
uint32_t Copies();
// The b1 run the last BeforeDraw counted (-1 before the first), for host logs.
int CurrentRun();

// Debug: t37 and t32 show the main depth and colour target as they were
// before the n-th draw or depth clear of the frame on the weapon's context
// (-1 = off, the normal run copies). -2 logs one frame's scene copies and our
// draws, in order.
void DebugDepthAt(int drawIndex);
// Measuring switches, bit by bit (kDbg*); 0 is normal. Any thread.
enum DebugBits : unsigned {
    kDbgNoVmPrepass = 1,   // no depth-only pass before viewmodel draws that write no depth
    kDbgNoTimers    = 2,   // no GPU timestamp queries
    kDbgTraceVm     = 4,   // log the viewmodel run's draws for one frame, then clears itself
};
void SetDebugBits(unsigned bits);
unsigned DebugBits();
// Debug: every n-th frame the viewmodel is not found (0 = off) - exercises the
// fallback to the last good scene copy that covers a detection miss.
void DebugMissEvery(int n);
// Debug: a GPU ring of the last ~5 s of the scene copy the weapon read, small.
// 1 = record, 0 = stop (freed at the next frame), 2 = dump at the next
// present: black-spike frames as .ppm plus a .csv of every frame.
void FrameRing(int op);
// Where a dump goes (created if missing, one level). Unset: the dump is refused.
void SetDumpDir(const char* dir);

// One status line: file, compiles, failures, draws.
void Report();
bool AnySceneActive();

} // namespace WeaponFx
