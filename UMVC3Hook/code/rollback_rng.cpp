//Disable rng for objects we don't restore, stage objects
//Disable character sound rng (for now)

#include "../pch.h"

#include "rollback.h"
#include "rollback_memory.h"
#include "rollback_rng.h"
#include "mk10utils.h"
#include "netplay.h"
#include "controller.h"
#include "gameplay_hooks.h"
#include "spectate.h"
#include "trainingboot.h"
#include "generator_tail_watch.h" // TEMPORARY: see that file.

#include <cstring>

extern void HookLog(const char* fmt, ...);

static constexpr uintptr_t FN_RNG_RANDOM_INT = 0x14014EB30;
static constexpr uintptr_t FN_RNG_ADVANCE = 0x14014EAB0;
static constexpr uintptr_t FN_RNG_LERP_RANDOM = 0x14014EA70;
static constexpr uintptr_t FN_RNG_NEXT_FLOAT = 0x14014EE10;
static constexpr uintptr_t FN_RNG_FLOAT_IN_RANGE = 0x140455550;
static constexpr uintptr_t FN_RNG_INT_IN_RANGE = 0x140455590;
static constexpr uintptr_t FN_RNG_NEXT = 0x14000AF80;
static constexpr uintptr_t FN_RNG_NEXT_IMPL = 0x1404600F0;
static constexpr uintptr_t FN_EFFECT_NEXT_RANDOM = 0x140543B70;
// Stage object classes, their generic FSM helpers, and stage implementations
// live in this image range. Their random results are local presentation state
// and must never advance the shared gameplay stream.
static constexpr uintptr_t STAGE_OBJECT_CODE_BEGIN = 0x1401CFC20;
static constexpr uintptr_t STAGE_OBJECT_CODE_END = 0x140200000;
static constexpr uintptr_t EFFECT_RNG_CALLSITE_A = 0x14080D423;
static constexpr uintptr_t EFFECT_RNG_CALLSITE_B = 0x14080D4A0;
static constexpr uintptr_t SOUND_RNG_CALLSITE_A = 0x1405D4C47;
static constexpr uintptr_t SOUND_RNG_CALLSITE_B = 0x1405D4CBB;
// sGSound::queueVoice5 selects a voice sampler variant directly with the
// global stream; this path does not go through sGSound__selectRandomVoiceVariant.
static constexpr uintptr_t SOUND_VOICE_QUEUE_RNG_CALLSITE = 0x1402AE35A;
// sCamera::jitterStep uses the shared stream for screen shake when its
// logistic-map mode is disabled. Jitter is presentation-only.
static constexpr uintptr_t CAMERA_JITTER_CALLSITE_A = 0x14092E29D;
static constexpr uintptr_t CAMERA_JITTER_CALLSITE_B = 0x14092E2E7;
static constexpr uintptr_t PARTICLE_RNG_CALLSITES[] = {
    0x140550D7B, 0x140550DA2, 0x140550DCE, 0x140550F4B,
    0x140550F5B, 0x140550F92, 0x1405513E2, 0x1407C1789,
};
static constexpr uintptr_t EFFECT_NOISE_RNG_CALLSITES[] = {
    0x14062FE19, 0x14062FE25, 0x14062FE65, 0x14062FE90,
    0x14062FEBD, 0x14062FF4E, 0x14062FF5A, 0x14062FF6F,
    0x14062FFAF,
};
static constexpr uintptr_t CLOUD_RNG_CALLSITES[] = {
    0x14070BFCB, 0x14070BFF2, 0x14070C01E, 0x14070C1A1,
    0x14070C1B1, 0x14070C1E8, 0x14070C642, 0x14076C6BE,
    0x14076CC76, 0x14076CC97, 0x14076CCC3, 0x14076CD75,
    0x14076CD9C, 0x14076CE3B,
};
static constexpr uintptr_t SHADOW_RNG_CALLSITE = 0x14067584B;
static constexpr uintptr_t JIGENZAN_EFFECT_RNG_CALLSITES[] = {
    0x1401C03B0, 0x1401C03D3,
    0x1401C054E, 0x1401C0571,
    0x1401C06FA, 0x1401C071D,
};
static constexpr uintptr_t FN_HSIENKO_SELECT_ANKI = 0x1400A1260;
static constexpr uintptr_t FN_SET_RESERVED_ANKI = 0x1400D4D90;
static constexpr uintptr_t FN_RCHRCPU_RNG_MOD_N = 0x14010FE50;
static constexpr uintptr_t GLOBAL_RNG_STATE = 0x140D765D8;
static constexpr uintptr_t FN_SOUND_RANDOM_VARIANT = 0x1402A9110;

using RandomIntRangeFn = int(__fastcall*)(void*, int, int, void*);
using RngAdvanceFn = float(__fastcall*)(uint64_t, void*);
using RngLerpRandomFn = float(__fastcall*)(uint64_t, float, float, void*);
using RngNextFloatFn = float(__fastcall*)(uint32_t*);
using RngFloatInRangeFn = float(__fastcall*)(float, float);
using RngIntInRangeFn = int(__fastcall*)(int, int);
using RngNextFn = void(__fastcall*)(uint32_t*);
using EffectNextRandomFn = uint64_t(__fastcall*)(void*, int);
using HsienKoSelectAnkiFn = int(__fastcall*)(void*);
using SetReservedAnkiFn = void(__fastcall*)(void*, int);
using RChrCpuRngModNFn = uint32_t(__fastcall*)(void*, uint32_t);

static RandomIntRangeFn oRandomIntRange = nullptr;
static RngAdvanceFn oRngAdvance = nullptr;
static RngLerpRandomFn oRngLerpRandom = nullptr;
static RngNextFloatFn oRngNextFloat = nullptr;
static RngFloatInRangeFn oRngFloatInRange = nullptr;
static RngIntInRangeFn oRngIntInRange = nullptr;
static RngNextFn oRngNext = nullptr;
static RngNextFn oRngNextImpl = nullptr;
static EffectNextRandomFn oEffectNextRandom = nullptr;
static HsienKoSelectAnkiFn oHsienKoSelectAnki = nullptr;
static SetReservedAnkiFn oSetReservedAnki = nullptr;
static RChrCpuRngModNFn oRChrCpuRngModN = nullptr;
static int g_rngTraceFrame = -1;
static int g_rngTraceCount = 0;
static int g_ankiTraceFrame = -1;
static int g_ankiTraceCount = 0;
static int g_ankiReserveTraceFrame = -1;
static int g_ankiReserveTraceCount = 0;

static int RngTraceFrame();

static bool IsStageObjectCallsite(uint64_t caller)
{
    const uint64_t address = caller;
    return address >= _addr(STAGE_OBJECT_CODE_BEGIN) &&
           address < _addr(STAGE_OBJECT_CODE_END);
}

static bool IsPresentationRngCallsite(uint64_t caller)
{
    if (caller == _addr(EFFECT_RNG_CALLSITE_A) ||
           caller == _addr(EFFECT_RNG_CALLSITE_B) ||
           caller == _addr(SOUND_RNG_CALLSITE_A) ||
           caller == _addr(SOUND_RNG_CALLSITE_B) ||
           caller == _addr(SOUND_VOICE_QUEUE_RNG_CALLSITE) ||
           caller == _addr(CAMERA_JITTER_CALLSITE_A) ||
           caller == _addr(CAMERA_JITTER_CALLSITE_B) ||
           caller == _addr(SHADOW_RNG_CALLSITE)) {
        return true;
    }
    for (uintptr_t address : PARTICLE_RNG_CALLSITES)
        if (caller == _addr(address)) return true;
    for (uintptr_t address : EFFECT_NOISE_RNG_CALLSITES)
        if (caller == _addr(address)) return true;
    for (uintptr_t address : CLOUD_RNG_CALLSITES)
        if (caller == _addr(address)) return true;
    for (uintptr_t address : JIGENZAN_EFFECT_RNG_CALLSITES)
        if (caller == _addr(address)) return true;
    return false;
}

// --- The effect stream --------------------------------------------------------------
// Effects draw from sEffect's own XorShift state (+0x3C of the singleton at
// 0x140E17A38), and through the lengths that come of it decide when a shot
// that ends with its effect ends. As one stream with a memory, shared by every
// effect, it could not survive a rollback: an effect the snapshot cannot hold
// is neither rewound nor replayed, so its draws were missing from the stream
// after one, and every effect from then on drew other values than on a peer
// that had not rolled back (seen 2026-12-16, doc/desync_repro.md).
//
// So the stream has no memory any more. An effect's update draws from a state
// seeded from the frame and that effect's own fields, whatever ran before it;
// draws outside any effect's update (a spawn) come from a state seeded from
// the frame alone at the first use in each tick. Nothing here needs rewinding.
static constexpr uintptr_t PTR_SEFFECT = 0x140E17A38;
static constexpr uintptr_t FN_UEFFECT_MOVE = 0x1405E5720;       // uEffect::move
static constexpr uintptr_t FN_UEFFECT_MOVE_AFTER = 0x1405E57A0; // uEffect::moveAfter
extern uint32_t g_resimSerial; // rollback_resim.cpp: one per re-simulation

using EffectUpdateFn = void(__fastcall*)(void*);
static EffectUpdateFn oEffectMove = nullptr;
static EffectUpdateFn oEffectMoveAfter = nullptr;
static uint64_t g_effectStreamTick = ~0ull;

static uint64_t MixEffectSeed(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static void SeedEffectStream(uint32_t* state, uint64_t seed)
{
    for (int i = 0; i < 4; ++i) {
        seed = MixEffectSeed(seed);
        state[i] = (uint32_t)seed | (i == 0 ? 1u : 0u); // never all zero
    }
}

static uint32_t* EffectStream()
{
    const uint64_t sEffect = *(uint64_t*)_addr(PTR_SEFFECT);
    return sEffect ? (uint32_t*)(sEffect + 0x3C) : nullptr;
}

static int32_t EffectStreamFrame()
{
    return g_isResimulating ? g_resimulateCurrentFrame : Controller_GetExecutingFrame();
}

// The stream outside effect updates, seeded once a tick. A frame played again
// by a rollback is another tick of the same frame and starts from the same
// seed, which is the point.
static void BeginEffectStreamTick(uint32_t* state)
{
    const int32_t frame = EffectStreamFrame();
    const uint64_t tick = ((uint64_t)g_resimSerial << 33) |
        ((uint64_t)(g_isResimulating ? 1 : 0) << 32) | (uint32_t)frame;
    if (tick == g_effectStreamTick) return;
    g_effectStreamTick = tick;
    SeedEffectStream(state, 0x5EFFEC7000000000ull ^ (uint32_t)frame);
}

// What tells one effect from another without naming an address or a counter
// of this process: its class, where it is, how long it has run. Two effects
// alike in all of these draw alike, which shows as twins and harms nothing.
static uint64_t EffectSeed(void* effect, uint32_t phase)
{
    const uint8_t* e = (const uint8_t*)effect;
    const auto u32 = [e](size_t at) { return (uint64_t)*(const uint32_t*)(e + at); };
    uint64_t seed = ((uint64_t)(uint32_t)EffectStreamFrame() << 32) | phase;
    seed = MixEffectSeed(seed ^ (*(const uint64_t*)e - _addr(0x140000000))); // class
    // Its own position (an offset, for one that follows something), not the
    // world matrix at +0xC0: that comes out of the parent's joints, which a
    // rollback has been seen to leave different for a few frames.
    seed = MixEffectSeed(seed ^ (u32(0x50) | (u32(0x54) << 32)));            // mPos x, y
    seed = MixEffectSeed(seed ^ u32(0x58));                                  // mPos z
    seed = MixEffectSeed(seed ^ (u32(0x124) | (u32(0x1D4) << 32)));          // mTimer; life timer and frame
    seed = MixEffectSeed(seed ^ (u32(0x1E4) | (u32(0x204) << 32)));          // mSetNo; generator counts
    return seed;
}

static void EffectUpdate(void* effect, EffectUpdateFn original, uint32_t phase)
{
    uint32_t* state = EffectStream();
    if (!state || !effect || !Netplay_IsActive()) {
        original(effect);
        return;
    }
    BeginEffectStreamTick(state);
    uint32_t outside[4];
    std::memcpy(outside, state, sizeof(outside));
    SeedEffectStream(state, EffectSeed(effect, phase));
    original(effect);
    // Whatever this effect drew, the stream outside it is where it was: an
    // effect that is not ticked (one left on live time through a replay)
    // changes nothing for the others.
    std::memcpy(state, outside, sizeof(outside));
}

static void __fastcall hkEffectMove(void* effect)
{
    EffectUpdate(effect, oEffectMove, 1);
}

static void __fastcall hkEffectMoveAfter(void* effect)
{
    // TEMPORARY: the two GeneratorTailWatch calls; remove with generator_tail_watch.cpp.
    const bool badBefore = GeneratorTailWatch_BeforeEffectUpdate(effect);
    EffectUpdate(effect, oEffectMoveAfter, 2);
    GeneratorTailWatch_AfterEffectUpdate(effect, badBefore);
}

static uint64_t __fastcall hkEffectNextRandom(void* effect, int useEffectRng)
{
    if (!GameplayHooks_IsActive()) return oEffectNextRandom(effect, useEffectRng);
    // The native zero path advances the shared gameplay stream. Effects have
    // their own state at sEffect+0x3C, so always draw from that local stream.
    if (Netplay_IsActive() && effect) BeginEffectStreamTick((uint32_t*)((uint8_t*)effect + 0x3C));
    return oEffectNextRandom(effect, 1);
}

using SoundRandomVariantFn = int(__fastcall*)(uint64_t, void*, int);
static SoundRandomVariantFn oSoundRandomVariant = nullptr;

static uint32_t SplitMix32(uint64_t& x)
{
    uint64_t z = (x += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return (uint32_t)(z ^ (z >> 31));
}

// sGSound__selectRandomVoiceVariant picks character voice variants (pain
// clips included, see pain_voice.cpp) with the global XorShift. Online it runs
// on a per-frame stream instead: the global state is swapped for one seeded
// from the frame and the requested cue, then put back. Both peers, and a resim
// of the frame, pick the same voices regardless of what other sounds ran
// first, and gameplay RNG is never touched by audio.
static int __fastcall hkSoundRandomVariant(uint64_t soundContext, void* soundRef, int variant)
{
    if (!Netplay_IsActive())
        return oSoundRandomVariant(soundContext, soundRef, variant);

    const int32_t frame = g_isResimulating ? g_resimulateCurrentFrame : Controller_GetExecutingFrame();
    uint64_t seed = ((uint64_t)(uint32_t)frame << 32) | (uint32_t)variant;
    uint32_t* global = (uint32_t*)_addr(GLOBAL_RNG_STATE);
    uint32_t saved[4];
    std::memcpy(saved, global, sizeof(saved));
    for (int i = 0; i < 4; ++i)
        global[i] = SplitMix32(seed) | (i == 0 ? 1u : 0u); // never all zero
    const int result = oSoundRandomVariant(soundContext, soundRef, variant);
    std::memcpy(global, saved, sizeof(saved));
    return result;
}

// uCharacter__selectProfileVariant picks a character's intro (kind 1) and win
// (kind 2) profile row with percent rolls on the global XorShift, and caches
// the result on the character. The intro pick is made while the battle is
// being set up, before the peers' start-up barrier seeds anything: every
// machine rolled on whatever its own global stream held, so two machines
// could play different intros, and a different intro draws the character's
// own RNG differently once the match runs. Online the intro pick rolls on a
// stream derived from things every machine has (the game number, the six
// characters, and which character is asking), and the global stream is put
// back afterwards.
static constexpr uintptr_t FN_SELECT_PROFILE_VARIANT = 0x140055B50;
static constexpr uintptr_t FN_CHR_GET_TEAM_INDEX = 0x140004AC0;
static constexpr uint32_t UCHARACTER_PROFILE_KIND1 = 0x6828;
static constexpr uint32_t UCHARACTER_DEF_MEMBER_ID = 0x2DAC;
using SelectProfileVariantFn = uint32_t(__fastcall*)(uint64_t, int, uint64_t, int*);
static SelectProfileVariantFn oSelectProfileVariant = nullptr;
extern "C" uint32_t FrameStepper_GetBattleGeneration();

static uint32_t __fastcall hkSelectProfileVariant(uint64_t character, int eventKind,
                                                  uint64_t opponent, int* outMetadata)
{
    if (!Netplay_IsActive() || eventKind != 1 || !character ||
        *(int32_t*)(character + UCHARACTER_PROFILE_KIND1) >= 0)
        return oSelectProfileVariant(character, eventKind, opponent, outMetadata);

    // A spectator numbers games as the players do.
    const uint32_t game = Spectate_IsViewing() ? Spectate_PlayGameId()
                                               : FrameStepper_GetBattleGeneration();
    const TrainingBootConfig& roster = TrainingBoot_GetConfig();
    uint64_t seed = 0x1D7A0C5EEDull ^ ((uint64_t)game << 40);
    for (int i = 0; i < 3; ++i) {
        seed = seed * 131 + (uint32_t)roster.p1Chars[i];
        seed = seed * 131 + (uint32_t)roster.p2Chars[i];
    }
    const uint32_t team = ((uint32_t(__fastcall*)(uint64_t))_addr(FN_CHR_GET_TEAM_INDEX))(character);
    const int32_t member = *(int32_t*)(character + UCHARACTER_DEF_MEMBER_ID);
    seed = seed * 131 + team * 3 + (uint32_t)member;

    uint32_t* global = (uint32_t*)_addr(GLOBAL_RNG_STATE);
    uint32_t saved[4];
    std::memcpy(saved, global, sizeof(saved));
    for (int i = 0; i < 4; ++i)
        global[i] = SplitMix32(seed) | (i == 0 ? 1u : 0u); // never all zero
    const uint32_t result = oSelectProfileVariant(character, eventKind, opponent, outMetadata);
    std::memcpy(global, saved, sizeof(saved));
    HookLog("Netplay: intro profile team=%u member=%d row=%u (game %u)\n", team, member, result,
            game);
    return result;
}

static void __fastcall hkRngNextCommon(uint32_t* state, RngNextFn original,
                                       uint64_t caller)
{
    if (!Netplay_IsActive()) {
        original(state);
        return;
    }

    const bool isolateGlobalRng = state == (uint32_t*)_addr(GLOBAL_RNG_STATE) &&
        (IsStageObjectCallsite(caller) || IsPresentationRngCallsite(caller));
    uint32_t savedGlobal[4] = {};
    if (isolateGlobalRng)
        std::memcpy(savedGlobal, state, sizeof(savedGlobal));

    original(state);

    if (isolateGlobalRng) {
        std::memcpy(state, savedGlobal, sizeof(savedGlobal));
        //HookLog("PRESENTRNG frame=%d resim=%d caller=0x%llX state=preserved\n",
        //        frame, g_isResimulating ? 1 : 0, caller);
    }

}

static void __fastcall hkRngNext(uint32_t* state)
{
    hkRngNextCommon(state, oRngNext,
                    (uint64_t)__builtin_return_address(0));
}

static void __fastcall hkRngNextImpl(uint32_t* state)
{
    hkRngNextCommon(state, oRngNextImpl,
                    (uint64_t)__builtin_return_address(0));
}

static float __fastcall hkRngNextFloat(uint32_t* state)
{
    const uint64_t caller = (uint64_t)__builtin_return_address(0);
    const bool isolate = Netplay_IsActive() &&
        state == (uint32_t*)_addr(GLOBAL_RNG_STATE) &&
        IsStageObjectCallsite(caller);
    uint32_t savedGlobal[4] = {};
    if (isolate)
        std::memcpy(savedGlobal, state, sizeof(savedGlobal));

    const float result = oRngNextFloat(state);
    if (isolate)
        std::memcpy(state, savedGlobal, sizeof(savedGlobal));
    return result;
}

static float __fastcall hkRngFloatInRange(float low, float high)
{
    const uint64_t caller = (uint64_t)__builtin_return_address(0);
    const bool isolate = Netplay_IsActive() &&
        IsStageObjectCallsite(caller);
    uint32_t savedGlobal[4] = {};
    if (isolate)
        std::memcpy(savedGlobal, (void*)_addr(GLOBAL_RNG_STATE),
                    sizeof(savedGlobal));

    const float result = oRngFloatInRange(low, high);
    if (isolate)
        std::memcpy((void*)_addr(GLOBAL_RNG_STATE), savedGlobal,
                    sizeof(savedGlobal));
    return result;
}

static int __fastcall hkRngIntInRange(int low, int high)
{
    const uint64_t caller = (uint64_t)__builtin_return_address(0);
    const bool isolate = Netplay_IsActive() &&
        IsStageObjectCallsite(caller);
    uint32_t savedGlobal[4] = {};
    if (isolate)
        std::memcpy(savedGlobal, (void*)_addr(GLOBAL_RNG_STATE),
                    sizeof(savedGlobal));

    const int result = oRngIntInRange(low, high);
    if (isolate)
        std::memcpy((void*)_addr(GLOBAL_RNG_STATE), savedGlobal,
                    sizeof(savedGlobal));
    return result;
}

static float __fastcall hkRngAdvance(uint64_t stateArg, void* rngOwner)
{
    if (!Netplay_IsActive())
        return oRngAdvance(stateArg, rngOwner);

    uint32_t globalBefore[4] = {};
    uint32_t globalAfter[4] = {};
    std::memcpy(globalBefore, (void*)_addr(GLOBAL_RNG_STATE), sizeof(globalBefore));
    const uint64_t caller = (uint64_t)__builtin_return_address(0);
    const bool presentationCaller =
        IsStageObjectCallsite(caller) || IsPresentationRngCallsite(caller);
    float result = oRngAdvance(stateArg, rngOwner);
    std::memcpy(globalAfter, (void*)_addr(GLOBAL_RNG_STATE), sizeof(globalAfter));
    const bool usedGlobalRng =
        std::memcmp(globalBefore, globalAfter, sizeof(globalBefore)) != 0;

    if (presentationCaller && usedGlobalRng) {
        std::memcpy((void*)_addr(GLOBAL_RNG_STATE), globalBefore,
                    sizeof(globalBefore));
        //HookLog("PRESENTRNGADV frame=%d resim=%d caller=0x%llX state=preserved\n",
        //        frame, g_isResimulating ? 1 : 0, caller);
    }
    return result;
}

static float __fastcall hkRngLerpRandom(uint64_t context, float low, float high,
                                        void* rngOwner)
{
    if (!Netplay_IsActive())
        return oRngLerpRandom(context, low, high, rngOwner);

    const uint64_t caller = (uint64_t)__builtin_return_address(0);
    uint32_t before[4] = {};
    std::memcpy(before, (void*)_addr(GLOBAL_RNG_STATE), sizeof(before));
    const float result = oRngLerpRandom(context, low, high, rngOwner);
    uint32_t after[4] = {};
    std::memcpy(after, (void*)_addr(GLOBAL_RNG_STATE), sizeof(after));
    const bool usedGlobalRng =
        std::memcmp(before, after, sizeof(before)) != 0;

    if (usedGlobalRng && IsPresentationRngCallsite(caller))
        std::memcpy((void*)_addr(GLOBAL_RNG_STATE), before, sizeof(before));

    return result;
}

static uint32_t __fastcall hkRChrCpuRngModN(void* cpu, uint32_t modulus)
{
    if (!Netplay_IsActive())
        return oRChrCpuRngModN(cpu, modulus);

    return rand() % modulus;
    uint32_t savedState[4];
    void* globalState = (void*)_addr(GLOBAL_RNG_STATE);
    std::memcpy(savedState, globalState, sizeof(savedState));
    uint32_t result = oRChrCpuRngModN(cpu, modulus);
    std::memcpy(globalState, savedState, sizeof(savedState));
    return result;
}

static int RngTraceFrame()
{
    uint64_t replay = *(uint64_t*)_addr(0x140d4d9d8);
    return replay ? *(int32_t*)(replay + 0x54) : -1;
}

static bool IsAnkihouRngCaller(uint64_t caller, void* rngOwner)
{
    if (rngOwner && GetObjectDti((uint64_t)rngOwner) == (uint64_t)_addr(0x140D455F8))
        return true;
    return caller == (uint64_t)_addr(0x1400A1289) ||
           caller == (uint64_t)_addr(0x14018BAF1) ||
           caller == (uint64_t)_addr(0x14018B5C2) ||
           caller == (uint64_t)_addr(0x14018D245 + 5) ||
           caller == (uint64_t)_addr(0x14018D299 + 5);
}

static int __fastcall hkRandomIntRange(void* stateArg, int low, int high,
                                       void* rngOwner)
{
    uint64_t caller = (uint64_t)__builtin_return_address(0);
    if (!IsAnkihouRngCaller(caller, rngOwner))
        return oRandomIntRange(stateArg, low, high, rngOwner);

    int frame = RngTraceFrame();
    if (frame != g_rngTraceFrame) {
        g_rngTraceFrame = frame;
        g_rngTraceCount = 0;
    }

    uint32_t globalBefore[4] = {};
    uint32_t ownerBefore[4] = {};
    std::memcpy(globalBefore, (void*)_addr(0x140D765D8), sizeof(globalBefore));
    if (rngOwner)
        std::memcpy(ownerBefore, (uint8_t*)rngOwner + 0x2D80, sizeof(ownerBefore));

    int result = oRandomIntRange(stateArg, low, high, rngOwner);

    uint32_t globalAfter[4] = {};
    uint32_t ownerAfter[4] = {};
    std::memcpy(globalAfter, (void*)_addr(0x140D765D8), sizeof(globalAfter));
    if (rngOwner)
        std::memcpy(ownerAfter, (uint8_t*)rngOwner + 0x2D80, sizeof(ownerAfter));

    if (g_rngTraceCount++ < 32) {
        /*HookLog("RNGTRACE frame=%d resim=%d caller=0x%llX stateArg=0x%llX owner=0x%llX "
                "range=[%d,%d] result=%d global=%08X,%08X,%08X,%08X->%08X,%08X,%08X,%08X "
                "ownerRng(+0x2D80)=%08X,%08X,%08X,%08X->%08X,%08X,%08X,%08X\n",
                frame, g_isResimulating ? 1 : 0, caller, (uint64_t)stateArg,
                (uint64_t)rngOwner, low, high, result,
                globalBefore[0], globalBefore[1], globalBefore[2], globalBefore[3],
                globalAfter[0], globalAfter[1], globalAfter[2], globalAfter[3],
                ownerBefore[0], ownerBefore[1], ownerBefore[2], ownerBefore[3],
                ownerAfter[0], ownerAfter[1], ownerAfter[2], ownerAfter[3]);*/
    }
    return result;
}

static int __fastcall hkHsienKoSelectAnki(void* character)
{
    if (!character)
        return oHsienKoSelectAnki(character);

    int frame = RngTraceFrame();
    if (frame != g_ankiTraceFrame) {
        g_ankiTraceFrame = frame;
        g_ankiTraceCount = 0;
    }

    uint32_t reservedBefore = *(uint32_t*)((uint8_t*)character + 0x68FC);
    uint32_t commandBefore = *(uint32_t*)((uint8_t*)character + 0x13C4);
    uint32_t actionId = *(uint32_t*)((uint8_t*)character + 0x1310);
    uint32_t rngBefore[4] = {};
    std::memcpy(rngBefore, (uint8_t*)character + 0x2D80, sizeof(rngBefore));

    int result = oHsienKoSelectAnki(character);

    uint32_t rngAfter[4] = {};
    std::memcpy(rngAfter, (uint8_t*)character + 0x2D80, sizeof(rngAfter));
    uint64_t caller = (uint64_t)__builtin_return_address(0);

    if (g_ankiTraceCount++ < 64) {
        /*HookLog("ANKITRACE frame=%d resim=%d caller=0x%llX char=0x%llX action=0x%08X "
                "reserved=%d commandBefore(+0x13C4)=%08X callbackResult=%d "
                "rng(+0x2D80)=%08X,%08X,%08X,%08X->%08X,%08X,%08X,%08X\n",
                frame, g_isResimulating ? 1 : 0, caller, (uint64_t)character,
                actionId, (int32_t)reservedBefore, commandBefore, result,
                rngBefore[0], rngBefore[1], rngBefore[2], rngBefore[3],
                rngAfter[0], rngAfter[1], rngAfter[2], rngAfter[3]);*/
    }
    return result;
}

static void __fastcall hkSetReservedAnki(void* character, int value)
{
    if (!character)
        return oSetReservedAnki(character, value);

    int frame = RngTraceFrame();
    if (frame != g_ankiReserveTraceFrame) {
        g_ankiReserveTraceFrame = frame;
        g_ankiReserveTraceCount = 0;
    }

    uint32_t before = *(uint32_t*)((uint8_t*)character + 0x68FC);
    uint32_t actionId = *(uint32_t*)((uint8_t*)character + 0x1310);
    uint64_t caller = (uint64_t)__builtin_return_address(0);
    oSetReservedAnki(character, value);

    if (g_ankiReserveTraceCount++ < 32) {
        /*HookLog("ANKIRESERVE frame=%d resim=%d caller=0x%llX object=0x%llX "
                "action=0x%08X before=%d after=%d\n",
                frame, g_isResimulating ? 1 : 0, caller, (uint64_t)character,
                actionId, (int32_t)before, value);*/
    }
}

void Rollback_InitRngHooks()
{
    MH_STATUS status = GameplayHooks_Create((LPVOID)_addr(FN_EFFECT_NEXT_RANDOM),
                                     (LPVOID)&hkEffectNextRandom,
                                     (LPVOID*)&oEffectNextRandom);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_EFFECT_NEXT_RANDOM));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable effect RNG isolation (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook effect RNG isolation (%d)\n", status);
    }

    const struct { uintptr_t address; LPVOID detour; LPVOID* original; } effectUpdates[] = {
        {FN_UEFFECT_MOVE, (LPVOID)&hkEffectMove, (LPVOID*)&oEffectMove},
        {FN_UEFFECT_MOVE_AFTER, (LPVOID)&hkEffectMoveAfter, (LPVOID*)&oEffectMoveAfter},
    };
    for (const auto& hook : effectUpdates) {
        status = GameplayHooks_Create((LPVOID)_addr(hook.address), hook.detour, hook.original);
        if (status == MH_OK) status = GameplayHooks_QueueEnable((LPVOID)_addr(hook.address));
        if (status != MH_OK)
            HookLog("Rollback: failed to hook the effect update at 0x%llX for its own draws (%d)\n",
                    (unsigned long long)hook.address, status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_SELECT_PROFILE_VARIANT),
                                  (LPVOID)&hkSelectProfileVariant,
                                  (LPVOID*)&oSelectProfileVariant);
    if (status == MH_OK)
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_SELECT_PROFILE_VARIANT));
    if (status != MH_OK)
        HookLog("Rollback: failed to hook intro profile selection (%d)\n", status);

    status = GameplayHooks_Create((LPVOID)_addr(FN_SOUND_RANDOM_VARIANT),
                                  (LPVOID)&hkSoundRandomVariant,
                                  (LPVOID*)&oSoundRandomVariant);
    if (status == MH_OK)
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_SOUND_RANDOM_VARIANT));
    if (status != MH_OK)
        HookLog("Rollback: failed to hook sound variant RNG (%d)\n", status);

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_NEXT),
                                      (LPVOID)&hkRngNext,
                                      (LPVOID*)&oRngNext);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RNG_NEXT));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable next-state RNG trace (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook next-state RNG trace (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_NEXT_IMPL),
                           (LPVOID)&hkRngNextImpl,
                           (LPVOID*)&oRngNextImpl);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RNG_NEXT_IMPL));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable implementation RNG trace (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook implementation RNG trace (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_NEXT_FLOAT),
                           (LPVOID)&hkRngNextFloat,
                           (LPVOID*)&oRngNextFloat);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RNG_NEXT_FLOAT));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable stage RNG float isolation (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook stage RNG float consumers (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_FLOAT_IN_RANGE),
                           (LPVOID)&hkRngFloatInRange,
                           (LPVOID*)&oRngFloatInRange);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RNG_FLOAT_IN_RANGE));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable stage float-range isolation (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook stage float ranges (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_INT_IN_RANGE),
                           (LPVOID)&hkRngIntInRange,
                           (LPVOID*)&oRngIntInRange);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RNG_INT_IN_RANGE));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable stage integer-range isolation (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook stage integer ranges (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_ADVANCE),
                                     (LPVOID)&hkRngAdvance,
                                     (LPVOID*)&oRngAdvance);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RNG_ADVANCE));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable shared RNG trace (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook shared RNG trace (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_LERP_RANDOM),
                           (LPVOID)&hkRngLerpRandom,
                           (LPVOID*)&oRngLerpRandom);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RNG_LERP_RANDOM));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable lerp RNG isolation (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook lerp RNG isolation (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RCHRCPU_RNG_MOD_N),
                                      (LPVOID)&hkRChrCpuRngModN,
                                      (LPVOID*)&oRChrCpuRngModN);
    if (status == MH_OK) {
        status = GameplayHooks_QueueEnable((LPVOID)_addr(FN_RCHRCPU_RNG_MOD_N));
        if (status != MH_OK)
            HookLog("Rollback: failed to enable CPU RNG hook (%d)\n", status);
    } else {
        HookLog("Rollback: failed to hook CPU RNG dispatch (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_RNG_RANDOM_INT),
                                     (LPVOID)&hkRandomIntRange,
                                     (LPVOID*)&oRandomIntRange);
    // Intentionally left disabled; this hook is diagnostic-only.
    if (status != MH_OK) {
        HookLog("Rollback: failed to hook Ankihou RNG trace (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_HSIENKO_SELECT_ANKI),
                           (LPVOID)&hkHsienKoSelectAnki,
                           (LPVOID*)&oHsienKoSelectAnki);
    // Intentionally left disabled; this hook is diagnostic-only.
    if (status != MH_OK) {
        HookLog("Rollback: failed to hook Hsien-Ko Anki selector trace (%d)\n", status);
    }

    status = GameplayHooks_Create((LPVOID)_addr(FN_SET_RESERVED_ANKI),
                           (LPVOID)&hkSetReservedAnki,
                           (LPVOID*)&oSetReservedAnki);
    // Intentionally left disabled; this hook is diagnostic-only.
    if (status != MH_OK) {
        HookLog("Rollback: failed to hook Hsien-Ko Anki reserve trace (%d)\n", status);
    }
}
