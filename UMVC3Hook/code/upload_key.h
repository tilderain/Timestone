#pragma once

// The slot the log-upload signing key lives in. It is deliberately empty in
// git: the key is a secret, and a key committed here would be in every clone of
// this repository forever.
//
// CI fills it after the build, the same way the release is signed afterwards:
// tools/set_upload_key.py finds the marker below in the built Timestone.asi and
// writes 32 key bytes directly behind it. A build that is never patched keeps
// an all-zero key, and LogUpload refuses to send anything with it, so a build
// without the secret cannot post unauthenticated uploads by accident.
//
// The marker and the bytes must stay in one struct: the tool writes relative to
// the marker, so nothing may be inserted between them.

#define TIMESTONE_UPLOAD_KEY_ID "2026-12"

struct TimestoneUploadKeySlot {
    char marker[40];
    unsigned char key[32];
};

// const, but the file bytes are patched before the image is linked into a
// release; the code below is its only reader, which keeps it from being dropped.
__attribute__((used)) static const TimestoneUploadKeySlot kTimestoneUploadKeySlot = {
    "TIMESTONE-UPLOAD-KEY-SLOT-V1",
    {0},
};
