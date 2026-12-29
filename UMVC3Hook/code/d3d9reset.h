#pragma once

#include <cstdint>
#include <d3d9.h>

// Install the property queue, apply/release boundary and UI job controller
// before the renderer starts. Device ownership comes from the native renderer's
// UI creation job, never from arbitrary CreateDevice calls. A pending transition keeps the
// native game stack suspended; the UI and network threads remain independent.
bool D3D9Reset_InstallNativeHooks();
// Rendering is forced inline; runtime selection is disabled.
inline constexpr bool D3D9Reset_RenderingThreadOverrideAvailable = false;
// Always returns 0 (force inline); the setter rejects other modes.
int D3D9Reset_GetRenderingThreadOverride();
bool D3D9Reset_IsRenderingThreadEnabled();
bool D3D9Reset_SetRenderingThreadOverride(int mode);
bool D3D9Reset_IsNativeCreation(IDirect3DDevice9** output);
[[noreturn]] void D3D9Reset_AbortStartup(const char* reason);

// A successful Begin holds the plugin device lock until End. Never hold this
// lease across the original EndScene, Reset, or a native UI-thread submission.
bool D3D9Reset_BeginOverlay(IDirect3DDevice9* device);
// True while a native graphics transition (start-up, or a change of
// resolution or mode) is rebuilding the renderer and restyling the window.
bool D3D9Reset_TransitionInProgress();
void D3D9Reset_EndOverlay();
// Call while holding the overlay lease. Setters persist and queue changes;
// native properties and device resets are applied only at the safe boundary.
bool D3D9Reset_GetResolution(UINT& width, UINT& height);
bool D3D9Reset_SetResolution(UINT width, UINT height);
bool D3D9Reset_IsFullscreen();
bool D3D9Reset_SetFullscreen(bool enabled);
// The game's FullScreen setting is on for the last two of these; the last is
// refused where D3D9Ex_FullscreenAvailable() says no.
enum class DisplayMode { Windowed, Borderless, Fullscreen };
DisplayMode D3D9Reset_GetDisplayMode();
bool D3D9Reset_SetDisplayMode(DisplayMode mode);
bool D3D9Reset_SetVsync(bool enabled);

void D3D9ResetDiagnostics_RecordGraphicsSync();
void D3D9ResetDiagnostics_BeginAppReset(bool forwarded);
void D3D9ResetDiagnostics_EndAppReset(uint64_t result, uint64_t elapsedMs);
void D3D9ResetDiagnostics_RecordDeviceReset();
void D3D9ResetDiagnostics_StartStartupWatchdog();
void D3D9ResetDiagnostics_CompleteStartup();
// Where every thread of the game is, for a hang: to the log, with the Ex
// backend's state. At most a few times a run.
void D3D9ResetDiagnostics_LogAllThreads(const char* why);
