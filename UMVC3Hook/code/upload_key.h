#pragma once

// The key this build signs log uploads with, and the id the server knows it by.
// The server's ring holds {id, secret} pairs, so rotating is: add a new id and
// its 32 bytes here, ship a build that uses it, and drop the old entry from the
// ring a week later. Nothing else in the plugin may include this file.

#define TIMESTONE_UPLOAD_KEY_ID "2026-12"

static const unsigned char kTimestoneUploadKey[] = {
    0x18, 0xdb, 0x23, 0x09, 0xd5, 0x96, 0xac, 0x40,
    0x80, 0xf2, 0x43, 0xd8, 0x6b, 0x8c, 0xa3, 0x9a,
    0x3e, 0xc4, 0xee, 0x75, 0xb7, 0x78, 0x52, 0x3e,
    0x2b, 0xc9, 0x56, 0x16, 0xbc, 0x43, 0x37, 0xb8,
};

static const unsigned int kTimestoneUploadKeyBytes =
    static_cast<unsigned int>(sizeof(kTimestoneUploadKey));
