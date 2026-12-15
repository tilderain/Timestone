// Input suggestions, sending side. See input_suggest.h.
#include "../pch.h"
#include "input_suggest.h"

#include "controller.h"
#include "input_latch.h"
#include "netplay.h"

#include <dinput.h>
#include <atomic>

using namespace InputSuggestLogic;
using InputLatchLogic::Keys;

extern "C" bool Pad_SlotIsXInputTwin(uint64_t pad, uint32_t slot);

namespace {
// The decode hooks are handed a pad slot from this offset on (doc/pad.md);
// the XInput user index and the two thresholds are relative to that.
constexpr uint32_t SlotDecodeBase = 0x58;
constexpr uint32_t SlotUser = 0x18, SlotTriggerThreshold = 0x1D, SlotStickThreshold = 0x1E;
// Events looked at per device and poll: more than a frame of play queues.
constexpr DWORD PeekEvents = 64;
// The poller keeps running this long after the last frame that needed it.
constexpr ULONGLONG PollerHoldMs = 200;

struct XRead {
    uint64_t slotBase;
    uint32_t user;
    uint8_t triggerThreshold;
    int16_t stickThreshold;
    Pad shown;
};

// This frame's reads. Game thread only.
XRead g_xReads[PAD_MAX_SLOTS];
uint32_t g_xReadCount = 0;
InputSuggestDiRead g_diReads[PAD_MAX_SLOTS];
uint32_t g_diReadCount = 0;
InputSuggestKeyboardRead g_keyboardRead{};
bool g_keyboardReadValid = false;
bool g_modelMissed = false;
bool g_holdsDevices = false; // the context has device references to give back

// What the poller predicts from. Written by the game thread once a frame,
// read by the poller every millisecond.
struct Context {
    uint32_t epoch;          // g_epoch when it was published; stale once that moves on
    uint32_t generation;
    int32_t targetFrame;
    uint32_t otherPads;      // slots the poller cannot see, as last read
    uint32_t keyboardInput;  // the keyboard's part while it is not predicted
    uint32_t remap[RemapBits];
    XRead pads[PAD_MAX_SLOTS];
    uint32_t padCount;
    InputSuggestDiRead diPads[PAD_MAX_SLOTS];
    uint32_t diPadCount;
    bool keyboardPredicted;
    InputSuggestKeyboardRead keyboard;
    KeyAction keys[KeyActionCount];
};
SRWLOCK g_lock = SRWLOCK_INIT;
Context g_context{};
// Moves on at every pad read and every publication, so that a poll which
// looked at the devices under an older picture is dropped.
std::atomic<uint32_t> g_epoch{1};
// The logical input the opponent has last been told of for the target frame:
// to begin with, the input of the frame before it.
std::atomic<uint32_t> g_lastSent{0};
std::atomic<uint32_t> g_sent{0}, g_modelMisses{0};
std::atomic<ULONGLONG> g_pollerWantedTick{0};

Pad FromState(const XInputState* state)
{
    return {state->wButtons, state->bLeftTrigger, state->bRightTrigger,
            state->sThumbLX, state->sThumbLY, state->sThumbRX, state->sThumbRY};
}

// The devices of a context are kept alive by a reference each, from the frame's
// input capture to the next pad read: the poller may be in the middle of one.
void ForEachDevice(const Context& context, void (*call)(IDirectInputDevice8A*))
{
    for (uint32_t i = 0; i < context.diPadCount; ++i)
        if (context.diPads[i].device) call(static_cast<IDirectInputDevice8A*>(context.diPads[i].device));
    if (context.keyboardPredicted && context.keyboard.device)
        call(static_cast<IDirectInputDevice8A*>(context.keyboard.device));
}

// The game thread's side of the lock. The poller holds it for the few
// microseconds a poll takes, but it can lose the processor inside them, and
// the game thread must not stand still for that: it tries for a moment and
// then does without (no suggestions for a frame; references given back a
// frame later).
bool TryLockForGame()
{
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (TryAcquireSRWLockExclusive(&g_lock)) return true;
        for (int i = 0; i < 8; ++i) YieldProcessor();
    }
    return false;
}

// The events queued on a device since the game last drained it, left in place.
int Peek(void* device, DeviceEvent* out)
{
    DIDEVICEOBJECTDATA events[PeekEvents];
    DWORD count = PeekEvents;
    const HRESULT result = static_cast<IDirectInputDevice8A*>(device)->GetDeviceData(
        sizeof(DIDEVICEOBJECTDATA), events, &count, DIGDD_PEEK);
    if (FAILED(result)) return 0; // not buffered, lost: nothing known beyond the last read
    for (DWORD i = 0; i < count; ++i)
        out[i] = {events[i].dwOfs, events[i].dwData};
    return static_cast<int>(count);
}
} // namespace

bool InputSuggest_Collecting()
{
    return Netplay_IsActive() && !Netplay_IsSpectator();
}

void InputSuggest_BeginPadRead()
{
    g_xReadCount = g_diReadCount = 0;
    g_keyboardReadValid = false;
    g_epoch.fetch_add(1, std::memory_order_relaxed);
    // The devices are given back before the game's own read of them, where
    // it also closes and reopens one that dropped out: a reference left on a
    // closed pad would keep it acquired under the game's feet.
    if (g_holdsDevices && TryLockForGame()) {
        ForEachDevice(g_context, [](IDirectInputDevice8A* device) { device->Release(); });
        g_context.diPadCount = 0;
        g_context.keyboardPredicted = false;
        g_context.epoch = 0;
        ReleaseSRWLockExclusive(&g_lock);
        g_holdsDevices = false;
    }
}

void InputSuggest_NoteXInputRead(uint64_t slotBase, const XInputState* shown)
{
    if (g_xReadCount >= PAD_MAX_SLOTS || !slotBase || !shown) return;
    XRead& read = g_xReads[g_xReadCount++];
    read.slotBase = slotBase;
    read.user = *(const uint32_t*)(slotBase + SlotUser);
    read.triggerThreshold = *(const uint8_t*)(slotBase + SlotTriggerThreshold);
    read.stickThreshold = *(const int16_t*)(slotBase + SlotStickThreshold);
    read.shown = FromState(shown);
}

void InputSuggest_NoteDirectInputRead(const InputSuggestDiRead& read)
{
    if (g_diReadCount < PAD_MAX_SLOTS && read.slotBase && read.device)
        g_diReads[g_diReadCount++] = read;
}

void InputSuggest_NoteKeyboardRead(const InputSuggestKeyboardRead& read)
{
    g_keyboardRead = read;
    g_keyboardReadValid = read.device != nullptr;
}

bool InputSuggest_TakeModelMiss()
{
    const bool missed = g_modelMissed;
    g_modelMissed = false;
    return missed;
}

void InputSuggest_PublishFrame(const InputSuggestFrame& frame)
{
    static Context next; // large; game thread only
    next = {};
    next.generation = frame.generation;
    next.targetFrame = frame.targetFrame;
    memcpy(next.remap, frame.remap, sizeof(next.remap));
    memcpy(next.keys, frame.keys, sizeof(next.keys));

    // The same slots the game's input was merged from (ReadAllPadSlots): the
    // XInput and DirectInput ones as they were shown to the game, any other
    // as it reads.
    uint32_t padInput = 0;
    for (uint32_t slot = 0; slot < PAD_MAX_SLOTS && frame.pad; ++slot) {
        const uint64_t slotBase = frame.pad + slot * PAD_SLOT_STRIDE;
        if (!*(const uint8_t*)(slotBase + PAD_SLOT_ACTIVE) ||
            !*(const uint8_t*)(slotBase + PAD_SLOT_DEVICE_KIND) ||
            Pad_SlotIsXInputTwin(frame.pad, slot))
            continue;
        const XRead* xRead = nullptr;
        for (uint32_t i = 0; i < g_xReadCount; ++i)
            if (g_xReads[i].slotBase == slotBase + SlotDecodeBase) xRead = &g_xReads[i];
        const InputSuggestDiRead* diRead = nullptr;
        for (uint32_t i = 0; i < g_diReadCount; ++i)
            if (g_diReads[i].slotBase == slotBase + SlotDecodeBase) diRead = &g_diReads[i];
        if (xRead && xRead->user < 4) {
            next.pads[next.padCount++] = *xRead;
            padInput |= Decode(xRead->shown, xRead->triggerThreshold, xRead->stickThreshold);
        } else if (diRead) {
            next.diPads[next.diPadCount++] = *diRead;
            padInput |= Decode(diRead->decode, diRead->shown, diRead->hat) | diRead->keptDirections;
        } else {
            const uint32_t input = *(const uint32_t*)(slotBase + PAD_SLOT_INPUT);
            next.otherPads |= input;
            padInput |= input;
        }
    }

    // The keyboard is predicted while its keys alone account for its part of
    // the input. Otherwise (the game is taking player 1 from the pad and
    // gives the keys nothing, or a mouse button is in it) that part is
    // carried along as it is.
    next.keyboardInput = frame.keyboardInput;
    if (g_keyboardReadValid &&
        KeyboardInput(g_keyboardRead.shown, next.keys) == frame.keyboardInput) {
        next.keyboardPredicted = true;
        next.keyboard = g_keyboardRead;
    }
    if (!next.padCount && !next.diPadCount && !next.keyboardPredicted)
        return; // nothing here the poller can follow

    // The model against the game: the same device state must give the same
    // input, or nothing predicted from it is worth sending.
    padInput = ApplySOCD(padInput);
    if (padInput != frame.padInput ||
        (Remap(padInput, next.remap) | frame.keyboardInput) != frame.logicalInput) {
        g_modelMisses.fetch_add(1, std::memory_order_relaxed);
        g_modelMissed = true;
        return;
    }

    const ULONGLONG now = GetTickCount64();
    const bool pollerNeeded = next.diPadCount || next.keyboardPredicted;
    const bool wake = pollerNeeded &&
        now - g_pollerWantedTick.load(std::memory_order_relaxed) >= PollerHoldMs;

    if (!TryLockForGame()) return;
    ForEachDevice(next, [](IDirectInputDevice8A* device) { device->AddRef(); });
    ForEachDevice(g_context, [](IDirectInputDevice8A* device) { device->Release(); });
    g_holdsDevices = pollerNeeded;
    g_lastSent.store(frame.logicalInput, std::memory_order_relaxed);
    next.epoch = g_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
    g_context = next;
    ReleaseSRWLockExclusive(&g_lock);
    if (pollerNeeded) g_pollerWantedTick.store(now, std::memory_order_relaxed);
    if (wake) InputLatch_WakePoller();
}

uint32_t InputSuggest_Epoch()
{
    return g_epoch.load(std::memory_order_relaxed);
}

bool InputSuggest_WantsPoller()
{
    return GetTickCount64() - g_pollerWantedTick.load(std::memory_order_relaxed) < PollerHoldMs;
}

void InputSuggest_Poll(uint32_t epoch, const Pad pads[4], const bool sampled[4],
                       const uint64_t windows[4])
{
    uint32_t generation = 0, logical = 0;
    int32_t targetFrame = -1;
    {
        AcquireSRWLockShared(&g_lock);
        const Context& context = g_context;
        // The picture this poll's samples belong to, and still the newest.
        bool usable = context.epoch == epoch && g_epoch.load(std::memory_order_relaxed) == epoch;
        uint32_t padInput = context.otherPads;
        for (uint32_t i = 0; usable && i < context.padCount; ++i) {
            const XRead& read = context.pads[i];
            if (!sampled[read.user]) {
                usable = false; // the pad did not answer: nothing known about it
                break;
            }
            padInput |= Decode(NextRead(read.shown, pads[read.user], windows[read.user],
                                        read.triggerThreshold),
                               read.triggerThreshold, read.stickThreshold);
        }
        DeviceEvent events[PeekEvents];
        for (uint32_t i = 0; usable && i < context.diPadCount; ++i) {
            const InputSuggestDiRead& read = context.diPads[i];
            uint32_t hat = read.hat;
            const uint32_t buttons =
                NextButtons(read.shown, read.end, events, Peek(read.device, events), &hat,
                            read.decode);
            padInput |= Decode(read.decode, buttons, hat);
        }
        uint32_t keyboardInput = context.keyboardInput;
        if (usable && context.keyboardPredicted) {
            const InputSuggestKeyboardRead& read = context.keyboard;
            keyboardInput = KeyboardInput(
                NextKeys(read.shown, read.end, events, Peek(read.device, events),
                         read.keyOfOffset, context.keys),
                context.keys);
        }
        // The game may have read its devices while this was being worked
        // out: what was peeked is then no longer "since the last read".
        if (usable && g_epoch.load(std::memory_order_relaxed) == epoch) {
            logical = Remap(ApplySOCD(padInput), context.remap) | keyboardInput;
            if (logical != g_lastSent.load(std::memory_order_relaxed)) {
                g_lastSent.store(logical, std::memory_order_relaxed);
                generation = context.generation;
                targetFrame = context.targetFrame;
            }
        }
        ReleaseSRWLockShared(&g_lock);
    }
    if (targetFrame < 0) return;
    g_sent.fetch_add(1, std::memory_order_relaxed);
    Netplay_SendInputSuggestion(generation, targetFrame, logical);
}

void InputSuggest_TakeStats(uint32_t* sent, uint32_t* modelMisses)
{
    *sent = g_sent.exchange(0, std::memory_order_relaxed);
    *modelMisses = g_modelMisses.exchange(0, std::memory_order_relaxed);
}
