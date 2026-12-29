# Material Cache Bandaids: Potential Root Fix and Removal Plan

## Status

Reconciled **2026-10-26** with `rollback_runtime.cpp`, permitted model/snapshot
source, and read-only Ghidra **8193** (`umvc3.exe.unpacked.exe`, base
`0x140000000`). Existing crash observations and the overlap example below are
historical evidence, not a newly reproduced failure. No runtime changes, builds,
tests or shared Ghidra mutations were made.

This document describes a suspected rollback snapshot corruption path and a
plan for removing the runtime material-cache guards after the root cause is
verified. The snapshot overlap is currently a hypothesis, not a confirmed
diagnosis.

The crash logger's `character_dti` interior-object label is not proof of an
overlap. It classifies addresses using a nominal `0x6A60` character extent, so
an address reported as `uFeliciaF+0x6970` may be a separate allocation that
happens to follow the character.

## Observed Failure

The recurring failure sequence was:

1. A character material cache initially contained valid `nDraw::MaterialChar`
   objects.
2. After rollback, one or more cache entries contained null pointers or objects
   reduced to the generic `MtObject` vtable at `0x140A6A510`.
3. Native material traversals assumed every entry was valid and dispatched
   virtual methods through the stale object.
4. Repairing the cache repeatedly delayed the crash but eventually exhausted or
   corrupted renderer/allocator state.

Relevant native paths include:

| Address | Function | Failure |
|---:|---|---|
| `0x14055FBC0` | `uBaseModel__resetMaterials` | Releases and rebuilds runtime material entries |
| `0x14055FDC0` | `uBaseModel_vfn22` | Iterates cached entries for render-binding refresh |
| `0x140564110` | `uToonModel__method_140564110` | Calls material virtual `+0x38` |
| `0x1405DCCA0` | cached render-binding refresh | Assumes its material/model argument is non-null |
| `0x140549F50` | Material-control value getter (historically misnamed joint-position lookup) | Traverses the target's material entries; its output is not established as a joint position |

Material objects and their reference counts are process-local renderer state.
They must not be restored from a gameplay snapshot or released repeatedly while
headless resimulation is replaying historical action transitions.

## Current Mitigations

`rollback_runtime.cpp` currently contains defensive behavior:

- Character and character-weapon material resets are suppressed during
  resimulation.
- Suppressed resets mark the model for one deferred live validation.
- `uBaseModel_vfn22` and `uToonModel__method_140564110` repair a marked cache
  before entering native unchecked traversals.
- The historically named `hkGetJointPos` guard at `0x140549F50` returns the
  native default vector when target material entries fail validation during
  resimulation; do not infer joint-lookup semantics from its source/log name.
- Character model post-move and particle-generator model presentation updates
  are omitted during headless replay.
- `uBaseModel__resetMaterials` clears recycled entries before native code can
  invoke their unrelated virtual methods. If any non-null entry is invalid,
  the current sanitizer zeros the **entire array**, including apparently valid
  aliases, before native reset. This deliberately avoids uncertain releases;
  it is containment with possible leaks, not ownership recovery.

Checked source anchors: `rollback_runtime.cpp:134-223` (roster/weapon matching,
release-slot validity, fixed 64-entry pending list), `536-636` (reset/repair),
`664-704` (misnamed getter guard and character-only post filter), and
`995-1049` (hook installation attempts). Pending-list overflow is silently
unrecorded; pointer identity and a callable vtable do not prove allocation
generation or semantic ownership. A count of zero is considered cache-ready.
The hooks attempt installation individually, so source presence is not proof
that every guard succeeded in a running process.

Native instruction correction: `0x14055FAC0` is `JMP 0x140564110`.
The latter calls material virtual `+0x38` at `0x140564158`, then ORs the
`isCBuffer` predicate into model `+0x4FC` at `0x140564172`. Thus the existing
repair hook at `0x140564110` also covers callers through that thunk; it does
not make the loop a pure-rendering no-op. `0x1405E0530` gates on animation
`+0x98`, samples/setters through the evaluator at `0x1405DA590`, **then**
advances active clocks within the four slots. Sampler setter `0x1405DEDB0` can release/incRef
resources. The proposed omission/removal policy must preserve those contracts.

These measures are useful crash containment, but the material reset suppression,
pending repair list, and render-time validation are bandaids. They react to a
split renderer timeline instead of proving that snapshots cannot corrupt it.

## Primary Root-Cause Hypothesis

`BuildRegionsUncached()` historically expanded every character smaller than
`0x6A60` to the nominal character size. A valid helper subclass can be smaller
than that fallback. Capturing the expanded range may therefore include the next
heap allocation.

One observed layout was:

```text
uFeliciaF object       = 0xF7F4770
Hulk material entries = 0xF7FB0E0
difference             = 0x6970
```

If the live `uFeliciaF` DTI size is below `0x6970`, a forced `0x6A60` snapshot
region includes Hulk's material pointer array. Restoring that region can
resurrect historical material pointers after their reference-counted objects
have been destroyed.

The earlier snapshot correction used the reported DTI size when it was at least the
verified shared `cChr` boundary `0x68F0`; `0x6A60` became only a fallback for an
invalid size. This remains a plausible root-level correction, not a freshly
verified current `BuildRegionsUncached` contract: that implementation was outside
this pass's permitted reads. It must be verified against runtime allocation
boundaries rather than inferred from this retained note.

Current, narrower ownership evidence is visible in
`concrete_snapshot.cpp:1210-1236`: concrete **shot** restore preserves the
material cache pointer/count together (`+0x110..+0x120`), joint ownership header,
and actor resource/helper block (`+0x13E8..+0x1440`). Its class-specific shot
playback exceptions are not a universal character/material isolation proof.
`ConcreteCharacterSnapshot_RestoreFields` (`1513-1551`) still combines detected
tail scalars with verified/generated ranges; the explicit-range proposal below
must not be represented as fully implemented for the entire character body.

## Verification Plan

### 1. Record Exact Object Extents

For each object in both character lists, capture the following in a debug-only
snapshot manifest:

- Object address.
- DTI address and name.
- Raw `DecodeDtiSize()` result.
- Final snapshot region size.
- End address of the region.

The manifest should be emitted once per roster generation or included in the
existing snapdump output. It should not become permanent per-frame logging.

### 2. Record Process-Local Material Ranges

For every live character model, record:

- Model address.
- Material entry-array address at `model+0x110`.
- Entry count at `model+0x118`.
- Byte interval `[entries, entries + count * 8)`.

Compare these intervals against every rollback region. Any intersection is a
snapshot contract violation unless the region is explicitly the material owner,
which character gameplay snapshots must never be.

### 3. Add Region-Overlap Validation

In debug builds, sort snapshot regions by start address and reject or report:

- Regions that overlap one another unexpectedly.
- Character regions extending beyond their decoded DTI size.
- Regions intersecting known material arrays, renderer command buffers, model
  resources, or other process-local ownership ranges.
- External regions whose owner slot no longer points to the captured allocation.

The release implementation should trim or omit an invalid region rather than
silently accepting an overlap.

### 4. Confirm the Writer

Use snapdump data to compare a material array immediately before and after
`Rollback_RestoreSnapshot()`. The root cause is confirmed only if a restore
changes the array without a native material operation occurring between the two
captures.

If restore does not write the array, the investigation must move to material
ownership and refcount transitions. In that case, capture the exact caller of
the final release and determine which second owner retained an uncounted alias.

## Preferred Root Fix

### Exact Region Sizes

Always use the decoded DTI allocation size when it is plausible. A nominal size
must only recover a missing or corrupt DTI size; it must never enlarge a valid
smaller derived class.

The fallback should also be bounded by the containing committed allocation when
that boundary can be identified safely.

### Explicit Character Restore Ranges

The stronger long-term fix is to stop restoring the entire character body and
then heuristically preserving values that look like pointers. Packed flags and
float pairs can resemble pointers, while renderer-owned scalar fields may not.

Character restore should instead copy an explicit manifest of deterministic
gameplay ranges:

- Action and status state.
- Position, velocity, hitbox, damage, input, and command matcher state.
- Verified concrete-character scalar tails.
- External gameplay allocations with validated owner slots.

It should explicitly omit:

- `uBaseModel` resource and material ownership.
- Material arrays and reference counts.
- Render command pages and dirty-command caches.
- Scene layers, shaders, particle models, and presentation-only transforms.
- Weak pointers whose targets are reconstructed separately.

This removes dependence on `IsLikelyPointer()` as the primary ownership policy
and makes accidental restoration of adjacent allocations much harder.

### Headless Presentation Boundary

Headless replay should advance gameplay effect lifetimes and deterministic
effect state without executing model/material presentation work. Newly created
resimulation effects may still require enough resource initialization for their
gameplay state, but renderer material cloning and particle-model transforms
should occur only on the live timeline or during an explicit post-resimulation
presentation rebuild.

The boundary should be defined by native function behavior rather than broad DTI
class exclusions. A function can be skipped only after confirming that it does
not mutate gameplay state, RNG, effect lifetime, collision, or ownership needed
by later deterministic code.

## Bandaid Removal Plan

Removal must be staged so a regression identifies which invariant remains
broken.

### Phase 1: Prove Snapshot Isolation

Keep all guards enabled while running the overlap validator. Require:

- No snapshot region intersects any material entry array.
- No valid DTI size is expanded past its allocation.
- Material arrays remain byte-identical across restore unless native live code
  changes them.
- No material object reaches the generic `MtObject` vtable while still cached.

### Phase 2: Remove Lazy Render Repair

Disable the hooks for:

- `uBaseModel_vfn22` at `0x14055FDC0`.
- `uToonModel__method_140564110` at `0x140564110`.

Retain the reset sanitizer temporarily. Stress test ordinary rollback and F9
roster restarts. Any stale traversal here means snapshot isolation or material
ownership is still incorrect.

### Phase 3: Remove Pending Material Repairs

Remove:

- `g_pendingMaterialRepairs`.
- `MarkMaterialRepairPending()` and related lookup/removal helpers.
- Deferred live validation from the render hooks.

At this stage, a suppressed headless reset must be unnecessary because the live
material cache remains valid and presentation state is rebuilt through a proven
live-only path.

### Phase 4: Remove the Reset Sanitizer

Remove stale-entry clearing from `hkResetMaterials` and restore the native reset
call for live execution. Keep headless suppression only if testing proves that
native character resets mutate renderer ownership during resimulation.

If no headless reset suppression is necessary after the snapshot contract is
fixed, remove the reset detour entirely.

### Phase 5: Reassess Adjacent Guards

The misnamed material-value getter guard at `0x140549F50` and the particle-model
filter were introduced from related headless presentation crashes, but they are
not strictly material-cache repairs. Remove them only after independently
proving that their respective target material tables and effect-model resources
are initialized and owned correctly during resimulation. They are separate
proof obligations, not two joint-table fixes.

## Stress-Test Matrix

Each removal phase should pass:

- Local F7 rollback tests at depths 1 through 15.
- Two-peer netplay at low latency and at approximately 300 ms RTT.
- Repeated F9 roster restarts across at least 20 battles.
- Felicia, Hulk, Hsien-Ko, Phoenix Wright, Firebrand, Shuma-Gorath, and effect-
  heavy teams.
- Assists, tag transitions, TAC, DHC, throws, supers, and KO transitions.
- Repeated rollback during action changes that normally call material reset.
- Checksum agreement and no growth in render-command, material, or effect
  allocations.

## Acceptance Criteria

The material bandaids can be removed when all of the following hold:

- Snapshot manifests show no process-local render ownership in restored regions.
- Material arrays do not change across restore.
- Native material resets never encounter null, recycled, or aliased entries.
- No material-related access violation occurs during extended stress testing.
- Render-command page use remains bounded across repeated battles.
- Effect and character visuals recover correctly after rollback.
- Both peers retain deterministic gameplay checksums.

Until these criteria are met, the runtime guards should be treated as temporary
containment, not as the final rollback architecture. Explicit per-guard switches
are a removal/testing recommendation, not a verified current implementation.
No source evidence in the inspected runtime establishes the older experimental
global material-post timing or exact-class skip as currently installed; see
[`material_post_scope_20261016.md`](material_post_scope_20261016.md).

## Deferred resets are carried out, not only validated (2026-11-20)

Static analysis, Ghidra 8192; not yet confirmed in a running match.

X-Factor's dark pulse is `uCharacter__updateTeamMaterialEffect` `0x1400419D0`
(called from `uCharacter__moveAfter` `0x14004C360`, which runs in resim). While
the team flag `cChrTeam::mFlag & 0x8000` is set it starts three repeating
colour jobs (0.5 -> 0.1 over 60 frames; `uActorGameModel__getMaterialColorJob`
slot 1 and two siblings), sets `mMaterialEffectFlags (+0x152C) |= 2` and the
latch `+0x41FC = 1`. When the flag clears it calls vfn `+0x220`
(`uActorGameModel__initializeSelectedMaterialVjobs` `0x140200430`, stops the
jobs whose bit is clear) and then vfn `+0x438`
(`uCharacter__resetMaterialsIfAlive` `0x14004CD80` ->
`uBaseModel__resetAllMaterial` `0x14055FBC0`), which is what puts the original
colours back. `uCharacter__move_base` does the same for flag bit 4 at
`0x14004C030`.

`hkResetMaterials` skips that reset for a live character during resim and
marks the model. `RepairPendingMaterialCache` then re-ran the reset only if
the cache failed validation, so with a healthy cache the reset was dropped: the
jobs were stopped, nothing restored the colours, and the character stayed dark
whenever X-Factor ended inside a replayed frame. It now performs the marked
reset on the first live pass (and leaves the mark alone while still replaying).

Cost: a reset marked in a replay whose outcome is later rolled back is still
carried out once. An active job rewrites its colours the next frame, and the
X-Factor stencil `0x69` is set again on every X-Factor frame (below). A stencil
set once by something else (a cut-in) is not re-applied until its owner does.

## X-Factor state audit (2026-11-20)

Static analysis, Ghidra 8192. Where X-Factor lives and what a rollback does
with it:

| State | Where | Rollback |
|---|---|---|
| Active flag, timer, set time, resistance time, level, per-level set times, armour flag, stock count | `cChrTeam::mFlag & 0x8000`, `+0xC0`, `+0xC4`, `mXFactorResAddTime`, `+0xDC`, `+0xC8..+0xD0`, `mArmorXFactor`, `+0x2A8` | Whole team object (`TEAM_SIZE 0x2C0`) is saved and restored |
| The ability itself: speed, damage and flag payload | `cChrAbility` at `uCharacter+0x1560`, six inline `Prim` of `0x80` from `+0x1570`, type at `Prim+0x0C` (4 = X-Factor) | `Prim+0x08..+0x77` restored; the sound cookie `+0x78` stays live |
| Dark-pulse latch and its flag bits | `+0x41FC`, `mMaterialEffectFlags +0x152C & 2`, `mNo2F +0x1500 & 0x8000000` | Restored with the character |
| Dark-pulse jobs | slot 1 of the colour, specular and reflective job arrays (`0x140042000`, `0x140042060`, `0x140042030`) | Not rewound: presentation |
| Outline stencil `0x69` / `3` | `nDraw::Material` of the model and weapons | Not rewound: presentation |
| Screen filter | `uXFactorOutlineFilter__move 0x140139750` | Recomputed from the abilities every frame |
| Aura effect 0x24 | spawned by `getCharacterInstallPointer 0x140023B70` | An ordinary effect; ends itself when the ability is gone |

Activation is `0x140021740` (team): request bit `0x10000` from the character's
ability flags, then `mFlag |= 0x8000`, level, `initializeCharacterXFactorAbility
0x140021170` per member, announcer and voice requests, stock decrement. Expiry
is the tail of `cChrTeam__updateAggregateState 0x140022870`: flag cleared,
`cChrAbility__resetSlotByType(4)` per member. `Prim::updateAndExpire
0x140024E90` calls vfn `+0x338` (`uCharacter__hideChildMaterialsIfInactive`,
stencil `0x69`) on every X-Factor frame and `Prim::reset 0x140024BC0` calls vfn
`+0x340` (`uCharacter__restoreChildMaterials`, stencil `3`). No shot class
tests for X-Factor: nothing about projectiles is specific to it.

Two gaps, both presentation and both now closed:

1. The end-of-pulse material reset dropped when it fell in a replayed frame
   (section above).
2. A restore that removes X-Factor rewrites the ability slot and the latch
   directly, so neither `Prim::reset` nor the pulse cleanup runs. When the
   X-Factor only existed in predicted frames (a local activation that the
   corrected timeline refuses, for instance because the character was in fact
   hit first), the stencil stayed `0x69` and the three jobs kept pulsing with
   the latch at 0, for the rest of the round. The character restore now
   compares live and saved state and, on that transition, calls
   `Rollback_EndStaleXFactorPresentation`: vfn `+0x340`, and for a lost pulse
   vfn `+0x88` on the three jobs plus an owed material reset. If the replay
   activates X-Factor again the game sets everything up again.

Not covered here: a `uGameEffectModel` with control bit `0x8000000` keeps its
own stencil latch (`+0x8A8 & 0x10000000`, `updateOwnerState 0x14013B700`); a
phantom X-Factor can leave such a model at `0x69`, visible only as an outline
during the opponent's X-Factor. Sounds requested at activation go through the
sound layer and were not audited.

## A deferred character reset goes through vfn +0x438 (2026-12-21)

Static analysis, Ghidra 8192; not yet confirmed in a running match.

Firebrand's Luminous Body is a texture swap, not a colour job:
`uRedArremer__local_1400bcbc0` replaces two textures on every material of the
model, and the flag is byte `+0x68FD`. Any material reset rebuilds the
materials with the stock textures, so his vfn `+0x438`
(`uFirebrand__resetHitbox` `0x1400BEB90`, misnamed) is the base
`uCharacter__resetMaterialsIfAlive` followed by the swap again while the flag
is set. The carried-out deferred reset called `uBaseModel__resetAllMaterial`
directly, so the swap was lost and he stayed in his normal colours until the
install ended. It now calls vfn `+0x438` for a character on either team list.

The other overrides of `+0x438`: `uRedArremerSh` `0x1400C06D0` (shadow
textures, flag `+0x6908`), `uHsienKo` and `uShumaGorath` (ability 0xE / 7
active: set the material colours and skip the reset), `uPhoenixWright`
(weapon textures for body type 7 outside Japanese).

Not covered: a restore that takes the install away or brings it back writes
`+0x68FD` directly, and nothing swaps the textures to match until the next
reset.
