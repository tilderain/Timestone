#pragma once

#include <windows.h>
#include <cstdio>

// A record of every call made in this process that can stop a thread or
// replace its registers: suspend, read context, write context, queue an APC,
// and continue from a context (how an exception handler or an APC hands a
// thread back). Crashes of 2026-12-12 at Timestone.asi+0x934D8 show a register
// holding a value nothing in the running code wrote; this says whether
// anything in the process touched the thread first. Calls made from another
// process are not seen.

//
// TEMPORARY. To switch it off, set THREAD_WATCH_ENABLED to 0: nothing is
// hooked and the three calls below compile to nothing. To delete it, remove
// thread_watch.cpp and this header, the thread_watch.cpp line in the Makefile,
// and the lines marked THREAD_WATCH in dllmain.cpp, exception.cpp and
// environment_log.cpp (an include and a call in each).
#define THREAD_WATCH_ENABLED 1

#if THREAD_WATCH_ENABLED

// Once, at process start.
void ThreadWatch_Install();

// One log line with how many calls were recorded and the time recording took,
// so the cost can be read from any session's log. `when` names the moment.
void ThreadWatch_LogCost(const char* when);

// For a crash report on `thread`: totals, then the most recent calls, newest
// first, each with the return addresses of the code that made it.
void ThreadWatch_Report(FILE* file, DWORD thread);

#else

inline void ThreadWatch_Install() {}
inline void ThreadWatch_LogCost(const char*) {}
inline void ThreadWatch_Report(FILE*, DWORD) {}

#endif
