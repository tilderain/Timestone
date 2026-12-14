#pragma once
#include <cstdint>
#include "input_latch_logic.h"

// Pure arithmetic for input_suggest.cpp, kept free of Windows types so
// tools/test_input_suggest.py can compile it natively.
//
// Everything here mirrors something the game or the mod does to a pad between
// the hardware and a character:
//   NextRead  the sub-frame latch's rule (input_latch_logic.h);
//   Decode    sPad::cnvX360Pad (0x1405111B0);
//   ApplySOCD the mod's own clean-up of opposing directions;
//   Remap     cChrInput::buttonRemap (0x14002DA30), as a table.
namespace InputSuggestLogic {

struct Pad {
    uint16_t buttons;        // XINPUT_GAMEPAD::wButtons
    uint8_t left, right;     // triggers
    int16_t lx, ly, rx, ry;  // sticks
};

// What the game's next read of a pad will be given, if nothing more happens:
// `shown` is what it was given at its last read, `current` the pad now, and
// `window` everything the poller has sampled since that read. Buttons and
// triggers are latched, so a change already in the window is certain; sticks
// are whatever they are at the read.
constexpr Pad NextRead(const Pad& shown, const Pad& current, uint64_t window,
                       uint8_t triggerThreshold)
{
    const InputLatchLogic::XWindow w = InputLatchLogic::Unpack(
        InputLatchLogic::Merge(window, current.buttons, current.left, current.right));
    Pad next = current;
    next.buttons = InputLatchLogic::ResolveOpposites(
        InputLatchLogic::Report<uint16_t>(shown.buttons, w.anyDown, current.buttons), current.buttons);
    next.left = InputLatchLogic::ReportTrigger(shown.left, current.left, w.maxLeft,
                                               triggerThreshold);
    next.right = InputLatchLogic::ReportTrigger(shown.right, current.right, w.maxRight,
                                                triggerThreshold);
    return next;
}

// sPad::cnvX360Pad: an XInput state as the pad slot's button mask.
constexpr uint32_t Decode(const Pad& pad, uint8_t triggerThreshold, int16_t stickThreshold)
{
    const uint16_t b = pad.buttons;
    uint32_t mask = 0;
    if (b & 0x0010) mask |= 0x8;      // Start
    if (b & 0x0020) mask |= 0x1;      // Back
    if (b & 0x0001) mask |= 0x10;     // D-pad up
    if (b & 0x0002) mask |= 0x40;     // D-pad down
    if (b & 0x0004) mask |= 0x80;     // D-pad left
    if (b & 0x0008) mask |= 0x20;     // D-pad right
    if (b & 0x8000) mask |= 0x1000;   // Y
    if (b & 0x2000) mask |= 0x2000;   // B
    if (b & 0x1000) mask |= 0x4000;   // A
    if (b & 0x4000) mask |= 0x8000;   // X
    if (b & 0x0100) mask |= 0x100;    // LB
    if (b & 0x0200) mask |= 0x200;    // RB
    if (b & 0x0040) mask |= 0x2;      // L3
    if (b & 0x0080) mask |= 0x4;      // R3
    if (pad.left > triggerThreshold) mask |= 0x400;
    if (pad.right > triggerThreshold) mask |= 0x800;
    const int high = stickThreshold, low = -static_cast<int>(stickThreshold);
    if (pad.ly > high) mask |= 0x10000;
    if (pad.ly < low) mask |= 0x40000;
    if (pad.lx < low) mask |= 0x80000;
    if (pad.lx > high) mask |= 0x20000;
    if (pad.ry > high) mask |= 0x100000;
    if (pad.ry < low) mask |= 0x400000;
    if (pad.rx < low) mask |= 0x800000;
    if (pad.rx > high) mask |= 0x200000;
    return mask;
}

// Resolve simultaneous opposing direction bits (D-pad 0x10..0x80, left stick
// 0x10000..0x80000).
constexpr uint32_t ApplySOCD(uint32_t input)
{
    if ((input & 0x80020) == 0x80020) input &= 0xFFFFFFDF;
    if ((input & 0x20080) == 0x20080) input &= 0xFFFDFFFF;
    if ((input & 0xA0) == 0xA0) input &= 0xFFFFFFDF;
    if ((input & 0xA0000) == 0xA0000) input &= 0xFFFDFFFF;
    if ((input & 0x40010) == 0x40010) input &= 0xFFFBFFFF;
    if ((input & 0x10040) == 0x10040) input &= 0xFFFFFFBF;
    if ((input & 0x50) == 0x50) input &= 0xFFFFFFBF;
    if ((input & 0x50000) == 0x50000) input &= 0xFFFBFFFF;
    return input;
}

// cChrInput::buttonRemap gives each pad bit a set of logical actions and ORs
// them, so remapping any mask is the OR of what its bits map to alone.
constexpr int RemapBits = 24;
constexpr uint32_t Remap(uint32_t padMask, const uint32_t table[RemapBits])
{
    uint32_t logical = 0;
    for (int bit = 0; bit < RemapBits; ++bit)
        if (padMask >> bit & 1) logical |= table[bit];
    return logical;
}

// ---------------------------------------------------------------------------
// DirectInput pads and the keyboard: devices with an event buffer. The poller
// looks at the events queued since the game's last read without taking them.
// ---------------------------------------------------------------------------
struct DeviceEvent {
    uint32_t offset; // DIDEVICEOBJECTDATA::dwOfs
    uint32_t data;   // ...::dwData
};

// sPad::cnvWinPad (0x1405108E0) maps a pad's buttons, hat and axes to the
// slot's mask through a table of its own per device, and every bit of the
// mask is an OR of single objects. So the mask for any set of buttons and any
// hat position is the OR of what each gives alone, which the game thread
// collects by running the game's decode on a copy of the slot. The axes are
// part of `base` and stay as they were at the last read.
constexpr int DiButtonCount = 32;
constexpr int DiHatStates = 9; // centred, then the eight directions clockwise from up
constexpr uint32_t DiButtonOffset = 0x30, DiHatOffset = 0x20; // in c_dfDIJoystick2
struct DiDecode {
    uint32_t base;
    uint32_t button[DiButtonCount];
    uint32_t hat[DiHatStates];
};

// A hat reports hundredths of a degree clockwise from up, and the game takes
// any negative value for centred. Its four direction tests are ranges with
// the same boundaries whichever way a device's map turns them, so every value
// falls into one of nine classes that decode alike: centred, the four exact
// directions and the four spans between them. HatValue gives one value of
// each, which for a hat that only reports the eight directions is the value
// itself.
constexpr int HatState(uint32_t value)
{
    if (static_cast<int32_t>(value) < 0) return 0;
    if (value == 0 || value >= 36000) return 1;
    if (value < 9000) return 2;
    if (value == 9000) return 3;
    if (value < 18000) return 4;
    if (value == 18000) return 5;
    if (value < 27000) return 6;
    if (value == 27000) return 7;
    return 8;
}

constexpr uint32_t HatValue(int state)
{
    return state <= 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(state - 1) * 4500u;
}

constexpr uint32_t Decode(const DiDecode& decode, uint32_t buttons, uint32_t hat)
{
    uint32_t mask = decode.base | decode.hat[HatState(hat)];
    for (int i = 0; i < DiButtonCount; ++i)
        if (buttons >> i & 1) mask |= decode.button[i];
    return mask;
}

// The buttons the game's next read will be shown (the latch's rule for
// buffered devices, input_latch.cpp CnvWinPad): `shown` at its last read,
// `end` where the buttons stood when that read's window closed, and the
// events since. `hat` is brought up to its newest value.
inline uint32_t NextButtons(uint32_t shown, uint32_t end, const DeviceEvent* events,
                            int count, uint32_t* hat, const DiDecode& decode)
{
    InputLatchLogic::EventWindow<uint32_t> window{};
    window.Begin(end);
    for (int i = 0; i < count; ++i) {
        const uint32_t button = events[i].offset - DiButtonOffset;
        if (button < static_cast<uint32_t>(DiButtonCount))
            window.Event(1u << button, (events[i].data & 0x80) != 0);
        else if (events[i].offset == DiHatOffset)
            *hat = events[i].data;
    }
    return InputLatchLogic::DropOpposedTaps(
        InputLatchLogic::Report(shown, window.anyDown, window.state), window.state,
        [&](uint32_t buttons) { return Decode(decode, buttons, *hat); });
}

// The keyboard's part of the logical input: sGameConfig (0x140251F10) gives
// each of twenty actions one key, and the action's bits while it is held.
constexpr int KeyActionCount = 20;
struct KeyAction {
    uint8_t key;     // virtual-key code, 0 for none (or a mouse button)
    uint32_t input;
};

inline uint32_t KeyboardInput(const InputLatchLogic::Keys& held, const KeyAction* actions)
{
    uint32_t input = 0;
    for (int i = 0; i < KeyActionCount; ++i)
        if (actions[i].key && (held.w[actions[i].key >> 5] >> (actions[i].key & 31) & 1))
            input |= actions[i].input;
    return input;
}

// The keys the game's next read will be shown. `keyOfOffset` is the game's
// table from DirectInput key offsets to virtual-key codes. Shift, Ctrl and
// Alt are held while either of their two keys is, as in the game.
// The keys bound to up, down, left and right, for the latch's rule on
// opposite directions (logical input bits 0x10, 0x40, 0x80, 0x20).
inline InputLatchLogic::DirectionKeys DirectionKeysOf(const KeyAction* actions)
{
    InputLatchLogic::DirectionKeys directions{};
    constexpr uint32_t bits[4] = {0x10, 0x40, 0x80, 0x20};
    for (int d = 0; d < 4; ++d)
        for (int i = 0; i < KeyActionCount && !directions.key[d]; ++i)
            if (actions[i].input & bits[d]) directions.key[d] = actions[i].key;
    return directions;
}

inline InputLatchLogic::Keys NextKeys(const InputLatchLogic::Keys& shown,
                                      const InputLatchLogic::Keys& end,
                                      const DeviceEvent* events, int count,
                                      const uint8_t* keyOfOffset, const KeyAction* actions)
{
    using InputLatchLogic::Keys;
    InputLatchLogic::EventWindow<Keys> window;
    window.Begin(end);
    for (int i = 0; i < count; ++i) {
        const uint8_t key = events[i].offset < 256 ? keyOfOffset[events[i].offset] : 0;
        if (key) window.Event(Keys::Bit(key), (events[i].data & 0x80) != 0);
    }
    Keys next = InputLatchLogic::ResolveOpposites(
        InputLatchLogic::Report(shown, window.anyDown, window.state), window.state,
        DirectionKeysOf(actions));
    const uint32_t sides = next.w[5]; // 0xA0..0xA5: left and right Shift, Ctrl, Alt
    next.w[0] &= ~(7u << 0x10);       // 0x10..0x12: Shift, Ctrl, Alt
    if (sides & 0x03) next.w[0] |= 1u << 0x10;
    if (sides & 0x0C) next.w[0] |= 1u << 0x11;
    if (sides & 0x30) next.w[0] |= 1u << 0x12;
    return next;
}

} // namespace InputSuggestLogic
