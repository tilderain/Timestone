#!/usr/bin/env python3
"""The intro / outro skip's press test (UMVC3Hook/code/skip_press.h)."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

HARNESS = r"""
#undef NDEBUG
#include "skip_press.h"
#include <cassert>

int main()
{
    const uint32_t L = 0x10, M = 0x20;
    {   // A charge held through the outro: another attack still skips.
        SkipPress s;
        assert(!s.Sample(100, L));
        for (int f = 101; f < 160; ++f) assert(!s.Sample(f, L));
        assert(s.Sample(160, L | M));
        assert(!s.Sample(161, L | M));
        assert(!s.Sample(162, L));
        assert(s.Sample(163, L | M));
    }
    {   // From nothing held; the same press is not taken twice in a frame.
        SkipPress s;
        assert(!s.Sample(0, 0));
        assert(s.Sample(1, M));
        assert(!s.Sample(1, M));
        assert(!s.Sample(2, 0));
    }
    {   // Held since before the sampling began, or began again.
        SkipPress s;
        assert(!s.Sample(10, 0));
        assert(!s.Sample(500, L));
        assert(!s.Sample(501, L));
        assert(!s.Sample(3, M)); // the next game counts from the start
        assert(!s.Sample(4, M));
    }
}
"""


class SkipPressTest(unittest.TestCase):
    def test_presses(self):
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "test.cpp"
            binary = pathlib.Path(directory) / "test"
            source.write_text(HARNESS)
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                            f"-I{ROOT / 'UMVC3Hook/code'}", str(source), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
