// dllmain.cpp : Defines the entry point for the DLL application.
#include "code/slow_section.h" // DIAGNOSTIC: see that file.
#include "pch.h"
#include <shellapi.h>
#include <objbase.h>
#include "IniSafe.h"
#include <iostream>
#include "code/umvc3.h"
#include "MemoryMgr.h"
#include "includes.h"
#include "code/umvc3menu.h"
#include "code/eNotifManager.h"
#include "utils/Trampoline.h"
#include "code/eSettingsManager.h"
#include "code/UMVC3Camera.h"
#include "code/LaunchMenu.h"
#include "code/updater.h"
#include "code/LaunchMenu_settings.h"
#include "code/launch_music.h"
#include "code/framestepper.h"
#include "code/escmenu_imgui.h"
#include "code/live_benchmark.h"
#include "code/keyboard_input.h"
#include "code/lag_diagnostics.h"
#include "code/sanitize_log.h"
#include "code/log_upload.h"
#include "code/replay.h"
#include "code/trainingboot.h"
#include "code/lobby_flow.h"
#include "code/lobby_ime.h"
#include "code/online_rewards.h"
#include "code/lobby_local.h"
#include "code/launchmenu_utils.h"
#include "code/netplay.h"
#include "code/replay.h"
#include "code/controller.h"
#include "code/autotest.h"
#include "code/diag.h"
#include "code/gameplay_hooks.h"
#include "code/xinput_discovery.h"
#include "code/input_latch.h"
#include "code/d3d9reset.h"
#include "code/shader_constants.h"
#include "code/d3d9ex.h"
#include "code/method_hook.h"
#include "code/frame_pacing.h"
#include "code/mod_heap.h"
#include "code/exception.h"
#include "code/environment_log.h"
#include "code/thread_watch.h" // THREAD_WATCH
#include "code/mk10utils.h"
#include <Windows.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>
#include "kiero/minhook/include/MinHook.h"
#include <enet/enet.h>
#include <psapi.h>
//#include "code/generated.h"

// Hook logging stays in memory during gameplay and is persisted only at
// explicit lifecycle boundaries.
static SRWLOCK g_hookLogLock = SRWLOCK_INIT;
static char g_hookLogFilename[MAX_PATH] = {};
static std::vector<char> g_hookLogBuffer;
static std::string g_hookLogSnapshotFilename;
static char g_hookConsoleBuffer[64 * 1024] = {};
static bool g_hookConsoleOutputEnabled = false;
static HMODULE g_asiModule = nullptr;

static constexpr size_t kHookLogMaxBytes = 4 * 1024 * 1024;
static constexpr size_t kHookLogRetainedBytes = 3 * 1024 * 1024;
static constexpr char kHookLogDiscardMarker[] =
	"=== older log entries discarded ===\n";

// Tail of what has already been flushed to disk. Flushing empties
// g_hookLogBuffer, so the crash report reads its recent lines from here too.
static char g_hookLogFlushedTail[32 * 1024] = {};
static size_t g_hookLogFlushedTailLength = 0;

static void HookLogRememberFlushedLocked(const char* data, size_t length)
{
	const size_t capacity = sizeof(g_hookLogFlushedTail);
	if (length >= capacity) {
		memcpy(g_hookLogFlushedTail, data + length - capacity, capacity);
		g_hookLogFlushedTailLength = capacity;
		return;
	}
	if (g_hookLogFlushedTailLength + length > capacity) {
		const size_t keep = capacity - length;
		memmove(g_hookLogFlushedTail,
			g_hookLogFlushedTail + g_hookLogFlushedTailLength - keep, keep);
		g_hookLogFlushedTailLength = keep;
	}
	memcpy(g_hookLogFlushedTail + g_hookLogFlushedTailLength, data, length);
	g_hookLogFlushedTailLength += length;
}

static bool HookLogConsoleEnabledByConfig()
{
	char iniPath[MAX_PATH] = {};
	const DWORD length = GetModuleFileNameA(nullptr, iniPath, sizeof(iniPath));
	if (!length || length >= sizeof(iniPath))
		return false;
	char* filename = strrchr(iniPath, '\\');
	char* forwardSlash = strrchr(iniPath, '/');
	if (!filename || (forwardSlash && forwardSlash > filename))
		filename = forwardSlash;
	filename = filename ? filename + 1 : iniPath;
	snprintf(filename, sizeof(iniPath) - (filename - iniPath), "Timestone.ini");
	char configuredValue[32] = {};
	if (GetPrivateProfileStringA("Settings", "EnableConsole", "",
			configuredValue, sizeof(configuredValue), iniPath) == 0) {
		IniSafe_WriteString("Settings", "EnableConsole", "0", iniPath);
		return false;
	}
	return GetPrivateProfileIntA("Settings", "EnableConsole", 0, iniPath) == 1;
}

static void HookLogAppendLocked(const char* data, size_t length)
{
	if (!data || !length)
		return;
	g_hookLogBuffer.insert(g_hookLogBuffer.end(), data, data + length);
	if (g_hookLogBuffer.size() <= kHookLogMaxBytes)
		return;

	const size_t markerLength = sizeof(kHookLogDiscardMarker) - 1;
	const size_t keepBudget = kHookLogRetainedBytes - markerLength;
	size_t keepStart = g_hookLogBuffer.size() - keepBudget;
	while (keepStart < g_hookLogBuffer.size() &&
		g_hookLogBuffer[keepStart] != '\n')
		++keepStart;
	if (keepStart < g_hookLogBuffer.size())
		++keepStart;

	const size_t keepLength = g_hookLogBuffer.size() - keepStart;
	memmove(g_hookLogBuffer.data() + markerLength,
		g_hookLogBuffer.data() + keepStart, keepLength);
	memcpy(g_hookLogBuffer.data(), kHookLogDiscardMarker, markerLength);
	g_hookLogBuffer.resize(markerLength + keepLength);
}

static bool HookLogAppendToFile(const char* filename, const char* data,
	size_t length)
{
	FILE* output = fopen(filename, "ab");
	if (!output)
		return false;
	bool success = !length || fwrite(data, 1, length, output) == length;
	success = success && fflush(output) == 0;
	success = fclose(output) == 0 && success;
	return success;
}

static void HookLogRotatePreviousSessionLocked(const char* filename)
{
	if (!filename || !filename[0] ||
		GetFileAttributesA(filename) == INVALID_FILE_ATTRIBUTES)
		return;

	const char* extension = strrchr(filename, '.');
	const char* backslash = strrchr(filename, '\\');
	const char* forwardSlash = strrchr(filename, '/');
	const char* separator = backslash;
	if (!separator || (forwardSlash && forwardSlash > separator))
		separator = forwardSlash;
	if (extension && separator && extension < separator)
		extension = nullptr;

	char previousFilename[MAX_PATH] = {};
	const int written = extension
		? snprintf(previousFilename, sizeof(previousFilename),
			"%.*s.previous%s", static_cast<int>(extension - filename),
			filename, extension)
		: snprintf(previousFilename, sizeof(previousFilename),
			"%s.previous.log", filename);
	if (written <= 0 || written >= static_cast<int>(sizeof(previousFilename)))
		return;

	MoveFileExA(filename, previousFilename,
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

static bool HookLogFlushLocked()
{
	if (g_hookConsoleOutputEnabled)
		fflush(stdout);
	if (!g_hookLogFilename[0])
		return false;
	if (g_hookLogBuffer.empty())
		return true;
	if (!HookLogAppendToFile(g_hookLogFilename, g_hookLogBuffer.data(),
			g_hookLogBuffer.size()))
		return false;
	// The run log is append-only like the main log: each flush adds only the
	// lines since the previous flush, so it must never be rewritten from the
	// buffer. Best effort; retrying would duplicate lines in the main log.
	if (!g_hookLogSnapshotFilename.empty())
		HookLogAppendToFile(g_hookLogSnapshotFilename.c_str(),
			g_hookLogBuffer.data(), g_hookLogBuffer.size());

	HookLogRememberFlushedLocked(g_hookLogBuffer.data(), g_hookLogBuffer.size());
	g_hookLogBuffer.clear();
	return true;
}

void HookLogSetFile(const char* filename)
{
	AcquireSRWLockExclusive(&g_hookLogLock);
	if (g_hookLogBuffer.capacity() == 0)
		g_hookLogBuffer.reserve(kHookLogMaxBytes);
	if (strcmp(g_hookLogFilename, filename) == 0) {
		ReleaseSRWLockExclusive(&g_hookLogLock);
		return;
	}
	HookLogRotatePreviousSessionLocked(filename);
	snprintf(g_hookLogFilename, sizeof(g_hookLogFilename), "%s", filename);
	g_hookLogSnapshotFilename.clear();
	SYSTEMTIME time = {};
	GetLocalTime(&time);
	char marker[MAX_PATH + 96] = {};
	const int markerLength = snprintf(marker, sizeof(marker),
		"=== UMVC3Hook Log Start %04u-%02u-%02u %02u:%02u:%02u.%03u "
		"(switched to %s) ===\n",
		time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
		time.wSecond, time.wMilliseconds, filename);
	if (markerLength > 0)
		HookLogAppendLocked(marker,
			std::min<int>(markerLength, sizeof(marker) - 1));
	ReleaseSRWLockExclusive(&g_hookLogLock);
}

// Seeds the run log with everything this session has logged so far, then
// keeps it in step with the main log by appending each later flush.
bool HookLogSetSnapshotFile(const char* filename)
{
	if (!filename || !filename[0])
		return false;
	AcquireSRWLockExclusive(&g_hookLogLock);
	bool created = g_hookLogSnapshotFilename == filename;
	if (!created && g_hookLogFilename[0]) {
		g_hookLogSnapshotFilename.clear();
		HookLogFlushLocked();
		created = GetFileAttributesA(g_hookLogFilename) != INVALID_FILE_ATTRIBUTES
			? CopyFileA(g_hookLogFilename, filename, TRUE) != FALSE
			: HookLogAppendToFile(filename, nullptr, 0);
		if (created)
			g_hookLogSnapshotFilename = filename;
	}
	ReleaseSRWLockExclusive(&g_hookLogLock);
	return created;
}

void HookLogFlush()
{
	AcquireSRWLockExclusive(&g_hookLogLock);
	HookLogFlushLocked();
	ReleaseSRWLockExclusive(&g_hookLogLock);
}

// Writes out what is buffered, then opens the log in whatever the system uses
// for .log files. The shell call runs on its own thread: file-association work
// must never run inside EndScene or a game tick.
static DWORD WINAPI HookLogOpenThread(LPVOID parameter)
{
	char* path = static_cast<char*>(parameter);
	const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	SHELLEXECUTEINFOA open = {};
	open.cbSize = sizeof(open);
	open.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
	open.lpVerb = "open";
	open.lpFile = path;
	open.nShow = SW_SHOWNORMAL;
	ShellExecuteExA(&open);
	if (SUCCEEDED(com)) CoUninitialize();
	delete[] path;
	return 0;
}

// `waitMs`: how long to wait for the viewer to be started. A caller about to
// end the process must wait, or the shell call dies with it.
static bool HookLogOpenInViewerImpl(DWORD waitMs)
{
	char* path = new char[MAX_PATH]();
	AcquireSRWLockExclusive(&g_hookLogLock);
	HookLogFlushLocked();
	const DWORD length = g_hookLogFilename[0]
		? GetFullPathNameA(g_hookLogFilename, MAX_PATH, path, nullptr) : 0;
	ReleaseSRWLockExclusive(&g_hookLogLock);
	HANDLE thread = length && length < MAX_PATH
		? CreateThread(nullptr, 0, HookLogOpenThread, path, 0, nullptr) : nullptr;
	if (!thread) {
		delete[] path;
		return false;
	}
	if (waitMs) WaitForSingleObject(thread, waitMs);
	CloseHandle(thread);
	return true;
}

bool HookLogOpenInViewer()
{
	return HookLogOpenInViewerImpl(0);
}

// The Esc menu's "Upload Log to Developers": the log is written out, a sanitized
// copy made and that copy sent, on a thread of its own. 0 nothing sent yet,
// 1 sending, 2 sent, 3 failed, 4 not sent: the developer has paused log
// uploads (asked first, before anything is made or sent).
static std::atomic<int> g_hookLogSendState{0};

static DWORD WINAPI HookLogSendThread(LPVOID parameter)
{
	char* path = static_cast<char*>(parameter);
	if (LogUpload_Paused(LogUploadKind::Log)) {
		g_hookLogSendState.store(4);
		delete[] path;
		return 0;
	}
	const bool sent = SanitizeLog_Export(path, MAX_PATH) && LogUpload_SendFile(LogUploadKind::Log, path, true);
	g_hookLogSendState.store(sent ? 2 : 3);
	delete[] path;
	return 0;
}

int HookLogSendState()
{
	return g_hookLogSendState.load();
}

// AutoUploadLogs: the session's log, sanitized, as the game is closed. Once,
// after the network has said goodbye. The upload runs on a thread of its own
// and closing waits at most five seconds for it, so a dead connection cannot
// hold the window open; the exit watchdog starts after that.
//
// The same send is made when the game stops itself with a fatal error
// (Hook_MtDebugAbort), there also after a yes from a player who has
// AutoUploadLogs off: `manual` says which.
void HookLogTryWriteFatal(const char* text);
struct HookLogExitUpload { char path[MAX_PATH]; bool manual; };
enum : DWORD { kExitUploadFailed = 0, kExitUploadSent = 1, kExitUploadPaused = 2 };
static DWORD WINAPI HookLogExitUploadThread(LPVOID parameter)
{
	HookLogExitUpload* upload = static_cast<HookLogExitUpload*>(parameter);
	const bool manual = upload->manual;
	// First, and small: the replay of a desynced game that closing ended.
	char replay[MAX_PATH];
	bool desynced = false;
	if (Replay_TakeUnsent(replay, sizeof(replay), desynced) && desynced &&
		!LogUpload_Paused(LogUploadKind::Desync))
		HookLogTryWriteFatal(LogUpload_SendReplay(LogUploadKind::Desync, replay, manual)
			? "UMVC3Hook: desync replay sent to the Timestone developers\n"
			: "UMVC3Hook: the desync replay could not be sent\n");
	if (LogUpload_Paused(LogUploadKind::Log)) {
		HookLogTryWriteFatal("UMVC3Hook: log uploads are paused by the Timestone developers; nothing sent\n");
		delete upload;
		return kExitUploadPaused;
	}
	const bool sent = SanitizeLog_Export(upload->path, MAX_PATH) &&
		LogUpload_SendFile(LogUploadKind::Log, upload->path, manual);
	HookLogTryWriteFatal(sent
		? (manual ? "UMVC3Hook: sanitized log sent to the Timestone developers (the player said yes)\n"
		          : "UMVC3Hook: sanitized log sent to the Timestone developers (AutoUploadLogs)\n")
		: "UMVC3Hook: the sanitized log could not be sent\n");
	delete upload;
	return sent ? kExitUploadSent : kExitUploadFailed;
}

// Sends the log as the process ends, once whatever ends it: one of the
// kExitUpload results (failed when it was sent already or took over 5 s).
static DWORD HookLogUploadAtEnd(bool manual)
{
	static volatile LONG done = 0;
	if (InterlockedExchange(&done, 1) != 0) return kExitUploadFailed;
	HookLogExitUpload* upload = new HookLogExitUpload{};
	upload->manual = manual;
	AcquireSRWLockExclusive(&g_hookLogLock);
	const bool flushed = HookLogFlushLocked();
	const DWORD length = g_hookLogFilename[0] && flushed
		? GetFullPathNameA(g_hookLogFilename, MAX_PATH, upload->path, nullptr) : 0;
	ReleaseSRWLockExclusive(&g_hookLogLock);
	HANDLE thread = length && length < MAX_PATH
		? CreateThread(nullptr, 0, HookLogExitUploadThread, upload, 0, nullptr) : nullptr;
	if (!thread) {
		delete upload;
		return kExitUploadFailed;
	}
	DWORD result = kExitUploadFailed;
	if (WaitForSingleObject(thread, 5000) == WAIT_TIMEOUT)
		HookLogTryWriteFatal("UMVC3Hook: the sanitized log was not sent within 5 s; closing without it\n");
	else
		GetExitCodeThread(thread, &result);
	CloseHandle(thread);
	return result;
}

static void HookLogUploadOnExit()
{
	if (LogUpload_AutoEnabled()) HookLogUploadAtEnd(false);
}

// MtDebug::abort (0x1404C50F0): where the game stops itself. It formats a
// message, shows it in a box and calls exit(1); ERR09 and ERR08 (a Direct3D
// call refused, out of memory), a file that could not be read and 20-odd
// other places end here. exit() never closes the window, so the log of such
// a session was not sent and nobody heard of it (2026-12-20: no ERR09 in
// 5,729 uploaded logs, which showed nothing either way).
//
// Here the message goes into the log, the opponent is told goodbye, and the
// log is sent: at once with AutoUploadLogs on, after a yes otherwise. Then
// the game's own box and exit, as before.
void HookLog(const char* fmt, ...);
typedef void (*MtDebugAbortFn)(void* state, const char* format, ...);
static MtDebugAbortFn oMtDebugAbort = nullptr;
static void Hook_MtDebugAbort(void* state, const char* format, ...)
{
	char message[1024] = {};
	va_list arguments;
	va_start(arguments, format);
	vsnprintf(message, sizeof(message) - 1, format ? format : "", arguments);
	va_end(arguments);
	static volatile LONG entered = 0; // a second thread failing meanwhile goes straight on
	if (InterlockedExchange(&entered, 1) == 0) {
		HookLog("UMVC3Hook: the game stopped itself with a fatal error: %s\n", message);
		HookLogFlush();
		SayGoodbyeOnExit();
		if (!Exception_IsAutoTestProcess()) {
			if (LogUpload_AutoEnabled()) {
				HookLogUploadAtEnd(false);
			} else {
				char question[1024 + 256] = {};
				snprintf(question, sizeof(question),
					"The game stopped with an error:\n\n%s\n\n"
					"Send the log to the Timestone developers? "
					"(Player names, Steam IDs and folder names are taken out.)", message);
				if (MessageBoxA(nullptr, question, "Timestone",
						MB_YESNO | MB_ICONERROR | MB_SYSTEMMODAL) == IDYES) {
					const DWORD result = HookLogUploadAtEnd(true);
					MessageBoxA(nullptr,
						result == kExitUploadSent ? "Log sent. Thank you!"
						: result == kExitUploadPaused
						? "Log uploads are paused for now, so nothing was sent. "
						  "Please upload Timestone.log to the bug-report channel!!"
						: "The log could not be sent. "
						  "Please upload Timestone.log to the bug-report channel!!",
						"Timestone", MB_OK | MB_ICONERROR | MB_SYSTEMMODAL);
				}
			}
		}
	}
	oMtDebugAbort(state, "%s", message);
}

void HookLogSendToDeveloper()
{
	int idle = g_hookLogSendState.load();
	if (idle == 1 || !g_hookLogSendState.compare_exchange_strong(idle, 1)) return;
	char* path = new char[MAX_PATH]();
	AcquireSRWLockExclusive(&g_hookLogLock);
	const bool flushed = HookLogFlushLocked();
	const DWORD length = g_hookLogFilename[0] && flushed
		? GetFullPathNameA(g_hookLogFilename, MAX_PATH, path, nullptr) : 0;
	ReleaseSRWLockExclusive(&g_hookLogLock);
	HANDLE thread = length && length < MAX_PATH
		? CreateThread(nullptr, 0, HookLogSendThread, path, 0, nullptr) : nullptr;
	if (!thread) {
		delete[] path;
		g_hookLogSendState.store(3);
		return;
	}
	CloseHandle(thread);
}

// For a fatal error the player has just acknowledged: the log is written out
// and opened before the process goes.
bool HookLogOpenInViewerBeforeExit()
{
	return HookLogOpenInViewerImpl(5000);
}

void HookLogTryFlush()
{
	if (!TryAcquireSRWLockExclusive(&g_hookLogLock))
		return;
	HookLogFlushLocked();
	ReleaseSRWLockExclusive(&g_hookLogLock);
}

void HookLogTryWriteFatal(const char* text)
{
	if (!text || !TryAcquireSRWLockExclusive(&g_hookLogLock))
		return;
	HookLogAppendLocked(text, strlen(text));
	HookLogFlushLocked();
	ReleaseSRWLockExclusive(&g_hookLogLock);
}

// The log is normally only written out at set points. If the game hangs on a
// black screen while starting, whatever was buffered is lost with it, so until
// the game has actually loaded a small thread writes any new lines out once a
// second. HookLog_MarkGameLoaded ends it.
void HookLog(const char* fmt, ...);
static std::atomic<bool> g_hookLogGameLoaded{false};
static std::atomic<bool> g_hookLogStartupFlusherStarted{false};

static DWORD WINAPI HookLogStartupFlusher(LPVOID)
{
	while (!g_hookLogGameLoaded.load(std::memory_order_acquire)) {
		Sleep(1000);
		HookLogTryFlush(); // nothing is written when no lines are waiting
	}
	return 0;
}

static void HookLogStartStartupFlusher()
{
	if (g_hookLogStartupFlusherStarted.exchange(true, std::memory_order_acq_rel))
		return;
	if (HANDLE thread = CreateThread(nullptr, 0, HookLogStartupFlusher, nullptr, 0, nullptr))
		CloseHandle(thread);
}

bool HookLog_IsGameLoaded()
{
	return g_hookLogGameLoaded.load(std::memory_order_acquire);
}

void HookLog_MarkGameLoaded()
{
	if (g_hookLogGameLoaded.exchange(true, std::memory_order_acq_rel))
		return;
	HookLog("UMVC3Hook: game loaded; startup log flushing stopped\n");
	HookLogFlush();
}

static void HookLogWriteConsoleLocked(const char* data, size_t length)
{
	if (!g_hookConsoleOutputEnabled)
		return;
	fwrite(data, 1, length, stdout);
	if (memchr(data, '\n', length))
		fflush(stdout);
}

void HookLog(const char* fmt, ...)
{
	LagDiagnosticScope diagnostic(LagMetric::HookLog);
	AcquireSRWLockExclusive(&g_hookLogLock);
	char stackBuffer[2048] = {};
	va_list args;
	va_start(args, fmt);
	const int length = vsnprintf(stackBuffer, sizeof(stackBuffer), fmt, args);
	va_end(args);
	if (length > 0 && length < (int)sizeof(stackBuffer)) {
		HookLogAppendLocked(stackBuffer, length);
		HookLogWriteConsoleLocked(stackBuffer, length);
	} else if (length >= (int)sizeof(stackBuffer)) {
		std::vector<char> formatted(static_cast<size_t>(length) + 1);
		va_start(args, fmt);
		vsnprintf(formatted.data(), formatted.size(), fmt, args);
		va_end(args);
		HookLogAppendLocked(formatted.data(), length);
		HookLogWriteConsoleLocked(formatted.data(), length);
	}
	ReleaseSRWLockExclusive(&g_hookLogLock);
}

static void CollectInstalledAsiFiles(const char* directory, bool recursive,
	const char* selfPath, std::vector<std::string>& files)
{
	char pattern[MAX_PATH] = {};
	if (snprintf(pattern, sizeof(pattern), "%s\\*", directory) >=
		(int)sizeof(pattern))
		return;

	WIN32_FIND_DATAA entry = {};
	HANDLE search = FindFirstFileA(pattern, &entry);
	if (search == INVALID_HANDLE_VALUE)
		return;

	do {
		if (strcmp(entry.cFileName, ".") == 0 ||
			strcmp(entry.cFileName, "..") == 0)
			continue;

		char path[MAX_PATH] = {};
		if (snprintf(path, sizeof(path), "%s\\%s", directory,
				entry.cFileName) >= (int)sizeof(path))
			continue;

		if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			if (recursive &&
				!(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
				CollectInstalledAsiFiles(path, true, selfPath, files);
			continue;
		}

		const char* extension = strrchr(entry.cFileName, '.');
		if (extension && _stricmp(extension, ".asi") == 0 &&
			_stricmp(path, selfPath) != 0)
			files.emplace_back(path);
	} while (FindNextFileA(search, &entry));
	FindClose(search);
}

static void WarnAboutOtherInstalledAsiModules()
{
	char gameDirectory[MAX_PATH] = {};
	DWORD gamePathLength = GetModuleFileNameA(
		nullptr, gameDirectory, sizeof(gameDirectory));
	if (!gamePathLength || gamePathLength >= sizeof(gameDirectory))
		return;
	char* filename = strrchr(gameDirectory, '\\');
	if (!filename)
		filename = strrchr(gameDirectory, '/');
	if (!filename)
		return;
	*filename = '\0';

	char selfPath[MAX_PATH] = {};
	if (!GetModuleFileNameA(g_asiModule, selfPath, sizeof(selfPath)))
		return;

	std::vector<std::string> files;
	CollectInstalledAsiFiles(gameDirectory, false, selfPath, files);
	char pluginDirectory[MAX_PATH] = {};
	snprintf(pluginDirectory, sizeof(pluginDirectory), "%s\\scripts", gameDirectory);
	CollectInstalledAsiFiles(pluginDirectory, true, selfPath, files);
	snprintf(pluginDirectory, sizeof(pluginDirectory), "%s\\plugins", gameDirectory);
	CollectInstalledAsiFiles(pluginDirectory, true, selfPath, files);
	if (files.empty())
		return;

	std::string message =
		"YOU HAVE OTHER MODS INSTALLED.\r\n"
		"THIS WILL CRASH AND BREAK YOUR GAME.\r\n"
		"PLEASE REMOVE THEM:";
	const size_t gameDirectoryLength = strlen(gameDirectory);
	for (const std::string& path : files) {
		const char* displayPath = path.c_str();
		if (_strnicmp(displayPath, gameDirectory, gameDirectoryLength) == 0 &&
			(displayPath[gameDirectoryLength] == '\\' ||
			 displayPath[gameDirectoryLength] == '/'))
			displayPath += gameDirectoryLength + 1;
		message += "\r\n";
		message += displayPath;
		HookLog("UMVC3Hook: Detected incompatible installed ASI: %s\n",
			displayPath);
	}
	MessageBoxA(nullptr, message.c_str(), "why",
		MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

// A d3d9.dll beside the game (BK4RB, DXVK, dgVoodoo, ReShade) is loaded in place of
// the system one. One has been seen to take the address space the hooks need.
static void WarnAboutLocalD3D9()
{
	HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
	char d3d9Path[MAX_PATH] = {}, gamePath[MAX_PATH] = {};
	const DWORD d3d9Length = d3d9 ? GetModuleFileNameA(d3d9, d3d9Path, sizeof(d3d9Path)) : 0;
	const DWORD gameLength = GetModuleFileNameA(nullptr, gamePath, sizeof(gamePath));
	if (!d3d9Length || d3d9Length >= sizeof(d3d9Path) || !gameLength || gameLength >= sizeof(gamePath))
		return;
	char* d3d9Name = strrchr(d3d9Path, '\\');
	char* gameName = strrchr(gamePath, '\\');
	if (!d3d9Name || !gameName)
		return;
	*d3d9Name = *gameName = '\0';
	if (_stricmp(d3d9Path, gamePath) != 0)
		return;
	HookLog("UMVC3Hook: d3d9.dll is loaded from the game folder, not from Windows\n");
	// A replay run from the command line (tools/desync_repro.py) has nobody
	// at it to press OK, and several may start at once.
	if (strstr(GetCommandLineA(), "-replay="))
		return;
	MessageBoxA(nullptr,
		"There is a d3d9.dll in the game folder (BK4RB, DXVK, dgVoodoo, ReShade or similar),\r\n"
		"and the game is using it instead of the Windows one.\r\n\r\n"
		"Your game might crash with this on.\r\n"
		"If it does, remove or rename d3d9.dll in the game folder.",
		"Timestone", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

void HookLogWriteRecent(FILE* file)
{
	if (!file)
		return;
	fprintf(file, "---- recent HookLog lines (up to 50) ----\n");
	if (!TryAcquireSRWLockExclusive(&g_hookLogLock)) {
		fprintf(file, "  <unavailable>\n");
		return;
	}
	// Recent lines span the flushed tail followed by the unflushed buffer.
	const size_t tailLength = g_hookLogFlushedTailLength;
	const size_t total = tailLength + g_hookLogBuffer.size();
	if (!total) {
		ReleaseSRWLockExclusive(&g_hookLogLock);
		fprintf(file, "  <none>\n");
		fprintf(file, "---- end recent HookLog lines ----\n");
		return;
	}
	const auto at = [tailLength](size_t index) {
		return index < tailLength ? g_hookLogFlushedTail[index]
			: g_hookLogBuffer[index - tailLength];
	};

	size_t start = 0;
	int lineCount = 0;
	bool reachedLimit = false;
	for (size_t i = total; i > 0; --i) {
		if (at(i - 1) == '\n' && i < total) {
			++lineCount;
			if (lineCount == 50) {
				start = i;
				reachedLimit = true;
				break;
			}
		}
	}
	// A full tail usually begins mid-line; skip that partial line.
	if (!reachedLimit && tailLength == sizeof(g_hookLogFlushedTail)) {
		while (start < tailLength && g_hookLogFlushedTail[start] != '\n')
			++start;
		if (start < tailLength)
			++start;
	}
	if (start < tailLength)
		fwrite(g_hookLogFlushedTail + start, 1, tailLength - start, file);
	const size_t bufferStart = start > tailLength ? start - tailLength : 0;
	if (bufferStart < g_hookLogBuffer.size())
		fwrite(g_hookLogBuffer.data() + bufferStart, 1,
			g_hookLogBuffer.size() - bufferStart, file);
	if (at(total - 1) != '\n')
		fputc('\n', file);
	ReleaseSRWLockExclusive(&g_hookLogLock);
	fprintf(file, "---- end recent HookLog lines ----\n");
}

void HookLogAppendFile(const char* filename, long offset)
{
	if (!filename || offset < 0)
		return;

	FILE* source = fopen(filename, "r");
	if (!source || fseek(source, offset, SEEK_SET) != 0) {
		if (source)
			fclose(source);
		return;
	}

	if (TryAcquireSRWLockExclusive(&g_hookLogLock)) {
		char buffer[4096];
		size_t bytesRead = 0;
		while ((bytesRead = fread(buffer, 1, sizeof(buffer), source)) != 0)
			HookLogAppendLocked(buffer, bytesRead);
		HookLogFlushLocked();
		ReleaseSRWLockExclusive(&g_hookLogLock);
	}
	fclose(source);
}

using namespace Memory::VP;

// ---------------------------------------------------------------------------
// Boot timing instrumentation
// ---------------------------------------------------------------------------
static struct {
	LARGE_INTEGER start;
	LARGE_INTEGER freq;
	const char*  labels[32];
	LARGE_INTEGER stamps[32];
	int           count;
	int           dumped;
} g_bootTimer;
static SRWLOCK g_bootTimerLock = SRWLOCK_INIT;

// Laptop power behaviour, scoped to this process. SetProcessInformation is
// Windows 8+, and the build targets Windows 7, so it is resolved at runtime.
// MinGW headers lack the power-throttling declarations.
static void ApplyProcessPowerPolicy()
{
	struct PowerThrottlingState {
		ULONG Version;
		ULONG ControlMask;
		ULONG StateMask;
	};
	constexpr int kProcessPowerThrottling = 4;  // PROCESS_INFORMATION_CLASS
	constexpr ULONG kExecutionSpeed = 0x1;      // EcoQoS
	constexpr ULONG kIgnoreTimerResolution = 0x4; // Windows 11

	using SetProcessInformationFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
	auto setInfo = (SetProcessInformationFn)GetProcAddress(
		GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");
	if (!setInfo)
		return;

	// A control bit with its state bit clear opts out of that throttling.
	// The timer bit keeps Windows 11 honouring the game's own
	// timeBeginPeriod(1) in sApp__execute while the window is hidden.
	// Builds before Windows 11 reject the timer bit, so retry without it.
	PowerThrottlingState state = { 1, kExecutionSpeed | kIgnoreTimerResolution, 0 };
	BOOL ok = setInfo(GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state));
	if (!ok) {
		state.ControlMask = kExecutionSpeed;
		ok = setInfo(GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state));
	}
	HookLog("Power: throttling opt-out %s (mask 0x%lx, err %lu)\n",
			ok ? "applied" : "failed", state.ControlMask, ok ? 0ul : GetLastError());
}

static void BootTimer_Init()
{
	AcquireSRWLockExclusive(&g_bootTimerLock);
	QueryPerformanceFrequency(&g_bootTimer.freq);
	QueryPerformanceCounter(&g_bootTimer.start);
	g_bootTimer.count = 0;
	g_bootTimer.dumped = 0;
	ReleaseSRWLockExclusive(&g_bootTimerLock);
}

void BootTimer_Stamp(const char* label)
{
	AcquireSRWLockExclusive(&g_bootTimerLock);
	if (g_bootTimer.dumped) {
		ReleaseSRWLockExclusive(&g_bootTimerLock);
		return;
	}
	int idx = g_bootTimer.count;
	if (idx >= 32) {
		ReleaseSRWLockExclusive(&g_bootTimerLock);
		return;
	}
	QueryPerformanceCounter(&g_bootTimer.stamps[idx]);
	g_bootTimer.labels[idx] = label;
	g_bootTimer.count = idx + 1;
	ReleaseSRWLockExclusive(&g_bootTimerLock);
}

static void BootTimer_Dump()
{
	AcquireSRWLockExclusive(&g_bootTimerLock);
	if (g_bootTimer.dumped) {
		ReleaseSRWLockExclusive(&g_bootTimerLock);
		return;
	}
	g_bootTimer.dumped = 1;
	HookLog("=== BootTiming ===\n");
	double prevMs = 0.0;
	for (int i = 0; i < g_bootTimer.count; i++) {
		double ms = (double)(g_bootTimer.stamps[i].QuadPart - g_bootTimer.start.QuadPart)
			* 1000.0 / (double)g_bootTimer.freq.QuadPart;
		HookLog("  +%7.1f ms  (%+7.1f ms)  %s\n", ms, i == 0 ? 0.0 : ms - prevMs, g_bootTimer.labels[i]);
		prevMs = ms;
	}
	HookLog("=================\n");
	ReleaseSRWLockExclusive(&g_bootTimerLock);
}

// Auto-connect target (passed via -connect on command line for spawned 2nd instance)
static char g_autoConnectIp[64] = "";
static int  g_autoConnectPort = 0;
static int  g_trainingFrameLimit = 0;

// Window corner positioning for dual training
// 0=none, 1=top-right (host), 2=bottom-left (client)
static std::atomic<int> g_windowCorner { 0 };

// D3D9 device creation is not safe to race across the host and spawned client
// under Wine/Proton.  Keep the child launch behind the host's real device and
// behind the rest of the startup patches.
static std::atomic<bool> g_launchSetupComplete { false };
static std::atomic<bool> g_backgroundBootActive { false };
static std::atomic<bool> g_launchSelectionReady { false };
static HANDLE g_launchWindowShownEvent = nullptr;
static LaunchOption g_backgroundLaunchOption = LAUNCH_CANCELLED;
static bool g_savedBackgroundMove = false;
static bool g_backgroundMoveOverridden = false;
static constexpr UINT kRevealGameWindow = WM_APP + 0x371;
static void CompleteLaunchInitialization(LaunchOption opt);
static std::atomic<bool> g_dualSpawnPending { false };
static std::atomic<bool> g_dualClientSpawned { false };
static std::atomic<ENetPeer*> g_dualConnectedPeer { nullptr };
static std::atomic<bool> g_dualConnectionFailed { false };
static std::atomic<bool> g_d3d9CreateDeviceHookReady { false };
static HANDLE g_dualHostDeviceReadyEvent = nullptr;

static bool CharacterNamesEqual(const char* lhs, const char* rhs)
{
	while (*lhs || *rhs) {
		while (*lhs == ' ' || *lhs == '-' || *lhs == '_' || *lhs == '.') ++lhs;
		while (*rhs == ' ' || *rhs == '-' || *rhs == '_' || *rhs == '.') ++rhs;
		char left = *lhs;
		char right = *rhs;
		if (left >= 'A' && left <= 'Z') left = (char)(left - 'A' + 'a');
		if (right >= 'A' && right <= 'Z') right = (char)(right - 'A' + 'a');
		if (left != right) return false;
		if (left) ++lhs;
		if (right) ++rhs;
	}
	return true;
}

static int ParseAutoTestCharacter(const char* cmdLine)
{
	const char* arg = strstr(cmdLine, "-autotest=");
	if (!arg) return -1;

	const bool quotedArgument = arg > cmdLine && arg[-1] == '"';
	const char* value = arg + 10;
	bool quotedValue = false;
	if (*value == '"') {
		quotedValue = true;
		++value;
	}
	char name[64] = {};
	int length = 0;
	while (value[length] && length < (int)sizeof(name) - 1) {
		if (value[length] == '"') break;
		if (!quotedArgument && !quotedValue && value[length] == ' ') break;
		name[length] = value[length];
		++length;
	}
	name[length] = '\0';
	if (!name[0]) return 0;

	char* end = nullptr;
	long id = strtol(name, &end, 10);
	if (end && *end == '\0' && id >= 1 && id < kCharNameCount)
		return (int)id;
	for (int i = 1; i < kCharNameCount; ++i) {
		if (CharacterNamesEqual(name, kCharNames[i]))
			return i;
	}
	return 0;
}

static int ParseAutoTestPort(const char* cmdLine)
{
	const char* arg = strstr(cmdLine, "-autotest-port=");
	if (!arg) return 0;

	const char* value = arg + strlen("-autotest-port=");
	char* end = nullptr;
	long port = strtol(value, &end, 10);
	if (end == value || (*end != '\0' && *end != ' ' && *end != '"') ||
		port < 1 || port > 65535)
		return -1;
	return (int)port;
}

static int ParseTrainingFrameLimit(const char* cmdLine)
{
	const char* arg = strstr(cmdLine, "-training-frame-limit=");
	if (!arg) return 0;

	const char* value = arg + strlen("-training-frame-limit=");
	char* end = nullptr;
	long frames = strtol(value, &end, 10);
	if (end == value || (*end != '\0' && *end != ' ' && *end != '"') ||
		frames < 1 || frames > 10000000)
		return -1;
	return (int)frames;
}

extern LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

EndScene oEndScene = NULL;
using BackendPresentFn = HRESULT (WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
static BackendPresentFn oBackendPresent = nullptr;
static HRESULT WINAPI hkBackendPresent(IDirect3DDevice9* device, const RECT* source,
    const RECT* destination, HWND window, const RGNDATA* dirty)
{
    HRESULT result;
    const int64_t pacing = FramePacing_BeforePresent(device);
    {
        LagDiagnosticScope diagnostic(LagMetric::BackendPresent);
        SlowSection slow("Present"); // DIAGNOSTIC: slow_section.h.
        result = oBackendPresent(device, source, destination, window, dirty);
    }
    FramePacing_OnPresent(device, pacing);
    return result;
}
WNDPROC oWndProc;
static HWND window = NULL;
extern bool ChrSelImGui_IsOpen();

// Share the render-frame keyboard snapshot with hotkeys and ImGui.
void PollKeyboardDirectly()
{
    if (!window || ImGui::GetCurrentContext() == nullptr)
        return;

    ImGuiIO& io = ImGui::GetIO();
    static bool prevKeys[256] = { 0 };
    const bool menuOpen = TheMenu->GetActiveState();
    const bool rosterOpen = ChrSelImGui_IsOpen();
    const bool escMenuOpen = EscMenuImGui_IsOpen();
    BYTE keyboardState[256] = {};
    bool pressed[256] = {};
    if ((!menuOpen && !rosterOpen && !escMenuOpen) ||
        !CopyKeyboardSnapshot(keyboardState, pressed)) {
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
        memset(io.KeysDown, 0, sizeof(io.KeysDown));
        memset(prevKeys, 0, sizeof(prevKeys));
        io.KeyCtrl = io.KeyShift = io.KeyAlt = false;
        return;
    }

    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    static const int navigationKeys[] = {
        VK_TAB, VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, VK_PRIOR, VK_NEXT,
        VK_HOME, VK_END, VK_INSERT, VK_DELETE, VK_BACK, VK_SPACE,
        VK_RETURN, VK_ESCAPE, VK_CONTROL, VK_SHIFT, VK_MENU
    };
    if (!menuOpen)
        memset(io.KeysDown, 0, sizeof(io.KeysDown));
    const int lastKey = menuOpen ? 256 : (int)IM_ARRAYSIZE(navigationKeys);
    for (int keyIndex = 0; keyIndex < lastKey; ++keyIndex)
    {
        const int vk = menuOpen ? keyIndex : navigationKeys[keyIndex];
        const bool isDown = (keyboardState[vk] & 0x80) != 0 || pressed[vk];
        const bool wasDown = prevKeys[vk];
        prevKeys[vk] = isDown;
        io.KeysDown[vk] = isDown;

        if (menuOpen && (pressed[vk] || (isDown && !wasDown)))
        {
            WCHAR wchar[4] = { 0 };
            if (ToUnicode(vk, MapVirtualKey(vk, MAPVK_VK_TO_VSC),
                          keyboardState, wchar, 4, 0) > 0)
            {
                for (int i = 0; wchar[i] != 0 && i < 4; i++)
                {
                    if (wchar[i] >= 32 && wchar[i] != 127)
                    {
                        ImGui_ImplWin32_WndProcHandler(window, WM_CHAR, wchar[i], 0);
                    }
                }
            }
        }
    }
    io.KeyCtrl = io.KeysDown[VK_CONTROL];
    io.KeyShift = io.KeysDown[VK_SHIFT];
    io.KeyAlt = io.KeysDown[VK_MENU];
}


void InitImGui(LPDIRECT3DDEVICE9 pDevice)
{
	// Counted with the rest of the mod's memory (the memory line).
	ImGui::SetAllocatorFunctions(
		[](size_t size, void*) { return ModHeap_Alloc(size); },
		[](void* block, void*) { ModHeap_Free(block); });
	ImGui::CreateContext();
	BootTimer_Stamp("ImGui context created");
	ImGuiIO& io = ImGui::GetIO();
	io.ConfigFlags = ImGuiConfigFlags_NoMouseCursorChange;
	ImGui_ImplWin32_Init(window);
	BootTimer_Stamp("ImGui Win32 backend initialized");
	ImGui_ImplDX9_Init(pDevice);
	BootTimer_Stamp("ImGui DX9 backend initialized");

	ImGuiStyle* style = &ImGui::GetStyle();
	style->WindowRounding = 6.0f;
	style->ItemSpacing = ImVec2(7, 5.5);
	style->FrameRounding = 2.0f;
	style->FramePadding = ImVec2(6, 4.25);

	// Load a Japanese-capable font so Shift-JIS property names render correctly.
	// Try loading a system font first, fall back to the embedded Shinonome font.
	io.Fonts->AddFontDefault();

	{
		ImFontConfig fontConfig;
		fontConfig.MergeMode = true;
		
fontConfig.OversampleH    = 1;
fontConfig.OversampleV    = 1;
fontConfig.PixelSnapH     = true;
fontConfig.RasterizerMultiply = 1.0f;
fontConfig.SizePixels     = 12.0f; // use exact integer sizes: 9, 10, 12, 14, 16...

		const ImWchar* jpRange = io.Fonts->GetGlyphRangesJapanese();

		BootTimer_Stamp("Loading msgothic.ttc");
		ImFont* jpFont = io.Fonts->AddFontFromFileTTF(
			"C:\\Windows\\Fonts\\msgothic.ttc", 12.0f, &fontConfig, jpRange);
		BootTimer_Stamp("Loaded msgothic.ttc");
		if (jpFont) {
			io.Fonts->Build();
			BootTimer_Stamp("Built Japanese font atlas");
			HookLog("InitImGui: merged msgothic.ttc Japanese glyphs\n");
		} else {
			io.Fonts->Build();
			BootTimer_Stamp("Built default font atlas");
			HookLog("InitImGui: WARNING - no Japanese font available\n");
		}
	}
}

// The game's own shutdown has been seen to hang after the window is closed
// (reported on Linux/Proton: music stops, the process never ends). Nothing is
// worth waiting for by then: the network is already closed and the log written.
static DWORD WINAPI ExitWatchdogThread(LPVOID)
{
	Sleep(10000);
	HookLogTryWriteFatal("UMVC3Hook: the game did not finish closing within 10 s; ending the process\n");
	TerminateProcess(GetCurrentProcess(), 0);
	return 0;
}

static void StartExitWatchdog()
{
	static volatile LONG started = 0;
	if (InterlockedExchange(&started, 1) != 0)
		return;
	HookLogTryWriteFatal("UMVC3Hook: window closing; exit watchdog armed\n");
	if (HANDLE thread = CreateThread(nullptr, 0, ExitWatchdogThread, nullptr, 0, nullptr))
		CloseHandle(thread);
}

static BOOL WINAPI ConsoleControlHandler(DWORD controlType)
{
	switch (controlType)
	{
	case CTRL_CLOSE_EVENT:
		PrepareForGameExit();
		return TRUE;
	case CTRL_LOGOFF_EVENT:
	case CTRL_SHUTDOWN_EVENT:
		DisableReturnToLaunchMenuOnExit();
		CleanupNetworkOnExit();
		HookLogFlush();
		return TRUE;
	default:
		return FALSE;
	}
}

LRESULT __stdcall WndProc(const HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    if (uMsg == WM_QUERYENDSESSION)
        DisableReturnToLaunchMenuOnExit();
    if (uMsg == WM_CLOSE || uMsg == WM_DESTROY) {
        PrepareForGameExit();
        HookLogUploadOnExit();
        StartExitWatchdog();
        // The game's WM_CLOSE handler calls through sMain without checking it,
        // and its shutdown loop still dispatches messages after sMain is
        // destroyed (sApp__execute, 0x14051DA70). A second click on the close
        // button lands there: the read of address 0 at umvc3.exe+0x51C50B.
        if (uMsg == WM_CLOSE && *(void**)_addr(0x140E177E8) == nullptr)
            return 0;
    }
    else if (uMsg == WM_ENDSESSION && wParam != FALSE) {
        CleanupNetworkOnExit();
        HookLogFlush();
    }

    switch (uMsg)
    {
    case WM_KILLFOCUS:
        TheMenu->m_bIsFocused = false;
        break;
    case WM_SETFOCUS:
        TheMenu->m_bIsFocused = true;
        break;
    default:
        break;
    }

    // Typed text for the native lobby's name and chat fields, and the input
    // method that goes with them (attached only while one is open).
    LRESULT imeResult = 0;
    if (lobby::Ime_WindowMessage(hWnd, uMsg, wParam, &lParam, LobbyFlow_WantsText(), &imeResult))
        return imeResult;

    const bool keyboardMessage = uMsg == WM_KEYDOWN || uMsg == WM_KEYUP ||
        uMsg == WM_CHAR || uMsg == WM_SYSKEYDOWN || uMsg == WM_SYSKEYUP;
    const bool keyboardOverlayOpen = TheMenu->GetActiveState() ||
        ChrSelImGui_IsOpen() || EscMenuImGui_IsOpen();
    // Mouse input is always useful; keyboard input is scoped to interactive UI.
    if (ImGui::GetCurrentContext() != nullptr &&
        (!keyboardMessage || keyboardOverlayOpen))
        ImGui_ImplWin32_WndProcHandler(hWnd, uMsg, wParam, lParam);

    if (TheMenu->GetActiveState() || EscMenuImGui_IsOpen())
    {
        // Intercept keyboard Raw Input while menu is open so key presses do not trigger game actions
        if (uMsg == WM_INPUT) {
            RAWINPUT raw = {};
            UINT size = sizeof(raw);
            const UINT received = GetRawInputData((HRAWINPUT)lParam, RID_INPUT,
                &raw, &size, sizeof(RAWINPUTHEADER));
            if (received != (UINT)-1 && received >= sizeof(RAWINPUTHEADER) &&
                raw.header.dwType == RIM_TYPEKEYBOARD)
                return DefWindowProcW(hWnd, uMsg, wParam, lParam);
        }

        // Suppress legacy keyboard events to ensure menu typing doesn't bleed into game operations
        if (uMsg == WM_KEYDOWN || uMsg == WM_KEYUP || uMsg == WM_CHAR ||
            uMsg == WM_SYSKEYDOWN || uMsg == WM_SYSKEYUP)
        {
            return 0; // Swallow event
        }
    }

    // F10 can be a hotkey. Windows would open the window's menu with it, and
    // this thread, which Steam's callbacks run on, would wait in there.
    if ((uMsg == WM_SYSKEYDOWN || uMsg == WM_SYSKEYUP) && wParam == VK_F10)
        return 0;

    return CallWindowProc(oWndProc, hWnd, uMsg, wParam, lParam);
}
bool init = false;
bool first_msg = true;
static volatile LONG g_endSceneOverlayInFlight = 0;
static volatile LONG g_firstD3D9CreateSeen = 0;
static volatile LONG g_firstD3D9EndSceneSeen = 0;
static std::atomic<bool> g_serializeD3D9CreateDevice { false };
static bool g_borderlessPresentationRequested = false;
static HWND g_d3d9FocusWindow = nullptr;
static UINT g_borderlessBackBufferWidth = 0;
static UINT g_borderlessBackBufferHeight = 0;
static void PositionDualTrainingWindow(HWND hwnd)
{
	const int corner = g_windowCorner.exchange(0);
	if (!corner)
		return;
	RECT rect;
	if (!GetWindowRect(hwnd, &rect))
		return;
	const int w = rect.right - rect.left;
	const int h = rect.bottom - rect.top;
	const int x = corner == 1 ? GetSystemMetrics(SM_CXSCREEN) - w : 0;
	const int y = corner == 1 ? 0 : GetSystemMetrics(SM_CYSCREEN) - h;
	SetWindowPos(hwnd, nullptr, x, y, 0, 0,
		SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void MatchImGuiToRenderTarget(LPDIRECT3DDEVICE9 device)
{
	IDirect3DSurface9* renderTarget = nullptr;
	if (FAILED(device->GetRenderTarget(0, &renderTarget)) || !renderTarget)
		return;

	D3DSURFACE_DESC desc = {};
	const HRESULT descResult = renderTarget->GetDesc(&desc);
	renderTarget->Release();
	if (FAILED(descResult) || !desc.Width || !desc.Height)
		return;

	ImGuiIO& io = ImGui::GetIO();
	const ImVec2 clientSize = io.DisplaySize;
	if (clientSize.x <= 0.0f || clientSize.y <= 0.0f)
		return;

	// Borderless presentation may stretch a game-resolution back buffer to a
	// monitor-sized client area. ImGui renders into that back buffer, so use its
	// coordinate space rather than the Win32 client dimensions.
	if (io.MousePos.x >= 0.0f && io.MousePos.y >= 0.0f) {
		io.MousePos.x *= (float)desc.Width / clientSize.x;
		io.MousePos.y *= (float)desc.Height / clientSize.y;
	}
	io.DisplaySize = ImVec2((float)desc.Width, (float)desc.Height);
}

void PrepareD3D9PresentationParameters(
	D3DPRESENT_PARAMETERS* parameters, const char* operation)
{
	if (!parameters)
		return;

	const UINT interval = IsLaunchVsyncEnabled()
		? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE;
	if (parameters->PresentationInterval != interval) {
		HookLog("D3D9: applying launcher VSync %s for %s (interval=0x%08X -> 0x%08X)\n",
			IsLaunchVsyncEnabled() ? "ON" : "OFF", operation,
			parameters->PresentationInterval, interval);
		parameters->PresentationInterval = interval;
	}

	// This is the requested logical mode, not a sticky "ever fullscreen" flag.
	// Native windowed transitions restore their own window style after Reset.
	g_borderlessPresentationRequested = !parameters->Windowed;
	g_borderlessBackBufferWidth = parameters->BackBufferWidth;
	g_borderlessBackBufferHeight = parameters->BackBufferHeight;
	if (parameters->Windowed)
		return;

	parameters->Windowed = TRUE;
	parameters->FullScreen_RefreshRateInHz = 0;
	// Once for each kind of request and interval: every graphics transition
	// asks again, the same way.
	static char loggedOperation[64] = {};
	static UINT loggedInterval = ~0u;
	if (strncmp(loggedOperation, operation, sizeof(loggedOperation) - 1) != 0 ||
		loggedInterval != parameters->PresentationInterval) {
		strncpy(loggedOperation, operation, sizeof(loggedOperation) - 1);
		loggedInterval = parameters->PresentationInterval;
		HookLog("D3D9: converted fullscreen %s to windowed borderless "
			"(interval=0x%08X)\n",
			operation,
			parameters->PresentationInterval);
	}
}

void PrepareD3D9NativeCreate(HWND focusWindow, D3DPRESENT_PARAMETERS* parameters)
{
	g_d3d9FocusWindow = focusWindow ? focusWindow : parameters->hDeviceWindow;
	PrepareD3D9PresentationParameters(parameters, "CreateDevice");
}

bool D3D9LogicalFullscreenRequested() { return g_borderlessPresentationRequested; }
bool D3D9BorderlessOnly() { return g_serializeD3D9CreateDevice; }

// The game opens its window where it last closed ([Window] MainX/MainY in its
// config.ini) and never checks that a monitor is still there: with a second
// monitor turned off since, only the taskbar button was to be seen
// (2026-12-29). A window whose title bar can be reached is left alone.
static void BringWindowOnScreen(HWND hwnd)
{
	RECT rect = {};
	if (IsIconic(hwnd) || !GetWindowRect(hwnd, &rect))
		return;
	// The middle of the title bar, less its ends: a sliver at a monitor's
	// edge is not enough to drag the window by.
	const LONG titleY = rect.top + GetSystemMetrics(SM_CYFIXEDFRAME) +
		GetSystemMetrics(SM_CYCAPTION) / 2;
	const RECT title = { rect.left + 64, titleY, rect.right - 64, titleY + 1 };
	if (MonitorFromRect(&title, MONITOR_DEFAULTTONULL))
		return;

	MONITORINFO info = { sizeof(info) };
	if (!GetMonitorInfoA(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &info))
		return;
	const RECT& work = info.rcWork;
	const LONG width = rect.right - rect.left, height = rect.bottom - rect.top;
	// One larger than the screen keeps its top left corner, and title bar, on it.
	const LONG spareX = work.right - work.left - width, spareY = work.bottom - work.top - height;
	const LONG x = work.left + (spareX > 0 ? spareX / 2 : 0);
	const LONG y = work.top + (spareY > 0 ? spareY / 2 : 0);
	const BOOL moved = SetWindowPos(hwnd, nullptr, x, y, 0, 0,
		SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	HookLog("D3D9: window was off screen at %ld,%ld size=%ldx%ld; %s %ld,%ld\n",
		rect.left, rect.top, width, height, moved ? "moved to" : "could not move it to", x, y);
}

// After every graphics transition, the start-up one included.
void ApplyD3D9BorderlessWindow()
{
	if (!g_d3d9FocusWindow)
		return;
	if (!g_borderlessPresentationRequested) {
		BringWindowOnScreen(g_d3d9FocusWindow);
		return;
	}
	// In fullscreen the window is Direct3D's to place.
	if (D3D9Ex_Fullscreen())
		return;

	HMONITOR monitor = MonitorFromWindow(
		g_d3d9FocusWindow, MONITOR_DEFAULTTONEAREST);
	MONITORINFO info = { sizeof(info) };
	if (!monitor || !GetMonitorInfoA(monitor, &info))
		return;

	const LONG_PTR oldStyle = GetWindowLongPtrA(g_d3d9FocusWindow, GWL_STYLE);
	LONG_PTR style = oldStyle;
	style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX |
		WS_MAXIMIZEBOX | WS_SYSMENU);
	style |= WS_POPUP;

	const LONG_PTR oldExStyle = GetWindowLongPtrA(g_d3d9FocusWindow, GWL_EXSTYLE);
	LONG_PTR exStyle = oldExStyle;
	exStyle &= ~(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE |
		WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);

	const RECT& rect = info.rcMonitor;
	int x = rect.left;
	int y = rect.top;
	int width = rect.right - rect.left;
	int height = rect.bottom - rect.top;
	if (g_serializeD3D9CreateDevice &&
		g_borderlessBackBufferWidth && g_borderlessBackBufferHeight) {
		width = (int)g_borderlessBackBufferWidth;
		height = (int)g_borderlessBackBufferHeight;
		if (g_windowCorner == 1)
			x = rect.right - width;
		else if (g_windowCorner == 2)
			y = rect.bottom - height;
	}

	// Already borderless and in place: leave the window alone. This runs
	// again after the start-up Reset, when the first Present may still be
	// in flight on DXVK's submit thread; reconfiguring the window under it
	// left vkQueuePresentKHR blocked for good (Proton, 2026-11-20), and the
	// game thread then waited forever on its first buffer lock.
	RECT current = {};
	if (style == oldStyle && exStyle == oldExStyle &&
		GetWindowRect(g_d3d9FocusWindow, &current) &&
		current.left == x && current.top == y &&
		current.right - current.left == width && current.bottom - current.top == height) {
		return;
	}

	if (style != oldStyle)
		SetWindowLongPtrA(g_d3d9FocusWindow, GWL_STYLE, style);
	if (exStyle != oldExStyle)
		SetWindowLongPtrA(g_d3d9FocusWindow, GWL_EXSTYLE, exStyle);
	SetWindowPos(g_d3d9FocusWindow, HWND_TOP,
		x, y, width, height,
		SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	HookLog("D3D9: applied borderless window position=%d,%d size=%dx%d\n",
		x, y, width, height);
}

static bool OverlayFrameDue()
{
	// Called under g_endSceneOverlayInFlight, including during frozen-frame renders.
	static ULONGLONG nextFrame = 0;
	// Scaled milliseconds preserve 60 Hz instead of rounding the period to 16 or 17 ms.
	const ULONGLONG now = GetTickCount64() * 60;
	if (now < nextFrame)
		return false;
	// Carry one frame of timing jitter; discard long stalls rather than accumulating work.
	if (!nextFrame || now - nextFrame >= 2000)
		nextFrame = now;
	nextFrame += 1000;
	return true;
}

long __stdcall hkEndScene(LPDIRECT3DDEVICE9 pDevice)
{
	// Another overlay's EndScene inside Present (Steam's). Ours is in the
	// picture already; drawn again here, it came out at the monitor's size or
	// the picture's by turns, and flickered (1600x900 on 1080p, 2026-12-29).
	if (D3D9Ex_PresentingPicture())
		return oEndScene(pDevice);
	// The overlay below saves and restores device state behind the constant
	// hooks; start the next frame's constants from scratch.
	ShaderConstants_Forget();
	if (InterlockedCompareExchange(&g_firstD3D9EndSceneSeen, 1, 0) == 0) {
		BootTimer_Stamp("First D3D9 EndScene");
		D3D9ResetDiagnostics_StartStartupWatchdog();
	}
	// Dear ImGui owns one process-global context and cannot tolerate concurrent
	// or reentrant EndScene callbacks mutating its current-window stack.
	if (InterlockedCompareExchange(&g_endSceneOverlayInFlight, 1, 0) != 0)
		return oEndScene(pDevice);
	if (!OverlayFrameDue()) {
		// Each back buffer needs the overlay, even when its UI/input state is unchanged.
		if (init && D3D9Reset_BeginOverlay(pDevice)) {
			if (ImGui::GetCurrentContext() && ImGui::GetIO().Fonts->TexID) {
				ImDrawData* drawData = ImGui::GetDrawData();
				if (drawData && drawData->Valid) {
					ImGui_ImplDX9_RenderDrawData(drawData);
				}
			}
			D3D9Reset_EndOverlay();
		}
		InterlockedExchange(&g_endSceneOverlayInFlight, 0);
		return oEndScene(pDevice);
	}
	LagDiagnosticScope sceneDiagnostic(LagMetric::EndScene);
	LagDiagnosticScope overlayDiagnostic(LagMetric::OverlaySetup);
	bool overlayReady;
	{
		LagDiagnosticScope diagnostic(LagMetric::OverlayAdmission);
		overlayReady = D3D9Reset_BeginOverlay(pDevice);
	}
	if (!overlayReady) {
		InterlockedExchange(&g_endSceneOverlayInFlight, 0);
		return oEndScene(pDevice);
	}

	//Exception_UpdateTestHotkey();

	if (!init)
	{
		LagDiagnosticScope diagnostic(LagMetric::OverlayInit);
		HookLog("D3D9: initializing overlay after native renderer readiness\n");

		D3DDEVICE_CREATION_PARAMETERS params = {};
		if (FAILED(pDevice->GetCreationParameters(&params))) {
			D3D9Reset_EndOverlay();
			InterlockedExchange(&g_endSceneOverlayInFlight, 0);
			return oEndScene(pDevice);
		}
		window = params.hFocusWindow;
		g_d3d9FocusWindow = window;
		// Window changes may synchronously dispatch to the UI thread. Do not
		// make that thread wait for a device lock while we wait for its window.
		D3D9Reset_EndOverlay();
		ApplyD3D9BorderlessWindow();

		PositionDualTrainingWindow(window);

		if (!oWndProc)
			oWndProc = (WNDPROC)SetWindowLongPtr(window, GWLP_WNDPROC, (LONG_PTR)WndProc);
		if (!D3D9Reset_BeginOverlay(pDevice)) {
			InterlockedExchange(&g_endSceneOverlayInFlight, 0);
			return oEndScene(pDevice);
		}
		InitImGui(pDevice);
		if (ImGui_ImplDX9_CreateDeviceObjects())
			BootTimer_Stamp("Created ImGui font/device resources");
		FrameStepper_SetDevice(pDevice);
		init = true;
		D3D9ResetDiagnostics_CompleteStartup();
		BootTimer_Stamp("Initialized ImGui overlay");
	}
	// Build the font/device resources behind the launcher, but do not let the
	// overlay consume launcher-owned settings or uninitialized gameplay hooks.
	if (!g_launchSetupComplete.load(std::memory_order_acquire)) {
		D3D9Reset_EndOverlay();
		const long result = oEndScene(pDevice);
		InterlockedExchange(&g_endSceneOverlayInFlight, 0);
		return result;
	}
	static bool bootTimingComplete = false;
	if (!bootTimingComplete) {
		BootTimer_Dump();
		bootTimingComplete = true;
	}

	// Capture the current back buffer if a snapshot was requested (pause / advance)
	{
		LagDiagnosticScope diagnostic(LagMetric::OverlayCapture);
		FrameStepper_Capture(pDevice);
		diagnostic.Next(LagMetric::OverlayKeyboardUpdate);
		UpdateKeyboardState();
		diagnostic.Next(LagMetric::OverlayDx9Frame);
		ImGui_ImplDX9_NewFrame();
		diagnostic.Next(LagMetric::OverlayWin32Frame);
		ImGui_ImplWin32_NewFrame();
		diagnostic.Next(LagMetric::OverlayRenderTarget);
		MatchImGuiToRenderTarget(pDevice);
		// Publish the shared keyboard snapshot before ImGui consumes this frame's input.
		diagnostic.Next(LagMetric::OverlayKeyboardPoll);
		PollKeyboardDirectly();
		EscMenuImGui_FeedGamepad();
		diagnostic.Next(LagMetric::OverlayImGuiFrame);
		ImGui::NewFrame();
	}
	ImGui::GetIO().MouseDrawCursor = false;
	overlayDiagnostic.Next(LagMetric::OverlayLogic);

	// Process menu logic, notifications, frame stepper, and freecam
	// (formerly in a separate HookUpdate thread with Sleep(1))
	EscMenuImGui_Update();
	UMVC3Hooks::HookProcessStuff();

	if (first_msg)
	{
		Notifications->SetNotificationTime(5500);
		Notifications->PushNotification("Timestone %s is running!", UMVC3HOOK_VERSION);
		first_msg = false;
		
	}
	if (Netplay_TakePlayerDisconnectNotice())
	{
		FrameStepper_ShowOpponentDisconnected();
	}
	extern void ChrSelImGui_Draw();
	overlayDiagnostic.Finish();
	{
		LagDiagnosticScope diagnostic(LagMetric::StatusHud);
		FrameStepper_Draw();
	}
	{
		LagDiagnosticScope diagnostic(LagMetric::CharacterHud);
		ChrSelImGui_Draw();
	}
	{
		LagDiagnosticScope diagnostic(LagMetric::EscapeHud);
		EscMenuImGui_Draw();
	}
	Replay_DrawOverlay();
	LobbyFlow_DrawOverlay();
	LiveBenchmark_Draw();

	if (TheMenu->GetActiveState())
	{
		TheMenu->Draw();
	}

	Notifications->Draw();

	ImGui::EndFrame();

	{
		LagDiagnosticScope diagnostic(LagMetric::ImGuiFinalize);
		ImGui::Render();
	}
	{
		LagDiagnosticScope diagnostic(LagMetric::ImGuiSubmit);
		ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
	}

	D3D9Reset_EndOverlay();
	const long result = oEndScene(pDevice);
	InterlockedExchange(&g_endSceneOverlayInFlight, 0);
	return result;
}

static bool SpawnDualTrainingClient()
{
	if (!g_dualSpawnPending.exchange(false, std::memory_order_acq_rel))
		return false;

	const LaunchDialogConfig& dlgCfg = GetLaunchDialogConfig();
	ENetHost* server = dlgCfg.enetHost;
	if (!server) {
		HookLog("UMVC3Hook: Dual training - host disappeared before client spawn\n");
		g_dualConnectionFailed.store(true, std::memory_order_release);
		return false;
	}

	// Process initialization can overlap. The child's hooked CreateDevice waits
	// for the host's real device before entering the serialized driver call.
	wchar_t exePath[MAX_PATH];
	GetModuleFileNameW(NULL, exePath, MAX_PATH);

	wchar_t wIp[64];
	MultiByteToWideChar(CP_ACP, 0, dlgCfg.hostIp, -1, wIp, 64);

	const wchar_t* cpuArg = TrainingBoot_GetCpuMode() == TRAINING_CPU_BOTH
		? L" -training-cpus"
		: TrainingBoot_GetCpuMode() == TRAINING_CPU_P2_ONLY
			? L" -training-p2-cpu" : L"";
	wchar_t frameLimitArg[64] = {};
	if (g_trainingFrameLimit > 0) {
		swprintf(frameLimitArg, std::size(frameLimitArg),
			L" -training-frame-limit=%d", g_trainingFrameLimit);
	}
	wchar_t autoTestArgs[768] = {};
	if (IsAutoTestLaunchEnabled()) {
		wcscpy(autoTestArgs, L" -autotest-client");
		const wchar_t* commandLine = GetCommandLineW();
		const struct { const wchar_t* source; const wchar_t* forwarded; } options[] = {
			{L"-autotest=", L"-autotest-case-character="},
			{L"-autotest-moves=", L"-autotest-case-moves="},
		};
		for (const auto& option : options) {
			const wchar_t* match = wcsstr(commandLine, option.source);
			if (!match)
				continue;
			const bool quotedArgument = match > commandLine && match[-1] == L'"';
			const wchar_t* value = match + wcslen(option.source);
			const bool quotedValue = *value == L'"';
			if (quotedValue)
				++value;
			const wchar_t* end = value;
			while (*end && *end != L'"' &&
				(quotedArgument || quotedValue || *end != L' '))
				++end;
			size_t used = wcslen(autoTestArgs);
			swprintf(autoTestArgs + used,
				std::size(autoTestArgs) - used, L" %ls\"%.*ls\"",
				option.forwarded, (int)(end - value), value);
		}
	}
	wchar_t spawnCmd[MAX_PATH + 896];
	swprintf(spawnCmd, std::size(spawnCmd),
		L"\"%ls\" -training%ls%ls%ls%ls -connect=%ls:%d",
		exePath, cpuArg, frameLimitArg, autoTestArgs,
		g_disableDesyncPause ? L" -no-desync-pause" : L"", wIp, dlgCfg.hostPort);

	STARTUPINFOW si = { sizeof(si) };
	PROCESS_INFORMATION pi;
	if (CreateProcessW(exePath, spawnCmd, NULL, NULL, FALSE,
		CREATE_NEW_CONSOLE, NULL, NULL, &si, &pi)) {
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		HookLog("UMVC3Hook: Spawned second instance after host D3D9 initialization "
			"(cpuMode=%d frameLimit=%d connect=%s:%d)\n",
			(int)TrainingBoot_GetCpuMode(), g_trainingFrameLimit,
			dlgCfg.hostIp, dlgCfg.hostPort);
	}
	else {
		HookLog("UMVC3Hook: Failed to spawn second instance (error %lu)\n", GetLastError());
		g_dualConnectionFailed.store(true, std::memory_order_release);
		return false;
	}
	g_dualClientSpawned.store(true, std::memory_order_release);
	return true;
}

static void WaitForDualTrainingClient()
{
	if (!g_dualClientSpawned.load(std::memory_order_acquire))
		return;

	const LaunchDialogConfig& dlgCfg = GetLaunchDialogConfig();
	ENetHost* server = dlgCfg.enetHost;
	if (!server) {
		g_dualConnectionFailed.store(true, std::memory_order_release);
		return;
	}

	// Keep the existing launch handshake, but run it after the graphics race
	// has been eliminated and outside DllMain.
	ENetEvent event;
	const ULONGLONG started = GetTickCount64();
	while (GetTickCount64() - started < 15000) {
		int result = enet_host_service(server, &event, 100);
		if (result > 0) {
			if (event.type == ENET_EVENT_TYPE_CONNECT) {
				event.peer->data = (void*)"connected";
				// Stop touching ENet before publishing ownership to the game thread.
				g_dualConnectedPeer.store(event.peer, std::memory_order_release);
				return;
			}
			else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
				enet_packet_destroy(event.packet);
			}
			else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
				break;
			}
		}
		else if (result < 0) {
			break;
		}
	}
	HookLog("UMVC3Hook: Dual training - connection failed or timed out (15s)\n");
	g_dualConnectionFailed.store(true, std::memory_order_release);
}

void UpdateLaunchNetworkConnection()
{
	if (g_dualConnectionFailed.load(std::memory_order_acquire)) {
		TrainingBoot_FailNetwork("dual-training client could not connect");
		return;
	}
	ENetPeer* peer = g_dualConnectedPeer.exchange(nullptr, std::memory_order_acquire);
	if (!peer)
		return;
	SetNetworkHandles(GetLaunchDialogConfig().enetHost, peer);
	SendTrainingLaunchPacket();
	FrameStepper_InitNetplay();
	if (!Netplay_IsActive()) {
		TrainingBoot_FailNetwork("could not start dual-training netplay");
		return;
	}
	HookLog("UMVC3Hook: Dual training - 2nd instance connected; game-thread netplay handoff complete\n");
}

// Native D3D9 device creation is a process-wide driver operation under
// Wine/Proton.  Serialize only that operation across the host and child so
// dual training can start immediately without reintroducing the rare startup
// D3DERR_NOTAVAILABLE race.
using Direct3D9CreateDeviceFn = HRESULT (WINAPI*)(
	IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
	D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
using Direct3D9GetAdapterModeCountFn = UINT (WINAPI*)(
	IDirect3D9*, UINT, D3DFORMAT);
using Direct3DCreate9Fn = IDirect3D9* (WINAPI*)(UINT);

static Direct3D9CreateDeviceFn g_originalD3D9CreateDevice = nullptr;
static Direct3D9GetAdapterModeCountFn g_originalD3D9GetAdapterModeCount = nullptr;
static Direct3DCreate9Fn g_originalDirect3DCreate9 = nullptr;
static HANDLE g_d3d9CreateDeviceMutex = nullptr;

static UINT WINAPI HookD3D9GetAdapterModeCount(
	IDirect3D9* d3d9, UINT adapter, D3DFORMAT format)
{
	const UINT count = g_originalD3D9GetAdapterModeCount
		? g_originalD3D9GetAdapterModeCount(d3d9, adapter, format) : 0;
	HookLog("D3D9: GetAdapterModeCount adapter=%u format=%u reported=%u\n",
		adapter, (UINT)format, count);
	constexpr UINT kGameModeCapacity = 256;
	if (count > kGameModeCapacity) {
		static volatile LONG logged = 0;
		if (InterlockedCompareExchange(&logged, 1, 0) == 0) {
			HookLog("D3D9: clamped adapter mode count from %u to %u "
				"(prevented sRender mode-list overflow)\n",
				count, kGameModeCapacity);
		}
		return kGameModeCapacity;
	}
	return count;
}

static HANDLE GetD3D9CreateDeviceMutex()
{
	HANDLE mutex = g_d3d9CreateDeviceMutex;
	if (mutex)
		return mutex;

	HANDLE candidate = CreateMutexA(nullptr, FALSE,
		"Local\\Timestone_D3D9CreateDevice");
	if (!candidate)
		return nullptr;

	PVOID previous = InterlockedCompareExchangePointer(
		reinterpret_cast<PVOID volatile*>(&g_d3d9CreateDeviceMutex),
		candidate, nullptr);
	if (previous) {
		CloseHandle(candidate);
		return reinterpret_cast<HANDLE>(previous);
	}
	return candidate;
}

static HANDLE GetDualHostDeviceReadyEvent()
{
	HANDLE event = g_dualHostDeviceReadyEvent;
	if (event)
		return event;

	const int port = g_autoConnectPort > 0
		? g_autoConnectPort : GetLaunchDialogConfig().hostPort;
	char name[64] = {};
	snprintf(name, sizeof(name), "Local\\Timestone_D3D9HostReady_%d", port);
	HANDLE candidate = CreateEventA(nullptr, TRUE, FALSE, name);
	if (!candidate)
		return nullptr;

	PVOID previous = InterlockedCompareExchangePointer(
		reinterpret_cast<PVOID volatile*>(&g_dualHostDeviceReadyEvent),
		candidate, nullptr);
	if (previous) {
		CloseHandle(candidate);
		return reinterpret_cast<HANDLE>(previous);
	}
	return candidate;
}

static HRESULT CreateD3D9Device(
	IDirect3D9* core, UINT adapter, D3DDEVTYPE type, HWND window, DWORD behavior,
	D3DPRESENT_PARAMETERS* parameters, IDirect3DDevice9** output)
{
	if (D3D9Ex_Enabled() && D3D9Reset_IsNativeCreation(output))
		return D3D9Ex_Create(adapter, type, window, behavior, parameters, output);
	return g_originalD3D9CreateDevice(core, adapter, type, window, behavior, parameters, output);
}

static HRESULT WINAPI HookD3D9CreateDevice(
	IDirect3D9* d3d9,
	UINT adapter,
	D3DDEVTYPE deviceType,
	HWND focusWindow,
	DWORD behaviorFlags,
	D3DPRESENT_PARAMETERS* presentationParameters,
	IDirect3DDevice9** returnedDevice)
{
	if (!g_originalD3D9CreateDevice)
		return D3DERR_DRIVERINTERNALERROR;
	const bool firstCreate =
		InterlockedCompareExchange(&g_firstD3D9CreateSeen, 1, 0) == 0;
	if (firstCreate)
		BootTimer_Stamp("First D3D9 CreateDevice entered");
	// Device ownership/window policy is handled by the native UI creation job.
	// This shared COM hook may also see overlay/helper devices.
	const D3DPRESENT_PARAMETERS requested = presentationParameters
		? *presentationParameters : D3DPRESENT_PARAMETERS{};
	if (presentationParameters) {
		/// TRACE LOG
		HookLog("D3D9: CreateDevice params adapter=%u deviceType=%u focusWindow=%p "
			"behavior=0x%08X bb=%ux%u format=%u count=%u ms=%u quality=%u "
			"swap=%u hwnd=%p windowed=%d autoDepth=%d depthFormat=%u "
			"flags=0x%08X refresh=%u interval=0x%08X\n",
			adapter, (UINT)deviceType, focusWindow, behaviorFlags,
			presentationParameters->BackBufferWidth,
			presentationParameters->BackBufferHeight,
			(UINT)presentationParameters->BackBufferFormat,
			presentationParameters->BackBufferCount,
			(UINT)presentationParameters->MultiSampleType,
			presentationParameters->MultiSampleQuality,
			(UINT)presentationParameters->SwapEffect,
			presentationParameters->hDeviceWindow,
			presentationParameters->Windowed,
			presentationParameters->EnableAutoDepthStencil,
			(UINT)presentationParameters->AutoDepthStencilFormat,
			presentationParameters->Flags,
			presentationParameters->FullScreen_RefreshRateInHz,
			presentationParameters->PresentationInterval);
	} else {
		HookLog("D3D9: CreateDevice params adapter=%u presentationParameters=<null>\n",
			adapter);
	}

	if (!g_serializeD3D9CreateDevice) {
		const HRESULT result = CreateD3D9Device(
			d3d9, adapter, deviceType, focusWindow, behaviorFlags,
			presentationParameters, returnedDevice);
		if (firstCreate)
			BootTimer_Stamp("First D3D9 CreateDevice returned");
		HookLog("D3D9: CreateDevice returned 0x%08X device=%p\n",
			(uint32_t)result, returnedDevice ? *returnedDevice : nullptr);
		return result;
	}

	// Let both processes initialize in parallel, but never let the spawned
	// client win the actual driver-device race against its host.
	if (g_autoConnectPort != 0) {
		HANDLE hostReady = GetDualHostDeviceReadyEvent();
		if (hostReady && WaitForSingleObject(hostReady, 15000) != WAIT_OBJECT_0)
			HookLog("D3D9: timed out waiting for dual-training host device\n");
	}

	HANDLE mutex = GetD3D9CreateDeviceMutex();
	DWORD waitResult = mutex ? WaitForSingleObject(mutex, 5000) : WAIT_FAILED;
	const bool ownsMutex = waitResult == WAIT_OBJECT_0 ||
		waitResult == WAIT_ABANDONED;

	HRESULT result = E_FAIL;
	for (int attempt = 0; attempt < 8; ++attempt) {
		if (presentationParameters)
			*presentationParameters = requested;
		result = CreateD3D9Device(
			d3d9, adapter, deviceType, focusWindow, behaviorFlags,
			presentationParameters, returnedDevice);
		if (result != D3DERR_NOTAVAILABLE || attempt == 7)
			break;
		Sleep(25);
	}
	if (firstCreate)
		BootTimer_Stamp("First D3D9 CreateDevice returned");

	if (ownsMutex)
		ReleaseMutex(mutex);

	if (result == D3DERR_NOTAVAILABLE) {
		HookLog("D3D9: CreateDevice remained unavailable after retries\n");
	}
	HookLog("D3D9: CreateDevice returned 0x%08X device=%p\n",
		(uint32_t)result, returnedDevice ? *returnedDevice : nullptr);
	return result;
}

static void InstallD3D9CreateDeviceHook(IDirect3D9* d3d9)
{
	if (!d3d9)
		return;

	void** vtable = *(void***)d3d9;
	if (!vtable)
		return;

	if (!g_originalD3D9GetAdapterModeCount && vtable[6]) {
		MH_STATUS modeCountStatus = MethodHook_Create(
			vtable, 6, (LPVOID)&HookD3D9GetAdapterModeCount,
			(LPVOID*)&g_originalD3D9GetAdapterModeCount);
		if (modeCountStatus != MH_OK && modeCountStatus != MH_ERROR_ENABLED) {
			HookLog("D3D9: failed to hook IDirect3D9::GetAdapterModeCount (%d)\n",
				modeCountStatus);
		}
	}

	if (g_originalD3D9CreateDevice || !vtable[16])
		return;

	MH_STATUS status = MethodHook_Create(
		vtable, 16, (LPVOID)&HookD3D9CreateDevice,
		(LPVOID*)&g_originalD3D9CreateDevice);
	if (status != MH_OK && status != MH_ERROR_ENABLED) {
		HookLog("D3D9: failed to hook IDirect3D9::CreateDevice (%d)\n", status);
		return;
	}

	g_d3d9CreateDeviceHookReady.store(true, std::memory_order_release);
}

static IDirect3D9* WINAPI HookDirect3DCreate9(UINT sdkVersion)
{
	IDirect3D9* d3d9 = g_originalDirect3DCreate9
		? g_originalDirect3DCreate9(sdkVersion) : nullptr;
	InstallD3D9CreateDeviceHook(d3d9);
	return d3d9;
}

static void InstallD3D9Hooks()
{
	HMODULE d3d9Module = GetModuleHandleA("d3d9.dll");
	if (!d3d9Module)
		d3d9Module = LoadLibraryA("d3d9.dll");
	if (!d3d9Module) {
		HookLog("D3D9: d3d9.dll is not available for startup hook\n");
		return;
	}

	void* create9Address = (void*)GetProcAddress(d3d9Module, "Direct3DCreate9");
	if (!create9Address) {
		HookLog("D3D9: Direct3DCreate9 export is unavailable\n");
		return;
	}

	MH_STATUS status = MH_CreateHook(
		create9Address, (LPVOID)&HookDirect3DCreate9,
		(LPVOID*)&g_originalDirect3DCreate9);
	if (status == MH_OK) {
		status = MH_EnableHook(create9Address);
	}
	if (status != MH_OK && status != MH_ERROR_ALREADY_CREATED &&
		status != MH_ERROR_ENABLED) {
		// The probe below still reaches the interface's vtable, which is all
		// the device hooks need (on ARM64EC the export can be Arm code).
		HookLog("D3D9: failed to hook Direct3DCreate9 (%d)\n", status);
	}

	// Install the COM method hook before the game creates its first device.
	// This creates only the D3D9 interface and never a second device.
	Direct3DCreate9Fn create9 = g_originalDirect3DCreate9
		? g_originalDirect3DCreate9
		: (Direct3DCreate9Fn)create9Address;
	IDirect3D9* probe = create9(D3D_SDK_VERSION);
	InstallD3D9CreateDeviceHook(probe);
	if (probe)
		probe->Release();
}



DWORD WINAPI MainThread(LPVOID lpReserved)
{
	BootTimer_Stamp("MainThread start");
	Notifications->Init();

	bool attached = false;
	bool clientSpawned = false;
	bool setupComplete = false;

	do
	{
		// Reuse the engine's real D3D9 device. Kiero's normal initialization
		// creates a second device, which serializes with native driver startup.
		uint64_t render = *(uint64_t*)_addr(0x140E179A8);
		void* device = render ? *(void**)(render + 0xB0) : nullptr;
		setupComplete = g_launchSetupComplete.load(std::memory_order_acquire);
		if (setupComplete && device && GetLaunchOption() == LAUNCH_DUAL_TRAINING) {
			HANDLE hostReady = GetDualHostDeviceReadyEvent();
			if (hostReady)
				SetEvent(hostReady);
		}
		if (setupComplete && !clientSpawned &&
			g_dualSpawnPending.load(std::memory_order_acquire) &&
			(g_d3d9CreateDeviceHookReady.load(std::memory_order_acquire) || device)) {
			clientSpawned = SpawnDualTrainingClient();
		}
		if (device) {
			// EndScene only warms the overlay until the gameplay barrier opens.
			if (!attached && kiero::initFromD3D9Device(device) == kiero::Status::Success)
			{
				const kiero::Status::Enum endSceneStatus =
					kiero::bind(42, (void**)&oEndScene, (void*)hkEndScene);
				if (endSceneStatus != kiero::Status::Success) {
					HookLog("D3D9: failed to hook EndScene (%d); dual-training child not started\n",
						(int)endSceneStatus);
					return FALSE;
				}
				BootTimer_Stamp("Hooked engine D3D9 device");
				// The D3D9Ex backend already hooks Present on its device and
				// times it there; a second hook on the same function fails.
				if (LAG_BACKEND_TIMING_ENABLED &&
					!D3D9Ex_IsDevice(static_cast<IDirect3DDevice9*>(device))) {
					const auto status = kiero::bind(17, (void**)&oBackendPresent, (void*)hkBackendPresent);
					if (status != kiero::Status::Success)
						HookLog("Timing: backend Present hook failed (%d)\n", (int)status);
				}
				attached = true;
			}
		}
		if (!attached || !setupComplete)
		{
			Sleep(1);
		}
	} while (!attached || !setupComplete);
	WaitForDualTrainingClient();
	LagDiagnostics_RunWriter();
	return TRUE;
}

// MinHook trampoline for aTitleLogo__update (0x140217700)
typedef void(__fastcall* TitleLogoUpdate_t)(uintptr_t param_1);
static TitleLogoUpdate_t oTitleLogoUpdate = nullptr;

using AppSaveItems_t = void(__fastcall*)(uintptr_t);
static AppSaveItems_t oAppSaveItems = nullptr;
static WNDPROC oNativeWndProc = nullptr;

// Toggle sApp::mBackgroundMove (+0x38) so the game keeps processing in the background, without saving the override.
static void __fastcall Hook_appSaveItems(uintptr_t app)
{
	if (g_backgroundMoveOverridden)
		*(bool*)(app + 0x38) = g_savedBackgroundMove;
	oAppSaveItems(app);
	if (g_backgroundBootActive.load(std::memory_order_acquire)) {
		// mainThreadEntry loads and saves options before its first tick. Override
		// BackgroundMove AFTER that save, without persisting the temporary value.
		g_savedBackgroundMove = *(bool*)(app + 0x38);
		*(bool*)(app + 0x38) = true;
		g_backgroundMoveOverridden = true;
	}
}

static LRESULT CALLBACK Hook_nativeWndProc(HWND hwnd, UINT message,
	WPARAM wParam, LPARAM lParam)
{
	if (message == kRevealGameWindow) {
		ApplyD3D9BorderlessWindow();
		PositionDualTrainingWindow(hwnd);
		ShowWindow(hwnd, SW_SHOW);
		SetForegroundWindow(hwnd);
		return 0;
	}
	if (g_backgroundBootActive.load(std::memory_order_acquire)) {
		if (message == WM_WINDOWPOSCHANGING && lParam) {
			auto* position = reinterpret_cast<WINDOWPOS*>(lParam);
			position->flags &= ~SWP_SHOWWINDOW;
			position->flags |= SWP_NOACTIVATE | SWP_NOZORDER;
		}
		if (message == WM_MOUSEACTIVATE)
			return MA_NOACTIVATE;
	}
	return oNativeWndProc(hwnd, message, wParam, lParam);
}

static DWORD WINAPI LaunchMenuThread(LPVOID)
{
	const LaunchOption opt = ShowLaunchMenu();
	LaunchMusic_BeginFadeOut();
	HookLog("UMVC3Hook: Background launch menu returned option %d\n", (int)opt);
	if (opt == LAUNCH_CANCELLED) {
		Updater_StartCompleted(); // left by choice, not a failed start
		CleanupNetworkOnExit();
		HookLogFlush();
		ExitProcess(0);
	}
	g_backgroundLaunchOption = opt;
	// Publish the final roster and network handles only after the menu has
	// stopped using them. Native gameplay never reads a live UI configuration.
	g_launchSelectionReady.store(true, std::memory_order_release);
	// Also release startup when window creation failed and the menu fell back
	// to Normal Launch without ever showing a window.
	if (g_launchWindowShownEvent)
		SetEvent(g_launchWindowShownEvent);
	return 0;
}

void LaunchMenu_NotifyWindowShown()
{
	BootTimer_Stamp("Launch window shown");
	if (g_launchWindowShownEvent)
		SetEvent(g_launchWindowShownEvent);
}

// What holds the address space around the exe, written when the trampoline
// page could not go where it normally does. One line per allocation of 16 MB
// or more and per free gap, so a log names whatever took the space.
static void LogAddressSpaceAroundExe()
{
	const uintptr_t exe = (uintptr_t)GetModuleHandle(nullptr);
	const uintptr_t stop = exe + 0x4200000000ull;
	uintptr_t cursor = 0x10000;
	unsigned lines = 0, smallCount = 0;
	unsigned long long smallBytes = 0;
	MEMORY_BASIC_INFORMATION info;
	while (cursor < stop && VirtualQuery((void*)cursor, &info, sizeof(info))) {
		const uintptr_t base = (uintptr_t)info.BaseAddress;
		uintptr_t end = base + info.RegionSize;
		unsigned long long committed = info.State == MEM_COMMIT ? info.RegionSize : 0;
		if (info.State != MEM_FREE) {
			// One allocation can be several regions; add them up.
			MEMORY_BASIC_INFORMATION next;
			while (VirtualQuery((void*)end, &next, sizeof(next)) && next.State != MEM_FREE
				&& next.AllocationBase == info.AllocationBase) {
				if (next.State == MEM_COMMIT)
					committed += next.RegionSize;
				end = (uintptr_t)next.BaseAddress + next.RegionSize;
			}
		}
		const unsigned long long size = end - base;
		if (info.State == MEM_FREE) {
			if (size >= 0x10000 && lines < 80) {
				HookLog("AddressSpace: free  0x%012llX  %llu KB\n", (unsigned long long)base, size >> 10);
				++lines;
			}
		} else if (size >= (16ull << 20) && lines < 80) {
			char file[MAX_PATH] = "";
			GetMappedFileNameA(GetCurrentProcess(), info.AllocationBase, file, sizeof(file));
			HookLog("AddressSpace: used  0x%012llX  %llu MB (committed %llu KB) type=0x%lX protect=0x%lX %s\n",
				(unsigned long long)base, size >> 20, committed >> 10, info.Type, info.AllocationProtect, file);
			++lines;
		} else {
			++smallCount;
			smallBytes += size;
		}
		if (end <= cursor)
			break;
		cursor = end;
	}
	HookLog("AddressSpace: plus %u allocations under 16 MB, %llu MB together; exe at 0x%llX\n",
		smallCount, smallBytes >> 20, (unsigned long long)exe);

	// Whether this process may create executable memory at all.
	using GetPolicy = BOOL(WINAPI*)(HANDLE, int, PVOID, SIZE_T);
	if (auto getPolicy = (GetPolicy)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetProcessMitigationPolicy")) {
		DWORD dynamicCode = 0;
		if (getPolicy(GetCurrentProcess(), 2 /* ProcessDynamicCodePolicy */, &dynamicCode, sizeof(dynamicCode)))
			HookLog("AddressSpace: dynamic code policy flags=0x%lX\n", dynamicCode);
	}
	SetLastError(0);
	void* anywhere = VirtualAlloc(nullptr, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	HookLog("AddressSpace: an executable page at any address: %p (error %lu)\n", anywhere, GetLastError());
	if (anywhere)
		VirtualFree(anywhere, 0, MEM_RELEASE);
}

// The trampoline page has to be within 2 GB of the exe, and normally sits just
// above it.
static void CheckTrampolinePlacement(uintptr_t page)
{
	const uintptr_t exe = (uintptr_t)GetModuleHandle(nullptr);
	if (page >= exe)
		return;
	if (page)
		HookLog("Trampoline: no free space above the exe, page placed below at 0x%llX\n", (unsigned long long)page);
	else
		HookLog("Trampoline: no free space within 2 GB of the exe, above or below\n");
	LogAddressSpaceAroundExe();
	if (!page) {
		// The start stops here, before the usual place for this warning.
		WarnAboutLocalD3D9();
		D3D9Reset_AbortStartup("No free memory within 2 GB of the game for the hooks; see Timestone.log");
	}
}

static void InitializeGameplayHooks()
{
	BootTimer_Stamp("Gameplay/rollback hook setup start");
	TheMenu->Initialize();
	// The page made at the top of OnInitializeHook.
	TheMenu->tramp = Trampoline::MakeTrampoline(GetModuleHandle(nullptr));
	TheMenu->PostInit();
	FrameStepper_Init();
	Controller_InitHooks();
	Diag_InitHooks();
	if (!GameplayHooks_Apply())
		D3D9Reset_AbortStartup("Could not apply gameplay/rollback startup hooks");
	BootTimer_Stamp("Gameplay/rollback hooks initialized");
}

// The Heroes & Heralds card table. aTitleLogo__advanceLogoScheduler
// (0x140217AF0) reads boot\spclist into sGameConfig's cSPCData as the logos
// end (cSPCData__loadSpcRecordsAndMarkTimedEffects, 0x140243D20), and nothing
// else ever does. The lobby and training boots leave the logo sequence before
// that, so the table stayed empty: every card showed as the same one and none
// had an effect in battle. Call once the common archives are resident, as the
// native call is.
static void LoadCardTableSkippedWithLogos()
{
	static bool loaded = false;
	if (loaded) return;
	loaded = true;
	using GetGameConfig = uintptr_t(__fastcall*)();
	using GetSPCData = uintptr_t(__fastcall*)(uintptr_t);
	using LoadSpcRecords = uint64_t(__fastcall*)(uintptr_t);
	const uintptr_t gameConfig = ((GetGameConfig)_addr(0x140001AB0))();
	const uintptr_t spcData = gameConfig ? ((GetSPCData)_addr(0x1400049F0))(gameConfig) : 0;
	if (!spcData || !((LoadSpcRecords)_addr(0x140243D20))(spcData))
		HookLog("UMVC3Hook: the Heroes & Heralds card table could not be loaded\n");
}

void __fastcall Hook_titleLogoUpdate(uintptr_t param_1)
{
	static bool firstCall = true;
	if (firstCall) {
		BootTimer_Stamp("aTitleLogo__update first call");
		firstCall = false;
	}
	if (g_backgroundBootActive.load(std::memory_order_acquire)) {
		if (!g_launchSelectionReady.load(std::memory_order_acquire)) {
			// Phase 0 requests common boot archives. Never run phase 1's logo
			// scheduler or transition to title while the launcher owns settings.
			if (*(int*)(param_1 + 0x78) == 0)
				oTitleLogoUpdate(param_1);
			static bool commonReady = false;
			if (!commonReady && *(int*)(param_1 + 0x78) == 1) {
				using GetManager = uintptr_t(__fastcall*)();
				using ArchivesReady = bool(__fastcall*)(uintptr_t, int32_t);
				const uintptr_t manager = ((GetManager)_addr(0x140001AF0))();
				if (manager && ((ArchivesReady)_addr(0x14025AC60))(manager, -1)) {
					commonReady = true;
					BootTimer_Stamp("Background common archives ready");
					HookLog("UMVC3Hook: Background common archives ready; waiting for Launch\n");
				}
			}
			// Frame pacer is not set yet, just sleep
			Sleep(commonReady ? 100 : 34);
			return;
		}
		CompleteLaunchInitialization(g_backgroundLaunchOption);
		if (g_backgroundMoveOverridden) {
			const uintptr_t app = *(uintptr_t*)_addr(0x140E17758);
			if (app)
				*(bool*)(app + 0x38) = g_savedBackgroundMove;
			g_backgroundMoveOverridden = false;
		}
		g_backgroundBootActive.store(false, std::memory_order_release);
		if (g_d3d9FocusWindow)
			PostMessageW(g_d3d9FocusWindow, kRevealGameWindow, 0, 0);
	}

	const bool lobbyBoot = LobbyFlow_IsEnabled();
	const bool trainingBoot = !lobbyBoot &&
		(GetLaunchOption() == LAUNCH_TRAINING ||
		 GetLaunchOption() == LAUNCH_DUAL_TRAINING);

	const int parentState = *(int*)(param_1 + 0x78);
	if (lobbyBoot && parentState >= 1) {
		// The lobby lives in the title area. Phase 1 would play the logos and
		// phase 2 the opening movie before queueing aTitle; once the common
		// archives are resident, request aTitle directly instead.
		typedef uintptr_t(__fastcall* GetManager_t)();
		typedef bool(__fastcall* AreArchivesLoaded_t)(uintptr_t, int32_t);
		const uintptr_t manager = ((GetManager_t)_addr(0x140001AF0))();
		if (manager && ((AreArchivesLoaded_t)_addr(0x14025AC60))(manager, -1)) {
			LoadCardTableSkippedWithLogos();
			LobbyFlow_EnterTitleFromLogo();
		}
		return;
	}
	if (trainingBoot && parentState == 1) {
		// State 1 normally creates and advances the Capcom/Marvel presentation.
		// Archive I/O advances independently, so poll its native readiness gate
		// without running the presentation or allowing it to reach title setup.
		typedef uintptr_t(__fastcall* GetManager_t)();
		typedef bool(__fastcall* AreArchivesLoaded_t)(uintptr_t, int32_t);
		const uintptr_t manager =
			((GetManager_t)_addr(0x140001AF0))();
		if (manager &&
			((AreArchivesLoaded_t)_addr(0x14025AC60))(manager, -1)) {
			LoadCardTableSkippedWithLogos();
			BootIntoTraining();
		}
		return;
	}

	// State 2 launches the title/menu area. This is only a fallback if the game
	// enters the hook after state 1 has already advanced.
	if (trainingBoot && parentState == 2) {
		BootIntoTraining();
		return;
	}

	oTitleLogoUpdate(param_1);

	// State 0 queues the common boot archives needed by battle. Start the config
	// load immediately after it advances, before state 1 is held above.
	if (trainingBoot) {
		const int nextState = *(int*)(param_1 + 0x78);
		if (nextState == 1 || nextState == 2) {
			BootIntoTraining();
		}
	}
}



// Debug counters exported for the DTI editor tab
int g_dbg_peekCalls = 0;
int g_dbg_peekKeydowns = 0;
int g_dbg_translated = 0;
int g_dbg_lastMsg = 0;

void OnInitializeHook()
{
	// Open log file for hook debugging (append mode so 2nd instance doesn't clobber)
	HookLogSetFile("Timestone.log");
	HookLogStartStartupFlusher();

	if (HookLogConsoleEnabledByConfig())
	{
		AllocConsole();
		freopen("CONIN$", "r", stdin);
		freopen("CONOUT$", "w", stdout);
		setvbuf(stdout, g_hookConsoleBuffer, _IOFBF,
			sizeof(g_hookConsoleBuffer));
		g_hookConsoleOutputEnabled = true;
	}
	if (!SetConsoleCtrlHandler(ConsoleControlHandler, TRUE))
		HookLog("UMVC3Hook: Failed to install console close handler (error %lu)\n",
			GetLastError());

	HookLog("UMVC3Hook::OnInitializeHook() | Begin!\n");
	// Taken before anything else runs. The page has to be within 2 GB of the
	// exe, and a wrapper d3d9.dll has been seen to take all the address space
	// there by the time the gameplay hooks are installed.
	CheckTrampolinePlacement((uintptr_t)Trampoline::MakeTrampoline(GetModuleHandle(nullptr)));
	WarnAboutOtherInstalledAsiModules();
	WarnAboutLocalD3D9();
	LogUpload_AutoEnabled(); // reads the ini now, so a crash handler never has to

	// Patch single-instance mutex check: JNZ -> JMP to allow multiple instances
	Memory::VP::Patch<uint8_t>(_addr(0x14051E1CB), 0xEB);

	// The Resource heap is made 256 MB, not 128. A character's motion list
	// (1.5 to 3.8 MB) has been refused by it with 19 to 40 MB free, and the
	// game reads through the null it is given (umvc3.exe+0x5A34E6, about 50
	// crash reports to 0.6.103, most after many offline battles). The size is
	// the constant in MOV dword [RBP-2C],8000000 at 0x14025611D, in the
	// function that makes the named heaps (0x140256050); it has to be changed
	// before that runs, which is said in the log if it has not been.
	{
		const uint8_t* const instruction = reinterpret_cast<const uint8_t*>(_addr(0x14025611D));
		static const uint8_t expected[7] = { 0xC7, 0x45, 0xD4, 0x00, 0x00, 0x00, 0x08 };
		const bool heapMade = reinterpret_cast<const uint64_t*>(_addr(0x140D762F0))[10] != 0;
		if (memcmp(instruction, expected, sizeof(expected)) != 0)
			HookLog("UMVC3Hook: Resource heap size not changed (the instruction is not the one expected)\n");
		else if (heapMade)
			HookLog("UMVC3Hook: Resource heap size not changed (the heap was already made)\n");
		else {
			Memory::VP::Patch<uint32_t>(_addr(0x140256120), 0x10000000);
			HookLog("UMVC3Hook: Resource heap will be made 256 MB\n");
		}
	}

	// Check for command-line args using GetCommandLineA (avoids wchar_t size mismatch
	// between Linux/GCC (32-bit) and Windows/MSVC (16-bit) under Wine/Proton)
	const char* cmdLineA = GetCommandLineA();
	HookLog("UMVC3Hook: Raw Command Line: %s\n", cmdLineA);
	Replay_CommandLine(cmdLineA); // -replay=<file>: doc/desync_repro.md
	g_disableDesyncPause = strstr(cmdLineA, "-no-desync-pause") != nullptr;
	if (g_disableDesyncPause)
		HookLog("UMVC3Hook: Desync auto-pause disabled; detection and dumps remain enabled\n");

	bool trainingArg = false;
	if (strstr(cmdLineA, "-training")) {
		trainingArg = true;
		SetLaunchOption(LAUNCH_TRAINING);
		HookLog("UMVC3Hook: Detected -training argument, entering training mode\n");
	}
	if (strstr(cmdLineA, "-training-cpus")) {
		TrainingBoot_SetCpuMode(TRAINING_CPU_BOTH);
		ConfigureCommandLineDualTraining();
		trainingArg = true;
		HookLog("UMVC3Hook: Dual training CPU control enabled for both teams\n");
	}
	else if (strstr(cmdLineA, "-training-p2-cpu")) {
		TrainingBoot_SetCpuMode(TRAINING_CPU_P2_ONLY);
		HookLog("UMVC3Hook: Training CPU control enabled for P2\n");
	}
	// The in-game lobby is the default entry: skip the external launcher, boot
	// to the title area and run the native lobby there. The launcher remains
	// available with -launcher or [Launch] NativeLobby=0. Training and autotest
	// launches keep their own direct boot.
	if (!trainingArg && !strstr(cmdLineA, "-autotest")) {
		char settingsPath[MAX_PATH] = {};
		LaunchMenuUtils::GetSettingsPath(settingsPath, sizeof(settingsPath));
		// Lobby test build (kLobbyTestBuild in lobby_local.h): the in-game
		// lobby against a same-PC stand-in for Steam, with a second game
		// instance started alongside. The first instance marks the second
		// with an internal argument.
		if (kLobbyTestBuild) {
			const char* childArg = strstr(cmdLineA, "-lobbytest-child=");
			const int instance = childArg ? atoi(childArg + 17) : 0;
			const bool lobbyTestChild = instance > 0;
			LocalLobby_Enable(instance);
			// Several processes: keep their logs apart, as dual training does.
			static char lobbyTestLog[40];
			snprintf(lobbyTestLog, sizeof(lobbyTestLog), "Timestone_client%d.log", instance);
			HookLogSetFile(instance == 0 ? "Timestone_host.log"
				: instance == 1 ? "Timestone_client.log" : lobbyTestLog);
			g_windowCorner = lobbyTestChild ? 2 : 1;
		}
		const bool launcherArg =
			!LocalLobby_Enabled() && strstr(cmdLineA, "-launcher") != nullptr;
		const bool launcherConfigured = !LocalLobby_Enabled() && settingsPath[0] &&
			GetPrivateProfileIntA("Launch", "NativeLobby", 1, settingsPath) == 0;
		if (launcherArg || launcherConfigured) {
			HookLog("UMVC3Hook: External launcher requested (%s)\n",
				launcherArg ? "-launcher" : "Timestone.ini");
		} else {
			trainingArg = true;
			SetLaunchOption(LAUNCH_TRAINING);
			LobbyFlow_Enable();
			HookLog("UMVC3Hook: Booting into the in-game lobby\n");
		}
	}
	if (strstr(cmdLineA, "-five-bars")) {
		TrainingBoot_SetFiveBarStart(true);
		HookLog("UMVC3Hook: Five-bar starting meter and level-3 Franks enabled for both teams\n");
	}

	const int autoTestCharacter = ParseAutoTestCharacter(cmdLineA);
	const int autoTestPort = ParseAutoTestPort(cmdLineA);
	g_trainingFrameLimit = ParseTrainingFrameLimit(cmdLineA);
	if (g_trainingFrameLimit < 0) {
		HookLog("UMVC3Hook: Invalid -training-frame-limit; use an integer from 1 to 10000000\n");
		g_trainingFrameLimit = 0;
	}
	FrameStepper_SetTrainingFrameLimit(g_trainingFrameLimit);
	if (g_trainingFrameLimit > 0) {
		HookLog("UMVC3Hook: Training frame limit set to %d fighting frames\n",
			g_trainingFrameLimit);
	}
	AutoTest_ConfigureCommandLine(cmdLineA);
	if (autoTestPort < 0) {
		HookLog("UMVC3Hook: Invalid -autotest-port; use a port from 1 to 65535\n");
	}
	if (autoTestCharacter > 0 && autoTestPort >= 0 &&
		ConfigureAutoTestDualTraining(autoTestCharacter, autoTestPort)) {
		trainingArg = true;
		HookLog("UMVC3Hook: Detected -autotest=%s, launching dual training with character ID %d%s on port %d\n",
			kCharNames[autoTestCharacter], autoTestCharacter,
			autoTestCharacter == 17 ? " active and Ryu assists" : " in all slots",
			GetLaunchDialogConfig().hostPort);
	} else if (autoTestCharacter == 0) {
		HookLog("UMVC3Hook: Invalid -autotest character; use a character name or ID 1-%d\n",
			kCharNameCount - 1);
	}

	// Check for -connect argument (format: -connect=IP:PORT) from dual training spawn
	const char* connectArg = strstr(cmdLineA, "-connect=");
	if (connectArg) {
		const char* connStr = connectArg + 9; // Skip past "-connect="

		// Isolate the connection string (stop at space, double-quote, or end)
		char tempConn[128] = {};
		int len = 0;
		while (connStr[len] && connStr[len] != ' ' && connStr[len] != '\"' && len < 127) {
			tempConn[len] = connStr[len];
			len++;
		}
		tempConn[len] = '\0';

		// Parse IP:PORT from tempConn
		const char* colon = strchr(tempConn, ':');
		if (colon) {
			size_t ipLen = colon - tempConn;
			if (ipLen < sizeof(g_autoConnectIp)) {
				strncpy(g_autoConnectIp, tempConn, ipLen);
				g_autoConnectIp[ipLen] = '\0';
			}
			g_autoConnectPort = atoi(colon + 1);
		}
		else {
			strncpy(g_autoConnectIp, tempConn, sizeof(g_autoConnectIp) - 1);
			g_autoConnectIp[sizeof(g_autoConnectIp) - 1] = '\0';
			g_autoConnectPort = 7777;
		}

		HookLog("UMVC3Hook: Detected -connect argument, target %s:%d\n",
			g_autoConnectIp, g_autoConnectPort);
		if (g_autoConnectPort > 0)
			SetLaunchOption(LAUNCH_DUAL_TRAINING);
	}

	PrepareAdvancedLaunchConfig();

	//if (opt == LAUNCH_TRAINING || opt == LAUNCH_DUAL_TRAINING) {
		// Patch aTitleLogo__processBootSequence @ 0x1402179ab: change JZ (0x74) to JMP (0xEB).
		// When the caution resource loads, the original code creates a MtAnim display object
		// and attaches it (which shows the epilepsy warning on screen). By jumping past that,
		// we skip the display entirely but still do the archive loading that follows.
		// Since param_1+0x60 stays NULL, sub-state 1 (the wait loop) immediately advances to
		// cleanup -- the caution screen never renders.
		Memory::VP::Patch<uint8_t>(_addr(0x1402179ab), 0xEB);
	//}

	// Hook aTitleLogo__update to skip logo movies (epilepsy/Capcom/Marvel) in training mode
	MH_STATUS mhStatus = MH_Initialize();
	if (mhStatus != MH_OK && mhStatus != MH_ERROR_ALREADY_INITIALIZED)
		D3D9Reset_AbortStartup("Could not initialize MinHook for graphics recovery");
	if (mhStatus == MH_OK || mhStatus == MH_ERROR_ALREADY_INITIALIZED) {
		KeyboardInput_Initialize();
		lobby::Ime_InstallHook();
		if (!D3D9Reset_InstallNativeHooks())
			D3D9Reset_AbortStartup("Could not install the graphics recovery controller; see Timestone.log");
		if (!(MH_CreateHook(
			(LPVOID)_addr(0x140217700),
			(LPVOID)Hook_titleLogoUpdate,
			(LPVOID*)&oTitleLogoUpdate
		) == MH_OK && MH_EnableHook((LPVOID)_addr(0x140217700)) == MH_OK)) {
			D3D9Reset_AbortStartup("Could not install the title/launcher readiness gate");
		}
		// Not needed to play: a failure here is said and nothing more.
		if (MH_CreateHook((LPVOID)_addr(0x1404C50F0), (LPVOID)&Hook_MtDebugAbort,
				(LPVOID*)&oMtDebugAbort) != MH_OK ||
			MH_EnableHook((LPVOID)_addr(0x1404C50F0)) != MH_OK)
			HookLog("UMVC3Hook: the game's fatal-error exit could not be hooked; a log is not sent from it\n");
	}
	// Install before sRender enumerates display modes. The mode-count hook protects
	// its fixed 256-entry array. Keep CreateDevice serialization scoped to the two
	// processes launched for local dual training.
	g_serializeD3D9CreateDevice =
		GetLaunchOption() == LAUNCH_DUAL_TRAINING || g_autoConnectPort != 0;
	InstallD3D9Hooks();

	LaunchOption opt = GetLaunchOption();
	if (!trainingArg) {
		// Keep a command-line escape hatch for driver/overlay testing.
		const bool backgroundLoading = !strstr(cmdLineA, "-no-background-loading");
		if (backgroundLoading) {
			if (MH_CreateHook((LPVOID)_addr(0x14051EDF0),
				(LPVOID)&Hook_appSaveItems, (LPVOID*)&oAppSaveItems) != MH_OK ||
				MH_EnableHook((LPVOID)_addr(0x14051EDF0)) != MH_OK ||
				MH_CreateHook((LPVOID)_addr(0x14051C490),
				(LPVOID)&Hook_nativeWndProc, (LPVOID*)&oNativeWndProc) != MH_OK ||
				MH_EnableHook((LPVOID)_addr(0x14051C490)) != MH_OK)
				D3D9Reset_AbortStartup("Could not install background startup hooks");
		}
		g_launchWindowShownEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
		if (g_launchWindowShownEvent) {
			g_backgroundBootActive.store(backgroundLoading, std::memory_order_release);
			HANDLE thread = CreateThread(nullptr, 0, LaunchMenuThread, nullptr, 0, nullptr);
			if (thread) {
				if (WaitForSingleObject(g_launchWindowShownEvent, INFINITE) != WAIT_OBJECT_0)
					D3D9Reset_AbortStartup("Could not wait for the launch window");
				InitializeGameplayHooks();
				if (!backgroundLoading) {
					WaitForSingleObject(thread, INFINITE);
					if (!g_launchSelectionReady.load(std::memory_order_acquire))
						D3D9Reset_AbortStartup("Launch menu ended without a selection");
					CloseHandle(thread);
					CompleteLaunchInitialization(g_backgroundLaunchOption);
					return;
				}
				CloseHandle(thread);
				BootTimer_Stamp("Background engine boot released");
				HookLog("UMVC3Hook: Loading engine/common archives behind launch menu\n");
				return;
			}
		}
		g_backgroundBootActive.store(false, std::memory_order_release);
		HookLog("UMVC3Hook: Launch thread/event creation failed; using blocking launch menu\n");
		opt = ShowLaunchMenu();
		LaunchMusic_BeginFadeOut();
	}
	InitializeGameplayHooks();
	CompleteLaunchInitialization(opt);
}

// sAction__openVersusPauseMenu (0x1402BA150) builds a battle's pause objects.
// For a native online battle it clears the pause request bytes (+0x5AB8..BA)
// and creates no uBattleUiPause; a netplay battle gets exactly that.
static void(__fastcall* g_originalOpenVersusPauseMenu)(uint64_t) = nullptr;

static void __fastcall Hook_OpenVersusPauseMenu(uint64_t self)
{
	if (!Netplay_IsActive()) {
		g_originalOpenVersusPauseMenu(self);
		return;
	}
	*(uint16_t*)(self + 0x5AB8) = 0;
	*(uint8_t*)(self + 0x5ABA) = 0;
}

static void CompleteLaunchInitialization(LaunchOption opt)
{
	if (opt == LAUNCH_CANCELLED) {
		Updater_StartCompleted(); // left by choice, not a failed start
		CleanupNetworkOnExit();
		HookLogFlush();
		ExitProcess(0);
	}
	BootTimer_Stamp("Launch selection received");
	TrainingBoot_SetNetworkRequired(opt == LAUNCH_DUAL_TRAINING ||
		g_autoConnectPort != 0 || GetLaunchDialogConfig().hostEnabled);
	if (opt == LAUNCH_NORMAL && !GameplayHooks_Disable())
		D3D9Reset_AbortStartup("Could not restore native gameplay hooks for Normal Launch");
	PrepareAdvancedLaunchConfig();
	// The in-game lobby is its own way back; do not relaunch the launcher.
	if (!LobbyFlow_IsEnabled())
		EnableReturnToLaunchMenuOnExit();
	g_serializeD3D9CreateDevice =
		opt == LAUNCH_DUAL_TRAINING || g_autoConnectPort != 0;

	// ---- Netplay pause patches ----
	// Force uBattleUiCreatePauseMenu_maybe (0x1402ba150) to always create the
	// uBattleUiPauseNetGallery (quit-match dialog overlay) and never create the
	// real uBattleUiPause menu (which freezes game logic).
	//
	// Patch 1: At the JZ that skips NetGallery creation when NOT in ranked mode,
	// NOP it so NetGallery is always created.
	//   Original: 0F 84 90 00 00 00  (JZ +0x90)
	//   Patched:  90 90 90 90 90 90  (NOP × 6)
	//Memory::VP::Nop(_addr(0x1402BA17E), 6);
	//HookLog("UMVC3Hook: Patched uBattleUiCreatePauseMenu JZ→NOP (force NetGallery)\n");

	// The real pause menu (uBattleUiPause) freezes game logic on one side
	// only, so a netplay match must not have one. It used to be patched out
	// for every battle; now only a battle set up during a netplay session
	// goes without, and offline modes keep their pause menu.
	// Launch Normally is left untouched.
	if (opt != LAUNCH_NORMAL) {
		void* target = (void*)_addr(0x1402BA150);
		// No pause menu in netplay.
		if (!(MH_CreateHook(target, (LPVOID)&Hook_OpenVersusPauseMenu,
				(LPVOID*)&g_originalOpenVersusPauseMenu) == MH_OK &&
			MH_EnableHook(target) == MH_OK))
			HookLog("UMVC3Hook: FAILED to hook sAction__openVersusPauseMenu\n");
		// Native online rewards for netplay matches; Steam achievement
		// delivery, which the removed native network update used to do.
		OnlineRewards_InstallHooks();
	}

	// Patch 3: uBattleUiPauseNetGallery_vfn5 (0x1402e4320) checks
	// isGameModeOnlineRanked — when false it calls the parent's vfn78 (no-op)
	// instead of uMenuSubBase_vfn5 (which actually renders the UI).
	// Change the conditional jump to unconditional so the NetGallery always renders.
	//   Original: 75 0C  (JNZ +0x0C)
	//   Patched:  EB 0C  (JMP +0x0C)
	//Memory::VP::Patch<uint8_t>(_addr(0x1402E433B), 0xEB);
	//HookLog("UMVC3Hook: Patched uBattleUiPauseNetGallery_vfn5 JNZ→JMP (force render)\n");

	if (opt == LAUNCH_DUAL_TRAINING && g_autoConnectPort == 0) {
		// Position host window to top-right corner
		g_windowCorner = 1;

		// Switch host log to host-specific file so host + client don't clobber each other
		HookLogSetFile("Timestone_host.log");
		HookLog("UMVC3Hook: Dual training host - switched to host log file\n");

		const LaunchDialogConfig& dlgCfg = GetLaunchDialogConfig();

		// Create the ENet host before launching the child. Both processes initialize
		// in parallel; the child gates only its D3D9 CreateDevice call on the host.
		ENetAddress addr;
		addr.host = ENET_HOST_ANY;
		addr.port = (enet_uint16)dlgCfg.hostPort;

		ENetHost* server = enet_host_create(&addr, 1, 2, 0, 0);
		if (!server) {
			HookLog("UMVC3Hook: Dual training - FAILED to create enet host on port %d\n",
				dlgCfg.hostPort);
			TrainingBoot_FailNetwork("could not create dual-training host");
		} else {
			Netplay_ConfigureHostLimits(server);
			SetNetworkHandles(server, nullptr);
			g_dualSpawnPending.store(true, std::memory_order_release);
			HANDLE hostReady = GetDualHostDeviceReadyEvent();
			if (hostReady)
				ResetEvent(hostReady);
			if (g_d3d9CreateDeviceHookReady.load(std::memory_order_acquire))
				SpawnDualTrainingClient();
			HookLog("UMVC3Hook: Dual training - hosting on port %d, child launch protected by D3D9 device serialization\n",
				dlgCfg.hostPort);
		}
	}

	// Auto-connect: second instance spawned by dual training connects back to host
	if (g_autoConnectPort != 0 && g_autoConnectIp[0] != '\0') {
		// Position client window to bottom-left corner
		g_windowCorner = 2;

		// Switch client log to client-specific file so host + client don't clobber each other
		HookLogSetFile("Timestone_client.log");

		HookLog("UMVC3Hook: Auto-connecting to host %s:%d\n",
			g_autoConnectIp, g_autoConnectPort);

		ENetHost* client = enet_host_create(NULL, 1, 2, 0, 0);
		if (client) {
			Netplay_ConfigureHostLimits(client);
			ENetAddress targetAddr;
			if (enet_address_set_host_ip(&targetAddr, g_autoConnectIp) != 0) {
				enet_address_set_host(&targetAddr, g_autoConnectIp);
			}
			targetAddr.port = (enet_uint16)g_autoConnectPort;

			ENetPeer* peer = enet_host_connect(client, &targetAddr, 2, 0);
			if (peer) {
				ENetEvent event;
				const ULONGLONG started = GetTickCount64();
				bool receivedLaunchConfig = false;
				while (GetTickCount64() - started < 15000) {
					int result = enet_host_service(client, &event, 100);
					if (result > 0) {
						if (event.type == ENET_EVENT_TYPE_CONNECT) {
							peer->data = (void*)"connected";
							SetNetworkHandles(client, peer);
							HookLog("UMVC3Hook: Auto-connect SUCCESS to %s:%d\n",
								g_autoConnectIp, g_autoConnectPort);
						}
						else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
							if (event.packet->dataLength == sizeof(LaunchTrainingPacket) &&
								*(uint32_t*)event.packet->data == PACKET_LAUNCH_TRAINING) {
								receivedLaunchConfig = ApplyTrainingLaunchPacket(
									*(const LaunchTrainingPacket*)event.packet->data);
								if (receivedLaunchConfig)
									HookLog("UMVC3Hook: Auto-connect received dual-training selection\n");
							}
							enet_packet_destroy(event.packet);
						}
						else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
							HookLog("UMVC3Hook: Auto-connect disconnected before launch sync\n");
							break;
						}
					}
					else if (result < 0) {
						HookLog("UMVC3Hook: Auto-connect service failed before launch sync\n");
						break;
					}
					if (receivedLaunchConfig) break;
				}
				if (!GetLaunchDialogConfig().enetPeer || !receivedLaunchConfig) {
					HookLog("UMVC3Hook: Auto-connect failed or timed out waiting for launch sync - destroying client\n");
					SetNetworkHandles(nullptr, nullptr);
					enet_host_destroy(client);
				}
			}
			else {
				HookLog("UMVC3Hook: Auto-connect - enet_host_connect returned NULL\n");
				enet_host_destroy(client);
			}
		}
		else {
			HookLog("UMVC3Hook: Auto-connect - enet_host_create FAILED\n");
		}
	}

	//InjectHook(_addr(0x14001B451), tramp->Jump(&UMVC3Camera::HookedSetRotation), PATCH_CALL);
	//InjectHook(_addr(0x14001B471), tramp->Jump(&UMVC3Camera::HookedSetPosition), PATCH_CALL);
	//InjectHook(_addr(0x14001A490), tramp->Jump(UMVC3Hooks::HookCamera), PATCH_JUMP);

	// Training mode: handled via code hooks (aTitleLogo__playLogoMovies patch) and
	// the training boot module which intercepts aTitle__update to transition
	// directly into a battle area with training mode settings.

	if (opt == LAUNCH_TRAINING || opt == LAUNCH_DUAL_TRAINING) {
		// Synthetic P2 input must work without a physical pad in training/netplay.
		// Leave native device detection untouched when launching normally.
		Memory::VP::Patch<uint8_t>(_addr(0x1402B4140), 0xB0);  // MOV AL,
		Memory::VP::Patch<uint8_t>(_addr(0x1402B4141), 0x01);  //   1
		Memory::VP::Patch<uint8_t>(_addr(0x1402B4142), 0xC3);  // RET

		// The direct aTitle transition still runs aTitle__load, which creates a
		// purely visual uLoading unit at 0x14021706F. Keep its state countdown and
		// resource readiness checks, but skip constructing the loading screen.
		Memory::VP::Nop(_addr(0x14021706F), 5);

		// Backup patch: in uBattleUiTrainingCheckP2PadAssigned_maybe @ 0x1402E57EE,
		// change JNZ to JMP so the function ALWAYS returns 1 (skip P2 wait state)
		// even if sPadCheckSlotDeviceAlive_maybe somehow returns false.
		// Original: 75 44 (JNZ +0x44) → EB 44 (JMP +0x44)
		Memory::VP::Patch<uint8_t>(_addr(0x1402E57EE), 0xEB);

		TrainingBoot_InitHooks();
	}

	// Hooks are already installed. Only the finalized launcher/network state
	// may be handed to netplay; Normal Launch has restored native gameplay above.
	if (opt != LAUNCH_NORMAL) {
		FrameStepper_InitNetplay();
		const bool dualHostPending = opt == LAUNCH_DUAL_TRAINING && g_autoConnectPort == 0;
		if (!dualHostPending &&
			(g_autoConnectPort != 0 || GetLaunchDialogConfig().hostEnabled) &&
			!Netplay_IsActive())
			TrainingBoot_FailNetwork("launch connection was not ready for netplay");
	} else {
		HookLog("UMVC3Hook: Normal launch - controller, frame-stepper/rollback, and input diagnostic hooks disabled\n");
	}

	// Force the global XorShift RNG state to the same initial seed on both
	// host and client instances.  The game normally does this once at startup
	// (MtXorShift__seed(&state, 0x1105) @ 0x140a3d120), but explicit
	// re-seeding here eliminates any risk of divergence caused by hook-init
	// code paths (different menu selections, timing, etc.) running before the
	// game's own RNG init.  Both sides must agree on the seed so that
	// deterministic RNG consumption stays in sync during netplay.
	HookLog("UMVC3Hook: Re-seeding global XorShift state with 0x1105\n");
	typedef void(__fastcall* SeedGlobalXorShift_t)();
	((SeedGlobalXorShift_t)_addr(0x140a3d120))();

	//InjectHook(_addr(0x140650c10), tramp->Jump(InitMainLoop), PATCH_JUMP);//parts of ui & particles
	//InjectHook(_addr(0x14004ad20), tramp->Jump(InitMainLoop), PATCH_JUMP);//parts pyshics
	//InjectHook(_addr(0x14004b9d0), tramp->Jump(InitMainLoop), PATCH_JUMP);//parts pyshics
	//InjectHook(_addr(0x14004bd30), tramp->Jump(InitMainLoop), PATCH_JUMP);//parts fighter freeze
	HookLog("UMVC3Hook: Startup patch and hook initialization complete\n");
	ApplyLaunchDisplayConfig();
	if (opt != LAUNCH_NORMAL)
		GameplayHooks_Activate();
	g_launchSetupComplete.store(true, std::memory_order_release);
}

bool CheckGame()
{
	char* gameName = (char*)(_addr(0x140B12D10));

	if (strcmp(gameName, "umvc3") == 0)
	{
		return true;
	}
	else
	{
		MessageBoxA(0, "Invalid game version!\nUMVC3Hook only supports latest (or it needs to be updated) Steam executable.", 0, MB_ICONINFORMATION);
		return false;
	}
}


// ---------------------------------------------------------------------------
// CreateFileW hook to log file loads during boot
// ---------------------------------------------------------------------------
static auto g_hkCreateFileW_orig = CreateFileW;
static HANDLE WINAPI g_hkCreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess,
	DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes,
	DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
	HANDLE hTemplateFile)
{
	HANDLE h = g_hkCreateFileW_orig(lpFileName, dwDesiredAccess, dwShareMode,
									 lpSecurityAttributes, dwCreationDisposition,
									 dwFlagsAndAttributes, hTemplateFile);
	if (lpFileName) {
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		double ms = (double)(t.QuadPart - g_bootTimer.start.QuadPart)
			* 1000.0 / (double)g_bootTimer.freq.QuadPart;
		HookLog("[FILEw: %+.0fms] %S\n", ms, lpFileName);
	}
	return h;
}

static auto g_hkCreateFileA_orig = CreateFileA;
static HANDLE WINAPI g_hkCreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess,
	DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes,
	DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
	HANDLE hTemplateFile)
{
	HANDLE h = g_hkCreateFileA_orig(lpFileName, dwDesiredAccess, dwShareMode,
									 lpSecurityAttributes, dwCreationDisposition,
									 dwFlagsAndAttributes, hTemplateFile);
	if (lpFileName) {
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		double ms = (double)(t.QuadPart - g_bootTimer.start.QuadPart)
			* 1000.0 / (double)g_bootTimer.freq.QuadPart;
		HookLog("[FILEa: %+.0fms] %s\n", ms, lpFileName);
	}
	return h;
}

BOOL WINAPI DllMain(HMODULE hMod, DWORD dwReason, LPVOID lpReserved)
{
	switch (dwReason)
	{
	case DLL_PROCESS_ATTACH:
		if (GetModuleHandleW(L"BK4RB.exe"))
			return FALSE;
		g_asiModule = hMod;
		DisableThreadLibraryCalls(hMod);
		break;
	case DLL_PROCESS_DETACH:
		// A rejected process attach must not clean up uninitialized mod systems.
		if (!g_asiModule)
			break;
		if (lpReserved) {
			// The process is ending and every other thread has already been
			// killed, possibly while holding the heap lock or one of ours.
			// Cleanup here, the static destructors after it, and the detach
			// routines of the DLLs behind this one can then wait forever on a
			// lock nobody will release. The network was closed and the log
			// written when the window closed, so end the process outright.
			HookLogTryWriteFatal("UMVC3Hook: process exit reached DLL detach\n");
			TerminateProcess(GetCurrentProcess(), 0);
		}
		LagDiagnostics_StopWriter();
		XInputDiscovery_Stop();
		InputLatch_Stop();
		Exception_RemoveHandler();
		CleanupNetworkOnExit();
		enet_deinitialize();
		kiero::shutdown();
		if (g_launchWindowShownEvent)
			CloseHandle(g_launchWindowShownEvent);
		break;
	}
	return TRUE;
}

// Ultimate ASI Loader invokes this export after LoadLibrary has returned.  The
// launch menu pumps Windows messages and must never run while DllMain holds the
// loader lock; clipboard, IME, accessibility, and themed-control code may load
// DLLs and otherwise deadlock the process.
extern "C" __declspec(dllexport) void InitializeASI()
{
	InitializeGameAddressBase();
	if (!CheckGame())
		return;
	// Before anything else: a restart from an update or the launch menu
	// waits here for the previous process to be gone.
	Updater_OnProcessStart();


	// Install CreateFileA/W hooks to log every file open
	/*{
		MH_STATUS mh = MH_Initialize();
		if (mh == MH_OK || mh == MH_ERROR_ALREADY_INITIALIZED) {
			MH_CreateHookApi(L"kernel32", "CreateFileA",
				(LPVOID)g_hkCreateFileA, (LPVOID*)&g_hkCreateFileA_orig);
			MH_CreateHookApi(L"kernel32", "CreateFileW",
				(LPVOID)g_hkCreateFileW, (LPVOID*)&g_hkCreateFileW_orig);
			MH_EnableHook(MH_ALL_HOOKS);
		}
	}*/

	Exception_InstallHandler();
	ThreadWatch_Install(); // THREAD_WATCH
	EnvironmentLog_Boot();
	BootTimer_Init();
	BootTimer_Stamp("InitializeASI entry");
	SettingsMgr->Init();
	ApplyProcessPowerPolicy();

	// ENet's packets and peers are counted with the rest of the mod's memory.
	ENetCallbacks enetMemory = {};
	enetMemory.malloc = [](size_t size) -> void* { return ModHeap_Alloc(size); };
	enetMemory.free = [](void* block) { ModHeap_Free(block); };
	if (enet_initialize_with_callbacks(ENET_VERSION, &enetMemory) != 0) {
		HookLog("UMVC3Hook: Failed to initialize enet!\n");
	}
	Replay_Init();

	CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
	BootTimer_Stamp("Before OnInitializeHook");
	OnInitializeHook();
	BootTimer_Stamp("After OnInitializeHook");
}
