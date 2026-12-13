#!/usr/bin/env python3
"""The gzip writer for uploaded logs (UMVC3Hook/code/gzip_logic.h), read back by Python's gzip."""
import gzip
import os
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

HARNESS = r"""
#include "gzip_logic.h"
#include <cstdio>
int main()
{
    std::vector<uint8_t> in, out;
    for (int c; (c = std::getchar()) != EOF;) in.push_back(static_cast<uint8_t>(c));
    GzipLogic::Gzip(in.data(), in.size(), out);
    return std::fwrite(out.data(), 1, out.size(), stdout) == out.size() ? 0 : 1;
}
"""


class GzipTests(unittest.TestCase):
    def test_round_trips(self):
        log = b"".join(b"[Netplay] Frame %d | RTT: %d ms | route=Relay (SDR) loss=0.%d%%\n"
                       % (i * 300, 30 + i % 5, i % 7) for i in range(20000))
        cases = [b"", b"a", b"ab", b"abc", b"aaaa" * 100000, bytes(range(256)) * 300,
                 os.urandom(200000), pathlib.Path(__file__).read_bytes(), log]
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "test.cpp"
            binary = pathlib.Path(directory) / "test"
            source.write_text(HARNESS)
            subprocess.run(["g++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-I", str(ROOT / "UMVC3Hook" / "code"),
                            str(source), "-o", str(binary)], check=True)
            for case in cases:
                packed = subprocess.run([str(binary)], input=case, capture_output=True, check=True).stdout
                self.assertEqual(gzip.decompress(packed), case)
            self.assertLess(len(packed) * 5, len(log))     # the last case: a repetitive log


if __name__ == "__main__":
    unittest.main()
