"""Input suggestions predict the game's next pad read from the poller's samples."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <cassert>
#include <cstdint>
#include "input_suggest_logic.h"
using namespace InputSuggestLogic;
using namespace InputLatchLogic;

// The latch's own read (input_latch.cpp, InputLatch_XInput), buttons and triggers.
static Pad LatchRead(const Pad& shown, uint64_t sampled, const Pad& now, uint8_t threshold) {
    const XWindow w = Unpack(Merge(sampled, now.buttons, now.left, now.right));
    Pad out = now;
    out.buttons = ResolveOpposites(Report<uint16_t>(shown.buttons, w.anyDown, now.buttons), now.buttons);
    out.left = ReportTrigger(shown.left, now.left, w.maxLeft, threshold);
    out.right = ReportTrigger(shown.right, now.right, w.maxRight, threshold);
    return out;
}

int main() {
    const uint8_t trigger = 30;
    const int16_t stick = 8000;

    // The decode, bit for bit as sPad::cnvX360Pad has it.
    static_assert(Decode({0x1000, 0, 0, 0, 0, 0, 0}, trigger, stick) == 0x4000);   // A
    static_assert(Decode({0x8000, 0, 0, 0, 0, 0, 0}, trigger, stick) == 0x1000);   // Y
    static_assert(Decode({0x0001, 0, 0, 0, 0, 0, 0}, trigger, stick) == 0x10);     // up
    static_assert(Decode({0x0008, 0, 0, 0, 0, 0, 0}, trigger, stick) == 0x20);     // right
    static_assert(Decode({0, 31, 30, 0, 0, 0, 0}, trigger, stick) == 0x400);       // strictly above
    static_assert(Decode({0, 0, 0, 8001, 0, 0, 0}, trigger, stick) == 0x20000);    // stick right
    static_assert(Decode({0, 0, 0, 8000, 0, 0, 0}, trigger, stick) == 0);
    static_assert(Decode({0, 0, 0, -8001, 8001, 0, 0}, trigger, stick) == 0x90000); // up-left
    static_assert(Decode({0, 0, 0, 0, 0, 0, -8001}, trigger, stick) == 0x400000);

    // Opposing directions, D-pad against stick included.
    static_assert(ApplySOCD(0x20 | 0x80) == 0x80);
    static_assert(ApplySOCD(0x10 | 0x40) == 0x10);
    static_assert(ApplySOCD(0x20 | 0x80000) == 0x80000);
    static_assert(ApplySOCD(0x1000 | 0x20) == (0x1000 | 0x20));
    // A released left tap must not override held right before facing conversion.
    constexpr auto back = NextRead({}, Pad{10, 0, 0, 0, 0, 0, 0}, Sample(4, 0, 0), trigger);
    static_assert(ApplySOCD(Decode(back, trigger, stick)) == 0x60);

    // The remap is the OR of each bit's own mapping.
    uint32_t table[RemapBits] = {};
    table[4] = 0x4; table[5] = 0x1; table[12] = 0x10; table[14] = 0x20 | 0x40;
    assert(Remap(0x10 | 0x1000 | 0x4000, table) == (0x4 | 0x10 | 0x20 | 0x40));
    assert(Remap(0x800000 | 0x2, table) == 0);

    // What is predicted for the next read is what the latch then gives the
    // game, whenever nothing else happens before that read: every pair of
    // shown state and window, with the pad left where the poller last saw it.
    uint32_t seed = 12345;
    auto next = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    for (int round = 0; round < 20000; ++round) {
        Pad shown{}, pad{};
        shown.buttons = next() & 0xF3FF;
        shown.left = next() & 0xFF;
        shown.right = next() & 0xFF;
        uint64_t window = Sample(next() & 0xF3FF, next() & 0xFF, next() & 0xFF);
        const int samples = next() % 4;
        for (int i = 0; i <= samples; ++i) {
            pad.buttons = next() & 0xF3FF;
            pad.left = next() & 0xFF;
            pad.right = next() & 0xFF;
            pad.lx = static_cast<int16_t>(next());
            pad.ly = static_cast<int16_t>(next());
            window = Merge(window, pad.buttons, pad.left, pad.right);
        }
        const Pad predicted = NextRead(shown, pad, window, trigger);
        const Pad read = LatchRead(shown, window, pad, trigger);
        assert(predicted.buttons == read.buttons && predicted.left == read.left &&
               predicted.right == read.right && predicted.lx == pad.lx && predicted.ly == pad.ly);
        assert(Decode(predicted, trigger, stick) == Decode(read, trigger, stick));
    }

    // A tap inside the window is already certain: letting go does not undo it.
    {
        const Pad shown{}, tapped{0x1000, 0, 0, 0, 0, 0, 0}, released{};
        uint64_t window = Sample(0, 0, 0);
        window = Merge(window, tapped.buttons, 0, 0);
        assert(Decode(NextRead(shown, tapped, window, trigger), trigger, stick) == 0x4000);
        window = Merge(window, released.buttons, 0, 0);
        assert(Decode(NextRead(shown, released, window, trigger), trigger, stick) == 0x4000);
    }
    // DirectInput pad: a hat value and its class's own value decode alike.
    static_assert(HatState(0xFFFFFFFF) == 0 && HatValue(0) == 0xFFFFFFFF);
    for (int state = 1; state < DiHatStates; ++state) assert(HatState(HatValue(state)) == state);
    static_assert(HatState(4400) == HatState(4500) && HatState(8999) == 2 && HatState(9001) == 4);
    static_assert(HatState(35999) == 8 && HatState(36000) == 1 && HatState(65535) == 1);
    {
        DiDecode decode{};
        decode.base = 0x400;                       // an axis held past its threshold
        decode.button[0] = 0x4000 | 0x400;         // collected with that axis: base bits ride along
        decode.button[3] = 0x1000;
        decode.hat[HatState(9000)] = 0x20 | 0x400; // right
        assert(Decode(decode, 0, 0xFFFFFFFF) == 0x400);
        assert(Decode(decode, 1u << 0 | 1u << 3, 9000) == (0x4000 | 0x1000 | 0x20 | 0x400));
        // A tap queued since the last read is shown at the next one, and the
        // hat is wherever its newest event left it.
        const DeviceEvent events[] = {{DiButtonOffset + 3, 0x80}, {DiHatOffset, 9000},
                                      {DiButtonOffset + 3, 0}, {4, 12345}};
        uint32_t hat = 0xFFFFFFFF;
        assert(NextButtons(0, 0, events, 4, &hat, decode) == 1u << 3 && hat == 9000);
        // Nothing queued: the next read shows where the last window ended,
        // which undoes a tap that was shown this frame.
        hat = 0xFFFFFFFF;
        assert(NextButtons(1u << 3, 0, nullptr, 0, &hat, decode) == 0 && hat == 0xFFFFFFFF);
        assert(NextButtons(1u << 3, 1u << 3, nullptr, 0, &hat, decode) == 1u << 3);
        // Let go and pressed again inside the window: stays down.
        const DeviceEvent again[] = {{DiButtonOffset, 0}, {DiButtonOffset, 0x80}};
        assert(NextButtons(1, 1, again, 2, &hat, decode) == 1);
        // A left tap against right held at the read is dropped, as in the latch.
        DiDecode pad{};
        pad.button[1] = 0x20; pad.button[2] = 0x80; pad.button[4] = 0x1000;
        const DeviceEvent reverse[] = {{DiButtonOffset + 2, 0x80}, {DiButtonOffset + 4, 0x80},
                                       {DiButtonOffset + 2, 0}, {DiButtonOffset + 4, 0},
                                       {DiButtonOffset + 1, 0x80}};
        hat = 0xFFFFFFFF;
        assert(NextButtons(0, 0, reverse, 5, &hat, pad) == (1u << 1 | 1u << 4));
    }
    // Keyboard: the keys bound to actions, by the game's offset-to-key table.
    {
        uint8_t keyOfOffset[256] = {};
        keyOfOffset[0x1E] = 'A';   // DIK_A
        keyOfOffset[0x2A] = 0xA0;  // DIK_LSHIFT -> VK_LSHIFT
        KeyAction actions[KeyActionCount] = {};
        actions[0] = {'A', 0x10};
        actions[1] = {0x10, 0x40}; // bound to Shift, either one
        actions[2] = {0, 0x8000};  // a mouse button: never from the keys
        Keys none{};
        const DeviceEvent press[] = {{0x1E, 0x80}, {0x2A, 0x80}, {0x99, 0x80}};
        Keys next = NextKeys(none, none, press, 3, keyOfOffset, actions);
        assert(KeyboardInput(next, actions) == (0x10 | 0x40));
        // Shift let go: the generic key goes with it.
        const DeviceEvent release[] = {{0x2A, 0}};
        next = NextKeys(next, next, release, 1, keyOfOffset, actions);
        assert(KeyboardInput(next, actions) == 0x10);
        {   // An up tap against down held at the read is dropped, as in the latch.
            uint8_t offsets[256] = {};
            offsets[0x11] = 'W'; offsets[0x1F] = 'S';
            KeyAction wasd[KeyActionCount] = {};
            wasd[0] = {'W', 0x10}; wasd[1] = {'S', 0x40};
            const DeviceEvent blip[] = {{0x1F, 0x80}, {0x11, 0x80}, {0x11, 0}};
            assert(KeyboardInput(NextKeys(none, none, blip, 3, offsets, wasd), wasd) == 0x40);
        }
        // A tap: shown for the one frame.
        const DeviceEvent tap[] = {{0x1E, 0x80}, {0x1E, 0}};
        assert(KeyboardInput(NextKeys(none, none, tap, 2, keyOfOffset, actions), actions) == 0x10);
    }
    // A stick is not latched: back inside the threshold, the direction is gone.
    {
        const Pad shown{}, pushed{0, 0, 0, 20000, 0, 0, 0}, centred{};
        uint64_t window = Sample(0, 0, 0);
        assert(Decode(NextRead(shown, pushed, window, trigger), trigger, stick) == 0x20000);
        assert(Decode(NextRead(shown, centred, window, trigger), trigger, stick) == 0);
    }
}
'''


class InputSuggestTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("g++"), "native g++ required")
    def test_prediction_arithmetic(self):
        with tempfile.TemporaryDirectory(prefix="input-suggest-") as temporary:
            cpp = Path(temporary) / "test.cpp"
            executable = Path(temporary) / "test"
            cpp.write_text(HARNESS)
            subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "UMVC3Hook/code"),
                            str(cpp), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    unittest.main()
