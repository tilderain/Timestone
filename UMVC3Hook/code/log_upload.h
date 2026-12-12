#pragma once

// Sends a sanitized crash report or log (sanitize_log.h) to the developer's
// upload address, gzip-compressed, with the mod's version and this install's
// random ID. Blocks for up to about ten seconds; false if it did not arrive.
// Only ever called after the player said yes: the crash dialog's question,
// the Esc menu's button, or AutoUploadLogs below.
enum class LogUploadKind { Crash, Log };
bool LogUpload_SendFile(LogUploadKind kind, const char* sanitizedPath);

// [Diagnostics] AutoUploadLogs in Timestone.ini. On: the sanitized log is sent
// when the game is closed and the sanitized crash report when it crashes,
// without asking each time. While the ini holds no answer the lobby asks once
// a start (LobbyUi::AskAutoUpload); its settings screen changes it later.
// The ini is read at the first call of either getter and not again, so the
// crash handler reads no file as long as one was made at start.
bool LogUpload_AutoEnabled();
bool LogUpload_AutoAnswered();
bool LogUpload_SetAuto(bool on);
