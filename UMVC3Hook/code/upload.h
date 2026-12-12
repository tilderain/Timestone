#pragma once

// Signed log uploads to logs.timestone.cloud.2143.me. The server takes a log
// only when it is signed with a key from its ring, so an edited or unsigned
// body never lands; the signature covers the file bytes, the name, the size
// and a nonce that cannot be reused.

// Reads `path` (at most 8 MiB), signs it and posts it. Blocking; `timeoutMs`
// bounds the wait for the answer. Returns whether the server accepted the
// upload (a 201 answer). It never calls HookLogFlush: the crash handler can run
// while HookLog owns that lock, and the crash log it uploads was closed before
// the call. `reason` is stored with the upload ("crash", "manual").
bool Upload_Log(const char* path, const char* reason, unsigned long timeoutMs);

// The settings menu's Upload Log: writes the log out first (safe outside a
// fault) and posts it on a thread of its own, so the dialog stays responsive.
// The outcome is one line in Timestone.log.
void Upload_LogAsync(const char* path, const char* reason);
