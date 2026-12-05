# Hang 2026-12-05 10:16 — Havok broadphase spin (not LiteShaders, documented for hand-off)

Status: **open, not fixed, not LiteShaders code.** Written for another agent to pick up. No code changed for it.

## What happened
- Build: LiteShaders 0.30.7 (branch batch-a), AE 1.7.104, modlist "The Last Prophet" (MO2), FSMP (hdtsmp64.dll) loaded.
  Features on: DLSS, Frame Generation, ER TAA, Linear Lighting, Reverse-Z, ER Volumetric Fog (+ ER fog volumes).
- The user was walking a shoreline near a waterfall, testing 0.30.7 (camera turns, 1st/3rd person toggle, ER fog toggle).
- `SkyrimSE.exe` went "Not Responding". Last LiteShaders.log line 10:16:00.458, checked 10:16:51:
  ```
  [10:16:00.457] [ERFogVolumes] auto: model 'effects\ambient\fxmistlow02halfvisadjust.nif' matched 'mist' ...
  [10:16:00.458] [ERFogVolumes] auto: model 'effects\fxwaterfallmistblast.nif' matched 'mist' ...
  ```
  Two Streamline warnings before it ("Frame rate over 100.00ms, reseting frame timer", 10:15:50 and 10:16:00): the
  frame time was already spiking 10 s before the stall.

## Evidence (cdb, non-invasive attach `cdb -pv -p <pid>`, two samples ~1 min apart)
Raw busy-thread stacks + `!runaway`: `docs/evidence/hang-2026-12-05-cdb-busy-threads.txt` (paths scrubbed).

`!runaway` (user-mode CPU): three threads spinning, everything else idle.

| Thread | CPU | Top of stack (SkyrimSE RVA -> AE 1.7.104 id) |
|---|---|---|
| 22 (0x48b8) | 1:31 | +0x110a583 = id81098+0x3d3 <- id80482+0x11d <- id64231+0x26e <- id61417 <- id77851+0x48c <- id18870 <- task chain (0xebc248 ...) |
| 186 (0x11ac) | 1:28 | +0x110a3ed = id81098+0x23d <- id80482+0x11d <- id64231+0x26e <- id80691+0x12a (thread entry) |
| 187 (0x4168) | 1:28 | +0xc26486 = id64803+0xd6 <- id81107+0x7a <- id80482+0xe1 <- id64231+0x26e <- id80691+0x12a |
| 0 main (0x9ef4) | 0:49, waiting | NtWaitForSingleObject <- id35409+0x31 <- id36564+0xac4 <- **hdtsmp64+0x52bbe** <- id36544+0x165 (main loop) |

Function identity (skyrim_re toolkit, `CR_TARGET=v17 q.py cs`, tags C = seen in disassembly):
- **id81098**: Havok broadphase job — references the timer string `"TtBroadphase"`. (C)
- **id80482**: Havok job dispatcher — calls one handler per job type (id81096, 81098, 81100-81111). (C)
- **id80691**: `hkCpuJobThreadPool` worker thread entry (string `"hkCpuJobThreadPool"`). (C)
- **id77851**: bhkWorld step — reads GMST `bUseWorldLock:HAVOK`. (C)
- id64803 / id81107: called from the dispatcher on thread 187; not named yet. (U)

Same top frames in both samples, ~90 s CPU each: the three Havok workers loop in the broadphase / collision job of one
physics step; the main thread waits for that step through FSMP's hook on the main loop. No thread had a LiteShaders
(CommunityShaders.dll) frame except its idle shader-compiler workers and thread pool (condition-variable waits).

## Assessment
- Classic Skyrim "Havok hang": the broadphase never finishes, usually because a rigid body has NaN / infinite / huge
  AABB values (a launched or corrupted object, a bad ragdoll, an HDT-SMP / FSMP body, a mesh with broken collision).
  Hypothesis (U) — not proven which body.
- **Not linked to LiteShaders changes.** Batch A (0.30.7) touches ER TAA, ER Tonemap, ER fog resources, swap-chain init,
  the shader cache, HeatHaze, SnowCover flags and the ISWaterBlend image-space pass — none touches physics.
  LiteShaders' only Havok contact: GrassCollision reads actor collision shapes (bhkRigidBody -> hkpShape bounds,
  read-only, Main::Update). ERFogVolumes only sets `AppCulled` (a render flag) on matched mist billboards. Neither
  writes physics state. Timing next to the waterfall-mist match is coincidence until shown otherwise.

## Suggested next steps (for the delegate)
1. Reproduce at the same spot (waterfall near the shoreline, 2:19 PM in-game; the user's save) with LiteShaders' Grass
   Collision and ER Fog Volumes off, then with FSMP off — cheap A/B to rule both sides.
2. On recurrence: full dump (`cdb -pv -p <pid> -c ".dump /ma <file>; q"`) and inspect the broadphase job's handles /
   the hkpWorld entity list for NaN AABBs (id81098 locals around +0x23d / +0x3d3).
3. Crash/hang logger output if any (no crash log was produced: it is a hang, not a crash).
4. Check the waterfall cell's objects (havok-enabled clutter, mist emitters with collision) with houseCARL / records.
