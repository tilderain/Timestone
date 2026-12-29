#include "d3d9ex.h"
#include "slow_section.h" // DIAGNOSTIC: see that file.
#include "d3d9reset.h"
#include "mk10utils.h"
#include "launchmenu_utils.h"
#include "lag_diagnostics.h"
#include "frame_pacing.h"
#include "environment_log.h"
#include "sprite_write_patch.h"
#include "../IniSafe.h"
#include "../kiero/minhook/include/MinHook.h"
#include "method_hook.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

extern void HookLog(const char*, ...);
extern void HookLogFlush();
extern "C" bool FrameStepper_IsBattleSynchronized();
// dllmain.cpp: the game's last request was for fullscreen (shown as the mod's
// borderless window unless D3D9Ex_Prepare decides otherwise); and whether this
// run may only ever use that window.
extern bool D3D9LogicalFullscreenRequested();
extern bool D3D9BorderlessOnly();

namespace {
bool enabled = false;
// VSync off on the flip swapchain. An ordinary Present there still queues
// each frame behind the last and blocks when the queue is full, which shows
// as uneven frame times; FORCEIMMEDIATE replaces the queued frame instead.
bool immediatePresent = false;
constexpr DWORD kForceImmediate = 0x00000100; // D3DPRESENT_FORCEIMMEDIATE; not in these headers
bool forceImmediateRefused = false;
// VSync on. With a one-frame queue an ordinary Present waits inside Direct3D
// for the queue to empty, about a whole frame, and holds the device's lock
// while it does (the device is created MULTITHREADED). The game's loader
// thread creates and fills textures through the same device, so it got the
// lock for about a millisecond a frame: on one Windows machine a character's
// textures took seconds to appear (2026-11-19, a 0.6.3 report: 363 textures,
// 845 ms inside the native create against 56 ms once Present stopped holding
// the lock, while every Present took 16 ms).
//
// The frame is still presented by the driver's own VSync, which is what keeps
// it evenly paced; only where the waiting happens changes. A first try with
// DONOTWAIT presents the frame if the queue has room. If it is full, the wait
// for the next refresh is spent in DwmFlush, outside Direct3D, and then an
// ordinary waiting Present is made, which now has little or nothing left to
// wait for. Polling the queue with a timer instead was tried and measured:
// it started frames up to 1.9 ms late.
constexpr DWORD kDoNotWait = 0x00000001; // D3DPRESENT_DONOTWAIT
constexpr HRESULT kStillDrawing = static_cast<HRESULT>(0x8876021CL); // D3DERR_WASSTILLDRAWING
bool doNotWaitRefused = false;
bool fellBack = false; // wanted, but the Ex device could not be created
// [Graphics] ExperimentalD3D9Ex=2: use the Ex device even where it is known
// to be a bad idea (see OnTranslationLayer).
bool forced = false;
IDirect3DDevice9Ex* exDevice = nullptr; // Borrowed from the native renderer.
HWND deviceWindow = nullptr;
const GUID stagingKey = {0x8cad6d71, 0xb8b5, 0x482c, {0xb2,0x14,0x71,0x73,0x65,0x78,0x30,0x31}};
const GUID bufferCopyKey = {0x8cad6d72, 0xb8b5, 0x482c, {0xb2,0x14,0x71,0x73,0x65,0x78,0x30,0x32}};
// [Graphics] D3D9ExStageBuffers=0 turns the deferred buffers off (see
// pendingBuffers), for comparing a load with and without them.
bool stageBuffers = true;

template<typename T>
T& Field(void* object, size_t offset)
{
    return *reinterpret_cast<T*>(static_cast<char*>(object) + offset);
}

void Check(HRESULT result, const char* operation)
{
    if (FAILED(result)) {
        HookLog("D3D9Ex: %s failed HRESULT=0x%08X\n", operation, (unsigned)result);
        D3D9Reset_AbortStartup(operation);
    }
}

// Which GPU textures have a staging copy, by texture. Every native texture
// map and unmap asks, adapted texture or not, and asking the texture itself
// (GetPrivateData) is a COM call with a GUID search and a reference count
// each time. A staging object lists itself when it is attached and takes
// itself out as it dies, which is while its GPU texture is being released.
struct Staging;
SRWLOCK stagingLock = SRWLOCK_INIT;
std::unordered_map<IDirect3DBaseTexture9*, Staging*> stagingByTexture;

// The real GPU texture owns this via private data. Shared native texture views
// automatically share its staging storage, and final COM release frees it.
struct Staging final : IUnknown {
    std::atomic<ULONG> refs {1};
    IDirect3DBaseTexture9* texture;
    const int type;    // of both textures; asked once, not on every map
    const UINT levels;
    IDirect3DBaseTexture9* gpu = nullptr; // set once attached; its key in stagingByTexture
    SRWLOCK mutex = SRWLOCK_INIT;
    unsigned locks = 0;
    bool pending = false; // nothing has gone up to the GPU texture yet
    explicit Staging(IDirect3DBaseTexture9* value)
        : texture(value), type(static_cast<int>(value->GetType())), levels(value->GetLevelCount()) {}
    HRESULT WINAPI QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualGUID(iid, IID_IUnknown)) return E_NOINTERFACE;
        *out = this; AddRef(); return S_OK;
    }
    ULONG WINAPI AddRef() override { return ++refs; }
    ULONG WINAPI Release() override {
        const ULONG left = --refs;
        if (!left) {
            if (gpu) {
                AcquireSRWLockExclusive(&stagingLock);
                const auto found = stagingByTexture.find(gpu);
                if (found != stagingByTexture.end() && found->second == this)
                    stagingByTexture.erase(found);
                ReleaseSRWLockExclusive(&stagingLock);
            }
            texture->Release();
            delete this;
        }
        return left;
    }
};

// Textures created but not yet sent to the GPU, by GPU texture. The managed
// pool the game was written for uploads a texture when it is first drawn, not
// when it is created; uploading at creation instead put the whole cost of a
// character or stage into its load (2026-11-19: loads noticeably longer than
// on the ordinary backend). So a new texture waits here until it is bound
// (SetTexture) or the per-frame warm-up reaches it. The set holds a reference
// on both objects, so neither can go away while it is listed.
SRWLOCK pendingLock = SRWLOCK_INIT;
std::unordered_map<IDirect3DBaseTexture9*, Staging*> pendingTextures;
std::atomic<unsigned> pendingCount {0};

// Static vertex and index buffers the game has filled but that are not on the
// GPU yet, by the game's own buffer object (nDraw::VertexBuffer/IndexBuffer).
// The game creates these MANAGED, which an Ex device does not have. Creating
// them in the default pool instead put a GPU allocation and a driver lock for
// every buffer of a character or stage on the loader's decoder threads, inside
// the archive decode (2026-11-20, a Windows NVIDIA machine: a stage archive
// decoded in 1.6 s against 0.13-0.5 s under DXVK, with textures already shown
// to cost little; that buffers are what took the time was not measured).
// So the game now fills a system-memory buffer, which costs neither, and the
// per-frame warm-up makes the GPU buffer on the game thread and puts it in the
// game's object in place of the copy. Until then the copy is what gets drawn,
// which Direct3D allows and is only slow. `cpu` holds a reference.
struct PendingBuffer { IUnknown* cpu; UINT size; bool index; };
SRWLOCK bufferLock = SRWLOCK_INIT;
std::unordered_map<void*, PendingBuffer> pendingBuffers;
std::atomic<unsigned> pendingBufferCount {0};
constexpr size_t kBufferSlot = 0x30; // nDraw::VertexBuffer/IndexBuffer: the Direct3D buffer
// Set around the game's own creation of a static buffer it fills at once; the
// device's create hook clears it when it has made that buffer in memory.
thread_local bool stagingBufferCreate = false;

struct BufferStats {
    std::atomic<unsigned> staged {0}, direct {0}, sent {0}, dropped {0}, shadowed {0}, uploads {0};
    std::atomic<int64_t> stagedUs {0}, directUs {0}, sentUs {0}, sentWorstUs {0}, uploadUs {0};
    // The game's locks of buffers with a memory copy, by what it asked for,
    // and what the copy up at unlock came to (2026-12-10: is it the plain
    // lock the copy up makes where the game asked for less, or the copy?).
    std::atomic<unsigned> locksPlain {0}, locksDiscard {0}, locksNoOverwrite {0}, locksReadOnly {0};
    std::atomic<unsigned> lockOtherFlags {0};
    std::atomic<int64_t> uploadBytes {0}, uploadWorstUs {0};
    // D3D9ExShadowBuffers=2: the same buffers locked on the GPU as before the
    // copies, with the driver's Lock and Unlock timed.
    std::atomic<unsigned> timedLocks {0}, retired {0};
    std::atomic<int64_t> timedLockUs {0}, timedUnlockUs {0}, timedWorstUs {0};
};
BufferStats bufferStats;

// For the failure line (D3D9Ex_LogState). Between a DONOTWAIT try that found
// the queue full and the waiting Present that follows it, other threads go on
// making Direct3D calls; whether a failure fell in that gap is recorded.
std::atomic<bool> betweenPresentTries {false};
std::atomic<unsigned> presentCalls {0}, presentsStillDrawing {0}, buffersStagedEver {0};
std::atomic<HRESULT> lastPresentResult {D3D_OK};
// Present found the device hung or lost and no ResetEx has succeeded since.
// While it is set D3D9Ex_Check asks for a reset even if the device says it is
// fine, so the rebuild Present asked for cannot skip its Reset.
std::atomic<bool> resetOwed {false};

// ---------------------------------------------------------------------------
// Real fullscreen (2026-12-20). A fullscreen request has always been turned
// into a borderless window of the mod's own. In the uploaded logs only about
// a fifth of installs had their frames shown without first going through the
// desktop compositor, which costs about a refresh of delay; a borderless
// window at the monitor's own size managed it on 24 installs of 64. Windows
// 10 and 11 turn a fullscreen request into a borderless flip window of their
// own ("fullscreen optimizations"), kept above the desktop, which may do
// better. Whether it does is what this is here to find out: the game summary
// line (frame_pacing.cpp) gives the latch either way.
//
// The device is still created windowed, and the game window is hidden behind
// the launcher then. Once the window has been up and in front for two
// seconds, outside a netplay game, the game is asked for one rebuild
// (PresentFrame), and the Reset of that rebuild asks for fullscreen at the
// picture's own size, in the display mode of that size nearest the desktop's
// refresh rate (FullscreenModeFor). With a picture smaller than the monitor
// Windows scales it, or the monitor changes mode, as the game unmodified
// would have it. A Reset that fails is made again windowed at once, and
// fullscreen is not asked for again in that run.
//
// Not used, the mod's borderless window as before: on Wine or
// before Windows 10, for the two windows of local dual training, on a
// monitor that is not the main one, and when the monitor lists no mode of
// the picture's size.
//
// Only when the player picks it over borderless, and hidden from the menus for
// now (kFullscreenOffered). With fullscreen optimizations turned off the game
// owns the screen: slow to leave, and the display can change mode.
// ---------------------------------------------------------------------------
double NowMs();
std::atomic<bool> fullscreenAllowed {false};   // [Graphics] D3D9ExFullscreen
std::atomic<bool> fullscreenArmed {false};     // the next Reset may ask for it
std::atomic<bool> fullscreenFailed {false};    // a Reset to it failed in this run
std::atomic<bool> fullscreenActive {false};    // the device is fullscreen now
std::atomic<UINT> activeWidth {0}, activeHeight {0}; // the back buffer in use
D3DDISPLAYMODEEX fullscreenMode = {};          // the display mode for that Reset

// Why real fullscreen is not used on this machine at all, or nullptr. Asked once.
const char* FullscreenRuledOut()
{
    static const char* const reason = []() -> const char* {
        if (D3D9BorderlessOnly()) return "local dual training shows two windows";
        const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        if (ntdll && GetProcAddress(ntdll, "wine_get_version")) return "running on Wine";
        RTL_OSVERSIONINFOW version = {};
        version.dwOSVersionInfoSize = sizeof(version);
        using GetVersion = LONG(WINAPI*)(RTL_OSVERSIONINFOW*);
        const auto getVersion = ntdll ? reinterpret_cast<GetVersion>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))) : nullptr;
        if (!getVersion || getVersion(&version) != 0 || version.dwMajorVersion < 10)
            return "Windows older than 10";
        return nullptr;
    }();
    return reason;
}

// How fullscreen optimizations are turned off, or nullptr. Asked once.
const char* FullscreenOptimizationsOff()
{
    static const char* const reason = []() -> const char* {
        // The "Disable fullscreen optimizations" box of the game's
        // Compatibility tab, for this user or for everybody.
        wchar_t exe[MAX_PATH] = {};
        const DWORD exeLength = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
            HKEY key = nullptr;
            if (!exeLength || exeLength >= MAX_PATH ||
                RegOpenKeyExW(root, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers",
                              0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
                continue;
            wchar_t layers[512] = {};
            DWORD size = sizeof(layers) - sizeof(wchar_t), type = 0;
            const bool found = RegQueryValueExW(key, exe, nullptr, &type,
                reinterpret_cast<BYTE*>(layers), &size) == ERROR_SUCCESS && type == REG_SZ;
            RegCloseKey(key);
            if (found && wcsstr(layers, L"DISABLEDXMAXIMIZEDWINDOWEDMODE"))
                return "off for the game";
        }
        // The switch for everything; 2 is off. Not documented by Microsoft,
        // so only that one value is taken to mean anything.
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"System\\GameConfigStore", 0, KEY_QUERY_VALUE, &key)
            == ERROR_SUCCESS) {
            DWORD mode = 0, size = sizeof(mode), type = 0;
            const bool found = RegQueryValueExW(key, L"GameDVR_FSEBehaviorMode", nullptr, &type,
                reinterpret_cast<BYTE*>(&mode), &size) == ERROR_SUCCESS && type == REG_DWORD;
            RegCloseKey(key);
            if (found && mode == 2) return "off for all games";
        }
        return nullptr;
    }();
    return reason;
}

// Whether the game's window is on the main monitor, the one fullscreen goes
// to (the device is made on adapter 0).
bool FullscreenOnMainMonitor()
{
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    const HMONITOR monitor = deviceWindow ? MonitorFromWindow(deviceWindow, MONITOR_DEFAULTTONULL) : nullptr;
    return monitor && GetMonitorInfoA(monitor, &info) && (info.dwFlags & MONITORINFOF_PRIMARY);
}

// The main monitor's display mode for a picture of this size: the desktop's
// own when that is the size, otherwise the listed mode of that size whose
// refresh rate is nearest the desktop's. False when there is none.
bool FullscreenModeFor(UINT width, UINT height, D3DDISPLAYMODEEX& out)
{
    if (!exDevice || !width || !height) return false;
    D3DDISPLAYMODEEX desktop = {};
    desktop.Size = sizeof(desktop);
    if (FAILED(exDevice->GetDisplayModeEx(0, &desktop, nullptr)) || !desktop.RefreshRate) return false;
    if (desktop.Width == width && desktop.Height == height) {
        out = desktop;
        return true;
    }
    IDirect3D9* plain = nullptr;
    IDirect3D9Ex* core = nullptr;
    if (FAILED(exDevice->GetDirect3D(&plain)) || !plain) return false;
    const HRESULT asked = plain->QueryInterface(__uuidof(IDirect3D9Ex), reinterpret_cast<void**>(&core));
    plain->Release();
    if (FAILED(asked) || !core) return false;
    D3DDISPLAYMODEFILTER filter = {};
    filter.Size = sizeof(filter);
    filter.Format = desktop.Format;
    filter.ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
    bool found = false;
    UINT nearest = 0;
    const UINT count = core->GetAdapterModeCountEx(D3DADAPTER_DEFAULT, &filter);
    for (UINT i = 0; i < count; ++i) {
        D3DDISPLAYMODEEX mode = {};
        mode.Size = sizeof(mode);
        if (FAILED(core->EnumAdapterModesEx(D3DADAPTER_DEFAULT, &filter, i, &mode)) ||
            mode.Width != width || mode.Height != height || !mode.RefreshRate)
            continue;
        const UINT off = mode.RefreshRate > desktop.RefreshRate ? mode.RefreshRate - desktop.RefreshRate
                                                                : desktop.RefreshRate - mode.RefreshRate;
        if (!found || off < nearest) {
            found = true;
            nearest = off;
            out = mode;
        }
    }
    core->Release();
    return found;
}

// Game thread, before a Present: whether to ask the game for the rebuild
// that goes to fullscreen. Looked at every half second; decided once for a
// size of picture, and said in the log either way.
bool FullscreenSwitchDue()
{
    static unsigned presents = 0;
    static UINT decidedWidth = 0, decidedHeight = 0;
    static double inFrontSince = 0.0;
    if (!fullscreenAllowed.load()) {
        // Borderless picked: out of fullscreen if in it, and decided anew next time.
        decidedWidth = 0;
        inFrontSince = 0.0;
        return fullscreenActive.load() && D3D9LogicalFullscreenRequested();
    }
    if (fullscreenActive.load(std::memory_order_relaxed) ||
        fullscreenFailed.load(std::memory_order_relaxed) || ++presents % 30)
        return false;
    const UINT width = activeWidth.load(), height = activeHeight.load();
    if (width == decidedWidth && height == decidedHeight) return false;
    const HWND window = deviceWindow;
    if (!D3D9LogicalFullscreenRequested() || FrameStepper_IsBattleSynchronized() || !window ||
        !IsWindowVisible(window) || IsIconic(window) || GetForegroundWindow() != window) {
        inFrontSince = 0.0;
        return false;
    }
    const double now = NowMs();
    if (inFrontSince == 0.0) inFrontSince = now;
    if (now - inFrontSince < 2000.0) return false;
    decidedWidth = width;
    decidedHeight = height;
    if (const char* reason = FullscreenRuledOut()) {
        HookLog("D3D9Ex: fullscreen: the mod's borderless window is used (%s)\n", reason);
        return false;
    }
    if (!FullscreenOnMainMonitor()) {
        HookLog("D3D9Ex: fullscreen: the mod's borderless window is used (the window is not on "
                "the main monitor)\n");
        return false;
    }
    D3DDISPLAYMODEEX mode = {};
    if (!FullscreenModeFor(width, height, mode)) {
        HookLog("D3D9Ex: fullscreen: the mod's borderless window is used (the main monitor lists "
                "no %ux%u mode)\n", width, height);
        return false;
    }
    HookLog("D3D9Ex: fullscreen: asking the game for one rebuild, to go from the mod's borderless "
            "window to a fullscreen request at %ux%u, %u Hz (fullscreen optimizations: %s)\n",
            width, height, mode.RefreshRate,
            FullscreenOptimizationsOff() ? FullscreenOptimizationsOff() : "on");
    HookLogFlush(); // on disk before the rebuild, in case that never ends
    fullscreenArmed.store(true);
    return true;
}
// Switches back to what 0.6.3 did, for finding which change since then a
// driver objects to (2026-11-21: a vertex buffer Lock failing with E_FAIL on
// one NVIDIA machine from 0.6.4 on, 0.6.3 being fine there).
// [Graphics] D3D9ExPlainPresent: every frame is one ordinary Present, with
// neither the DONOTWAIT try (VSync on) nor FORCEIMMEDIATE (VSync off). On
// unless set to 0 (2026-11-21): the same machine showed hundreds of frames a
// second with VSync on from 0.6.4, which only the DONOTWAIT path can do
// (0.6.3 presented the ordinary way and was held to the refresh rate), and
// hung for good at menu changes. That path had never run on Windows. The
// cost is the loader waiting behind Present again (see doNotWaitRefused).
// [Graphics] D3D9ExDeferTextures=0: a texture is uploaded whole as it is
// created, not at its first draw or by the per-frame warm-up.
bool plainPresent = true;
bool deferTextures = true;

// Since the last log line; see LogTextureStats. Counters only, added to
// without a lock from whichever thread creates, binds or presents; times are
// whole microseconds.
struct TextureStats {
    std::atomic<unsigned> created {0}, boundUploads {0}, warmUploads {0}, dropped {0};
    std::atomic<int64_t> fillUs {0}, gpuCreateUs {0}, boundUs {0}, boundWorstUs {0}, warmUs {0};
    std::atomic<bool> changed {false}; // anything to report
};
TextureStats textureStats;

void AddStat(std::atomic<unsigned>& count, std::atomic<int64_t>& total, double ms)
{
    count.fetch_add(1, std::memory_order_relaxed);
    total.fetch_add(static_cast<int64_t>(ms * 1000.0), std::memory_order_relaxed);
    textureStats.changed.store(true, std::memory_order_relaxed);
}

// The staging copy of a GPU texture, with a reference the caller releases,
// or null for a texture that has none.
Staging* GetStaging(IDirect3DBaseTexture9* texture)
{
    if (!texture) return nullptr;
    Staging* staging = nullptr;
    AcquireSRWLockShared(&stagingLock);
    const auto found = stagingByTexture.find(texture);
    if (found != stagingByTexture.end()) {
        // One on its way out (count already zero) is as good as gone.
        ULONG count = found->second->refs.load();
        while (count && !found->second->refs.compare_exchange_weak(count, count + 1)) {}
        if (count) staging = found->second;
    }
    ReleaseSRWLockShared(&stagingLock);
    return staging;
}

void Upload(Staging* staging, IDirect3DBaseTexture9* gpu)
{
    // Explicitly dirty level zero: native code can edit any mip independently.
    switch (staging->type) {
    case D3DRTYPE_TEXTURE:
        Check(static_cast<IDirect3DTexture9*>(staging->texture)->AddDirtyRect(nullptr), "dirty texture");
        break;
    case D3DRTYPE_CUBETEXTURE:
        for (unsigned face = 0; face < 6; ++face)
            Check(static_cast<IDirect3DCubeTexture9*>(staging->texture)->AddDirtyRect(
                static_cast<D3DCUBEMAP_FACES>(face), nullptr), "dirty cube texture");
        break;
    case D3DRTYPE_VOLUMETEXTURE:
        Check(static_cast<IDirect3DVolumeTexture9*>(staging->texture)->AddDirtyBox(nullptr), "dirty volume texture");
        break;
    default: D3D9Reset_AbortStartup("Unsupported staged texture type");
    }
    Check(exDevice->UpdateTexture(staging->texture, gpu), "upload managed texture");
}

// A 2D or cube texture sends up only the mip (and face) that was written.
// Volumes have no per-level surface copy: they go up whole, once nothing
// is mapped any more.
void UploadSubresource(Staging* staging, IDirect3DBaseTexture9* gpu, unsigned subresource)
{
    IDirect3DSurface9* from = nullptr;
    IDirect3DSurface9* to = nullptr;
    switch (staging->type) {
    case D3DRTYPE_TEXTURE:
        if (staging->levels == 1) {
            // One level: the lock recorded what was written, and UpdateTexture
            // sends exactly that in one call (the per-frame textures are these).
            Check(exDevice->UpdateTexture(staging->texture, gpu), "upload managed texture");
            return;
        }
        Check(static_cast<IDirect3DTexture9*>(staging->texture)->GetSurfaceLevel(subresource, &from),
            "staging texture level");
        Check(static_cast<IDirect3DTexture9*>(gpu)->GetSurfaceLevel(subresource, &to),
            "GPU texture level");
        break;
    case D3DRTYPE_CUBETEXTURE: {
        const UINT levels = staging->levels;
        const auto face = static_cast<D3DCUBEMAP_FACES>(subresource / levels);
        Check(static_cast<IDirect3DCubeTexture9*>(staging->texture)->GetCubeMapSurface(
            face, subresource % levels, &from), "staging cube level");
        Check(static_cast<IDirect3DCubeTexture9*>(gpu)->GetCubeMapSurface(
            face, subresource % levels, &to), "GPU cube level");
        break;
    }
    default:
        if (!staging->locks) Upload(staging, gpu);
        return;
    }
    const HRESULT result = exDevice->UpdateSurface(from, nullptr, to, nullptr);
    from->Release();
    to->Release();
    Check(result, "upload managed texture level");
}

double NowMs()
{
    static const double toMs = [] {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        return 1000.0 / static_cast<double>(frequency.QuadPart);
    }();
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return static_cast<double>(value.QuadPart) * toMs;
}

// Lists a texture as waiting; the set takes over the caller's two references.
void Requeue(Staging* staging, IDirect3DBaseTexture9* gpu)
{
    AcquireSRWLockExclusive(&pendingLock);
    pendingTextures.emplace(gpu, staging);
    pendingCount.store(static_cast<unsigned>(pendingTextures.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&pendingLock);
}

// A new texture: its first upload is owed.
void Defer(Staging* staging, IDirect3DBaseTexture9* gpu)
{
    staging->pending = true;
    staging->AddRef();
    gpu->AddRef();
    Requeue(staging, gpu);
}

// Takes a texture out of the waiting set: `gpu` itself, or any one when it is
// null. The caller then owns the set's two references.
bool TakePending(IDirect3DBaseTexture9*& gpu, Staging*& staging)
{
    AcquireSRWLockExclusive(&pendingLock);
    const auto found = gpu ? pendingTextures.find(gpu) : pendingTextures.begin();
    const bool taken = found != pendingTextures.end();
    if (taken) {
        gpu = found->first;
        staging = found->second;
        pendingTextures.erase(found);
        pendingCount.store(static_cast<unsigned>(pendingTextures.size()), std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&pendingLock);
    return taken;
}

enum class Flush { Uploaded, Dropped, Mapped };

// Sends a taken texture up and lets go of the set's references. One the game
// still has mapped cannot be read yet: the caller keeps the references and
// puts it back (Requeue). One nobody else holds any more (`binding` rules
// that out) is simply released.
Flush FlushPending(IDirect3DBaseTexture9* gpu, Staging* staging, bool binding)
{
    Flush outcome = Flush::Uploaded;
    AcquireSRWLockExclusive(&staging->mutex);
    bool unused = false;
    if (!binding) {
        gpu->AddRef();
        unused = gpu->Release() == 1; // only the set's own reference is left
    }
    if (unused) {
        outcome = Flush::Dropped;
        staging->pending = false;
    } else if (staging->locks) {
        outcome = Flush::Mapped;
    } else {
        Upload(staging, gpu);
        staging->pending = false;
    }
    ReleaseSRWLockExclusive(&staging->mutex);
    if (outcome == Flush::Mapped) return outcome;
    staging->Release();
    gpu->Release();
    return outcome;
}

// Most time a frame gives to uploading textures ahead of their first use.
// While textures are still being created the game is loading and nothing is
// lost by a longer frame. Once that stops (a fight or a menu is running, and
// a few textures are left over) and all through a netplay battle, a frame has
// little to spare.
constexpr double kWarmPlayMs = 1.0;
constexpr double kWarmLoadingMs = 6.0;
constexpr double kLoadingQuietMs = 250.0; // no texture created for this long: not loading
std::atomic<double> lastCreateMs {-kLoadingQuietMs};

double WarmBudget(double now)
{
    const bool loading = !FrameStepper_IsBattleSynchronized() &&
        now - lastCreateMs.load(std::memory_order_relaxed) < kLoadingQuietMs;
    return loading ? kWarmLoadingMs : kWarmPlayMs;
}

// Once a frame, before it is presented: upload waiting textures until the
// frame's budget is spent, so few are left to be uploaded at their first draw.
void WarmTextures()
{
    unsigned left = pendingCount.load(std::memory_order_relaxed);
    if (!left) return;
    const double start = NowMs();
    const double budget = WarmBudget(start);
    // Textures found still mapped: kept out of the set until the loop is over,
    // so each is tried once a frame and the ones behind it are reached.
    std::vector<std::pair<IDirect3DBaseTexture9*, Staging*>> mapped;
    double now = start;
    for (; left && now - start < budget; --left) {
        IDirect3DBaseTexture9* gpu = nullptr;
        Staging* staging = nullptr;
        if (!TakePending(gpu, staging)) break;
        const Flush outcome = FlushPending(gpu, staging, false);
        const double after = NowMs();
        if (outcome == Flush::Uploaded) {
            AddStat(textureStats.warmUploads, textureStats.warmUs, after - now);
        } else if (outcome == Flush::Dropped) {
            textureStats.dropped.fetch_add(1, std::memory_order_relaxed);
            textureStats.changed.store(true, std::memory_order_relaxed);
        } else {
            mapped.emplace_back(gpu, staging);
        }
        now = after;
    }
    for (const auto& entry : mapped) Requeue(entry.second, entry.first);
}

// What the texture path cost since the last line, at most every two seconds.
// A frame with nothing to report pays one load. Temporary: it is how a load
// on a real Windows driver gets compared with the ordinary backend.
void LogTextureStats()
{
    if (!textureStats.changed.load(std::memory_order_relaxed)) return;
    static ULONGLONG lastLog = 0;
    const ULONGLONG tick = GetTickCount64();
    if (tick - lastLog < 2000) return;
    lastLog = tick;
    textureStats.changed.store(false, std::memory_order_relaxed);
    const auto count = [](std::atomic<unsigned>& value) {
        return value.exchange(0, std::memory_order_relaxed);
    };
    const auto ms = [](std::atomic<int64_t>& value) {
        return static_cast<double>(value.exchange(0, std::memory_order_relaxed)) / 1000.0;
    };
    const unsigned created = count(textureStats.created);
    const unsigned bound = count(textureStats.boundUploads);
    const unsigned warm = count(textureStats.warmUploads);
    const unsigned dropped = count(textureStats.dropped);
    const double fill = ms(textureStats.fillUs), gpuCreate = ms(textureStats.gpuCreateUs);
    const double boundMs = ms(textureStats.boundUs), worst = ms(textureStats.boundWorstUs);
    const double warmMs = ms(textureStats.warmUs);
    const unsigned staged = count(bufferStats.staged), direct = count(bufferStats.direct);
    const unsigned sent = count(bufferStats.sent), unused = count(bufferStats.dropped);
    const double stagedMs = ms(bufferStats.stagedUs), directMs = ms(bufferStats.directUs);
    const double sentMs = ms(bufferStats.sentUs), sentWorst = ms(bufferStats.sentWorstUs);
    const unsigned shadowed = count(bufferStats.shadowed), uploads = count(bufferStats.uploads);
    const double uploadMs = ms(bufferStats.uploadUs);
    const unsigned plain = count(bufferStats.locksPlain), discard = count(bufferStats.locksDiscard);
    const unsigned noOverwrite = count(bufferStats.locksNoOverwrite);
    const unsigned readOnly = count(bufferStats.locksReadOnly);
    const unsigned otherFlags = count(bufferStats.lockOtherFlags);
    const double uploadKb = ms(bufferStats.uploadBytes) * 1000.0 / 1024.0;
    const double uploadWorst = ms(bufferStats.uploadWorstUs);
    const unsigned timed = count(bufferStats.timedLocks);
    const double timedLock = ms(bufferStats.timedLockUs), timedUnlock = ms(bufferStats.timedUnlockUs);
    const double timedWorst = ms(bufferStats.timedWorstUs);
    const unsigned retired = count(bufferStats.retired);
    // The first report of a session, and after it only one in which something
    // took long: a load's three lines were a tenth of every log, alike from
    // one game to the next. The counts of a report not written are let go.
    static bool reported = false;
    const bool slow = worst >= 4.0 || sentWorst >= 4.0 || uploadWorst >= 2.0 || timedWorst >= 2.0;
    if (reported && !slow && !retired) return;
    reported = true;
    HookLog("D3D9Ex: textures created=%u (fill %.1f ms, GPU create %.1f ms) "
            "uploaded at first draw=%u (%.1f ms, longest %.1f) ahead of use=%u (%.1f ms) "
            "released unused=%u waiting=%u\n",
            created, fill, gpuCreate, bound, boundMs, worst, warm, warmMs, dropped,
            pendingCount.load(std::memory_order_relaxed));
    if (retired)
        HookLog("D3D9Ex: %u buffers the game goes on rewriting gave up their memory copy and are "
                "locked on the GPU from here on\n", retired);
    if (plain || discard || noOverwrite || readOnly || timed)
        HookLog("D3D9Ex: the game's locks of copied buffers: plain=%u discard=%u no-overwrite=%u "
                "read-only=%u other flags=0x%X | copied up %.0f KB, longest copy up %.2f ms | "
                "locked on the GPU instead=%u (Lock %.1f ms, Unlock %.1f ms, longest pair %.2f ms)\n",
                plain, discard, noOverwrite, readOnly, otherFlags, uploadKb, uploadWorst,
                timed, timedLock, timedUnlock, timedWorst);
    if (staged || direct || sent || unused || uploads)
        HookLog("D3D9Ex: buffers filled in memory=%u (%.1f ms) created on the GPU directly=%u "
                "(%.1f ms, with a memory copy %u) sent to the GPU=%u (%.1f ms, longest %.1f) "
                "copied up at unlock=%u (%.1f ms) released unused=%u waiting=%u\n",
                staged, stagedMs, direct, directMs, shadowed, sent, sentMs, sentWorst, uploads,
                uploadMs, unused, pendingBufferCount.load(std::memory_order_relaxed));
}

// Waits for the desktop compositor's next pass, which follows the display's
// refresh. Not a Direct3D call, so the device's lock is free meanwhile. Where
// there is no compositor to wait for it returns at once and the Present that
// follows does the waiting, as it always did.
void WaitForRefresh()
{
    using Flush = HRESULT(WINAPI*)();
    static const Flush flush = [] {
        const HMODULE module = LoadLibraryW(L"dwmapi.dll");
        return module ? reinterpret_cast<Flush>(GetProcAddress(module, "DwmFlush")) : nullptr;
    }();
    if (flush) flush();
}

// Direct3D 9 running through Microsoft's D3D9On12 layer. The layer is known
// for trouble with this game on other programs and what the Ex device costs
// there is not understood, so on it the game stays on the ordinary backend.
// This was first taken to be what the slow Arc A750 ran on (2026-11-19: a
// character on the character select took about five seconds to appear on
// 0.6.3); that machine's 0.6.4 log showed Intel's own driver with the layer
// absent, so Intel adapters are turned away by vendor in D3D9Ex_Create and
// this check only covers the layer itself.
bool OnTranslationLayer()
{
    return GetModuleHandleA("d3d9on12.dll") != nullptr;
}

using TextureCreate = void(__fastcall*)(void*, void*, uint64_t, void*);
using TextureMap = void*(__fastcall*)(void*, void*, unsigned, int, void*);
using TextureUnmap = void(__fastcall*)(void*, unsigned);
TextureCreate originalTextureCreate = nullptr;
TextureMap originalTextureMap = nullptr;
TextureUnmap originalTextureUnmap = nullptr;

void __fastcall CreateTexture(void* object, void* shared, uint64_t flags, void* data)
{
    const int usage = Field<int>(object, 0x18);
    if (!exDevice || usage == 1 || usage == 2 || usage == 3 || usage == 5 ||
        (shared && reinterpret_cast<bool(__fastcall*)(void*, void*)>(_addr(0x140781FD0))(shared, object))) {
        originalTextureCreate(object, shared, flags, data);
        return;
    }
    // Keep the engine's format, compressed-block, mip, cube-face and volume
    // upload logic intact, but have it populate a CPU texture instead of MANAGED.
    auto*& slot = Field<IDirect3DBaseTexture9*>(object, 0x48);
    IDirect3DBaseTexture9* const before = slot;
    const double createStart = NowMs();
    Field<int>(object, 0x18) = 3; // Native USAGE_STAGING -> D3DPOOL_SYSTEMMEM.
    originalTextureCreate(object, nullptr, flags, data);
    Field<int>(object, 0x18) = usage;
    const double filled = NowMs();
    lastCreateMs.store(filled, std::memory_order_relaxed);
    // The native function creates nothing for texture kinds 0 and 8 (it
    // leaves or clears the slot): there is then nothing to adapt.
    if (!slot || slot == before) return;
    IDirect3DBaseTexture9* gpu = nullptr;
    const UINT levels = slot->GetLevelCount();
    switch (slot->GetType()) {
    case D3DRTYPE_TEXTURE: {
        D3DSURFACE_DESC desc = {};
        Check(static_cast<IDirect3DTexture9*>(slot)->GetLevelDesc(0, &desc), "texture description");
        IDirect3DTexture9* texture = nullptr;
        Check(exDevice->CreateTexture(desc.Width, desc.Height, levels, 0, desc.Format,
            D3DPOOL_DEFAULT, &texture, nullptr), "create GPU texture");
        gpu = texture;
        break;
    }
    case D3DRTYPE_CUBETEXTURE: {
        D3DSURFACE_DESC desc = {};
        Check(static_cast<IDirect3DCubeTexture9*>(slot)->GetLevelDesc(0, &desc), "cube description");
        IDirect3DCubeTexture9* texture = nullptr;
        Check(exDevice->CreateCubeTexture(desc.Width, levels, 0, desc.Format,
            D3DPOOL_DEFAULT, &texture, nullptr), "create GPU cube texture");
        gpu = texture;
        break;
    }
    case D3DRTYPE_VOLUMETEXTURE: {
        D3DVOLUME_DESC desc = {};
        Check(static_cast<IDirect3DVolumeTexture9*>(slot)->GetLevelDesc(0, &desc), "volume description");
        IDirect3DVolumeTexture9* texture = nullptr;
        Check(exDevice->CreateVolumeTexture(desc.Width, desc.Height, desc.Depth, levels, 0,
            desc.Format, D3DPOOL_DEFAULT, &texture, nullptr), "create GPU volume texture");
        gpu = texture;
        break;
    }
    default: D3D9Reset_AbortStartup("Unsupported native managed texture type");
    }
    auto* staging = new Staging(slot); // Takes the native CPU texture reference.
    Check(gpu->SetPrivateData(stagingKey, staging, sizeof(IUnknown*), D3DSPD_IUNKNOWN),
        "attach managed texture storage");
    staging->gpu = gpu;
    AcquireSRWLockExclusive(&stagingLock);
    stagingByTexture[gpu] = staging;
    ReleaseSRWLockExclusive(&stagingLock);
    slot = gpu;
    // Nothing is uploaded here: see pendingTextures.
    if (deferTextures) Defer(staging, gpu);
    else Upload(staging, gpu);
    staging->Release();
    AddStat(textureStats.created, textureStats.fillUs, filled - createStart);
    textureStats.gpuCreateUs.fetch_add(static_cast<int64_t>((NowMs() - filled) * 1000.0),
                                       std::memory_order_relaxed);
}

void* __fastcall MapTexture(void* object, void* result, unsigned subresource, int type, void* rect)
{
    auto* gpu = Field<IDirect3DBaseTexture9*>(object, 0x48);
    // Without an Ex device (a fallback) nothing is ever staged.
    Staging* staging = exDevice ? GetStaging(gpu) : nullptr;
    if (!staging) return originalTextureMap(object, result, subresource, type, rect);
    {
        AcquireSRWLockExclusive(&staging->mutex);
        D3DLOCKED_RECT mapped = {};
        D3DLOCKED_BOX box = {};
        HRESULT hr = D3DERR_INVALIDCALL;
        switch (staging->type) {
        case D3DRTYPE_TEXTURE:
            hr = static_cast<IDirect3DTexture9*>(staging->texture)->LockRect(
                subresource, &mapped, static_cast<RECT*>(rect), 0);
            break;
        case D3DRTYPE_CUBETEXTURE: {
            const UINT levels = staging->levels;
            hr = static_cast<IDirect3DCubeTexture9*>(staging->texture)->LockRect(
                static_cast<D3DCUBEMAP_FACES>(subresource / levels), subresource % levels,
                &mapped, static_cast<RECT*>(rect), 0);
            break;
        }
        case D3DRTYPE_VOLUMETEXTURE:
            // Native volume map ignores prect as well.
            hr = static_cast<IDirect3DVolumeTexture9*>(staging->texture)->LockBox(
                subresource, &box, nullptr, 0);
            mapped.pBits = box.pBits; mapped.Pitch = box.RowPitch;
            break;
        default: break;
        }
        Check(hr, "map managed texture");
        Field<void*>(result, 0) = mapped.pBits;
        Field<int>(result, 8) = mapped.Pitch;
        Field<int>(result, 12) = box.pBits ? box.SlicePitch : mapped.Pitch;
        ++staging->locks;
        ReleaseSRWLockExclusive(&staging->mutex);
    }
    staging->Release();
    return result;
}

void __fastcall UnmapTexture(void* object, unsigned subresource)
{
    auto* gpu = Field<IDirect3DBaseTexture9*>(object, 0x48);
    Staging* staging = exDevice ? GetStaging(gpu) : nullptr;
    if (!staging) { originalTextureUnmap(object, subresource); return; }
    {
        AcquireSRWLockExclusive(&staging->mutex);
        if (!staging->locks) D3D9Reset_AbortStartup("Unbalanced managed texture unmap");
        HRESULT hr = D3DERR_INVALIDCALL;
        switch (staging->type) {
        case D3DRTYPE_TEXTURE:
            hr = static_cast<IDirect3DTexture9*>(staging->texture)->UnlockRect(subresource); break;
        case D3DRTYPE_CUBETEXTURE: {
            const UINT levels = staging->levels;
            hr = static_cast<IDirect3DCubeTexture9*>(staging->texture)->UnlockRect(
                static_cast<D3DCUBEMAP_FACES>(subresource / levels), subresource % levels); break;
        }
        case D3DRTYPE_VOLUMETEXTURE:
            hr = static_cast<IDirect3DVolumeTexture9*>(staging->texture)->UnlockBox(subresource); break;
        default: break;
        }
        Check(hr, "unmap managed texture");
        --staging->locks;
        // A texture still waiting for its first upload goes up whole then.
        if (!staging->pending) UploadSubresource(staging, gpu, subresource);
        ReleaseSRWLockExclusive(&staging->mutex);
    }
    staging->Release();
}

using VertexCreate = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*);
using IndexCreate = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*);
using Present = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using TextureBind = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
VertexCreate originalVertexCreate = nullptr;
IndexCreate originalIndexCreate = nullptr;
Present originalPresent = nullptr;
TextureBind originalSetTexture = nullptr;

// A texture about to be drawn with: if its first upload is still owed, it
// happens now. With nothing waiting this is one load and a compare.
HRESULT WINAPI SetTexture(IDirect3DDevice9* device, DWORD stage, IDirect3DBaseTexture9* texture)
{
    if (texture && device == exDevice && pendingCount.load(std::memory_order_relaxed)) {
        IDirect3DBaseTexture9* gpu = texture;
        Staging* staging = nullptr;
        if (TakePending(gpu, staging)) {
            const double start = NowMs();
            const Flush outcome = FlushPending(gpu, staging, true);
            if (outcome == Flush::Mapped) Requeue(staging, gpu);
            const double took = NowMs() - start;
            if (outcome == Flush::Uploaded) {
                AddStat(textureStats.boundUploads, textureStats.boundUs, took);
                // Binds come from one thread; a lost update here would only
                // understate the longest one.
                const int64_t us = static_cast<int64_t>(took * 1000.0);
                if (us > textureStats.boundWorstUs.load(std::memory_order_relaxed))
                    textureStats.boundWorstUs.store(us, std::memory_order_relaxed);
            }
        }
    }
    return originalSetTexture(device, stage, texture);
}

// A memory copy of every static buffer the game creates empty in the managed
// pool and fills later through Lock (2026-12-10). The Ex device has no managed
// pool, so these are default-pool buffers, and a lock of one hands out the
// GPU's own memory: uncached, write-combined, and on a card with resizable
// BAR the video memory itself. rModel__convert fills a model's buffers through
// the lock wrappers (0x14079FA40 / 0x14079FEE0) and works on the vertices in
// place, and reading that memory back is many times slower than reading
// ordinary memory. On an AMD RX 6900 XT a character archive decoded in
// 160-310 ms on this backend against 17 ms on plain Direct3D 9: the game's
// decoder threads were in its own code (no Direct3D call) when sampled, the
// lock and unlock calls themselves cost little, and the loader slept waiting
// for them. The managed pool kept a memory copy and locked that; so does
// this. A lock returns the copy; the last unlock copies the range written
// since into the GPU buffer, in one sequential write. The copy lives in the
// buffer's private data, so it goes when the buffer does; the map only finds
// it. [Graphics] D3D9ExShadowBuffers=0 turns this off.
bool shadowBuffers = true;
// D3D9ExShadowBuffers=2: no copies; the buffers that would have one are locked
// on the GPU as before and those locks are timed, for comparing the two.
bool shadowTimeOnly = false;
const GUID shadowKey = {0x8cad6d73, 0xb8b5, 0x482c, {0xb2,0x14,0x71,0x73,0x65,0x78,0x30,0x33}};

struct Shadow;
SRWLOCK shadowMapLock = SRWLOCK_INIT;
std::unordered_map<void*, Shadow*> shadowMap;
std::atomic<unsigned> shadowCount {0};

struct Shadow final : IUnknown {
    std::atomic<ULONG> references {1};
    void* buffer = nullptr;
    uint8_t* data = nullptr;
    UINT size = 0;
    bool index = false;      // an index buffer: its Lock and Unlock may be other functions
    SRWLOCK lock = SRWLOCK_INIT;
    int depth = 0;           // locks not yet unlocked
    double timedLockMs = 0;  // shadowTimeOnly: what the open Lock took
    unsigned copies = 0;     // copies up made
    double firstCopyMs = 0;  // when the first was
    bool dirty = false;      // written since the last upload
    UINT from = 0, to = 0;   // the range written

    // With lock held: start..end is still to be copied to the GPU buffer.
    void Mark(UINT start, UINT end)
    {
        if (!dirty) {
            from = start;
            to = end;
            dirty = true;
        } else {
            if (start < from) from = start;
            if (end > to) to = end;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        if (IsEqualGUID(id, IID_IUnknown)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --references;
        if (left) return left;
        // The buffer is going (its private data is released with it).
        AcquireSRWLockExclusive(&shadowMapLock);
        const auto found = shadowMap.find(buffer);
        if (found != shadowMap.end() && found->second == this) shadowMap.erase(found);
        shadowCount.store(static_cast<unsigned>(shadowMap.size()), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&shadowMapLock);
        delete[] data;
        delete this;
        return 0;
    }
};

// A buffer is in use by its caller for the whole of a lock or unlock, so its
// copy (owned by the buffer) cannot go away during one.
Shadow* FindShadow(void* buffer)
{
    if (!shadowCount.load(std::memory_order_relaxed)) return nullptr;
    AcquireSRWLockShared(&shadowMapLock);
    const auto found = shadowMap.find(buffer);
    Shadow* shadow = found != shadowMap.end() ? found->second : nullptr;
    ReleaseSRWLockShared(&shadowMapLock);
    return shadow;
}

template<typename Buffer>
void AttachShadow(Buffer* buffer, UINT size, bool index)
{
    if (!shadowBuffers || !buffer || !size) return;
    auto* shadow = new (std::nothrow) Shadow;
    if (!shadow) return;
    if (!shadowTimeOnly) {
        shadow->data = new (std::nothrow) uint8_t[size]();
        if (!shadow->data) { delete shadow; return; }
    }
    shadow->buffer = buffer;
    shadow->size = size;
    shadow->index = index;
    AcquireSRWLockExclusive(&shadowMapLock);
    shadowMap[buffer] = shadow;
    shadowCount.store(static_cast<unsigned>(shadowMap.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&shadowMapLock);
    IUnknown* owner = shadow;
    if (FAILED(buffer->SetPrivateData(shadowKey, owner, sizeof(IUnknown*), D3DSPD_IUNKNOWN))) {
        HookLog("D3D9Ex: attach buffer copy failed\n");
        AcquireSRWLockExclusive(&shadowMapLock);
        shadowMap.erase(buffer);
        shadowCount.store(static_cast<unsigned>(shadowMap.size()), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&shadowMapLock);
        shadow->buffer = nullptr;
    }
    shadow->Release(); // the private data holds it now, or nothing does
    bufferStats.shadowed.fetch_add(1, std::memory_order_relaxed);
}

// The copy is for a buffer filled once and worked on in place (a model's, see
// above). The game also has buffers it locks whole and rewrites in part every
// frame, plain locks of 1.25 MB four times a frame in a match (2026-12-10):
// the copy up sent all of it each time, 300 MB a second and 0.6-0.8 ms of
// every frame, where before the copies the game wrote into the buffer and
// nothing was copied. A buffer still being copied up this long after its
// first copy is one of those: it gives its copy up and is locked on the GPU
// from then on, as it was. A model's buffers are done within the second its
// archive takes to decode. Called after a copy up, with no lock open and
// nothing left to copy, so the GPU buffer holds everything the copy does.
constexpr unsigned kRetireCopies = 16;
constexpr double kRetireAfterMs = 5000.0;

void RetireIfRewritten(Shadow* shadow, double now)
{
    uint8_t* data = nullptr;
    AcquireSRWLockExclusive(&shadow->lock);
    if (!shadow->copies++) shadow->firstCopyMs = now;
    if (shadow->copies >= kRetireCopies && now - shadow->firstCopyMs >= kRetireAfterMs &&
        !shadow->depth && !shadow->dirty) {
        data = shadow->data;
        shadow->data = nullptr; // a lock that still finds it goes to the GPU
    }
    ReleaseSRWLockExclusive(&shadow->lock);
    if (!data) return;
    AcquireSRWLockExclusive(&shadowMapLock);
    const auto found = shadowMap.find(shadow->buffer);
    if (found != shadowMap.end() && found->second == shadow) shadowMap.erase(found);
    shadowCount.store(static_cast<unsigned>(shadowMap.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&shadowMapLock);
    delete[] data;
    bufferStats.retired.fetch_add(1, std::memory_order_relaxed);
}

// Lock and Unlock of every vertex (Tag 0) or index (Tag 1) buffer; only the
// ones with a copy are changed.
template<int Tag>
struct ShadowLock {
    using LockFn = HRESULT(WINAPI*)(void*, UINT, UINT, void**, DWORD);
    using UnlockFn = HRESULT(WINAPI*)(void*);
    static inline LockFn originalLock = nullptr;
    static inline UnlockFn originalUnlock = nullptr;

    static HRESULT WINAPI Lock(void* buffer, UINT offset, UINT size, void** data, DWORD flags)
    {
        Shadow* shadow = FindShadow(buffer);
        if (!shadow) return originalLock(buffer, offset, size, data, flags);
        if (flags & D3DLOCK_READONLY) bufferStats.locksReadOnly.fetch_add(1, std::memory_order_relaxed);
        else if (flags & D3DLOCK_DISCARD) bufferStats.locksDiscard.fetch_add(1, std::memory_order_relaxed);
        else if (flags & D3DLOCK_NOOVERWRITE) bufferStats.locksNoOverwrite.fetch_add(1, std::memory_order_relaxed);
        else bufferStats.locksPlain.fetch_add(1, std::memory_order_relaxed);
        const DWORD others = flags & ~static_cast<DWORD>(D3DLOCK_READONLY | D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE);
        if (others) bufferStats.lockOtherFlags.fetch_or(others, std::memory_order_relaxed);
        if (!shadow->data) {
            const double start = NowMs();
            const HRESULT result = originalLock(buffer, offset, size, data, flags);
            shadow->timedLockMs = NowMs() - start;
            return result;
        }
        if (!data || offset > shadow->size) return D3DERR_INVALIDCALL;
        UINT end = size ? offset + size : shadow->size;
        if (end > shadow->size || end < offset) end = shadow->size;
        AcquireSRWLockExclusive(&shadow->lock);
        if (!(flags & D3DLOCK_READONLY) && end > offset) shadow->Mark(offset, end);
        ++shadow->depth;
        ReleaseSRWLockExclusive(&shadow->lock);
        *data = shadow->data + offset;
        return D3D_OK;
    }

    static HRESULT WINAPI Unlock(void* buffer)
    {
        Shadow* shadow = FindShadow(buffer);
        if (!shadow) return originalUnlock(buffer);
        if (!shadow->data) {
            const double start = NowMs();
            const HRESULT result = originalUnlock(buffer);
            const double unlockMs = NowMs() - start;
            const int64_t pairUs = static_cast<int64_t>((shadow->timedLockMs + unlockMs) * 1000.0);
            bufferStats.timedLockUs.fetch_add(static_cast<int64_t>(shadow->timedLockMs * 1000.0),
                                              std::memory_order_relaxed);
            bufferStats.timedUnlockUs.fetch_add(static_cast<int64_t>(unlockMs * 1000.0),
                                                std::memory_order_relaxed);
            if (pairUs > bufferStats.timedWorstUs.load(std::memory_order_relaxed))
                bufferStats.timedWorstUs.store(pairUs, std::memory_order_relaxed);
            bufferStats.timedLocks.fetch_add(1, std::memory_order_relaxed);
            textureStats.changed.store(true, std::memory_order_relaxed);
            return result;
        }
        AcquireSRWLockExclusive(&shadow->lock);
        if (!shadow->depth) {
            ReleaseSRWLockExclusive(&shadow->lock);
            return D3DERR_INVALIDCALL;
        }
        const bool upload = --shadow->depth == 0 && shadow->dirty;
        const UINT from = shadow->from, to = shadow->to;
        if (upload) shadow->dirty = false;
        ReleaseSRWLockExclusive(&shadow->lock);
        if (!upload) return D3D_OK;
        // The buffer's own kind of Lock and Unlock, which need not be the pair
        // this was entered through: an implementation may share one of the two
        // between vertex and index buffers and not the other.
        const LockFn lock = shadow->index ? ShadowLock<1>::originalLock : ShadowLock<0>::originalLock;
        const UnlockFn unlock = shadow->index ? ShadowLock<1>::originalUnlock : ShadowLock<0>::originalUnlock;
        const double start = NowMs();
        void* gpu = nullptr;
        HRESULT result = lock(buffer, from, to - from, &gpu, 0);
        if (FAILED(result)) {
            // Not copied: the range stays written, and the next unlock sends it.
            AcquireSRWLockExclusive(&shadow->lock);
            shadow->Mark(from, to);
            ReleaseSRWLockExclusive(&shadow->lock);
            return result;
        }
        memcpy(gpu, shadow->data + from, to - from);
        result = unlock(buffer);
        const double took = NowMs() - start;
        AddStat(bufferStats.uploads, bufferStats.uploadUs, took);
        // Counted in ms-thousandths like the times, so the same reader serves.
        bufferStats.uploadBytes.fetch_add(to - from, std::memory_order_relaxed);
        const int64_t tookUs = static_cast<int64_t>(took * 1000.0);
        if (tookUs > bufferStats.uploadWorstUs.load(std::memory_order_relaxed))
            bufferStats.uploadWorstUs.store(tookUs, std::memory_order_relaxed);
        if (SUCCEEDED(result)) RetireIfRewritten(shadow, start + took);
        return result;
    }
};

// Where a managed buffer goes on the Ex device: system memory when the game
// is about to fill it (see pendingBuffers), otherwise the default pool. The
// copy is read back later, so it is not write-only.
D3DPOOL BufferPool(DWORD& usage)
{
    if (!stagingBufferCreate) return D3DPOOL_DEFAULT;
    stagingBufferCreate = false;
    usage &= ~static_cast<DWORD>(D3DUSAGE_WRITEONLY);
    return D3DPOOL_SYSTEMMEM;
}

HRESULT WINAPI CreateVertex(IDirect3DDevice9* device, UINT size, DWORD usage, DWORD fvf,
    D3DPOOL pool, IDirect3DVertexBuffer9** output, HANDLE* shared)
{
    if (device != exDevice || pool != D3DPOOL_MANAGED)
        return originalVertexCreate(device, size, usage, fvf, pool, output, shared);
    pool = BufferPool(usage);
    if (pool != D3DPOOL_DEFAULT)
        return originalVertexCreate(device, size, usage, fvf, pool, output, shared);
    const double start = NowMs();
    const HRESULT result = originalVertexCreate(device, size, usage, fvf, pool, output, shared);
    if (SUCCEEDED(result) && output) AttachShadow(*output, size, false);
    AddStat(bufferStats.direct, bufferStats.directUs, NowMs() - start);
    return result;
}
HRESULT WINAPI CreateIndex(IDirect3DDevice9* device, UINT size, DWORD usage, D3DFORMAT format,
    D3DPOOL pool, IDirect3DIndexBuffer9** output, HANDLE* shared)
{
    if (device != exDevice || pool != D3DPOOL_MANAGED)
        return originalIndexCreate(device, size, usage, format, pool, output, shared);
    pool = BufferPool(usage);
    if (pool != D3DPOOL_DEFAULT)
        return originalIndexCreate(device, size, usage, format, pool, output, shared);
    const double start = NowMs();
    const HRESULT result = originalIndexCreate(device, size, usage, format, pool, output, shared);
    if (SUCCEEDED(result) && output) AttachShadow(*output, size, true);
    AddStat(bufferStats.direct, bufferStats.directUs, NowMs() - start);
    return result;
}

using BufferCreate = void(__fastcall*)(void*, unsigned, void*);
using BufferDestroy = void*(__fastcall*)(void*, uint64_t);
BufferCreate originalVertexBufferCreate = nullptr;
BufferCreate originalIndexBufferCreate = nullptr;
BufferDestroy originalVertexBufferDestroy = nullptr;
BufferDestroy originalIndexBufferDestroy = nullptr;

// The game's own buffer creation (nDraw::VertexBuffer/IndexBuffer::create):
// it creates the Direct3D buffer and, given data, fills it at once. Only that
// case is deferred: a buffer created empty is filled later through a lock
// this cannot see, and stays a default-pool buffer as before.
void CreateBuffer(BufferCreate original, bool index, void* object, unsigned size, void* data)
{
    const int usage = Field<int>(object, 0x18); // 1 dynamic, 3 staging: not managed
    if (!exDevice || !stageBuffers || !data || usage == 1 || usage == 3) {
        original(object, size, data);
        return;
    }
    const double start = NowMs();
    stagingBufferCreate = true;
    original(object, size, data);
    const bool made = !stagingBufferCreate;
    stagingBufferCreate = false;
    const double now = NowMs();
    lastCreateMs.store(now, std::memory_order_relaxed);
    auto* cpu = Field<IUnknown*>(object, kBufferSlot);
    if (!made || !cpu) return;
    cpu->AddRef();
    IUnknown* replaced = nullptr;
    AcquireSRWLockExclusive(&bufferLock);
    PendingBuffer& entry = pendingBuffers[object];
    replaced = entry.cpu;
    entry.cpu = cpu;
    entry.size = size;
    entry.index = index;
    pendingBufferCount.store(static_cast<unsigned>(pendingBuffers.size()));
    ReleaseSRWLockExclusive(&bufferLock);
    if (replaced) replaced->Release();
    buffersStagedEver.fetch_add(1, std::memory_order_relaxed);
    AddStat(bufferStats.staged, bufferStats.stagedUs, now - start);
}
void __fastcall CreateVertexBuffer(void* object, unsigned size, void* data)
{
    CreateBuffer(originalVertexBufferCreate, false, object, size, data);
}
void __fastcall CreateIndexBuffer(void* object, unsigned size, void* data)
{
    CreateBuffer(originalIndexBufferCreate, true, object, size, data);
}

// A buffer object about to be destroyed is taken off the list first. The list
// is locked for the whole of a send, so the object cannot go away under one.
void ForgetBuffer(void* object)
{
    if (!pendingBufferCount.load()) return;
    IUnknown* cpu = nullptr;
    AcquireSRWLockExclusive(&bufferLock);
    const auto found = pendingBuffers.find(object);
    if (found != pendingBuffers.end()) {
        cpu = found->second.cpu;
        pendingBuffers.erase(found);
        pendingBufferCount.store(static_cast<unsigned>(pendingBuffers.size()));
    }
    ReleaseSRWLockExclusive(&bufferLock);
    if (!cpu) return;
    cpu->Release();
    bufferStats.dropped.fetch_add(1, std::memory_order_relaxed);
    textureStats.changed.store(true, std::memory_order_relaxed);
}
void* __fastcall DestroyVertexBuffer(void* object, uint64_t flags)
{
    ForgetBuffer(object);
    return originalVertexBufferDestroy(object, flags);
}
void* __fastcall DestroyIndexBuffer(void* object, uint64_t flags)
{
    ForgetBuffer(object);
    return originalIndexBufferDestroy(object, flags);
}

// Copies the game's buffer into the new GPU one, which from here on keeps the
// copy alive: anything still holding the copy's address goes on drawing the
// same data, and the managed pool kept such a copy too.
template<typename Buffer>
void FillBuffer(Buffer* cpu, Buffer* gpu, UINT size)
{
    void* from = nullptr;
    void* to = nullptr;
    Check(cpu->Lock(0, 0, &from, D3DLOCK_READONLY), "read buffer copy");
    Check(gpu->Lock(0, 0, &to, 0), "fill GPU buffer");
    memcpy(to, from, size);
    Check(gpu->Unlock(), "fill GPU buffer");
    Check(cpu->Unlock(), "read buffer copy");
    Check(gpu->SetPrivateData(bufferCopyKey, cpu, sizeof(IUnknown*), D3DSPD_IUNKNOWN),
        "keep buffer copy");
}

// Makes the GPU buffer for a listed one and gives it to the game's object,
// with bufferLock held. False when the object no longer has the copy (the
// game let go of it). Lets go of the list's reference either way.
bool SendBuffer(void* object, const PendingBuffer& entry)
{
    void*& slot = Field<void*>(object, kBufferSlot);
    const bool current = slot == static_cast<void*>(entry.cpu);
    if (current) {
        // The game's own choices for a static buffer: write-only, 16-bit indices.
        if (entry.index) {
            IDirect3DIndexBuffer9* gpu = nullptr;
            Check(originalIndexCreate(exDevice, entry.size, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16,
                D3DPOOL_DEFAULT, &gpu, nullptr), "create GPU index buffer");
            FillBuffer(static_cast<IDirect3DIndexBuffer9*>(entry.cpu), gpu, entry.size);
            slot = gpu;
        } else {
            IDirect3DVertexBuffer9* gpu = nullptr;
            Check(originalVertexCreate(exDevice, entry.size, D3DUSAGE_WRITEONLY, 0,
                D3DPOOL_DEFAULT, &gpu, nullptr), "create GPU vertex buffer");
            FillBuffer(static_cast<IDirect3DVertexBuffer9*>(entry.cpu), gpu, entry.size);
            slot = gpu;
        }
        entry.cpu->Release(); // the object's reference; it owns the GPU buffer now
    }
    entry.cpu->Release();
    return current;
}

// Once a frame, before it is presented, with a budget of its own: waiting
// buffers get their GPU buffer on this thread, the one that draws.
void WarmBuffers()
{
    unsigned left = pendingBufferCount.load(std::memory_order_relaxed);
    if (!left) return;
    const double start = NowMs();
    const double budget = WarmBudget(start);
    double now = start;
    for (; left && now - start < budget; --left) {
        AcquireSRWLockExclusive(&bufferLock);
        const auto found = pendingBuffers.begin();
        const bool any = found != pendingBuffers.end();
        bool sent = false;
        if (any) {
            sent = SendBuffer(found->first, found->second);
            pendingBuffers.erase(found);
            pendingBufferCount.store(static_cast<unsigned>(pendingBuffers.size()));
        }
        ReleaseSRWLockExclusive(&bufferLock);
        if (!any) break;
        const double after = NowMs();
        if (sent) {
            AddStat(bufferStats.sent, bufferStats.sentUs, after - now);
            const int64_t us = static_cast<int64_t>((after - now) * 1000.0);
            if (us > bufferStats.sentWorstUs.load(std::memory_order_relaxed))
                bufferStats.sentWorstUs.store(us, std::memory_order_relaxed);
        } else {
            bufferStats.dropped.fetch_add(1, std::memory_order_relaxed);
            textureStats.changed.store(true, std::memory_order_relaxed);
        }
        now = after;
    }
}

// The window procedure answers WM_PAINT with sRender::redraw (0x14053D0F0),
// which presents from the window thread while the game thread draws and
// presents its own frames; the game only looks at that result for a lost
// device. On a flip-model device the extra present is not harmless:
//  - the game thread's own Present was refused with D3DERR_INVALIDCALL as the
//    window was minimized in the lobby, which closed the game (0.6.11 log,
//    2026-11-30);
//  - Steam's overlay, entered from both threads at once, crashed inside
//    gameoverlayrenderer64.dll (0.6.11 crash capture, 2026-11-28).
// The game thread presents sixty times a second, so the window is repainted
// without it: on this thread, inside redraw, nothing is presented.
using RedrawFn = void(__fastcall*)(void*);
RedrawFn originalRedraw = nullptr;
thread_local bool inWindowRedraw = false;

// Marking the thread (inWindowRedraw, PresentFrame below) only keeps the
// repaint from presenting when this mod's Present hook is the first one
// reached. An overlay that hooked Present later is reached before it, and
// does its own Direct3D work on the window thread while the game thread is
// in the middle of a frame (2026-12-20: after a switch to the borderless
// window the window thread was inside DiscordHook64.dll from here, waiting
// for the device, the game thread was waiting inside the NVIDIA driver, and
// the driver's own thread never answered; three hangs in four runs on that
// machine). So with the Ex device the game's redraw is not called at all.
// What else it does, the game thread does every frame in
// sRender::endFrameAndPresent (0x14053A250): present the other swapchains
// and detach the draw nodes of retired textures.
void __fastcall WindowRedraw(void* render)
{
    if (exDevice) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            HookLog("D3D9Ex: the window's own repaint is left to the game thread's next frame\n");
        }
        return;
    }
    inWindowRedraw = true;
    originalRedraw(render);
    inWindowRedraw = false;
}

// ---------------------------------------------------------------------------
// The borderless window's picture at the monitor's size (2026-12-28).
// Windows shows a window's frames without its compositor only when they are
// the monitor's own size: in the uploaded logs 6 of 111 installs with a
// borderless picture of another size had that, against 146 of 272 at the
// monitor's. So the swapchain is made the monitor's size, and the game is
// given a surface of its own size for its back buffer, which is stretched
// onto the real one just before each Present (the compositor did it before,
// to the same shape).
//
// Everything outside this file goes on seeing the game's size. An overlay
// drawing in Present sees the game's surface if its hook runs before
// PresentFrame, and the real back buffer if it runs inside it.
// ---------------------------------------------------------------------------
bool scalePicture = true;              // [Graphics] D3D9ExScalePicture
IDirect3DSurface9* picture = nullptr;  // null while the two are the same size
UINT chainWidth = 0, chainHeight = 0;  // the real back buffer
thread_local bool presentingPicture = false;

using GetBackBufferFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, D3DBACKBUFFER_TYPE,
                                         IDirect3DSurface9**);
GetBackBufferFn originalGetBackBuffer = nullptr;
HRESULT WINAPI GetBackBuffer(IDirect3DDevice9* device, UINT chain, UINT index,
                             D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out)
{
    if (device != exDevice || !picture || presentingPicture || chain || index || !out)
        return originalGetBackBuffer(device, chain, index, type, out);
    picture->AddRef();
    *out = picture;
    return D3D_OK;
}

// The back buffer a request is to have: the monitor's size for a borderless
// window, the request's own otherwise.
void ChainSize(const D3DPRESENT_PARAMETERS& p, HWND window, UINT& width, UINT& height)
{
    width = p.BackBufferWidth;
    height = p.BackBufferHeight;
    if (!scalePicture || !p.Windowed || !width || !height || !D3D9LogicalFullscreenRequested() ||
        D3D9BorderlessOnly())
        return;
    // The monitor ApplyD3D9BorderlessWindow puts the window on.
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info)) return;
    width = info.rcMonitor.right - info.rcMonitor.left;
    height = info.rcMonitor.bottom - info.rcMonitor.top;
}

// After the device was made or reset with a back buffer of ChainSize: the
// game's own surface, when that is another size. False if it cannot be had.
bool MakePicture(IDirect3DDevice9* device, const D3DPRESENT_PARAMETERS& asked, UINT width, UINT height)
{
    if (width != asked.BackBufferWidth || height != asked.BackBufferHeight) {
        IDirect3DSurface9* surface = nullptr;
        const HRESULT made = device->CreateRenderTarget(asked.BackBufferWidth, asked.BackBufferHeight,
            asked.BackBufferFormat, D3DMULTISAMPLE_NONE, 0, FALSE, &surface, nullptr);
        if (FAILED(made)) {
            HookLog("D3D9Ex: no surface for the %ux%u picture (0x%08X); the back buffer keeps its "
                    "size in this run\n", asked.BackBufferWidth, asked.BackBufferHeight, (unsigned)made);
            scalePicture = false;
            return false;
        }
        device->ColorFill(surface, nullptr, D3DCOLOR_XRGB(0, 0, 0));
        picture = surface;
        HookLog("D3D9Ex: the %ux%u picture is stretched onto a %ux%u back buffer, the monitor's size\n",
                asked.BackBufferWidth, asked.BackBufferHeight, width, height);
    }
    chainWidth = width;
    chainHeight = height;
    return true;
}

void DropPicture()
{
    if (picture) picture->Release();
    picture = nullptr;
    chainWidth = chainHeight = 0;
}

// A ResetEx to a window. `parameters` has the game's size before and after.
HRESULT ResetToWindow(D3DPRESENT_PARAMETERS* parameters)
{
    const D3DPRESENT_PARAMETERS asked = *parameters;
    UINT width = 0, height = 0;
    ChainSize(asked, deviceWindow, width, height);
    parameters->BackBufferWidth = width;
    parameters->BackBufferHeight = height;
    HRESULT result = exDevice->ResetEx(parameters, nullptr);
    if (result == D3D_OK && !MakePicture(exDevice, asked, width, height)) {
        *parameters = asked;
        result = exDevice->ResetEx(parameters, nullptr);
        if (result == D3D_OK) MakePicture(exDevice, asked, asked.BackBufferWidth, asked.BackBufferHeight);
    }
    parameters->BackBufferWidth = asked.BackBufferWidth;
    parameters->BackBufferHeight = asked.BackBufferHeight;
    return result;
}

// Around a Present: the picture onto the real back buffer, which is the render
// target meanwhile for the overlays that draw there. The game's state is put
// back after, as its renderer remembers what it has set.
struct PicturePresent {
    IDirect3DSurface9 *back = nullptr, *target = nullptr, *depth = nullptr;
    D3DVIEWPORT9 viewport = {};
    RECT scissor = {};
    explicit PicturePresent(IDirect3DDevice9* device)
    {
        if (device != exDevice || !picture ||
            FAILED(originalGetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) || !back)
            return;
        device->StretchRect(picture, nullptr, back, nullptr, D3DTEXF_LINEAR);
        device->GetRenderTarget(0, &target);
        device->GetDepthStencilSurface(&depth);
        device->GetViewport(&viewport);
        device->GetScissorRect(&scissor);
        device->SetDepthStencilSurface(nullptr);
        device->SetRenderTarget(0, back);
        presentingPicture = true;
    }
    ~PicturePresent()
    {
        if (!back) return;
        presentingPicture = false;
        if (target) exDevice->SetRenderTarget(0, target);
        exDevice->SetDepthStencilSurface(depth);
        exDevice->SetViewport(&viewport);
        exDevice->SetScissorRect(&scissor);
        if (depth) depth->Release();
        if (target) target->Release();
        back->Release();
    }
};

HRESULT WINAPI PresentFrame(IDirect3DDevice9* device, const RECT* src, const RECT* dst,
    HWND window, const RGNDATA* dirty)
{
    HRESULT result;
    if (device == exDevice && inWindowRedraw) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            HookLog("D3D9Ex: the window's own repaint does not present (the game thread does)\n");
        }
        return D3D_OK;
    }
    if (device == exDevice && D3D9Reset_TransitionInProgress()) {
        // The renderer is being rebuilt and the window restyled under it.
        // DXVK presents on its own thread, so a present issued now is still
        // in flight while the window changes; at start-up that left
        // vkQueuePresentKHR blocked for good and the game frozen on its next
        // buffer lock (Proton, 2026-11-20). Nothing worth showing has been
        // drawn in a transition, so the frame is simply not presented.
        static bool reported = false;
        if (!reported) {
            reported = true;
            HookLog("D3D9Ex: not presenting during a graphics transition\n");
        }
        return D3D_OK;
    }
    if (device == exDevice && FullscreenSwitchDue()) {
        // Told to the game as a lost device, as a display mode change is
        // below: it rebuilds, and D3D9Ex_Check asks for the Reset.
        resetOwed.store(true);
        return D3DERR_DEVICELOST;
    }
    if (device == exDevice) {
        // Before the pacing hold, so the hold absorbs the time this takes.
        WarmBuffers();
        WarmTextures();
        LogTextureStats();
    }
    const PicturePresent shown(device); // before the hold, which allows for the work
    const int64_t pacing = FramePacing_BeforePresent(device);
    {
        // This hook owns Present on an Ex device, so the backend timing that
        // dllmain would otherwise bind to the same function is taken here.
        LagDiagnosticScope diagnostic(LagMetric::BackendPresent);
        SlowSection slow("Present");
        if (device == exDevice && !plainPresent && immediatePresent && !forceImmediateRefused) {
            result = exDevice->PresentEx(src, dst, window, dirty, kForceImmediate);
            if (result == D3DERR_INVALIDCALL) {
                // Not accepted here: present the ordinary way from now on.
                forceImmediateRefused = true;
                HookLog("D3D9Ex: FORCEIMMEDIATE refused; using ordinary Present\n");
                result = originalPresent(device, src, dst, window, dirty);
            }
        } else if (device == exDevice && !plainPresent && !immediatePresent && !doNotWaitRefused) {
            // VSync on only: with it off there is no refresh to wait for.
            result = exDevice->PresentEx(src, dst, window, dirty, kDoNotWait);
            if (result == kStillDrawing) {
                presentsStillDrawing.fetch_add(1, std::memory_order_relaxed);
                betweenPresentTries.store(true, std::memory_order_relaxed);
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    HookLog("D3D9Ex: waiting for the refresh outside Present\n");
                }
                WaitForRefresh();
                result = originalPresent(device, src, dst, window, dirty);
                betweenPresentTries.store(false, std::memory_order_relaxed);
            } else if (result == D3DERR_INVALIDCALL) {
                doNotWaitRefused = true;
                HookLog("D3D9Ex: DONOTWAIT refused; using ordinary Present\n");
                result = originalPresent(device, src, dst, window, dirty);
            }
        } else {
            result = originalPresent(device, src, dst, window, dirty);
        }
    }
    FramePacing_OnPresent(device, pacing);
    if (device != exDevice) return result;
    presentCalls.fetch_add(1, std::memory_order_relaxed);
    lastPresentResult.store(result, std::memory_order_relaxed);
    {
        // A game presenting far faster than any 60 fps pacing allows is not
        // being held by VSync or by its own frame wait: say so, at most every
        // five seconds, with what Present has been answering.
        static double windowStart = 0.0;
        static unsigned windowPresents = 0, windowOccluded = 0, windowFull = 0;
        ++windowPresents;
        if (result == S_PRESENT_OCCLUDED) ++windowOccluded;
        const unsigned full = presentsStillDrawing.load(std::memory_order_relaxed);
        const double tick = NowMs();
        if (windowStart == 0.0) { windowStart = tick; windowFull = full; }
        if (tick - windowStart >= 5000.0) {
            if (windowPresents > 5 * 100)
                HookLog("D3D9Ex: %u presents in %.0f ms (vsync=%d, occluded %u, queue found full %u)\n",
                        windowPresents, tick - windowStart,
                        immediatePresent ? 0 : 1, windowOccluded, full - windowFull);
            windowStart = tick;
            windowPresents = windowOccluded = 0;
            windowFull = full;
        }
    }
    if (result == S_PRESENT_OCCLUDED) return D3D_OK;
    // A display mode change is told to the game as a lost device, once, so it
    // rebuilds against the new mode. On some machines Present goes on saying
    // it after the rebuild, even after a ResetEx that succeeded (2026-12-16:
    // 39 sessions from 28 installs rebuilt every frame, up to 8348 times; two
    // more ended with Present failing mid-match). The device can still be drawn to in that state, so after the
    // one rebuild the game is told the frame was shown, until Present has not
    // said it for five seconds.
    {
        static double lastModeChange = 0.0; // 0: none being handled
        static unsigned modeChangePresents = 0;
        const double tick = NowMs();
        if (result == S_PRESENT_MODE_CHANGED) {
            const bool first = lastModeChange == 0.0;
            lastModeChange = tick;
            ++modeChangePresents;
            if (first) {
                HookLog("D3D9Ex: Present reports a display mode change (device state 0x%08X); asking the game for one rebuild\n",
                        (unsigned)exDevice->CheckDeviceState(deviceWindow));
                return D3DERR_DEVICELOST;
            }
            if (modeChangePresents == 2)
                HookLog("D3D9Ex: Present still reports the mode change after the rebuild (device state 0x%08X); drawing on without another\n",
                        (unsigned)exDevice->CheckDeviceState(deviceWindow));
            return D3D_OK;
        }
        if (lastModeChange != 0.0 && tick - lastModeChange >= 5000.0) {
            HookLog("D3D9Ex: display mode change over after %u presents reported it\n",
                    modeChangePresents);
            lastModeChange = 0.0;
            modeChangePresents = 0;
        }
    }
    // A hung device (Windows reset the display driver under the game), or one
    // Present calls lost or not reset: only a ResetEx brings it back, so the
    // game is told the device is lost and rebuilds, as for a mode change
    // (D3D9Ex_Check asks for the reset). Before this the game closed
    // (2026-12-17 and 2026-12-19: two sessions hung, both in the first frames
    // of a rematch; lost and not reset have not been seen). It still closes,
    // through Check below, when the reset did not cure it, when the game has
    // not rebuilt after 120 more presents, or when it happens again within
    // ten seconds of the device working.
    {
        static double lostSince = 0.0;    // 0: the device is working
        static double lastLossOver = 0.0; // 0: it always has
        static unsigned lostPresents = 0;
        const double tick = NowMs();
        if (result == D3DERR_DEVICEHUNG || result == D3DERR_DEVICELOST ||
            result == D3DERR_DEVICENOTRESET) {
            bool recover;
            if (lostSince == 0.0) {
                recover = lastLossOver == 0.0 || tick - lastLossOver >= 10000.0;
                if (recover)
                    HookLog("D3D9Ex: Present reports a %s device (0x%08X); asking the game for a rebuild\n",
                            result == D3DERR_DEVICEHUNG ? "hung" : "lost", (unsigned)result);
                else
                    HookLog("D3D9Ex: Present reports a %s device (0x%08X) again, %.0f ms after the last time ended\n",
                            result == D3DERR_DEVICEHUNG ? "hung" : "lost", (unsigned)result,
                            tick - lastLossOver);
                D3D9Ex_LogState();
                EnvironmentLog_Memory("device hung or lost");
                lostSince = tick;
                lostPresents = 0;
                resetOwed.store(true);
            } else {
                const bool wasReset = !resetOwed.load();
                recover = !wasReset && ++lostPresents <= 120;
                if (!recover)
                    HookLog("D3D9Ex: the device is still not working %.0f ms on (0x%08X, %s)\n",
                            tick - lostSince, (unsigned)result,
                            wasReset ? "after a reset that succeeded" : "the game has not rebuilt");
            }
            if (recover) return D3DERR_DEVICELOST;
        } else if (lostSince != 0.0) {
            HookLog("D3D9Ex: the device works again %.0f ms after Present first failed (0x%08X)\n",
                    tick - lostSince, (unsigned)result);
            lostSince = 0.0;
            lastLossOver = tick;
        }
    }
    // A Present that fails for want of memory, or is refused, loses that
    // picture and nothing else: the game and the match go on, and the next
    // one may well be taken (2026-11-26: one out-of-memory failure closed the
    // game as a lobby's textures were being made; 2026-11-30: one refused
    // Present closed it as the window was minimized). So the frame is skipped
    // and the game told it was shown, until every Present has failed for two
    // seconds with the window on screen; then it is handled as any other
    // failure is. A minimized window shows nothing either way, so the two
    // seconds do not run while it is. A removed device is never retried.
    static double failingSince = 0.0; // 0: the last Present did not fail this way
    if (result == E_OUTOFMEMORY || result == D3DERR_OUTOFVIDEOMEMORY ||
        result == D3DERR_INVALIDCALL) {
        const double tick = NowMs();
        const bool minimized = deviceWindow && IsIconic(deviceWindow);
        if (failingSince == 0.0) {
            failingSince = tick;
            HookLog("D3D9Ex: Present failed (0x%08X, window %s); skipping frames\n",
                    (unsigned)result, minimized ? "minimized" : "on screen");
            if (result != D3DERR_INVALIDCALL) EnvironmentLog_Memory("Present out of memory");
        }
        if (minimized) failingSince = tick;
        if (tick - failingSince < 2000.0) return D3D_OK;
    } else if (failingSince != 0.0) {
        HookLog("D3D9Ex: Present works again after %.0f ms (0x%08X)\n",
                NowMs() - failingSince, (unsigned)result);
        failingSince = 0.0;
    }
    Check(result, "D3D9Ex Present (restart required)");
    return result;
}

// A COM method gives its vtable and slot, so that it can be hooked there
// where Direct3D is native Arm code (see method_hook.h).
struct Hook { void* target; void* detour; void** original; void** vtable = nullptr; size_t slot = 0; };
bool Install(const Hook* hooks, size_t count)
{
    size_t created = 0;
    MH_STATUS status = MH_OK;
    for (size_t i = 0; i < count; ++i) {
        if (hooks[i].vtable) {
            status = MethodHook_Create(hooks[i].vtable, hooks[i].slot, hooks[i].detour,
                                       hooks[i].original, true);
            if (status != MH_OK) break;
            ++created;
            continue;
        }
        status = MH_CreateHook(hooks[i].target, hooks[i].detour, hooks[i].original);
        if (status != MH_OK) break;
        ++created;
        status = MH_QueueEnableHook(hooks[i].target);
        if (status != MH_OK) break;
    }
    if (status == MH_OK) status = MH_ApplyQueued();
    if (status == MH_OK) return true;
    for (size_t i = 0; i < created; ++i)
        MethodHook_Remove(hooks[i].target);
    HookLog("D3D9Ex: hook installation failed status=%d\n", (int)status);
    return false;
}

// See sprite_write_patch.h. Only over the bytes it was written against: a
// game build that differs there keeps its own code, reads and all.
void PatchSpriteWrites()
{
    unsigned done = 0;
    for (const SpriteWritePatch& patch : kSpriteWritePatches) {
        void* target = (void*)_addr(patch.address);
        if (memcmp(target, patch.original, patch.size) != 0) {
            HookLog("D3D9Ex: sprite fill at %p is not the code expected; left as it is\n", target);
            continue;
        }
        DWORD protection = 0;
        if (!VirtualProtect(target, patch.size, PAGE_EXECUTE_READWRITE, &protection)) {
            HookLog("D3D9Ex: sprite fill at %p could not be made writable (%lu)\n", target, GetLastError());
            continue;
        }
        memcpy(target, patch.replacement, patch.size);
        VirtualProtect(target, patch.size, protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), target, patch.size);
        ++done;
    }
    HookLog("D3D9Ex: UI sprite fills no longer read the vertex buffer (%u of %u patched)\n", done,
            static_cast<unsigned>(sizeof(kSpriteWritePatches) / sizeof(kSpriteWritePatches[0])));
}
} // namespace

bool D3D9Ex_Initialize()
{
    char path[MAX_PATH] = {};
    LaunchMenuUtils::GetSettingsPath(path, sizeof(path));
    // On unless the ini turns it off.
    const int setting = path[0] ? GetPrivateProfileIntA("Graphics", "ExperimentalD3D9Ex", 1, path) : 1;
    enabled = setting != 0;
    forced = setting == 2;
    if (!enabled) return true;
    const Hook hooks[] = {
        {(void*)_addr(0x140782060), (void*)CreateTexture, (void**)&originalTextureCreate},
        {(void*)_addr(0x1407832C0), (void*)MapTexture, (void**)&originalTextureMap},
        {(void*)_addr(0x140783A40), (void*)UnmapTexture, (void**)&originalTextureUnmap},
        {(void*)_addr(0x14079F900), (void*)CreateVertexBuffer, (void**)&originalVertexBufferCreate},
        {(void*)_addr(0x14079FDA0), (void*)CreateIndexBuffer, (void**)&originalIndexBufferCreate},
        {(void*)_addr(0x14079F890), (void*)DestroyVertexBuffer, (void**)&originalVertexBufferDestroy},
        {(void*)_addr(0x14079FD30), (void*)DestroyIndexBuffer, (void**)&originalIndexBufferDestroy},
        {(void*)_addr(0x14053D0F0), (void*)WindowRedraw, (void**)&originalRedraw},
    };
    stageBuffers = !path[0] || GetPrivateProfileIntA("Graphics", "D3D9ExStageBuffers", 1, path) != 0;
    HookLog("D3D9Ex: backend enabled; set [Graphics] ExperimentalD3D9Ex=0 to revert\n");
    if (!stageBuffers) HookLog("D3D9Ex: static buffers are created on the GPU directly\n");
    plainPresent = !path[0] || GetPrivateProfileIntA("Graphics", "D3D9ExPlainPresent", 1, path) != 0;
    fullscreenAllowed = kFullscreenOffered && path[0] &&
        GetPrivateProfileIntA("Graphics", "D3D9ExFullscreen", 0, path) != 0;
    scalePicture = !path[0] || GetPrivateProfileIntA("Graphics", "D3D9ExScalePicture", 1, path) != 0;
    deferTextures = !path[0] || GetPrivateProfileIntA("Graphics", "D3D9ExDeferTextures", 1, path) != 0;
    const int shadowSetting = path[0] ? GetPrivateProfileIntA("Graphics", "D3D9ExShadowBuffers", 1, path) : 1;
    shadowBuffers = shadowSetting != 0;
    shadowTimeOnly = shadowSetting == 2;
    if (!shadowBuffers) HookLog("D3D9Ex: buffers filled after creation are locked on the GPU directly\n");
    HookLog("D3D9Ex: %s; textures uploaded %s; static buffers %s\n",
            plainPresent ? "one ordinary Present a frame" : "DONOTWAIT / FORCEIMMEDIATE presents",
            deferTextures ? "at first use" : "as they are created",
            stageBuffers ? "staged in memory" : "created on the GPU directly");
    if (!Install(hooks, sizeof(hooks) / sizeof(hooks[0]))) return false;
    PatchSpriteWrites();
    return true;
}

bool D3D9Ex_Enabled() { return enabled; }

bool D3D9Ex_Fullscreen() { return fullscreenActive.load(std::memory_order_relaxed); }
bool D3D9Ex_FullscreenAvailable() { return kFullscreenOffered && exDevice && !FullscreenRuledOut(); }
bool D3D9Ex_FullscreenAllowed() { return fullscreenAllowed.load(); }
void D3D9Ex_AllowFullscreen(bool allowed)
{
    fullscreenAllowed.store(allowed);
    if (!allowed) fullscreenArmed.store(false);
}

void D3D9Ex_FallBack()
{
    // The texture hooks stay installed: without an Ex device they pass
    // straight through to the game's own code.
    enabled = false;
    fellBack = true;
}

const char* D3D9Ex_BackendName()
{
    if (exDevice) {
        if (fullscreenActive.load()) return "Direct3D 9Ex (fullscreen)";
        return D3D9LogicalFullscreenRequested() ? "Direct3D 9Ex (flip, borderless)" : "Direct3D 9Ex (flip)";
    }
    return fellBack ? "Direct3D 9 (9Ex unavailable)" : "Direct3D 9";
}
unsigned D3D9Ex_StagedTextures()
{
    AcquireSRWLockShared(&stagingLock);
    const size_t count = stagingByTexture.size();
    ReleaseSRWLockShared(&stagingLock);
    return static_cast<unsigned>(count);
}
void D3D9Ex_LogState()
{
    if (!exDevice) {
        HookLog("D3D9Ex: state at failure: backend=\"%s\"\n", D3D9Ex_BackendName());
        return;
    }
    HookLog("D3D9Ex: state at failure: vsync=%d do-not-wait=%d between-present-tries=%d "
            "presents=%u found-queue-full=%u last-present=0x%08X device-state=0x%08X "
            "textures-waiting=%u buffers-waiting=%u buffers-staged-this-run=%u stage-buffers=%d "
            "defer-textures=%d plain-present=%d\n",
            immediatePresent ? 0 : 1,
            !plainPresent && !immediatePresent && !doNotWaitRefused ? 1 : 0,
            betweenPresentTries.load(std::memory_order_relaxed) ? 1 : 0,
            presentCalls.load(std::memory_order_relaxed),
            presentsStillDrawing.load(std::memory_order_relaxed),
            (unsigned)lastPresentResult.load(std::memory_order_relaxed),
            (unsigned)exDevice->CheckDeviceState(deviceWindow),
            pendingCount.load(std::memory_order_relaxed),
            pendingBufferCount.load(std::memory_order_relaxed),
            buffersStagedEver.load(std::memory_order_relaxed), stageBuffers ? 1 : 0,
            deferTextures ? 1 : 0, plainPresent ? 1 : 0);
}

HRESULT D3D9Ex_DeviceState(IDirect3DDevice9* device)
{
    if (!device || device != exDevice) return D3D_OK;
    return exDevice->CheckDeviceState(deviceWindow);
}

bool D3D9Ex_IsDevice(IDirect3DDevice9* device)
{
    return device && device == exDevice;
}

void D3D9Ex_Prepare(D3DPRESENT_PARAMETERS& p)
{
    if (!enabled) return;
    // Fullscreen only for a Reset of the device there is, once armed
    // (FullscreenSwitchDue), and in a display mode of the picture's size.
    bool fullscreen = false;
    if (exDevice && fullscreenArmed.load() && !fullscreenFailed.load() &&
        D3D9LogicalFullscreenRequested() && !FullscreenRuledOut() && FullscreenOnMainMonitor()) {
        D3DDISPLAYMODEEX mode = {};
        if (FullscreenModeFor(p.BackBufferWidth, p.BackBufferHeight, mode)) {
            fullscreenMode = mode;
            fullscreen = true;
        }
    }
    if (!fullscreen && exDevice && fullscreenArmed.load() && !fullscreenFailed.load() &&
        D3D9LogicalFullscreenRequested()) {
        static bool said = false; // armed, and still not asked for: say so once
        if (!said) {
            said = true;
            HookLog("D3D9Ex: fullscreen: not asked for after all; the window is off the main "
                    "monitor now, or it lists no %ux%u mode\n", p.BackBufferWidth, p.BackBufferHeight);
        }
    }
    if (fullscreen) {
        p.Windowed = FALSE;
        p.FullScreen_RefreshRateInHz = fullscreenMode.RefreshRate;
        p.SwapEffect = D3DSWAPEFFECT_DISCARD; // FLIPEX is for a window only
        p.BackBufferCount = 1;
    } else {
        p.Windowed = TRUE;
        p.FullScreen_RefreshRateInHz = 0;
        p.SwapEffect = D3DSWAPEFFECT_FLIPEX;
        p.BackBufferCount = 2;
    }
    p.MultiSampleType = D3DMULTISAMPLE_NONE;
    p.MultiSampleQuality = 0;
    p.Flags &= ~D3DPRESENTFLAG_LOCKABLE_BACKBUFFER;
    immediatePresent = p.PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE;
    forceImmediateRefused = false;
    doNotWaitRefused = false;
    static unsigned loggedInterval = ~0u; // said when it changes, not at every transition
    if (loggedInterval != (unsigned)p.PresentationInterval) {
        loggedInterval = (unsigned)p.PresentationInterval;
        HookLog("D3D9Ex: presentation interval=0x%08X force-immediate presents=%d\n",
                (unsigned)p.PresentationInterval, immediatePresent ? 1 : 0);
    }
}

HRESULT D3D9Ex_Create(UINT adapter, D3DDEVTYPE type, HWND window, DWORD behavior,
    D3DPRESENT_PARAMETERS* parameters, IDirect3DDevice9** output)
{
    if (!parameters || !output || exDevice) return D3DERR_INVALIDCALL;
    *output = nullptr;
    // Do not silently stack the native-resource adapter on a translation layer.
    HMODULE module = GetModuleHandleA("d3d9.dll");
    char actual[MAX_PATH] = {}, system[MAX_PATH] = {};
    const DWORD actualLength = module ? GetModuleFileNameA(module, actual, MAX_PATH) : 0;
    const UINT systemLength = GetSystemDirectoryA(system, MAX_PATH);
    if (!actualLength || actualLength >= MAX_PATH || !systemLength || systemLength >= MAX_PATH)
        return E_FAIL;
    if (strlen(system) + sizeof("\\d3d9.dll") > sizeof(system)) return E_FAIL;
    strcat(system, "\\d3d9.dll");
    if (_stricmp(actual, system) != 0) {
        HookLog("D3D9Ex: d3d9.dll is not the system one (%s)\n", actual);
        return E_FAIL;
    }
    using CreateEx = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
    auto create = reinterpret_cast<CreateEx>(GetProcAddress(module, "Direct3DCreate9Ex"));
    if (!create) return E_FAIL; // not NOTAVAILABLE: the create hook retries that
    IDirect3D9Ex* core = nullptr;
    HRESULT result = create(D3D_SDK_VERSION, &core);
    if (FAILED(result)) return result;
    if (!forced && OnTranslationLayer()) {
        HookLog("D3D9Ex: Direct3D 9 runs through D3D9On12 here; using the ordinary backend "
                "(set [Graphics] ExperimentalD3D9Ex=2 to use 9Ex anyway)\n");
        core->Release();
        return E_FAIL;
    }
    // Which driver this really is, asked before any device exists so that an
    // Intel adapter never gets an Ex device at all. Intel Arc does not always
    // run Direct3D 9 through D3D9On12: the Arc A750 this was written for
    // reports its own driver (igd9trinity64.dll) with d3d9on12.dll and
    // d3d12.dll both absent (0.6.4 log, 2026-11-21), so the module check
    // alone let it through. The vendor is what identifies it.
    D3DADAPTER_IDENTIFIER9 identifier = {};
    const bool identified = SUCCEEDED(core->GetAdapterIdentifier(adapter, 0, &identifier));
    if (identified)
        HookLog("D3D9Ex: adapter \"%s\" driver %s vendor=0x%04lX device=0x%04lX "
                "d3d9on12=%d d3d12=%d dxvk=%d driver_version=%u.%u.%u.%u\n",
                identifier.Description, identifier.Driver, identifier.VendorId, identifier.DeviceId,
                GetModuleHandleA("d3d9on12.dll") ? 1 : 0, GetModuleHandleA("d3d12.dll") ? 1 : 0,
                GetModuleHandleA("dxvk_d3d9.dll") || GetModuleHandleA("winevulkan.dll") ? 1 : 0,
                unsigned(HIWORD(identifier.DriverVersion.HighPart)), unsigned(LOWORD(identifier.DriverVersion.HighPart)),
                unsigned(HIWORD(identifier.DriverVersion.LowPart)), unsigned(LOWORD(identifier.DriverVersion.LowPart)));
    if (!forced && identified && identifier.VendorId == 0x8086) {
        HookLog("D3D9Ex: Intel adapter; using the ordinary backend "
                "(set [Graphics] ExperimentalD3D9Ex=2 to use 9Ex anyway)\n");
        core->Release();
        return E_FAIL;
    }
    // Present statistics (which refresh each frame appeared on) are only
    // gathered for a device created with this flag; without it what
    // GetPresentStats answers is undefined. Frame pacing times presents
    // against the refresh with them (frame_pacing.cpp). A runtime that will
    // not have the flag gets the device without it.
    constexpr DWORD kEnablePresentStats = 0x00004000; // D3DCREATE_ENABLE_PRESENTSTATS
    IDirect3DDevice9Ex* device = nullptr;
    const D3DPRESENT_PARAMETERS game = *parameters;
    UINT width = 0, height = 0;
    ChainSize(game, game.hDeviceWindow ? game.hDeviceWindow : window, width, height);
    parameters->BackBufferWidth = width;
    parameters->BackBufferHeight = height;
    const D3DPRESENT_PARAMETERS asked = *parameters;
    result = core->CreateDeviceEx(adapter, type, window, behavior | kEnablePresentStats,
                                  parameters, nullptr, &device);
    if (FAILED(result)) {
        HookLog("D3D9Ex: no device with present statistics (HRESULT=0x%08X); creating one "
                "without\n", (unsigned)result);
        *parameters = asked;
        device = nullptr;
        result = core->CreateDeviceEx(adapter, type, window, behavior, parameters, nullptr, &device);
    } else {
        HookLog("D3D9Ex: present statistics enabled\n");
    }
    core->Release();
    if (FAILED(result)) return result;
    // The layer may only be loaded once a device exists.
    if (!forced && OnTranslationLayer()) {
        HookLog("D3D9Ex: Direct3D 9 runs through D3D9On12 here; using the ordinary backend "
                "(set [Graphics] ExperimentalD3D9Ex=2 to use 9Ex anyway)\n");
        device->Release();
        return E_FAIL;
    }
    // Nothing below may leave a half-adopted device behind: the caller falls
    // back to an ordinary one.
    result = device->SetMaximumFrameLatency(1);
    if (FAILED(result)) {
        HookLog("D3D9Ex: set maximum frame latency failed HRESULT=0x%08X\n", (unsigned)result);
        device->Release();
        return result;
    }
    if (!MakePicture(device, game, width, height)) {
        device->Release();
        return E_FAIL;
    }
    parameters->BackBufferWidth = game.BackBufferWidth;
    parameters->BackBufferHeight = game.BackBufferHeight;
    exDevice = device;
    deviceWindow = parameters->hDeviceWindow ? parameters->hDeviceWindow : window;
    auto** vtable = *reinterpret_cast<void***>(device);
    const Hook hooks[] = {
        {vtable[26], (void*)CreateVertex, (void**)&originalVertexCreate, vtable, 26},
        {vtable[27], (void*)CreateIndex, (void**)&originalIndexCreate, vtable, 27},
        {vtable[17], (void*)PresentFrame, (void**)&originalPresent, vtable, 17},
        {vtable[18], (void*)GetBackBuffer, (void**)&originalGetBackBuffer, vtable, 18},
        {vtable[65], (void*)SetTexture, (void**)&originalSetTexture, vtable, 65},
    };
    if (!Install(hooks, sizeof(hooks) / sizeof(hooks[0]))) {
        exDevice = nullptr;
        deviceWindow = nullptr;
        DropPicture();
        device->Release();
        return E_FAIL;
    }
    // The memory copies of buffers (see Shadow): Lock and Unlock are shared by
    // every buffer of a kind, so they are found on two throwaway buffers.
    // Without them the device still works, locking the GPU's memory directly.
    if (shadowBuffers) {
        IDirect3DVertexBuffer9* vertices = nullptr;
        IDirect3DIndexBuffer9* indices = nullptr;
        bool hooked = false;
        if (SUCCEEDED(device->CreateVertexBuffer(64, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT,
                &vertices, nullptr)) &&
            SUCCEEDED(device->CreateIndexBuffer(64, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16,
                D3DPOOL_DEFAULT, &indices, nullptr))) {
            auto** vb = *reinterpret_cast<void***>(vertices);
            auto** ib = *reinterpret_cast<void***>(indices);
            // Each function is hooked once: an implementation may use one
            // Lock, one Unlock or both for the two kinds of buffer, and a
            // shared one is entered through the vertex hook for both.
            const bool oneLock = ib[11] == vb[11], oneUnlock = ib[12] == vb[12];
            Hook locks[4] = {
                {vb[11], (void*)ShadowLock<0>::Lock, (void**)&ShadowLock<0>::originalLock, vb, 11},
                {vb[12], (void*)ShadowLock<0>::Unlock, (void**)&ShadowLock<0>::originalUnlock, vb, 12},
            };
            size_t count = 2;
            // A vtable hook (Arm code) covers one vtable only, so a shared
            // function is pointed at the vertex hook in the index vtable too.
            const bool slots = MethodHook_IsArmCode(vb[11]);
            if (!oneLock)
                locks[count++] = {ib[11], (void*)ShadowLock<1>::Lock, (void**)&ShadowLock<1>::originalLock, ib, 11};
            else if (slots)
                locks[count++] = {ib[11], (void*)ShadowLock<0>::Lock, (void**)&ShadowLock<0>::originalLock, ib, 11};
            if (!oneUnlock)
                locks[count++] = {ib[12], (void*)ShadowLock<1>::Unlock, (void**)&ShadowLock<1>::originalUnlock, ib, 12};
            else if (slots)
                locks[count++] = {ib[12], (void*)ShadowLock<0>::Unlock, (void**)&ShadowLock<0>::originalUnlock, ib, 12};
            hooked = Install(locks, count);
            // The copy up at unlock calls an index buffer's originals by kind.
            if (hooked && oneLock) ShadowLock<1>::originalLock = ShadowLock<0>::originalLock;
            if (hooked && oneUnlock) ShadowLock<1>::originalUnlock = ShadowLock<0>::originalUnlock;
        }
        if (vertices) vertices->Release();
        if (indices) indices->Release();
        shadowBuffers = hooked;
        if (hooked && shadowTimeOnly)
            HookLog("D3D9Ex: buffers filled after creation are locked on the GPU, the locks timed\n");
        else if (hooked) HookLog("D3D9Ex: buffers filled after creation keep a memory copy\n");
        else HookLog("D3D9Ex: buffer locks could not be hooked; buffers are locked on the GPU\n");
    }
    *output = device;
    activeWidth.store(parameters->BackBufferWidth);
    activeHeight.store(parameters->BackBufferHeight);
    HookLog("D3D9Ex: active FLIPEX device=%p maximumFrameLatency=1\n", device);
    return D3D_OK;
}

void D3D9Ex_PictureSize(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS& effective)
{
    D3DSURFACE_DESC desc = {};
    if (!D3D9Ex_IsDevice(device) || !picture || FAILED(picture->GetDesc(&desc))) return;
    effective.BackBufferWidth = desc.Width;
    effective.BackBufferHeight = desc.Height;
}

bool D3D9Ex_PresentingPicture() { return presentingPicture; }

bool D3D9Ex_ChainSizeOwed(const D3DPRESENT_PARAMETERS& request)
{
    if (!exDevice || !chainWidth) return false;
    UINT width = 0, height = 0;
    ChainSize(request, deviceWindow, width, height);
    return width != chainWidth || height != chainHeight;
}

HRESULT D3D9Ex_Reset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* parameters)
{
    if (!D3D9Ex_IsDevice(device)) return D3DERR_INVALIDCALL;
    DropPicture();
    HRESULT result;
    if (!parameters->Windowed) {
        // Fullscreen in the mode D3D9Ex_Prepare chose. The mode's
        // format is the display's; if that is refused, the back buffer's is
        // tried, which is what some programs pass.
        const D3DPRESENT_PARAMETERS asked = *parameters;
        D3DDISPLAYMODEEX mode = fullscreenMode;
        result = exDevice->ResetEx(parameters, &mode);
        if (result == D3DERR_INVALIDCALL && mode.Format != asked.BackBufferFormat) {
            *parameters = asked;
            mode = fullscreenMode;
            mode.Format = asked.BackBufferFormat;
            result = exDevice->ResetEx(parameters, &mode);
        }
        if (SUCCEEDED(result)) {
            if (result != D3D_OK)
                HookLog("D3D9Ex: fullscreen: the Reset answered 0x%08X, taken as done\n", (unsigned)result);
            result = D3D_OK; // the callers ask for exactly this
            HookLog("D3D9Ex: fullscreen: in use at %ux%u, %u Hz (Windows presents it; "
                    "the mod's borderless window is not)\n", asked.BackBufferWidth,
                    asked.BackBufferHeight, mode.RefreshRate);
        } else {
            // Not again in this run, and the same Reset once more as the
            // window it would have been without any of this.
            HookLog("D3D9Ex: fullscreen: the Reset failed (0x%08X); back to the mod's borderless "
                    "window for this run\n", (unsigned)result);
            fullscreenFailed.store(true);
            *parameters = asked;
            parameters->Windowed = TRUE;
            parameters->FullScreen_RefreshRateInHz = 0;
            parameters->SwapEffect = D3DSWAPEFFECT_FLIPEX;
            parameters->BackBufferCount = 2;
            result = ResetToWindow(parameters);
        }
    } else {
        result = ResetToWindow(parameters);
    }
    if (result == D3D_OK) {
        fullscreenActive.store(!parameters->Windowed);
        activeWidth.store(parameters->BackBufferWidth);
        activeHeight.store(parameters->BackBufferHeight);
        resetOwed.store(false);
        Check(exDevice->SetMaximumFrameLatency(1), "restore maximum frame latency");
    }
    return result;
}

HRESULT D3D9Ex_Check(IDirect3DDevice9* device)
{
    if (!D3D9Ex_IsDevice(device)) return device->TestCooperativeLevel();
    const HRESULT result = exDevice->CheckDeviceState(deviceWindow);
    if (result == S_PRESENT_OCCLUDED) return D3D_OK;
    if (result == S_PRESENT_MODE_CHANGED) return D3DERR_DEVICENOTRESET;
    // A hung device comes back with a reset, and so does one Present called
    // lost or not reset whatever the device says of itself now (PresentFrame
    // asks the game for the rebuild).
    if (result == D3DERR_DEVICEHUNG) return D3DERR_DEVICENOTRESET;
    if (result == D3D_OK && resetOwed.load()) return D3DERR_DEVICENOTRESET;
    return result;
}
