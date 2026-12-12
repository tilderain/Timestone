#pragma once

// Sends a sanitized crash report or log (sanitize_log.h) to the developer's
// upload address, gzip-compressed, with the mod's version and this install's
// random ID. Blocks for up to about ten seconds; false if it did not arrive.
// Only ever called after the player said yes: the crash dialog's question or
// the Esc menu's button.
enum class LogUploadKind { Crash, Log };
bool LogUpload_SendFile(LogUploadKind kind, const char* sanitizedPath);
