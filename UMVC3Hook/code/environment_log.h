#pragma once

#include <windows.h>

// What a tester's machine is, written to Timestone.log so a report can be
// read without asking. None of this runs per frame.

// Once, at process start: processor, memory, Windows build, power.
void EnvironmentLog_Boot();

// The processor line from start-up (name, signature, microcode, cores,
// memory), for the crash report. Only reads a buffer filled at start-up.
const char* EnvironmentLog_ProcessorLine();

// How fast the processor is running now, as "processor 2100 of 2300 MHz
// (allowed 2300)": the mean over its cores, their rated speed, and the lowest
// speed any core is being held to (below the rated one when the system is
// throttling it for heat or power). One system call; not for every frame.
void EnvironmentLog_ProcessorSpeed(char* out, size_t size);

// The DLLs in the process that are neither Windows' own nor the game's:
// overlays, injectors, other mods. Written only when the list differs from
// the one last written, so it can be called wherever something may have been
// injected since (device creation, match launch).
void EnvironmentLog_Modules();

// The game controllers plugged in, by name, with the API each answers to.
// Opening the devices to ask their names can take a moment, so this is done
// on a thread of its own and the lines arrive shortly after the call.
void EnvironmentLog_Controllers();

// The picture: back buffer, windowed/borderless/fullscreen, vsync, and the
// mode of the monitor the window is on. Written only when it changes.
void EnvironmentLog_Display(HWND window, unsigned width, unsigned height, bool windowed,
                            bool vsync);

// What could keep Windows from showing the game's frames directly: every
// monitor with its mode and whether HDR is on, and the windows of other
// programs over the game's. Written only when it changes, from a thread of its
// own; called as a netplay game ends.
void EnvironmentLog_Screens();

// How much memory the process and its picture are using, in one line: asked
// for wherever a long session might be growing (each game's boot, each return
// to the lobby), so a log shows whether a figure climbs from game to game.
// `when` names the moment.
void EnvironmentLog_Memory(const char* when);

// The game's own heaps, each as "slot name in use/peak/capacity" in MB, and
// the heap motion lists load from. Reads memory only (the crash report uses it).
void EnvironmentLog_GameHeaps(char* out, size_t size);
