#pragma once
#include <d3d9.h>

bool D3D9Ex_Initialize();
bool D3D9Ex_Enabled();
// The Ex device could not be created: use the ordinary backend for this run.
void D3D9Ex_FallBack();
// What the game is rendering with, for display.
const char* D3D9Ex_BackendName();
void D3D9Ex_Prepare(D3DPRESENT_PARAMETERS& parameters);
HRESULT D3D9Ex_Create(UINT adapter, D3DDEVTYPE type, HWND window, DWORD behavior,
    D3DPRESENT_PARAMETERS* parameters, IDirect3DDevice9** output);
bool D3D9Ex_IsDevice(IDirect3DDevice9* device);
// The game's size into a swapchain's parameters, where the real back buffer is
// the monitor's size and the game has a surface of its own (d3d9ex.cpp).
void D3D9Ex_PictureSize(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS& effective);
// Whether that real back buffer would be another size for this request, so a
// Reset is needed though nothing the game asks for has changed.
bool D3D9Ex_ChainSizeOwed(const D3DPRESENT_PARAMETERS& request);
// This thread is presenting a picture stretched onto a back buffer of another
// size. An EndScene now is another program's overlay, drawing on the latter.
bool D3D9Ex_PresentingPicture();
HRESULT D3D9Ex_Reset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* parameters);
HRESULT D3D9Ex_Check(IDirect3DDevice9* device);
// The Ex device is in fullscreen as Windows presents it, not in the mod's
// borderless window (see "Real fullscreen" in d3d9ex.cpp).
bool D3D9Ex_Fullscreen();
// Whether the menus list it. Hidden (2026-12-28): on the first PC it was tried
// on, borderless had the same latency and does not minimize on alt-tab.
inline constexpr bool kFullscreenOffered = false;
bool D3D9Ex_FullscreenAvailable(); // offered, and this machine can have it
// The player's pick of it over borderless ([Graphics] D3D9ExFullscreen).
bool D3D9Ex_FullscreenAllowed();
void D3D9Ex_AllowFullscreen(bool allowed);
// What the device says of itself now (CheckDeviceState: occluded, the mode
// changed, lost, hung), unmapped; D3D_OK for a device that is not the Ex one.
HRESULT D3D9Ex_DeviceState(IDirect3DDevice9* device);
// One log line of what the Ex backend was doing, written when a Direct3D call
// has failed: the game treats any such failure as fatal.
void D3D9Ex_LogState();
// For the memory line (EnvironmentLog_Memory): how many textures are alive
// that carry a system-memory copy. Zero without the Ex device.
unsigned D3D9Ex_StagedTextures();
