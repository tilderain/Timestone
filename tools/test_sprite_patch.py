#!/usr/bin/env python3
"""The sprite fills without their reads (UMVC3Hook/code/sprite_write_patch.h):
the game's own instructions and the replacement are run on the same random
vertex memory, for every 16-bit source value and two million random cases, and
must leave the same bytes. x86-64 Linux only (the code is run as it is)."""
import pathlib
import platform
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

HARNESS = r"""
#include "sprite_write_patch.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>

// Runs a region (a ret is put after it) with r10 = vertices, rbp = rsi =
// source, eax = colour, xmm0 = 0, as the game enters it.
extern "C" void run(void* code, void* vertices, void* source, uint32_t colour);
__asm__(".text\n.globl run\nrun:\n"
        "push %rbp\npush %rbx\npush %rsi\n"
        "mov %rsi,%r10\nmov %rdx,%rbp\nmov %rdx,%rsi\nmov %ecx,%eax\n"
        "xorps %xmm0,%xmm0\ncall *%rdi\n"
        "pop %rsi\npop %rbx\npop %rbp\nret\n");

int main()
{
    const uintptr_t page = 0x14078B000;
    int bad = 0;
    unsigned seed = 1234;
    for (const SpriteWritePatch& patch : kSpriteWritePatches) {
        uint8_t* maps[2];
        for (int k = 0; k < 2; ++k) {
            maps[k] = static_cast<uint8_t*>(mmap(nullptr, 0x36B000, PROT_READ | PROT_WRITE | PROT_EXEC,
                                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            if (maps[k] == MAP_FAILED) return 2;
            uint8_t* at = maps[k] + (patch.address - page);
            memcpy(at, k ? patch.replacement : patch.original, patch.size);
            at[patch.size] = 0xC3;
            const float bias = 32768.0f;
            memcpy(maps[k] + (kSpriteWriteConstant - page), &bias, 4);
        }
        srand(seed++);
        for (int i = 0; i < 2000000; ++i) {
            uint8_t first[0x80], second[0x80], source[0x20];
            for (uint8_t& byte : first) byte = static_cast<uint8_t>(rand());
            for (uint8_t& byte : source) byte = static_cast<uint8_t>(rand());
            if (i < 0x10000) { const uint16_t value = static_cast<uint16_t>(i); memcpy(source + 0x14, &value, 2); }
            memcpy(second, first, sizeof(first));
            const uint32_t colour = static_cast<uint32_t>(rand()) * 2654435761u;
            run(maps[0] + (patch.address - page), first, source, colour);
            run(maps[1] + (patch.address - page), second, source, colour);
            if (memcmp(first, second, sizeof(first)) && bad++ < 3)
                printf("0x%llX differs on case %d\n", static_cast<unsigned long long>(patch.address), i);
        }
    }
    return bad != 0;
}
"""


class SpritePatchTests(unittest.TestCase):
    @unittest.skipUnless(platform.machine() == "x86_64" and platform.system() == "Linux", "runs x86-64 code")
    def test_replacement_leaves_the_same_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "test.cpp"
            binary = pathlib.Path(directory) / "test"
            source.write_text(HARNESS)
            subprocess.run(["g++", "-std=c++20", "-O1", "-Wall", "-Wextra",
                            "-I", str(ROOT / "UMVC3Hook" / "code"), str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_applied_only_over_the_game_s_own_bytes(self):
        source = (ROOT / "UMVC3Hook" / "code" / "d3d9ex.cpp").read_text()
        self.assertIn("memcmp(target, patch.original, patch.size)", source)
        self.assertIn("FlushInstructionCache", source)


if __name__ == "__main__":
    unittest.main()
