#pragma once

// Sends a sanitized crash report or log (sanitize_log.h) to the developer's
// upload address, gzip-compressed, with the mod's version and this install's
// random ID. Blocks for up to about ten seconds; false if it did not arrive.
// Only ever called after the player said yes: the crash dialog's question,
// the Esc menu's button, or AutoUploadLogs below.
// `manual`: the player sent this one by hand (the Esc menu's button, a yes to
// the crash dialog) rather than AutoUploadLogs; the upload says which.
enum class LogUploadKind { Crash, Log, Desync, CrashReplay };
bool LogUpload_SendFile(LogUploadKind kind, const char* sanitizedPath, bool manual);

// Sends the replay of a game that desynced (Desync) or that a crash ended
// (CrashReplay; replay.h), with the two player names in its header blanked:
// what remains is the teams, the inputs, this side's rollbacks and the
// checksums. With a desync go the match id (netplay.h) and the game's number,
// for its stored name. Blocks like LogUpload_SendFile. A desync's is sent
// only with AutoUploadLogs on (replay.cpp); a crashed game's also after a yes
// to the crash dialog's question (exception.cpp).
bool LogUpload_SendReplay(LogUploadKind kind, const char* replayPath, bool manual);

// Whether the developer has paused uploads of that kind (tools/log_worker;
// each kind is paused separately). One small request, asked
// before anything is sent; true only when the answer is "paused", so an
// address that cannot be reached still gets the upload's own attempt.
bool LogUpload_Paused(LogUploadKind kind);

// [Diagnostics] AutoUploadLogs in Timestone.ini. On: the sanitized log is sent
// when the game is closed and the sanitized crash report when it crashes
// (with the replay of the netplay game the crash ended), without asking each
// time. While the ini holds no answer the lobby asks once
// a start (LobbyUi::AskAutoUpload); its settings screen changes it later.
// The ini is read at the first call of either getter and not again, so the
// crash handler reads no file as long as one was made at start.
bool LogUpload_AutoEnabled();
bool LogUpload_AutoAnswered();
bool LogUpload_SetAuto(bool on);
