# An indirect call arms once into a guarded direct call, behind a switch

Decided 2026-12-04. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

In #175's busy Lion's Arch sample, the game thread's 3,109 units hold 5,442 indirect call and jump
sites, and their L1 table lookups hold 1.39% of the thread's samples (1.29% on x86 targets). Two
thirds of that sits on the load from the 16 MB L1 table and the `sub` waiting on it. Reading the
target register out of the lookup samples showed 93% of x86-to-x86 executions go to their site's
most common target and 91% to the first target seen (`INLINE-CACHE.md` in my workspace).

With `FEX_INDIRECTCALLCACHE=1`, every indirect call (`call reg`, `call [reg + offset]`,
`call [rip + disp]`) and every non-indexed memory indirect jump (`jmp [reg + offset]`,
`jmp [rip + disp]`) emits a pre-emitted inline guard loading `Record->GuestRIP` (initialized to
`~0ULL`), and arms once on its first execution:

- **Inline site (never patched by arming).** The site is
  `ldr TMP1, &Record->GuestRIP; sub TMP1, TMP1, RipReg; cbnz TMP1, lookup; adr TMP1, return; stp RetReg, TMP1, [callret_sp, #-16]!; bl ThunkLabel`,
  six host instructions for a call with a return block (down from 11) and four for a memory jump
  (down from 9). Register jumps (`jmp reg`) and indexed SIB jumps (`jmp [base + idx*scale]`)
  include jump tables and keep the inline L1 lookup.
- **Arming (ARMv8 CMODX-safe).** `Record->GuestRIP` starts at `~0ULL`, so the first execution
  misses to `LookupLabel`, whose first instruction is `b ArmLabel`. The out-of-line arm stub writes
  `RipReg` to `State.rip`, pushes the call-return stack entry for calls, and calls
  `ExitFunctionArmer` (in the dispatcher) with a pointer to `IndirectArmData { LookupOffset }`,
  placed right before the site's 20-byte thunk and `ExitFunctionLinkData`. Under
  `CodeInvalidationMutex` shared, `LookupCache` write lock and `ScopedJITWrite`, `ExitFunctionArm`
  verifies the site belongs to `CurrentCodeBuffer` and checks whether `LookupLabel` is already
  `nop`. For an x86 target it publishes `Record->GuestRIP` with a release barrier (`dsb ish` on
  arm64) and atomically patches `LookupLabel` from `b ArmLabel` to `nop` (an ARMv8 CMODX-legal
  `B -> NOP` transition), then flushes the instruction cache. For an ARM64EC target
  (`RtlIsEcCode`), it leaves `Record->GuestRIP` at `~0ULL` and patches `b ArmLabel` to `nop`, so
  native imports never arm as x86 direct links and fall straight into the L1 lookup without calling
  C++ again. It returns `DispatcherLoopTop` to finish that first execution cleanly without relying
  on dynamic registers across the C++ call.
- **Target written once.** Code buffers are shared across threads. A thread that passes the guard
  for target `G` can be preempted before `bl`, so changing `Record->GuestRIP` to another target
  could send that thread into the wrong callee. Keeping the first target forever guarantees a
  thread past the guard only reaches `G`'s block or `G`'s thunk. Misses run the out-of-line L1
  lookup and end in `blr TMP2; b return` (pushing the continuation after `blr` on the call-return
  stack so the host return predictor stays balanced).
- **Linking and invalidation.** Indirect sites use a dedicated `ExitFunctionLinkIndirect` (leaving
  legacy `ExitFunctionLink` untouched when `FEX_INDIRECTCALLCACHE=0`). `ExitFunctionLinkIndirect`
  rejects unarmed/null/ARM64EC targets, verifies under the lookup-cache write lock that `GuestRip`
  still maps to `HostCode` in `BlockList`, and checks that the caller site and record belong to
  `CurrentCodeBuffer` before patching or calling `AddBlockLink`. In-range targets patch `bl <-> bl`
  or `b <-> b` (`DirectBlockDelinkerIndirect`); far targets publish `Record->HostCode` and patch
  the 20-byte thunk's leading `b +12` to `nop` (`B <-> NOP`, `IndirectSiteFarDelinker`), so every
  concurrent instruction patch stays inside ARMv8's CMODX set.

Across the 3,109 hot units of #175's busy span (with `FEX_ENTRYHEADERLOOKUP=1` and
`FEX_RETURNLOOKUPOUTOFLINE=1`):

- 0 IRValidation errors and 0 assertions across all 3,109 units, alone, with all dev switches, and
  with `FEX_INLINECALLS=256`.
- Off (`=0`) and unset produce 0 diffs across all 3,109 units (950,703 host words).
- On (`=1`), 5,389 sites use the inline cache: 5,302 indirect calls at 6 host instructions and 87
  non-indexed memory indirect jumps at 4 host instructions. Total code, thunks and literals grow
  from 950,703 to 1,086,052 words (+135,349 words, 528.7 KB).

## Consequences

- Off, `OpcodeDispatcher.cpp` keeps `BranchHint::None` for indirect jumps and `BranchOps.cpp` emits
  the exact previous code. `CodeSizeValidation` probes `call rax; nop` (11 to 6), `jmp [rax + 8]`
  (9 to 4) and `jmp rax` (9 to 9), and the core job verifies `unset` equals `0`.
- Single-step blocks (`CheckTF`) and units restarted with `RequiresFarARM64Jumps` (including any
  site whose `Record->GuestRIP` falls outside `ldr`'s 1 MB reach) skip the inline cache and keep
  the inline L1 lookup. `ExitFunctionArm` also skips arming when `TF` is set or `TargetRIP` is 0,
  or when the site lies outside the thread's active `CurrentCodeBuffer`.
- `DiskCache::Store` copies blocks before `AddBlockMapping`, so cached blocks are always stored
  unarmed with `SYMBOL_LITERAL_EXITFUNCTION_ARMER` and `SYMBOL_LITERAL_EXITFUNCTION_LINKER_INDIRECT`
  relocated on load. When `EnableCodeCachingWIP` is on, `BranchOps.cpp` skips the inline cache.
- Out-of-line lookup and arm stubs get RIP entries with their site's guest offset, and no
  `CPUState` or `CpuStateFrame` field moves (`ExitFunctionArm` is called through a dispatcher
  literal), so `GW2Contract.h` and my Wine sampler stay untouched.
- The option affects code generation, so the disk cache keeps blocks of each value apart, and
  `FormatVersion` goes from 70 to 71 in the branch's last commit.
- Tests:
  - `unittests/ASM/Primary/Primary_FF_IndirectCallCache.asm` covers `call reg`, `call [reg + offset]`,
    `jmp [reg + offset]`, `jmp reg`, `jmp [base + idx*8]`, nested indirect calls and `CF`/`ZF`
    preservation across arming, hits and misses. The core job adds `FEX_INDIRECTCALLCACHE=1` to
    `asm-cuts` and `asm-inline`.
  - `tests/gw2/indirectcache.c` tests all indirect forms, native ARM64EC targets (`kernel32.dll`
    first-seen native and mixed with x86), single-stepping unarmed and armed sites, the 3-thread
    100,000-round contention and invalidation stress test from `INLINE-CACHE.md`, and concurrent
    arming races on 400 fresh unarmed sites (x86 vs x86 and x86 vs ARM64EC), off, on and in the
    rerun sets.
- Dev builds turn it on for `Gw2-64.exe` once the app has its row (`dev-switches.conf`).

## Alternatives I rejected

- **Re-arming on a miss.** Two threads share the same code buffer. Updating `Record->GuestRIP` and
  `bl` without a stop-the-world barrier lets a thread preempted between the guard and `bl` run the
  wrong callee. Arming once covers 91% of GW2's executions with no cross-thread hazard.
- **Patching `b arm` to `ldr` in place.** ARMv8 concurrent code modification (CMODX) only allows
  patching among `{B, BL, BRK, HVC, ISB, NOP, SMC, SVC}` while another core can fetch the word.
  Pre-emitting `ldr` at the site with `Record->GuestRIP = ~0ULL` and patching `LookupLabel` from
  `b ArmLabel` to `nop` (and far thunks between `b +12` and `nop`) keeps the same 6/4 inline
  instruction counts while staying 100% CMODX-safe.
- **Leaving ARM64EC targets unarmed (`b arm`).** Staying at `b arm` would send every native import
  call through C++ `ExitFunctionArm` and two locks on every execution. Patching `LookupLabel` from
  `b ArmLabel` to `nop` while leaving `Record->GuestRIP` at `~0ULL` keeps native targets off the
  x86 link path at zero runtime lock cost.
- **Caching `jmp reg` and indexed SIB jumps.** Those forms include switch jump tables, which miss
  often and would pay the out-of-line miss penalty.
- **Storing `ExitFunctionArm` in `JITPointers`.** Adding a field in `CoreState.h` would either
  shift offsets or recompile every file that includes it. A literal in `Dispatcher.cpp` next to
  `l_CompileSingleStep` avoids touching `CoreState.h`.

## Evidence

- jdrly/gw2-on-mac #394 and `advisor-plans/2026-11-27-fex-hot-code/INLINE-CACHE.md`.
- `CodeSizeValidation` probes and the 3,109 hot units of `rips-real.txt` (0 IRValidation errors,
  5,389 cached sites, 0 diffs off vs unset).
- 501 `unittests/ASM` runs (including `Primary_FF_IndirectCallCache.asm`) under the vixl simulator:
  identical pass/fail results across off, on, and `asm-cuts` + `FEX_INLINECALLS=64`.
