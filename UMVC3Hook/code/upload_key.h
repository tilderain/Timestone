#pragma once

// The key this build signs log uploads with, and the id the server knows it by.
//
// The committed copy holds zeroes, which the uploader reads as "no key in this
// build" and refuses to send anything; CI substitutes the real bytes from the
// TIMESTONE_UPLOAD_KEY build secret before the build (see build.yaml), so the
// secret never enters git. A local build, or a fork pull request with no
// secrets, keeps the zeroes and cannot post an unauthenticated upload.
//
// Rotation is: add an id and its 32 bytes to the server's ring, ship a build
// with the new id below, and drop the old entry from the ring a week later.

#define TIMESTONE_UPLOAD_KEY_ID "2026-12"

static const unsigned char kTimestoneUploadKey[32] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const unsigned int kTimestoneUploadKeyBytes =
    static_cast<unsigned int>(sizeof(kTimestoneUploadKey));
