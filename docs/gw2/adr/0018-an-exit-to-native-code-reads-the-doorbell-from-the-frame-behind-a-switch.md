# An exit to native code reads the suspend doorbell from the frame, behind a switch

Decided 2026-11-30. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

Every exit from JIT code into native code checks the suspend doorbell after it clears
`InSimulation`. `ExitFunctionEC` and `ExitFunctionECSkipFPCR` (`Module.S`) reach it in three loads,
each waiting for the one before: `TEB->ChpeV2CpuAreaInfo`, its `SuspendDoorbell` pointer, the
doorbell. While JIT code runs, that pointer is the address of `CpuStateFrame::SuspendDoorbell`
(`ThreadInit`), and JIT code holds the frame in `x28`, so the doorbell is one load away at
`x28 + 0x530`, the offset the JIT's own polls read in the ARM64EC build: `add x16, x28, #0x530`
off the chain, then `ldr w17, [x16]`. The game thread makes 36,800
exits a frame at #398's busy spot, and in #175's session 0.43% of its samples sit on the exit's
instructions after the FPCR test.

With `FEX_EXITDOORBELLFROMFRAME=1`, `ProcessInit` gives every thread one of four new exits through
`CpuStateFrame::Pointers.ExitFunctionEC`, the pointer every exit of JIT code branches through:

| `FEX_EXITFPCRCHECK` | Thread without a stats slot | With one (`FEX_PROFILESTATS`) |
|---|---|---|
| `always`, or `afp` with AFP | `ExitFunctionECFrameDoorbell` | `ExitFunctionECCountedFrameDoorbell` |
| `afp` without AFP | `ExitFunctionECSkipFPCRFrameDoorbell` | `ExitFunctionECCountedSkipFPCRFrameDoorbell` |

Each takes the doorbell's address, `x28 + 0x530`, into `x16` and clears `InSimulation` before it
reads the doorbell, as the engine's exit does. A thread stopped between the store and the load is
in native code, and a context set on it then passes through the ARM64EC context, which keeps `x16`
and zeroes `x28` (Wine's `unwind.h`). Then the exit goes to
`ExitFunctionSuspendResumePoint` or, rung, to `ExitFunctionSuspendPoint`, whose `brk` FEX handles
by the address as before. `Module.cpp` checks `0x530` with a `static_assert`. The counted exits and
the hardware TSO wrappers keep reading through the CPU area's pointer: the wrappers run where `x28`
isn't known, and the counted exits need the stats pointer next to the doorbell anyway.

The single load is aurora-silicon/fex's, from its pull request 56 (open, MIT, head `b44de886`). I
wrote mine on my tree. #407 expected my offset to differ from aurora's `#0x530`, from the
`[x28, #2752]` (0xac0) of the hot-code study's listing. That listing comes from a Linux build with
the Windows suspend check forced in, whose frame is laid out differently. In the ARM64EC build the
doorbell is at 0x530, as in aurora's, which the build's `static_assert` showed on the first run.

## Why `check_target_ec` keeps its path

aurora's pull request also sends `check_target_ec` straight to `ExitFunctionSuspendResumePoint` for
an ARM64EC target, and jdrly/gw2-on-mac#407 asked for that too. Native code enters
`check_target_ec` through `DispatchJump` and `RetToEntryThunk`, where `x28` is the native caller's
register and not the frame, so in aurora's tree the frame load in `ExitFunctionEC` is safe only with
that change. Mine doesn't need it: the frame load is only in the new exits, which
`check_target_ec` never reaches. It keeps branching to `ExitFunctionEC`, which still reads through
the CPU area.

I left it out for two reasons, and Jan agreed on 2026-11-30:

- **It can't sit behind a switch with its bytes kept.** `DispatchJump` and `RetToEntryThunk` are DLL
  exports (`libarm64ecfex.def`) that Wine resolves when it loads FEX. A switch would need a load and
  a branch in `check_target_ec` itself, or a second pair of exports, and with the switch off the
  path would no longer be the engine's.
- **It isn't the game thread's path.** It runs when native code goes to native code through x86's
  calling convention, and the game's exits go from x86 code to native code.

## Consequences

- Off, every thread gets the exits it got before, and no byte of `ExitFunctionEC`, its FPCR-less
  entry, `check_target_ec` or the suspend points changes. The new exits sit after them in
  `Module.S`.
- Code generation doesn't change: the JIT branches through `Pointers.ExitFunctionEC` as before, and
  the option has `AffectsCodeGen` false, so `FormatVersion` stays. No offset in `GW2Contract.h`
  moves. The option's place in the generated list shifts `CONFIG_VERSION`'s ordinal, so a disk
  cache's key changes, as with each option of mine. My arm64 builds don't enable the disk cache.
- If `SuspendDoorbell` ever moves in `CpuStateFrame`, the `static_assert` stops the build, and
  `Module.S`'s `#0x530` has to follow.
- Tests: `tests/gw2/exitbell.c` suspends a thread that loops over calls to native code 1,000 times,
  each within 10 s, and has a native function return to its native caller through `check_target_ec`
  1,000 times. Off under both FEXes, on with the full exit and with `FEX_PROFILESTATS`, and off and
  on with `FEX_SKIPRETURNSITESUSPENDCHECK=1`. With that switch the exit's check is the only poll in
  the loop, so a doorbell the exit missed fails the suspend's 10 s. The dev rerun set has both
  switches and `afp`, so `counters-dev` runs the fourth exit.
- Dev builds turn it on for `Gw2-64.exe` once the app's `dev-switches.conf` has the line
  `FEX_EXITDOORBELLFROMFRAME=1`.

## Alternatives I rejected

- **Changing `ExitFunctionEC` in place, with aurora's `check_target_ec` change.** It is shorter, but
  the engine's exit and the native-to-native path would change with the switch off.
- **Reading the stats pointer from the frame in the counted exits as well.** Only threads with
  `FEX_PROFILESTATS` take them, and those runs measure, they aren't play.

## Evidence

- jdrly/gw2-on-mac #407, #398, #392 (the exit's FPCR read, this fork's #31) and #175.
- My workspace's `docs/research/fex-upstream-2026-11-30.md` (aurora's pull request 56) and
  `advisor-plans/2026-11-28-native-exits/STUDY.md`.
