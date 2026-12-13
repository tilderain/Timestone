#!/usr/bin/env python3
"""Write the log-upload signing key into a built Timestone.asi.

The key is a secret, so it is not in this repository: upload_key.h ships with an
empty slot, and this tool fills it after the build, the way the release is
signed after the build. The slot is one struct in the binary, a fixed marker
followed by the 32 key bytes, so the bytes can be found and replaced without
the compiler or linker being involved.

Usage: tools/set_upload_key.py dist/Timestone.asi <64 hex characters>

Refuses when the marker is missing or ambiguous, and when the slot already
holds a different key -- that means the binary was built with a key and is not
the one you asked for, so the answer is a rebuild, not an overwrite.
"""

import re
import sys

MARKER = b"TIMESTONE-UPLOAD-KEY-SLOT-V1"
MARKER_SIZE = 40  # char marker[40] in upload_key.h
KEY_SIZE = 32


def die(message):
    print(f"set_upload_key: {message}", file=sys.stderr)
    sys.exit(1)


def main(argv):
    if len(argv) != 3:
        die("usage: set_upload_key.py <binary> <64 hex characters>")
    path, key_hex = argv[1], argv[2].strip()
    if not re.fullmatch(r"[0-9a-fA-F]{64}", key_hex):
        die("the key must be exactly 64 hex characters (32 bytes)")
    key = bytes.fromhex(key_hex)
    if not any(key):
        die("the key is all zeroes, which the client treats as 'not configured'")

    with open(path, "rb") as handle:
        image = bytearray(handle.read())

    offsets = [m.start() for m in re.finditer(re.escape(MARKER), bytes(image))]
    if not offsets:
        die(f"marker not found in {path}: was it built from this source tree?")
    if len(offsets) > 1:
        die(f"marker appears {len(offsets)} times in {path}: refusing to guess")

    at = offsets[0] + MARKER_SIZE
    if at + KEY_SIZE > len(image):
        die("marker sits too near the end of the file for a key to follow it")
    current = bytes(image[at:at + KEY_SIZE])
    if current == key:
        print(f"set_upload_key: {path} already carries this key (unchanged)")
        return 0
    if any(current):
        die("the slot already holds a different key: rebuild before injecting another")
    if not any(image[offsets[0]:offsets[0] + MARKER_SIZE - len(MARKER)]):
        die("the marker padding is not zero: the slot layout is not what this tool expects")

    image[at:at + KEY_SIZE] = key
    with open(path, "wb") as handle:
        handle.write(image)

    # Read it back through a second open: if this fails, the release would ship
    # a build that silently cannot upload.
    with open(path, "rb") as handle:
        check = handle.read()
    if check[at:at + KEY_SIZE] != key:
        die("the key did not survive the write")

    print(f"set_upload_key: {path} carries the key now (kid is in upload_key.h)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
