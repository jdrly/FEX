# My FEX fork as a patch series

- Fork: jdrly/FEX, branch `gw2-on-mac`.
- Base: athei/FEX `76c130ef8839b2be71f5a303a333b0c7d2dc40c6`, Mach9 v0.9.2
  (`FEX-2610-431-g76c130e`).

## Mach9 v0.9.2, 2027-01-02

I rebuilt my v0.9.0 series through `a266c2b0429` and replayed it onto `76c130ef883` as 36 commits
for 33 topics. 26 applied clean and 10 needed a hand: `code-buffer`, `block-lookups`,
`return-lookup`, `return-site-suspend`, `engine-pins`, `suspend-no-poll`, `block-map`, `cfg-fold`,
`slot-and-scalars` and `native-leaves`. I left out `entry-compile-lock`, `codegen-cuts`,
`singlestep-fix` and `suspend-fix`, which the old line carried only to take them out again (ADRs
0012 and 0013). The old line stays reachable as the second parent of a move merge, so I skip it as
`kept-0.9.0-history`, and athei's 79 commits up to `3864e67caf0` with it, since athei rewrote those
on this base. For the next replay I start at `76c130ef883`.

Upstream brought 18 changes and its disk cache version 62. These meet my options:

- `b7caaeb0f` puts a NOP before each entry point on Windows. A drop turns it into a trap, so a
  return by the call-return stack never runs dropped code, and the guest goes on at the address of
  the entry point behind it. With `FEX_ENTRYHEADERLOOKUP` and `FEX_SUSPENDWITHOUTPOLL` an entry
  point has no code of its own, so where a `test` folds into its `jcc` its host address is the
  `jcc`'s too. `return-targets` takes the guest's address at the NOP instead, which is a safe point
  for a suspend as well.
- `41ce83e25` maps a dropped block again without a compile while the bytes of its instructions are
  the same. A unit with a native leaf or a call through the CFG slot depends on other memory too, so
  `kept-blocks` never keeps one. A decode that starts over without an inlined callee still keeps
  its bytes.
- `b2f886051` restarts a block whose split atomic writes to the block's own code, which it finds by
  the header the entry stored. With `FEX_ENTRYHEADERLOOKUP` no entry stores one, so `split-atomic`
  looks it up first.
- `dcb574170` links a call to the block its target has once both locks are held. The link of
  `FEX_INDIRECTCALLCACHE` looked there under both locks already, and links nothing when its thread
  found another block before. `8e8eb44a2` moves the trap of a poll behind the code, and the two
  options that leave a poll out leave that out too.

The rest of the move:

- On my M5 Max with Xcode 27.3 the engine's commit gives all four files of Mach9 v0.9.2 byte for
  byte, the DLLs apart from their link times. So the strict gate holds there for the `.so` files too.
- `NativeLeaves.cpp` has new hashes for two functions of `ntdll`. In their code only the distances to
  what is outside of it changed (ADR 0033).
- In VIXL's simulator FEXCore's tests have the block layout of Windows now, for `DroppedBlocks`.
- `smoke/fex.c` has 26 more cases. Its `suspend_entry` takes a suspend only at the first instruction
  of a piece of code, and `FEX_SUSPENDWITHOUTPOLL` also stops a thread at a block inside one. So
  `fex.zsh` builds `fexnopoll.exe` for the case that sets the option: there every address in the piece
  passes whose values the thread has.
- The engine's `.so` files no longer import `pthread_jit_write_protect_supported_np`. `compare.py`'s
  self-test needs an engine, so lint skips it, and `gw2.yml` would have ended there. In a move I run
  `compare.py selftest` on the new engine's files before anything is dispatched.
- `LLVM_MINGW_VERSION`, `MACOSX_DEPLOYMENT_TARGET` and `build-fex.sh` are unchanged. The engine's FEX
  was compiled with Xcode 27.3 on `xcode-27`.
- `WINE_APFLG_COMMIT` still names my Wine's `ntdll.so` for v0.9.0. Its server protocol is 1001 and
  v0.9.2's 1003, so its cases can't pass until my Wine fork has a build for v0.9.2.
- `protected-pins.txt` keeps `a266c2b0429`, which GW2 on Mac 1.0.0 ships.
- `FormatVersion` and all 126 listings go to 86, above the engine's 62 and my 85.
- `l1-2way-stability` backports five post-v0.9.2 upstream `athei/FEX` fixes without changing code
  generation or `FormatVersion` (stays 86): `41ddd059d5` (reject jumps to address 0 in L1),
  `edc38d9096` (2-way set-associative L1 cache in the same memory with `LoadL1SetAddress`, keeping
  `DispatcherL1Lookup` and `FEX_SUSPENDWITHOUTPOLL` intact), `f65f13a311` (drop the lockless
  L2-to-L1 store in the dispatcher), `75a4bb3c3d` (early exit on 0-use nodes in
  `IREmitter::ReplaceAllUsesWithRange`), and `2931ca68c5` (split blocks before IR fills the buffer,
  with per-half guard pages and an `EmittedEntry` guard for `FEX_INLINECALLS`).
- `clock-cuts-clones-selects` (jdrly/gw2-on-mac#739) adds four options, all off by default: `FEX_RDTSCP`
  (ADR 0034), `FEX_CODEGENCUTS` (ADR 0035), `FEX_INLINECALLS_CLONELEAF` (ADR 0036) and `FEX_IFCONVERSION`
  (ADR 0037). With all four off the 126 listings keep their code. `FormatVersion` and the listings, 130
  with the new ones, go to 87.
- `hot-cold-slab` (jdrly/gw2-on-mac#745) adds `FEX_HOTCOLDSLAB`, off by default (ADR 0038). With it off the 130
  listings keep their code. `FormatVersion` and the listings go to 88. It also names upstream's
  `FEX_VOLATILEMETADATA` in `VERSION`'s `switches:` line, and `FEX_IFCONVERSION` tests 64 bits where a jump
  says no size.

## Mach9 v0.9.0, 2026-12-27

I rebuilt my v0.8.1 series through `01dffed6b8a` as 37 commits for 33 topics and replayed them onto
`3864e67caf0`. 29 applied clean and 8 needed a hand: `counters`, `block-lookups`, `exit-fpcr`,
`return-site-suspend`, `inline-calls`, `engine-pins`, `suspend-no-poll` and `apple-apflg`. No topic
came out empty. The old line stays reachable as the second parent of a move merge, so I skip it as
`kept-0.8.1-history`, athei's `a51beb137fe` with it, since athei rewrote that commit on this base.
For the next replay I start at `3864e67caf0`.

- `01dffed6b8a` (#62) is a topic of its own, `cfg-fold`.
- Upstream brought 16 changes and its disk cache version 60. The one that meets my options is
  `b36115475`: a conditional branch back in the code polls the suspend doorbell, as my dropped
  `suspend-fix` did. Such a loop now runs the poll each turn, except with
  `FEX_SUSPENDWITHOUTPOLL` active, where nothing polls.
- Three of my options broke on that poll without a conflict, and `back-edge-resume` is the fix: the
  folds of ADRs 0015 and 0021 keep the compare of a jcc that polls, an inlined `ret` doesn't poll
  after it popped its return address (0019), and a callee with a backward jcc keeps its return
  check while threads poll (0023).
- `smoke/fex.c` links `ws2_32` now and takes longer, so the smoke cases get 160 seconds.
  `LLVM_MINGW_VERSION`, `MACOSX_DEPLOYMENT_TARGET` and `build-fex.sh` are unchanged. The engine's
  FEX was compiled with Xcode 27.3 on `xcode-27`.
- `WINE_APFLG_COMMIT` names my Wine's `ntdll.so` for v0.9.0 since 2027-01-01. Until then it named
  the v0.8.1 one, whose server protocol is 997 and v0.9.0's 1001, so its cases couldn't pass.
- `FormatVersion` and all 124 listings go to 81, above the engine's 60 and my 80.

## Mach9 v0.8.1, 2026-12-21

I rebuilt the 35 commits of my v0.7.0 series through `0f0de2816fe` (#55). All 34 carried
commits replayed onto `a51beb137fe` with zero conflicts, and `processor-count` came out empty
because Mach9 v0.8.1 carries upstream `9e159d335`, so I dropped that topic. I kept the v0.7.0
line through `0f0de2816fe` reachable as the second parent of a move merge. For the next replay
I start at `a51beb137fe` and skip the old line in the machine blocks.

- Between `7cfbcc683c8` and `a51beb137fe`, upstream moved from FEX-2612 to FEX-2612.1
  (Linux-only `DiskCache::LockBeforeFork`/`UnlockAfterFork`, Steam temp folder guard, CPU
  processor count fix `9e159d335`, docs version line) and added `9d3a4697f` in
  `InvalidationTracker::QueryExecutableRangeLocked` to clamp non-writable ranges against RWX
  intervals below the address as well as above it. That strictly tightens `Frontend.cpp`'s
  `EnsureBytesReadable` and `PreScanSmallCallee` writability checks with no conflict against my
  fork topics.
- I updated `.github/workflows/gw2.yml` for Mach9 v0.8.1 pins (`a51beb137fe`,
  `FEX-2610-397-ga51beb1`, `59ead2ede92` and its `smoke/fex.c` adding `validated_page_below`
  and `processor_count`). Because Mach9 v0.8.0+ places the installed Wine tree under
  `wine/wine.app/Contents/SharedSupport/wine` with top-level `bin`, `lib` and `share` symlinks,
  selective engine extraction now reads inside `wine.app` with `--strip-components 5`.
  `LLVM_MINGW_VERSION` (20261117), `MACOSX_DEPLOYMENT_TARGET` (27.0) and `build-fex.sh` flags
  are unchanged.
- I kept the engine's 113 listings (unchanged from v0.7.0) and my 11 option probes under
  `unittests/InstructionCountCI/FEXOpt/`. My final disk cache bump sets `FormatVersion` and all
  124 listings to 79, above the engine's 59 and my previous 78, so v0.7.0 caches never mix with
  v0.8.1's `InvalidationTracker` RWX range change.

### After it

On 2026-12-26 I mapped what came since (jdrly/gw2-on-mac#690). `361851d84d3` (#58) is a topic of its
own, `disk-cache-memory`: with `FEX_DISKCACHEMEMORYSIZE` above 0, the copy a disk hit leaves in memory
starts at the blob's header, so the next lookup can use it. It has no switch, since it fixes a read
past the buffer in code that is off by default. The rules place `b1c21f77622` (#57) and
`ea432e9c332` (#59), with a new one for `.depot/`. The series builds into 35 commits for 32 topics,
and its tree and its replay onto `a51beb137fe` are both `gw2-on-mac`'s at `ea432e9c332`.

`ecb135ecfb9` (#61) is under `suspend-no-poll`, for the constants it takes out of `SuspendRelocator.h`.
The rules place its other files but the API tests, which come along.

## After Mach9 v0.7.0

For jdrly/gw2-on-mac#533 I harden `FEX_INLINECALLS_SMALL`, broaden `FEX_INLINECALLS_FALLTHROUGH`
and `FEX_INLINERETELIDE`, and finish `FEX_TIGHT_CAS`'s atomic siblings. `FEX_INLINECALLS_SMALL`
now runs a bounded pre-scan before queueing an unlisted target and keeps a per-thread 4,096-entry
negative cache cleared on code invalidation, isolates small retries from `MaxInlineRetries` and
listed `FEX_INLINECALLSITES`, skips multi-site shared targets so small leaves never hit
`ReloadRIP()`, allows `int3` (`0xCC`), `int 0x29` (`__fastfail`) and cold non-entry-block calls,
and works without `FEX_INLINECALLSITES`. `FEX_INLINECALLS_FALLTHROUGH` now relocates all blocks
of any single-site inlined callee before its continuation independently of `FEX_INLINERETELIDE`,
inverting `InlinedRet` so predicted return matches fall through and cold mismatches branch
out-of-line. `SetInlineInfo` adds reg-reg `XCHGOp`, `PExtrOp<i64Bit>`, `PINSROp<i64Bit>`, `HSUBP`,
`VFADDP`, `ADDSUBP`, `VURAVG`, `PHADD`/`PHSUB`/`PHADDS`/`PHSUBS`/`PMULHRSW`, `MPSADBWOp`,
`PCLMULQDQOp` and BMI1/BMI2 ops (checking `Src[0]` is not `RSP` on `XCHGOp` and `MULX`). I keep
`NeedsLoopPoll = true` unconditional in `FindLoopsNeedingSuspendCheck()` so `GetThreadContext`
flag liveness at suspend safe points holds under `FEX_SUSPENDWITHOUTPOLL=1` (ADR 0019, ADR 0026).
Under `FEX_TIGHT_CAS=1`, `XADDOp` passes `AllowUpperGarbage = true` and 64-bit `cmpxchg16b` omits
its two redundant `csel` instructions. I raise the format and all 124 listings to 78.

For jdrly/gw2-on-mac#528 I extend `inline-calls` (ADR 0019) with `FEX_INLINECALLS_SMALL`,
off at 0. With a valid `FEX_INLINECALLSITES` list I can also inline unlisted direct calls
to closed leaves that return on every path. I count the whole callee including each `ret`
against both budgets. I reject calls, traps, writable code and cycles within the leaf.
I use the suspend walk to distinguish a cycle from a jump back to a shared return.
If a listed call shares the target it keeps the full `FEX_INLINECALLS` budget. I keep
the existing proofs for return elision and fall-through and raise the format and all
124 listings to 77.

For jdrly/gw2-on-mac#522 I leave `FEX_TIGHT_CAS` off by default. With it on I use the
low operand bits directly for memory `cmpxchg`. For byte and word compares I shift both
operands for NZCV. Parity uses the low byte and auxiliary carry uses the low nibble.
On LSE I copy the accumulator into the result register when it overlaps neither the address
nor the desired value. I save three instructions at 8, 16 and 32 bits. The 64-bit case
already uses a single `casal`. I raise the format and all 124 listings to 76.

For jdrly/gw2-on-mac#518 I extend `inline-ret-elide` (ADR 0023) with
`FEX_INLINECALLS_FALLTHROUGH=1`, off by default. With `FEX_INLINECALLS` and
`FEX_INLINERETELIDE=1` on ARM64EC I move a proven one-block leaf just before the call's
continuation in the IR list. The decoder closes the callee to outside edges, the proof admits
one call site, and the block ends in its only return. The caller already precedes its
continuation in guest order. I skip entry-point continuations, shared leaves and multi-block
callees. The JIT can drop both branches while keeping the push, stack adjustment, flags and
guest block boundaries. I keep decoder order for loop analysis and invalidation. Inlining
stays disabled with the disk cache. I raise the format and all 124 listings to 75.

## Mach9 v0.7.0, 2026-12-14

I rebuilt the 32 commits of my 0.4.0 series through `adf45136d` (#48). Both the series and
its replay on 0.4.0 reproduced tree `247855ff6cb4`. I kept the old line reachable as a merge
parent. For the next replay I start at `7cfbcc683c8` and skip the old line in the machine blocks.

- I kept only the GW2 workflow and changed its eight engine pins. The contract test moves
  `callret_sp` past `CoreFlags` now that the pad is gone. I set the macOS deployment target to
  27.0 to match both engine libraries. The shared ccache stays as in #48.
- I kept the parser and SVE2.1 controls alongside my block probes. The engine includes
  `upstream-shufps`, so I dropped that empty topic and kept my separate copy propagation pass.
- Windows now tests `SupportsAVX()` after the overrides. Hiding AVX also hides VAES and leaves
  AES-NI alone. I backported `9e159d3` and its processor count test as `processor-count`.
- CPUID ends its block. CPUID and syscalls share the L1 lookup. With no-poll active on ARM64EC
  I move a hit to TMP1 before the jump check reads the doorbell into TMP2. The new 64-bit
  `CoreFlags` occupies the old pad and the pointer changes follow the doorbell.
- APFLG uses host hash bit 38 after the RNG erratum bit. The instruction count flag uses bit 39.
  The separate floating-point hash still tracks AFP, RPRES and BF16.
- I kept the engine's 113 listings and my 11 option probes. My final cache bump sets all 124
  listings and `FormatVersion` to 74, above the engine's 59 and my previous 73.
- In run 49201787043 all instruction counts passed. I replaced the 0.4.0 reference with the
  three x87 listings the runner rewrote (ADR 0003). I carry no assembly or count failures.

## Historical inventory for 0.4.0

The app defaults and deployment columns below describe the releases named there. In particular,
my 0.2.4 app uses `disableavx`. The current replay inventory is in the machine blocks.

- Head the topic table was written against: `3e0bd23b8c0` (#26), 2026-11-26.
- Series branch: `series/2026-11-26`.

My app's 0.2.1 ships my FEX next to the engine's and starts the game on the engine's. None of the
topics below reaches a player by default. `gw2om.sh set fex mine` brings the fork's defaults
(`block-lookups`) and the diagnostics, and dev builds turn on most of the switches that are off,
until I decide that `fex` defaults to mine in a release.

The workspace's ADR 0015 makes each of my forks a curated patch series. This file is the series of
this one: every commit in `engine-0.4.0..gw2-on-mac` with its topic, and the rules that cut those
commits into one or a few commits per topic on a `series/…` branch. That branch's tree equals
`gw2-on-mac`'s. It is the same code cut differently, and nothing on it is dropped.

63 commits are in `engine-0.4.0..3e0bd23b8c0`. 30 are what I carry on the engine's commit
(`git rev-list --no-merges engine-0.4.0..gw2-on-mac ^5ee7f94bb`). The other 33 are the 0.3.1 line,
which the move to 0.4.0 kept reachable under a merge, and the two merges of that move.

## Topics

How to read the columns:

- **Fork default** is what the code does with the variable unset, by `Config.json.in`.
- **0.2.1 with `fex=mine`** is what my app's 0.2.1 does in a release build after
  `gw2om.sh set fex mine`. *Set* means the app writes the variable into the game's compatdb rule.
  *Shipped, unset* means the code is in the files 0.2.1 installs and the fork default applies.
  *Not in use* means nothing a player runs reads it. 0.2.1 installs my FEX at `52cb7a2`, so #25 and
  #26 aren't in it.
- **App** is where my app's `arm64` branch names the variable, at `c328492`. *Release* is a line a
  release build writes. *Dev list* is `DEV_SWITCHES`, which only a development build reads. *Gone
  list* is `DEV_GONE`. The app's `FEX_SWITCHES` table, the release rows for my FEX's switches, is
  empty. Dropping a switch the dev list writes needs a `DEV_GONE` row in the app first.
- **Verdict.** A drop is a proposal, and I decide each one. Everything that never became a default
  and has no note against it is "decide", with the open case named.

| Topic | Commits | What it does | Switches (fork default) | 0.2.1 with `fex=mine` | App | Evidence | Verdict |
|---|---|---|---|---|---|---|---|
| `ci` | 9 | The `GW2` workflow: builds Mach9's four FEX files, gates them against the engine's, runs my tests and FEX's own, and decides which tests a change runs | none | not in use | no | n/a | **keep.** CI |
| `tests` | 2 | Where a hung program stands, and the stress job's rounds | none | not in use | no | n/a | **keep.** Tests |
| `docs` | 1 | `AGENTS.md`, this file and the ADRs. The backfill brought 0001 to 0005. 0006 to 0011 came with their pull requests, and the rules put them here | none | not in use | no | n/a | **keep.** Docs |
| `engine-pins` | 3 | The check against Mach9 0.4.0's engine, its five x87 listings in the core reference, and my disk cache bump. By the rules it also holds every `FormatVersion` change and every regenerated listing under `unittests/InstructionCountCI`, #25's included. `FormatVersion` is 58 at head, the base has 53 | none | shipped | no | The fork's `AGENTS.md`: a change to code generation raises the version, and the bump stays last | **keep.** Each move writes it again |
| `counters` | 3 | A stats slot for every thread, up to about 29,000 in the 4 MB object, and four new counts (#3, #6). #26 adds no code: `VERSION` names the slot fix on its `fixes:` line, `profilestats-slots` (ADR 0011) | none of its own. They ride on FEX's `FEX_PROFILESTATS` | `FEX_PROFILESTATS=1` set with Debug logging and my `ntdll.so` | Release: `FEX_PROFILESTATS`, only while my FEX is in place and its `VERSION` names `profilestats-slots` (the app's ADR 0024) | The triage's 1.60 million native exits a second and `code_buffer_moves 0` come from them. The engine's own FEX faults at its 37th thread with `FEX_PROFILESTATS=1` on macOS, and mine doesn't (ADR 0011, jdrly/gw2-on-mac#344) | **keep.** Diagnostics my Wine fork reads |
| `block-lookups` | 3 | The dispatcher looks in L1 before it leaves for C++ (#7), a block entry stores no header (#8), and both are the fork's defaults (#22) | `FEX_DISPATCHERL1LOOKUP` (on), `FEX_ENTRYHEADERLOOKUP` (on) | shipped, on. `FEX_ENTRYHEADERLOOKUP=0` set while the sampler can run | Release: `FEX_ENTRYHEADERLOOKUP=0` for the sampler. Gone list: both, with `0` as the off value | About 1 fps at equal draws in every busy band on dev.16 (ADR 0008) | **keep.** The fork's defaults, and the only FEX change with a number from play |
| `code-buffer` | 1 | The first code buffer can start at 128 MB (#4) | `FEX_INITIALCODEBUFFERMB` (16, upstream's) | shipped, unset | Dev list: `=128` | With 128, `code_buffer_moves 0` on every thread of the long dev.23 session (the triage). No session without it since | **decide.** Never a default. The open case is one line: is the count 0 at 16 too |
| `tso-syscalls` | 1 | On ARM64EC with hardware TSO switched per thread, a thread stays on hardware TSO across a guest system call. Unix calls still switch it off (#5) | `FEX_HARDWARETSOSYSCALLS` (`switch`, upstream's) | shipped, unset | Dev list: `=keep` | No measurement | **decide.** Never a default |
| `entry-compile-lock` | 2 | One compile per guest entry when threads miss on it together (#10), and where its lock sits after athei's split of `CompileBlock`. On Windows ARM64 FEX's pool allocators also read the CPU's counter for their clock in place of `QueryPerformanceCounter` | `FEX_ENTRYCOMPILELOCK` (off), gone since the drop | shipped, unset | Dev list: `=1`, gone list since jdrly/gw2-on-mac#373 | No measurement. The game thread compiles 12.8 blocks a second in the long dev.23 session (the triage), which is little | **dropped 2026-11-27** (ADR 0013). Last in `gw2-on-mac` at `3863eae77` |
| `codegen-cuts` | 1 | Shorter code for a 32-bit `lea` and for sign-extending loads that need no TSO emulation (#11). Its title says three cuts, and `Config.json.in` had these two options for it | `FEX_LEA32BITADDS` (off), `FEX_SIGNEXTENDINGLOADS` (off), both gone since the drop | shipped, unset | Dev list: both `=1`, gone list since jdrly/gw2-on-mac#373 | No measurement. It added two instruction-count listings, gone with it, and its `FormatVersion` step touched the other 108 | **dropped 2026-11-27** (ADR 0013). Last in `gw2-on-mac` at `3863eae77` |
| `avx-hide` | 1 | `FEX_HOSTFEATURES=disableavx` hides AVX from the game (#12) | FEX's own variable, with a value only my FEX honours (unset) | shipped, unset | Dev list: `=disableavx`, with the app's code to join several values | No frame number. Upstream's `834c976` renames the field its lines test (the triage) | **decide.** Never a default, and it is the FEX topic the next base is known to break |
| `singlestep-fix` | 1 | While TF is set, indirect branches go through the dispatcher, so a single step isn't lost (#13) | `FEX_TRAPFLAGINDIRECTBRANCHES` (off), gone since the drop | shipped, unset | no | Found by a test. Nobody has seen it in play, and it acts only while TF is set, by a debugger's single step or by guest code | **dropped 2026-11-27** (ADR 0013). Last in `gw2-on-mac` at `3863eae77` |
| `suspend-fix` | 1 | A thread spinning in a loop closed by a conditional backward branch can be suspended (#14). The JIT emits the check on Windows only | `FEX_CONDBACKEDGESUSPEND` (off), gone since the drop | shipped, unset | An ADR only | Two instructions more per taken conditional back-edge, for a problem nobody has seen in play. I asked why we were adding something that costs frames, and kept it out of dev builds (the app's ADR 0009, 2026-11-15) | **dropped 2026-11-26** (ADR 0012). Last in `gw2-on-mac` at `537a2281c` |
| `return-lookup` | 1 | A predicted guest return falls through to its `ret`, and the L1 lookup for a missed one moves after the unit's code (#25, from Squark's patch `0045`) | `FEX_RETURNLOOKUPOUTOFLINE` (off) | not in 0.2.1 | None yet. jdrly/gw2-on-mac#350 adds its dev list row | 48 bytes a return site off, 16 on plus 36 after the unit (ADR 0010). Squark's author measured 3.19 to 2.58 ns a call with 4,096 small functions. No number from GW2: jdrly/gw2-on-mac#343 waits for my on and off sessions | **decide.** Never a default. The open case is #343's sessions |
| `upstream-shufps` | 1 | FEX-Emu's `604f018` and its test `b5a4954`, picked as they are with their authors (jdrly/gw2-on-mac#381): a `SHUFPS` with the same register as both sources takes `PSHUFD`'s one-source path. It came after the head this table was written against | none. It is upstream's code in upstream's file, without the switch ADR 0002 asks for, as #381 decided: every shuffle gives the same result on my Mac, and a switch of mine would conflict when the base brings the commit. On a host with SVE256, which my Mac doesn't have, `vshufps xmm, xmm, xmm, 0xe4` now keeps the source's upper lane, where the old code cleared it (review of #381) | not in 0.2.1 | no | `Gw2-64.exe` has 9,789 `shufps` with one register twice. 7,255 have an immediate other than 0 and take the new path. 4,977 of those are broadcasts, three instructions before and one after, and 0xc9's 1,214 go from a two-table lookup to a one-table one (the triage of 2026-11-27). No number from play | **keep until the base has it.** A replay onto a base that has both `604f018` and `b5a4954` reports it empty, and the topic goes |
| `guest-address-literal` | 1 | A guest address above 4 GB, a return address or a `[rip + …]` address, is one `ldr` of a literal after the unit's code in place of three moves, and an instruction that reads and writes `[rip + …]` builds the address once (ADR 0014, jdrly/gw2-on-mac#391). It came after the head this table was written against | `FEX_GUESTADDRESSLITERALS` (off) | not in 0.2.1 | None yet. Its dev list row is for me to file | On the 3,109 units of #175's busy span 41,262 guest addresses built in three moves or two become 41,170 `ldr`s: a direct call is 5 instructions in place of 7 (17,907 calls of that shape) and a `[rip + …]` load 2 in place of 4 (2,850). 1.48% of the game thread's samples sat on the moves (the hot-code study of 2026-11-27, lever 3). No number from play | **decide.** Never a default. The open case is a session on and off |
| `exit-fpcr` | 1 | An exit from JIT code into native code skips its `FPCR` read and its AH and NEP tests when AFP is off, the only case in which nothing sets either bit (jdrly/gw2-on-mac#392). The exit is chosen once, at process start, and `ExitFunctionEC` keeps its bytes. It came after the head this table was written against | `FEX_EXITFPCRCHECK` (`always`, the engine's exit) | not in 0.2.1 | None yet. Its dev list row is `=afp` | 0.47% of the game thread's samples sit on that `mrs` in #175's session of 2026-11-27, at 28,000 to 43,000 exits a frame (the hot-code study's lever 5). The exit microbenchmark's ns a call are in the pull request. No number from play | **decide.** Never a default. The open case is a sampler session with `afp` |
| `branch-fold` | 1 | `FoldBranch` looks past the guest-opcode marker before a `Jcc` and past `test`'s flag invalidation, so a compare with zero and its `jz` or `jnz` become one `cbz` or `cbnz`, and a float compare's `axflag` goes into its branch, when the flags are dead on both exits (ADR 0015, jdrly/gw2-on-mac#395, from aurora-silicon/fex `edd71e9`). It came after the head this table was written against | `FEX_FOLDBRANCHPASTMARKERS` (off) | not in 0.2.1 | None yet. Its dev list row is for me to file | On the 3,109 units of #175's busy span, 5,927 compares and 2,053 `axflag`s go: 1,088,837 words to 1,080,840 (the hot-code study's harness). 3.07% of the game thread's samples sat on a compare with zero before a flag branch, 0.82% of it on `subs` forms that keep PF and stay. A fault after a folded branch doesn't report x86's flags (ADR 0015). No number from play | **decide.** Never a default. The open case is a sampler session and fps on and off |
| `return-site-suspend` | 1 | The block a call in the same unit returns to doesn't poll the suspend doorbell, since the callee's entry did (ADR 0016, jdrly/gw2-on-mac#389, the idea of Squark's `0035` and MetalSharp's `0011`). The JIT emits the poll on Windows only. It came after the head this table was written against | `FEX_SKIPRETURNSITESUSPENDCHECK` (off) | not in 0.2.1 | None yet. Its dev list row is for me to file | On the 3,109 units of #175's busy span the 24,095 checks at return sites go, and the 3,109 at units' first entries and 704 before backward jumps stay: two instructions less a call that returns. 0.74% of the game thread's samples sat on those checks (the hot-code study of 2026-11-27, lever 1). Squark measured 1.1% fewer instructions and no change in time. No number from play | **decide.** Never a default. The open case is a session on and off |
| `abi-flags` | 1 | In the main executable's `.text` a `ret`, a `call` or both mark the six arithmetic flags written before their exit, so the dead-flag pass drops what only the exit would have read, as the Windows x64 ABI allows (ADR 0017, jdrly/gw2-on-mac#390). The ARM64EC frontend registers the range. My search of `Gw2-64.exe` found no function that passes a flag across either. It came after the head this table was written against | `FEX_ABIFLAGS` (`off`) | not in 0.2.1 | None yet. Its dev list row is `=both` | On the 3,109 units of #175's busy span, 1,088,837 host instructions become 1,079,931 at `ret`, 1,070,579 at `call` and 1,061,487 at `both`. 1.43% of the game thread's samples sat on the lines that go, 606 of them on `cfinv` (the hot-code study of 2026-11-27, lever 2). No number from play | **decide.** Never a default. The open case is fps and the precision checks on and off |
| `lookup-cache-unmark` | 1 | When a thread ends, its lookup cache takes its range out of the Windows frontends' emulated overcommit before it frees the range, not after. On ARM64EC, which tears a thread down outside `ThreadCreationMutex`, a thread that starts meanwhile can otherwise get the same range and lose its mark, fault on its first lazily committed page and deadlock on that mutex against a file read that invalidates code. WOW64 holds the mutex through the teardown (jdrly/gw2-on-mac#406, from aurora-silicon/fex pull request 58). It came after the head this table was written against | `FEX_LOOKUPCACHEUNMARKFIRST` (off) | not in 0.2.1 | None yet. Its dev list row is `=1` | Hearthstone hung on it while loading its data files (aurora's report). My tree has the same order, and nothing of mine has shown the hang. It runs once at each thread's end, on no hot path | **decide.** Not a default yet. By #406 it becomes one after a release with it on in dev builds and no new hang |
| `exit-doorbell` | 1 | An exit from JIT code into native code reads the suspend doorbell from the frame in `x28`, one load in place of three chained through the CPU area (ADR 0018, jdrly/gw2-on-mac#407, the load from aurora-silicon/fex's pull request 56). The exit is chosen once, at process start, as `exit-fpcr`'s is, and `ExitFunctionEC` and `check_target_ec` keep their bytes. It came after the head this table was written against | `FEX_EXITDOORBELLFROMFRAME` (off) | not in 0.2.1 | None yet. Its dev list row is `=1` | 0.43% of the game thread's samples sit on the exit's instructions after the FPCR test in #175's session, at 36,800 exits a frame at #398's busy spot. The ceiling is about 0.3 M cycles a frame. The exit microbenchmark's ns a call are in the pull request. No number from play | **decide.** Never a default. The open case is #398's counters in a session on and off |
| `inline-calls` | 1 | A direct call to a closed callee of at most `FEX_INLINECALLS` instructions, at a call site `FEX_INLINECALLSITES` lists (any without a list), compiles into the caller's unit: the call pushes and jumps, the callee's `ret` compares and jumps back, with no call-return stack entry, `bl`, `ret` or entry poll. The header of a loop that contains an inlined call polls instead, a call-return stack miss puts the popped entry back, and guest offsets in the IR are signed (ADR 0019, jdrly/gw2-on-mac#408). It came after the head this table was written against | `FEX_INLINECALLS` (0, off), `FEX_INLINECALLSITES` (unset) | not in 0.2.1 | None yet. Its dev list rows are `FEX_INLINECALLS=256` and `FEX_INLINECALLSITES` at the game build's list | On the 3,109 units of #175's busy span with #175's 1,232 hot call sites, 931 edges inline for 11.8% more host code at 256, 699 for 4.9% at 64 (the issue asked for 954 and 11%; Jan accepted these on 2026-11-30). The call protocol held 4.8% of the game thread's samples where the callee is closed, and the inlined edges' lines 4.78% in the prototype (the advisor report of 2026-11-30, item 1). No number from play | **decide.** Never a default. The open case is cycles a frame and fps on and off with the list |
| `memcpy-tail` | 1 | A non-overlapping `rep movsb` (`|dst - src| >= 32`) copies the 1 to 31 bytes left after its 32-byte loop with a 16/8/4/2/1 `tbz` ladder in both directions instead of falling through to the byte-by-byte loop. Overlapping copies (`|dst - src| < 32`) keep the byte loop (ADR 0020, jdrly/gw2-on-mac#393). It came after the head this table was written against | `FEX_MEMCPYTAIL` (off) | not in 0.2.1 | None yet. Its dev list row is `=1` | In #175's busy span `rep movsb` held 1.0% of the game thread's samples (1,124), 232 of them on the byte tail loop, and a single hot `memcpy` unit emits it (89 to 121 body instructions, 108 to 140 full unit). On my M5 Max the 16/8/4/2/1 ladder measured 3.7x to 6.15x faster than the byte loop. No number from play | **decide.** Never a default. The open case is `memcpy`'s rows in a sampler session |
| `bittest-fold` | 1 | Single-bit `test` with `jz` or `jnz` (8, 16, 32 and 64-bit) and constant-bit `bt` or `btc` with `jc` or `jnc` fold into one `tbz` or `tbnz` when NZCV is dead on both exits (ADR 0021, jdrly/gw2-on-mac#454). It came after the head this table was written against | `FEX_BITTESTFOLD` (off) | not in 0.2.1 | None yet. Its dev list row is for me to file | On the 3,109 units of #175's busy span with `#408` inlining on, 1,015,586 host instructions become 1,013,056 (-2,530, -0.25%), and without inlining 908,145 become 905,877 (-2,268, -0.25%), with zero `IRValidation` errors. No number from play | **decide.** Never a default. The open case is fps on and off |
| `copy-prop` | 1 | Intra-block copy propagation rewrites loads of a copied fixed GPR or FPR to read its source, removes the copy store when a later full-width non-inserting write overwrites the destination without an intervening barrier, reverts rewrites whose copy store survived, and collapses one-source `VZip(VDup, VDup)` `shufps` broadcasts into a single `VDup` (ADR 0022, jdrly/gw2-on-mac#455). It came after the head this table was written against | `FEX_COPYPROP` (off) | not in 0.2.1 | None yet. Its dev list row is for me to file | On the 3,109 units of #175's busy span with the dev switches on, 896,728 host instructions drop to 893,300 (-3,428, 228 units smaller, 4 up by 2 each, 0 IRValidation errors). The hot frustum-culling unit drops from 328 to 264 (-64), turning every `movaps` + `shufps` broadcast into one `dup`. In the local prototype on my M5 Max, that unit ran 1.48x faster (73.50 ms to 49.53 ms over 82M iterations). No number from play | **decide.** Never a default. The open case is a session and fps on and off |
| `inline-ret-elide` | 1 | On ARM64EC, a single-site inlined leaf proven by an audited handler whitelist not to write memory, modify `rsp` or suspend inside its body keeps the call's return-address push for faults and SEH unwind and skips the return-address pop, compare and miss exit (ADR 0023, jdrly/gw2-on-mac#456). It came after the head this table was written against | `FEX_INLINERETELIDE` (off) | not in 0.2.1 | None yet. Its dev list row is `=1` | On the 3,197 units of #175's busy-span harness with `FEX_INLINECALLS=256` and #175's 1,232 sites, 183 of 983 inlined calls elide, cutting 2,958 host instructions (-0.30%, 993,171 to 990,213), 52 of them in the game's hottest unit, with 0 IRValidation errors. No number from play | **decide.** Never a default. The open case is cycles a frame and fps on and off with `FEX_INLINECALLS` |
| `indirect-call-cache` | 1 | An indirect call or non-indexed memory indirect jump emits a pre-emitted guarded direct call (6 instructions) or jump (4 instructions) with `Record->GuestRIP` initialized to `~0ULL`, arming once via `ExitFunctionArm` (`b arm` to `nop` at `LookupLabel`, CMODX-safe) and linking via a dedicated `ExitFunctionLinkIndirect` (`BL <-> BL`, `B <-> B`, `B <-> NOP` far thunk). ARM64EC targets keep `GuestRIP = ~0ULL` and patch `b arm` to `nop` so misses fall straight into the out-of-line L1 lookup (ADR 0024, jdrly/gw2-on-mac#394). It came after the head this table was written against | `FEX_INDIRECTCALLCACHE` (off) | not in 0.2.1 | None yet. Its dev list row is `=1` | In #175's busy span indirect lookups held 1.39% of the game thread's samples (93% to their site's most common target, 91% to the first seen; bound 0.55 to 1.2%). Across the 3,109 hot units, 5,302 calls drop from 11 to 6 inline instructions and 87 memory jumps from 9 to 4. No number from play | **decide.** Never a default. The open case is cycles a frame, fps and `icsites.py` lookup share on and off |
| `suspend-no-poll` | 1 | On ARM64EC, omits every JIT suspend doorbell poll (block entries, backward jumps, and inlined loop headers). `FEXUnixLib` wraps Wine's `SIGUSR1` handler to redirect interrupted JIT threads to a private per-thread out-of-line relocator that finishes the current basic block to the next recorded guest safe point without mutating shared JIT code (ADR 0025, jdrly/gw2-on-mac#410). It came after the head this table was written against | `FEX_SUSPENDWITHOUTPOLL` (off) | not in 0.2.1 | None yet. Its dev list row is for me to file | Removes all remaining block-entry, backward-jump, and inlined-loop-header polls on ARM64EC while allowing call-free conditional loops to suspend. Verified across all 3,109 hot GW2 units with 0 IRValidation errors and 55,962/55,962 relocations passing (including with `FEX_INDIRECTCALLCACHE` and `FEX_INLINERETELIDE`). No number from play yet | **decide.** Never a default. The open case is cycles a frame at equal draws in play |
| `apple-apflg` | 1 | Keeps x86 PF and AF in Apple Silicon hardware NZCV bits 26 and 27 when `FEX_HOSTFEATURES=enableapflg` is set and the runtime bare-metal (`kern.hv_vmm_present=0`) + hardware + Wine CPSR probe passes (under `HardwareTSO::RunWhileEnabled`), and reclaims `REG_PF` (`r9`) and `REG_AF` (`r24`) for ARM64EC dynamic RA (6 to 8 GPRs), parking `REPE`/`REPNE CMPS` operands in `CPUState::CmpsLoopOperands[2]` inside existing tail padding (ADR 0026, jdrly/gw2-on-mac#397, ported from `aurora-silicon/fex` PR #6 and PR #22). It came after the head this table was written against | FEX's own `FEX_HOSTFEATURES` with `enableapflg` / `disableapflg` (off) | not in 0.2.1 | None yet. Needs `jdrly/wine#66` (`WINE_HEAT_APFLG=1`, `0xfe20fc30`) to activate in play | Stage 1 confirmed exact x86 PF/AF in NZCV bits 26 and 27 on my M5 Max under `thread_set_x86_64_compat(1)`, and a bare-metal preemption probe passed 20/20 100 ms spins, 32/32 threads over 48 thread-seconds, and 100/100 `SIGUSR1` deliveries with zero flips (Virtualization.framework VMs fail closed via `kern.hv_vmm_present`). Across all 3,109 hot GW2 units with `IRValidation` on: 0 asserts and 0 errors, -3,822 host words (-0.40%) on default switches and -10,804 (-0.69%; code-only -10,809, -0.74%) on dev.6 switches before the ARM64EC 6-to-8 GPR RA reclaim. No number from play yet | **decide.** Never a default. The open case is cycles a frame and fps in play with `WINE_HEAT_APFLG=1` |
| `kept-0.3.1-history` | 31 | athei's 10 commits of the 0.3.1 base and my 21 on them, reachable under the merges | n/a | n/a | n/a | n/a | **keep as history.** Not replayed. Its content is in the 30 |
| `engine-move-merges` | 2 | `4af914c59`, with `597e7ccbedd`'s tree, and `35f3f2d0c` (#21), with `8a969bc74`'s | n/a | n/a | n/a | n/a | **keep as history.** No tree effect |

Sum: 9 + 2 + 1 + 3 + 3 + 3 + 1 + 1 + 2 + 1 + 1 + 1 + 1 + 1 + 31 + 2 = 63.

Numbers like #25 are this fork's pull requests. The triage is my workspace's
`upstream-watch-triage-2026-11-25.md`, in its `docs/research/`.

### For me to decide

- **Does `fex` default to mine in a release?** Until it does, the whole series is carried for dev
  builds and for `set fex mine`. `block-lookups` is the one topic with a result from play.
- **Open:** `code-buffer`, `tso-syscalls`, `avx-hide`, `return-lookup`, `guest-address-literal`,
  `exit-fpcr`, `branch-fold`, `return-site-suspend`, `abi-flags`, `lookup-cache-unmark`,
  `exit-doorbell`, `inline-calls`, `memcpy-tail`, `bittest-fold`, `copy-prop`, `inline-ret-elide`,
  `indirect-call-cache`, `suspend-no-poll` and `apple-apflg`. None has a number from play.

### Dropped

| Topic | Dropped | Last in `gw2-on-mac` at | Record |
|---|---|---|---|
| `suspend-fix` | 2026-11-26 | `537a2281c` (#27) | ADR 0012, jdrly/gw2-on-mac#361. No list of the app wrote `FEX_CONDBACKEDGESUSPEND`, and the app's ADR 0009 records why I kept it out of dev builds |
| `entry-compile-lock` | 2026-11-27 | `3863eae77` (#28) | ADR 0013, jdrly/gw2-on-mac#375. The lock can't shorten a wait, and the code buffer is less than half full with or without it. The app's `DEV_GONE` row is #373's |
| `codegen-cuts` | 2026-11-27 | `3863eae77` (#28) | ADR 0013, jdrly/gw2-on-mac#375. It touches 0.82% of GW2's instructions, and Squark's author measured no change in time. The app's `DEV_GONE` rows are #373's |
| `singlestep-fix` | 2026-11-27 | `3863eae77` (#28) | ADR 0013, jdrly/gw2-on-mac#375. Off in every build, and I found no `popf` in GW2 that sets TF. A handler that sets it in a `CONTEXT` isn't ruled out |

A drop is a commit on `gw2-on-mac` that takes the topic's code out. The topic keeps its lines in
the machine blocks, and before the series is next built the drop commit gets one too, under the
topic. The topic's series commit then holds what the drop left: for `suspend-fix`, the include
of `Interface/Core/JIT/DebugData.h` in `BranchOps.cpp`, which `return-lookup` uses.

The drop of 2026-11-27 is one commit for three topics, and `series-topics` gives a commit one. Its
paths outside the rules are `entry-compile-lock`'s (`Core.cpp`, `ThreadPoolAllocator.h`),
`codegen-cuts`' (`MemoryOps.cpp`, `OpcodeDispatcher.cpp`, `OpcodeDispatcher.h`, `IR.json`,
`unittests/ASM`) and `singlestep-fix`'s (`BranchOps.cpp`, `JIT.cpp`, `JITClass.h`). Its
`BranchOps.cpp` hunk also changes the line of `return-lookup` that tested `ViaDispatcher`, so its
slice applies only after `return-lookup`'s commit. Whichever of the three its line names, the
other two keep their code in their own series commits and lose it in that one. The three leave
nothing behind once dropped. On 2026-11-27 I built the series with a stand-in for the squash
commit, once under `singlestep-fix` and once under `entry-compile-lock`, with `3863eae77` under
`suspend-fix`: both gave 16 commits for 15 topics and the head's tree. Either line works.

### What a drop costs

Each line is the series replayed onto `597e7ccbedd` with one topic's commits left out, on
2026-11-26:

| Topic left out | Result |
|---|---|
| `suspend-fix`, `singlestep-fix`, `codegen-cuts`, `avx-hide`, `entry-compile-lock`, `tso-syscalls`, `code-buffer` | clean, each alone |
| `return-lookup` | clean. The core job's return check stays in `ci` and fails: it reads the `Return site` line that `CodeSizeValidation` prints, and that line comes with the topic |
| `block-lookups` | one conflict hunk, in `Source/Tools/CodeSizeValidation/Main.cpp`, in `return-lookup`. The core job's `Block entry` check stays in `ci` |
| `counters` | one conflict hunk, in `FEXCore/include/FEXCore/Utils/SHMStats.h`, in `block-lookups`. The `fixes: profilestats-slots` line stays in `ci`, so the app would turn on `FEX_PROFILESTATS` for a FEX without the fix: that line goes with the topic. The `slots` cases stay in `tests` |

A clean drop of a topic with an option of its own still leaves the declaration in `options`,
which reads a variable nothing acts on. `avx-hide` declares none, since `FEX_HOSTFEATURES` is FEX's,
but `ci` still names `disableavx` among my switches and `tests` still expects AVX hidden. A topic that changes code generation leaves stale listings in `engine-pins`. Both go
in a small commit after the drop, and the listings are regenerated as at every bump. Whether the
rest builds without the topic is the first run's answer after the drop.

## The series branch

The commits that aren't merges and aren't in a skipped topic are cut by the rules below: a commit's
files under a rule's paths go to that rule's topic, whatever the commit's own topic, so the CI,
test and doc lines of a feature commit land in `ci`, `tests` and `docs`. Then the slices are
picked onto the base topic by topic, in the order below (greedy): per round and topic, a topic
takes its slices until one doesn't apply yet, and the rest wait for the next round. Here one round
places them all, so each topic is one commit.

| # | Series commit | Commits it takes slices from |
|---|---|---|
| 1 | `ci` | 20 |
| 2 | `options` | 10 |
| 3 | `counters` | 2 |
| 4 | `docs` | 12 |
| 5 | `tests` | 21 |
| 6 | `code-buffer` | 1 |
| 7 | `tso-syscalls` | 1 |
| 8 | `block-lookups` | 3 |
| 9 | `entry-compile-lock` | 2 |
| 10 | `codegen-cuts` | 1 |
| 11 | `avx-hide` | 1 |
| 12 | `singlestep-fix` | 1 |
| 13 | `suspend-fix` | 1 |
| 14 | `return-lookup` | 1 |
| 15 | `engine-pins` | 5 |

That is 15 topics: 14 of the table's, and `options`, which holds `Config.json.in` and `Context.h`.
Every switch is declared there one under the other, so without it leaving one switch topic out
conflicts in every later one. It also holds two lines of `Context.h` that aren't declarations
(`SyncCurrentBlock` and the entry locks' array). In that 2026-11-26 build, `engine-pins` is last, as
`AGENTS.md` asks of the disk cache bump, with every `FormatVersion` change and listing of the series
in it. `counters`
takes slices from 2 commits: #26's lines are all under `.github` and `docs`. Each series commit's
message names its topic in `Series-Topic:` and lists the `gw2-on-mac` commits it is made of.

Onto athei's `macos-patched` at `cfcbb86469d`, the tip of 2026-11-25, all 15 apply clean.

On 2026-12-06, with the 16 commits after `9085ab554` mapped through `d8fab21bfaa` (`FormatVersion`
73), the series builds into 32 commits for 31 topics. `engine-pins` (the `FormatVersion` bump) is
28th, and four commits follow it in round 2: `singlestep-fix` part 2 (`9085ab554`, which runs after
`return-lookup`), `indirect-call-cache`, `suspend-no-poll` and `apple-apflg`. Onto Mach9 v0.6.0's
FEX commit `7cfbcc683c8` (`7cfbcc683c86a9f239e076437afb44e89a1e3903`), 25 commits apply clean,
`upstream-shufps` is empty because v0.6.0 carries FEX-Emu `604f018` and `b5a4954`, and 6 conflict:

- `ci`: 9 upstream workflow files I deleted and upstream changed.
- `block-lookups`: `Source/Tools/CodeSizeValidation/Main.cpp` (1 hunk).
- `avx-hide`: `Source/Windows/Common/CPUFeatures.cpp` (1 hunk). v0.6.0 carries upstream `834c976`
  (`SupportsAVXInst`) and drops `HostFeatures.SupportsAVX = HostType == Arm64ec` because WOW64
  gained AVX support. `Source/Common/HostFeatures.cpp` still sets `SupportsAES256` before
  `OverrideFeatures` applies `disableavx`, so `avx-hide`'s resolution still has to clear
  `SupportsAES256` when `!HostFeatures.SupportsAVX()`. The earlier FEX-2611.1 base (`83d5b75d4`)
  moved `SupportsAVX` into `ProcessFeatures.SupportsAVX` instead. Today the workspace check
  `avx-field` flags only `SupportsAVXInst`. Flagging `ProcessFeatures.SupportsAVX` as well is
  tracked in jdrly/gw2-on-mac#405.
- `engine-pins`: `FEXCore/Source/Interface/Core/DiskCache.h` (base 59 against mine 73) and the
  `unittests/InstructionCountCI/` listings.
- `suspend-no-poll`: `FEXCore/Source/Interface/Core/Dispatcher/Dispatcher.cpp` (1 hunk) and
  `FEXCore/Source/Interface/Core/JIT/BranchOps.cpp` (1 hunk).
- `apple-apflg`: `FEXCore/include/FEXCore/Core/HostFeatures.h` (1 hunk) and
  `Source/Common/HostFeatures.cpp` (1 hunk).

The replay checks onto `7cfbcc683c8` report four results: `avx-field` flags `SupportsAVXInst`,
`disk-cache` flags `DiskCache.h`, left in conflict (base 59, mine 73), `profiler-clock` is ok
(`QueryPerformanceCounter` stays in `Profiler.cpp`), and `contract` flags
`FEXCore/include/FEXCore/Core/CoreState.h` (`CoreFlags` replaces `_pad1` in `CPUState` and
`JITPointers` changes after `SuspendDoorbell`, so `GW2Contract.h`'s offsets and
`offsetof(CpuStateFrame, SuspendDoorbell)` stay put).

## Machine blocks

My workspace's replay script reads these blocks by their fence label. Paths are globs where `*`
matches `/` too, and the first rule that matches wins.

```series-topics
3d2c6f343c6290d87e1884a070be46acf3dfe607 kept-0.7.0-history
9c3053478cf1bb4845442c2eb117d7e4dd22aecf kept-0.7.0-history
4d6a835796588972ed0b53de99eae7ad7f1abb91 kept-0.7.0-history
cd72028a4128dd751e555b2b7dcf52fb4e2b0693 kept-0.7.0-history
fb8eea202d42935539b38e56dd0571bd3b49f04b kept-0.7.0-history
a6254f3e21648e433c34c9fef60c72afc20ac6e8 kept-0.7.0-history
6668c5d85af88b79b7c6a4b8950525367e034609 kept-0.7.0-history
a262e8898f17f5dab8d608d071c5347aff06177d kept-0.7.0-history
7a75972740d311f73674450cb2e6417077726007 kept-0.7.0-history
01c51880d3f7731b2d548d34dc1e362c63666767 kept-0.7.0-history
42f6edd218f23ec1340494a90f52295b868a434b kept-0.7.0-history
9d8265d665161e5768ac228c850eb8a9a23957b3 kept-0.7.0-history
9457b9791ba9e8f418a94ef4bea2cdf00a044d48 kept-0.7.0-history
cb000cbf19d25bce8800474da2a7712d80f2b6b5 kept-0.7.0-history
1e18f6953ab73b6c85659b4ae2d82cf3de7fc53a kept-0.7.0-history
6ae5ff672317f8d85d27749ec5186503377030ac kept-0.7.0-history
d34fd5903b124b3652ef3301c23751ab3dfbb625 kept-0.7.0-history
0433ca10ac903963c34a2893241abc8ac0214f2a kept-0.7.0-history
854dc0a9da198cfbdb9d0362f1b2e3bf284466b1 kept-0.7.0-history
334179bad5df030cb08a078393bb1279b70b1932 kept-0.7.0-history
a2e25513abd481ef19005650facc893fcedaaa92 kept-0.7.0-history
fa4f65e2546931869554029cdf1472b49afb6863 kept-0.7.0-history
d54818145c30f309550ec622de61062abb3fae74 kept-0.7.0-history
d5e817b25cb693f77b7c2901239820a75099ee66 kept-0.7.0-history
7b09d36d033f7419004aa6106bb448260a90498f kept-0.7.0-history
d05c0bac4bc0290b00280643e9708a5f5e95b38a kept-0.7.0-history
2f1eb20b65e0b663ce9c833d1fca2b493c329509 kept-0.7.0-history
1ee735d48caba9da69782a50bfb804dd11c7eb21 kept-0.7.0-history
c6f7845f344fbf48757682ac2b5714b85910a439 kept-0.7.0-history
a8de48229ebd48574c56b3c2bb3e6ac9a73688c9 kept-0.7.0-history
55d309b97d91ab2a9890f791cfc772a5799d47f4 kept-0.7.0-history
02855c67a94a6d2e66609edf8105c3d58f0f6236 kept-0.7.0-history
3cf2f6951c59e11bfed93dd550c2ed5b47076048 kept-0.7.0-history
a1bfd4fad41b94562640b22c97fb21a6f9ab6c80 kept-0.7.0-history
c3bbf11bc816b445a2543ffb9f51b76a90dbe2c6 kept-0.7.0-history
e41915d5a085611941e40083b8d7e1e1c564adf5 kept-0.7.0-history
00794d3e07e3e41ea0d1b5abaa98c55cdc344558 kept-0.7.0-history
f05f8d5b133f1b0d58848fa82ba6f338274bb951 kept-0.7.0-history
9d4fa4b46b1d8d834462a540539f37528883eec4 kept-0.7.0-history
bff3f7c3686b376a03d6c5700ecaf947008ca2e8 kept-0.7.0-history
3fcc436a6df3272aca7f1cdf43653d6aa9edbb44 kept-0.7.0-history
0bea04486a30797de23f95e6e9002b135a771206 kept-0.7.0-history
d06061da09f1136d3119613b0acd7157067c46ff kept-0.7.0-history
35a3c305f01ef0f622ef22a5c387e2a0ad0608ac kept-0.7.0-history
b9e412fdafc6d87a9221588d28dcb05fc361e60b kept-0.7.0-history
c2e25accebcbdc41b9be06f8b8f87df00b3b737f kept-0.7.0-history
9fde333b9012df6b37f99378fed09f992eb9ea5e kept-0.7.0-history
fc6952e3c5d07212667524751a5356879c81f7c8 kept-0.7.0-history
f1fa75f8fa1f8c61cf0ca9b84bf9629758355ba4 kept-0.7.0-history
b183e58ab648b39d01d8748d5ea9f5084c0727f1 kept-0.7.0-history
b14e778e1a9d8efc83d3322c7ae4e1bcadfee4d3 kept-0.7.0-history
f6b619e72b9f6fc6560307d130888336a962fc85 kept-0.7.0-history
02b23da05229ac68595d84b3c0bbd4918999fe14 kept-0.7.0-history
da1f65621a17b42ebcd72053a5df3a3616f11770 kept-0.7.0-history
ad0929c4c90cf76635b2d308aa70c4434d3c7353 kept-0.7.0-history
fd6399bfa06c6c8f2f8fe80e923ca244233e5f88 kept-0.7.0-history
7d33fe02c346d7995bad1bc6b8326dc02cf44849 kept-0.7.0-history
61c4904638cdd92c80aef532a394f33ab744b423 kept-0.7.0-history
551999a36b71fd619a2dffc7ff2fe8d1b00c87da kept-0.7.0-history
57c7077f176038dc0c4ebb346530fe7dce75ac09 kept-0.7.0-history
5a3f17aa73269cc59bc4897e561d2f8d6b82b650 kept-0.7.0-history
e335ad8c816a3c83f1d8c0880d96f1cd8e458b27 kept-0.7.0-history
56d0e901976c6e55c861cfb5f65d8b553b05f275 kept-0.7.0-history
45b86a0c4bc974115330ab1168918e81c802a91a kept-0.7.0-history
2fcc94a88511ddd5d2c0b84eb2a36f1d06577393 kept-0.7.0-history
d3d73f6737b42a0d6820c190ab99333c750e9873 kept-0.7.0-history
bd0dc0ae9b4bd4f3016b15789f13e7ee5fd95a59 kept-0.7.0-history
9b2a5331e52ea9f18f9dbea54511f13d4ffba70b kept-0.7.0-history
b2ae272d45c853cf1b8f4e03a64bea4071de618e kept-0.7.0-history
e2e497a4f5f6001c000c4b37453decb0539731ee kept-0.7.0-history
3119da6ddc9ae6b4f808890adbfbc1493ea7cb29 kept-0.7.0-history
ddf3ea74f428c54e352cdd8635a94208eadd3e12 kept-0.7.0-history
3f54eb4d2f3b3879cbf03755af64082b5e6012af kept-0.7.0-history
e783b860f0a1da5dde091ac00242f815614afa29 kept-0.7.0-history
597e7ccbedd2b88a19c575bbad2538da447e6c3d kept-0.7.0-history
8986239c391bf91da36743faade6a3cf03a874c5 kept-0.7.0-history
b077bcdbd341774d2513683a8af7c532ae960a0d kept-0.7.0-history
f81e02ef06e2864319cfc40a021fadd154b5d607 kept-0.7.0-history
d7020b77e16cc88da509562b571d54d637297578 kept-0.7.0-history
a6e9a772128c7eea3f8c5ac70f56c3554dffe8b4 kept-0.7.0-history
5ee7f94bb3a4f483dca5df47ffa1b7389a9c758d kept-0.7.0-history
e6798172a2317cf9a2ca6f50d438218bc2b27553 kept-0.7.0-history
c7daf3b91bddfbcf99e25fc0adc2fdfb06470382 kept-0.7.0-history
b9472890fab9d7e99ce90c1367c3ebc950c347ef kept-0.7.0-history
ead36f2f3e375acb97dad59f26a072b6d3fe8324 kept-0.7.0-history
0f5ed73f212835bb7acf42968749bb7aa5d6d393 kept-0.7.0-history
a62f9541e509ebd33e0d2e4c97250c00c375bd17 kept-0.7.0-history
4bbce871af5f6b7eb1e44260ebe663fe3591fc25 kept-0.7.0-history
06a94ddc22ee5fcd18c4d40205b321e30d4f519f kept-0.7.0-history
6cf9467fffe8379ce94bdf01cafb1839e5e3d8eb kept-0.7.0-history
d6d07750270d23605ddbdd19e97a27a2abae9b6e kept-0.7.0-history
44967b1eb59de10c15d532f43f719d8d4e7ec0c9 kept-0.7.0-history
10dc2c98600f18149092641858451c1f41a347c8 kept-0.7.0-history
07403843f028029279fbeedcd64e41f9fbedca16 kept-0.7.0-history
1e6c2d51e55011c027c5699a0b156faa1e9b2231 kept-0.7.0-history
591aa244bbffb9b10b5831fdf28617558cc3bc13 kept-0.7.0-history
411cf2c59bd55e6969d89619114971e02e32a86b kept-0.7.0-history
97d0dab86a876eb2fd0f6aa9978b25bf918791cb kept-0.7.0-history
ff25667bcf89166bfdcd4d0bc5bc6305bd9e6bc4 kept-0.7.0-history
9886b58f5407362f54c49cbc677275832d106816 kept-0.7.0-history
5426a51cde20ccea3bd7bcaf868adca0cc5e5cc5 kept-0.7.0-history
40b4e34eac7f0658e38543d66455c5cb4d1c8fed kept-0.7.0-history
2fd6673ddefe6be798e2d58770c8514c65b37ccf kept-0.7.0-history
2dcc85eab384ef897797d15e55d4e37222495924 kept-0.7.0-history
d119be7878c0b186e5ffc18169e9b32fdb159945 kept-0.7.0-history
8a969bc741516acd88e7a14b29abb93cc61a8fd1 kept-0.7.0-history
52cb7a24b38e001f1b76faf44c7495f2cb28d7aa kept-0.7.0-history
9b0d320f50ea20bb43c30cd2daed76b7a89f2b41 kept-0.7.0-history
dffbd2aa56cb48637b003935761382db8eb17821 kept-0.7.0-history
a4aa2cd5a595033b47796dd65351fc1b3ff899da kept-0.7.0-history
3e0bd23b8c01ee2783c282931363b2f2d12cc093 kept-0.7.0-history
537a2281c8245ae12a6d9b67101b629226dc0410 kept-0.7.0-history
3863eae771282ae33add637166d4ee9a81a1ed5f kept-0.7.0-history
9085ab554ece21175466940e7e9c199469ab9b7d kept-0.7.0-history
0db2675ee9dcd363ad8642a48366185146dc125c kept-0.7.0-history
c990d7eeaa000e6411de10e76d851b9a99c8dc7c kept-0.7.0-history
1319fff81d895d811ea4273c2cba9ac0466eb76c kept-0.7.0-history
3f2c96ce6087d93f9260002e8979ceea70585e79 kept-0.7.0-history
467926713f884110ae601f5b422ba6d6365c5b1b kept-0.7.0-history
67c408b04247db0432f285cd237642aa2583c0ef kept-0.7.0-history
25d1cdf8647dcda3e98c6186e0c89095cd6cc5c9 kept-0.7.0-history
74ed19b7d8b438e93e70eea72c0bf946b4c46f5f kept-0.7.0-history
f39e65aea27531b6487709055747f5ea43a8cac1 kept-0.7.0-history
56ce5d73e3bdb39a91c22a3dbae733b583202aa9 kept-0.7.0-history
cb52de185249f8cbbb6f8c2e078d2b2008ac2539 kept-0.7.0-history
0fb06835d146e17523702d2598fe24636ce8224f kept-0.7.0-history
08219fc39c37a41870e55a626c369dd91b604ed8 kept-0.7.0-history
a7b8d6fde18acb0dd56b47748ec89c3eee2619b6 kept-0.7.0-history
dc66ec4a38ea31ecd733915b644a9d363f005e32 kept-0.7.0-history
f7470bacd47111fe2152e8248c69743d3a7d2e30 kept-0.7.0-history
f9a55bff498f16ad1a4fb8711669d53255bf0fb0 kept-0.7.0-history
e9e5bb6615f73f7c0b937af59aa126a6752f1477 kept-0.7.0-history
46b691c62f124b892d76100d39b947934fb62984 kept-0.7.0-history
ae206ee1b44505f07165ca72b425e5a6058b1afb kept-0.7.0-history
88bffcf13d1af3c0ec51d9b30a1d2a57d991e480 kept-0.7.0-history
c81e41685b00399ed263c284e844814a37f8a250 kept-0.7.0-history
45a2889567fa1040c5da53b93caefd9ed6916e0f kept-0.7.0-history
578bbfd82ddda6e20636db29cf5767743d225fe0 kept-0.7.0-history
9737074586d52c9ed105731a3af38368641883c3 kept-0.7.0-history
6a22a21b40992cea15723114f794d3d3d85139c5 kept-0.7.0-history
fee38d935790ff99abe57001343c3ed629fb56d4 kept-0.7.0-history
f77c5b79a8ee391f8dcf7406d3f3b7584335ee1a kept-0.7.0-history
541a2216e62bbc1228ec5830987b9b27490029a3 kept-0.7.0-history
98d646789e9e1c36c1bfcdb6c01cb2f48dcfccd2 kept-0.7.0-history
b3ff06bd17badcbd528b55329ac839d33a4278cc kept-0.7.0-history
c6db10c42b58841e63af1261973a070904fc81ee kept-0.7.0-history
acb4bf2b7bc2fcdacb0fe331f6ca227201fb4911 kept-0.7.0-history
f14afa80c4c253281ae7c26eceb3a26ad266245c kept-0.7.0-history
53677279de861af361a622b7301a96b9bf295657 kept-0.7.0-history
130d575ed9944bb2e3a1da77c52033fb727873da kept-0.7.0-history
1ac4165f7de7934faa7936f894a82103f7f59039 kept-0.7.0-history
7b2381dc45067666375b41ab8746c1d1d065b0e1 kept-0.7.0-history
b7f57f7cfa49d343a8d4a2b3ef7a078ba3a1842b kept-0.7.0-history
732f2c2d4a7e81f330cd644cfb58dd2381b11bef kept-0.7.0-history
38b322fbea80dea446d0030264681508c25172c5 kept-0.7.0-history
0ffbeee2311c0dbacb14e7dc6f680eeaa7383d2e kept-0.7.0-history
64c0a7019cd269da1537383045acaa1b89d7dda7 kept-0.7.0-history
4f06c749c0b66ac71b08c52a271394ff006f4e67 kept-0.7.0-history
cdef8cda703f22b9399db44b32f53f089324e2e1 kept-0.7.0-history
85e017bdafbe0bed4462f5c971086fb260c53a9d kept-0.7.0-history
d5378e58d995a0394ddf26f31b9debdf976ec75d kept-0.7.0-history
e7c0626f8d3571501423af4bf54528671dce82fa kept-0.7.0-history
20fc5ec60d6102442ee31efa7ca6b174ed227792 kept-0.7.0-history
a86dbf7c1a3571dfef1232dbd309c35183b4abcc kept-0.7.0-history
a416060047c58c5aed00cff42f8154dcd428e3f2 kept-0.7.0-history
eba962806f6c4838320eb3e0fbab91d3fdcd9b63 kept-0.7.0-history
7bfdf4c96cc4d24bbb48e3402f52bcd57fffd122 kept-0.7.0-history
b585ba9b855037efaa82ee56ee4144187479c86c kept-0.7.0-history
cf3c977f74c72e56ea287771d60f6daa28595c29 kept-0.7.0-history
040d153e53790d628e314801a6be2eb56d280193 kept-0.7.0-history
cef4edbd41630cc510e9d5c620b592f9e5bae231 kept-0.7.0-history
a5e7c3f22020fd5c4b06b1507b22e304d6f33a61 kept-0.7.0-history
9ec4beef1f8da137d19cd723fe83565677cfb8c9 kept-0.7.0-history
25c880532356ed2c10d477adb22fc8a289575560 kept-0.7.0-history
89d0a18af71afc89db5373d1ccc58b326c48502c kept-0.7.0-history
eb31374331813318735f3379b32f789181b68aab kept-0.7.0-history
b6a7eb3a5966b3cd79d683c23a711e3d84eb8e69 kept-0.7.0-history
406a5dbffb3f3f32cf1f0a79f94ea3c4c639f777 kept-0.7.0-history
f7effd031e0d6c16018283ea2f9b0d628dcbdb98 kept-0.7.0-history
3119c52a1746c0ee404f7c324c6f7fc9d3e89325 kept-0.7.0-history
875295220bb52e1b73d6ee123b583122cd7e1925 kept-0.7.0-history
79b8f3a5145883a12efd1c267025ce86e326c3ea kept-0.7.0-history
5ba3db130bd32fc04294579a763b6ee6c79af789 kept-0.7.0-history
8ac6678339bbe9bcbc05a87e214e8b68b99f5307 kept-0.7.0-history
e96da3e60aa940d962ac222508f26ec70094008a kept-0.7.0-history
e08bd8efe9bf23a4ea4dee7ab793e7bf7ec03194 kept-0.7.0-history
b6862599ec977905d4214b8c6966e1931cce815c kept-0.7.0-history
237d6460a3e140a206fe7ef30c5252b71b721a35 kept-0.7.0-history
6ebc3b498754305a85686dcf552d9f31f2a86889 kept-0.7.0-history
3933d04a0c26c29c026368e2b04b9d38f883f400 kept-0.7.0-history
7cfbcc683c86a9f239e076437afb44e89a1e3903 kept-0.7.0-history
d8fab21bfaab831b7e66a8440614a4c8f7bbe2a3 kept-0.7.0-history
c061ff7057fd1d477868935ffd40ab9c67254ff5 kept-0.7.0-history
432dfaba616554379b05ab34381257d8d22d1e4e kept-0.7.0-history
48e934b04af56399ae01745dad88ce2dd0e5f965 kept-0.9.0-history
0a8cd00b9205b6c332a84ff02a8c72c5f9fec6e3 kept-0.9.0-history
279b32599c204a4f264605d318151bb22f03f7ce kept-0.9.0-history
d50e4a06d5455cc1ea8364f50c27c0f88b54c8f4 kept-0.9.0-history
a3d06b6fab599d731c24e772ddc9371aa12fe8ae kept-0.9.0-history
d6dc3f0917285835b0fbae8bce8d1eaa8e33754b kept-0.9.0-history
c43d4acc76c01b3c9b1ec5526ced7ed88edc3057 kept-0.9.0-history
8636422457af06e104565577ac0786be5be4e53e kept-0.9.0-history
439e2c981b8e716512dd1f49bfe50feecabc7d6e kept-0.9.0-history
91bd8a9a087fc3924f2436de52847c063e0803d8 kept-0.9.0-history
3b20ead25d97a716c8d8598ecd241a0111408e6d kept-0.9.0-history
6f7790187500802519d97b8ee7e5e45d6c7d4602 kept-0.9.0-history
8e4e3fb639c80c41056fe7ad0a280720d3a63a6d kept-0.9.0-history
7c9adae47ca17e4a883371ff862013a5962c2759 kept-0.9.0-history
e0a83342ad1356aaabfa9e612470ffbecbd84a2b kept-0.9.0-history
01c02ccee1ab5bc819fcaa13f6ad429aadc3730e kept-0.9.0-history
93c2b26b993b9b8fbaa5e68ce9dd9936b90ad134 kept-0.9.0-history
eccf539f27dc951bbeab414e17578119471999d4 kept-0.9.0-history
3b6cc5c4eed6dfa3f5801017a2dd99e096468354 kept-0.9.0-history
0d75e781220e3c8b91e4c390ca55fb3aa870e641 kept-0.9.0-history
dbf91a0d1a7ef2bd0b19d92dcab6060d4ca057bd kept-0.9.0-history
8096c1b5f2e1d175fbd258a68f65a48fd8893432 kept-0.9.0-history
9cdd76c2ce1d176e9e051584cdbc8fce61bb3157 kept-0.9.0-history
4a8410408c508c6d470c45a1b3a5f8fa1808519f kept-0.9.0-history
458890198cc264caa3286d0774994a42d9a9cb6a kept-0.9.0-history
afc30c49c10584087a66871b026e938e53d6ff82 kept-0.9.0-history
147d90b0291200bd0802f0078a2fc75a4bc63d65 kept-0.9.0-history
d05c79789c6f8393c180c3433794c2b623cbdf21 kept-0.9.0-history
0edbbe063179c2ca31c120dd5511406a7f6ce246 kept-0.9.0-history
5381f6766ba0e1a46678eaadc66e14837518cee6 kept-0.9.0-history
1b6f37b993ff912e9b475ce854fa1cb3981504fd kept-0.9.0-history
d2dbb76738c19521fad08621ae49a1b1c9e9f881 kept-0.9.0-history
b55e3338cedb31baeed0939c5ca3f319d5bbfbc8 kept-0.9.0-history
09ebd485d4433e348461bf075e8d153ffc6798ad kept-0.9.0-history
e534157b46dabce348c3997f4c457667683a7fc4 kept-0.9.0-history
b0e039f1180118da4408dd34431c989ad25cc39b kept-0.9.0-history
6f3d50823324b5c5b06ba13e91a9c065cd88bd08 kept-0.9.0-history
82e05db5e4cde61cc4c52d74f39ee81c811ef121 kept-0.9.0-history
ee0c324bddec65cd4d7318cc45793c2a790a54e9 kept-0.9.0-history
f3b7b8fc3c5e8ecb3c92ab159f8ae2e5438dc3eb kept-0.9.0-history
fbd373b79c12e79508ed82ba63e4bcdcb4b470b3 kept-0.9.0-history
2ffb524f3292e975a0f82256bafaa7d8bf9ab8f8 kept-0.9.0-history
883827d240e48276c6eae2b52a718ec8400fc53a kept-0.9.0-history
4aea94557aa15b83b64b6735519d12d72789601d kept-0.9.0-history
5402179b4c629368ec897d92e1dc736e5770446e kept-0.9.0-history
0d212a57ccfc1319e6aa9b888c1079c1318e57d3 kept-0.9.0-history
ff5cee9aec2485ad90adc2361a9f68c8da1e4d8e kept-0.9.0-history
7e4e2718aaca6f6d0ba7a11673d5bce9ccbd6038 kept-0.9.0-history
d24090e2f806977de288a876a054847272eacc9e kept-0.9.0-history
c9783d507656df4ae8f5607f13ecb72cabc99d1f kept-0.9.0-history
8d1207f1aea5872912a42ff32821b12d226dd8d4 kept-0.9.0-history
fa4edad8e6446f6c5f31f5c00dc18eddd37d9e7c kept-0.9.0-history
ec833f53404fb5b0d28a265e328a4f9d675d41d0 kept-0.9.0-history
3273401e789b4657f2cc76cab1cfcc22cf4b848c kept-0.9.0-history
9101c38f10edb59c97a43204833df4f88ff1332f kept-0.9.0-history
d2ef5227362e7c6f3a88e756aa0db07f03f4052d kept-0.9.0-history
4f5a5c6dfaaa39b4350b882b9e85f885b7e0052d kept-0.9.0-history
84db88edad19e6f1cd3b8e468986fe088a23b3f1 kept-0.9.0-history
be77a4c1006f227ead22f5d10946ec30003413a5 kept-0.9.0-history
0b557e06108f10f95a0fbc28c3c9a3d3756e9bcf kept-0.9.0-history
16f869090779c2cf32b0e9249a0d8ee023596323 kept-0.9.0-history
a51beb137fe357bd724a40a4fb5077601fed89fa kept-0.8.1-history
adf45136d4da95e3a474ea0c05a910733f6773a7 kept-0.7.0-history
46a21859b5424dc1a64057a5a0f898287f091d41 kept-0.7.0-history
010029c6743e3b7f7c44fcc1f62964cefe82e008 kept-0.7.0-history
ca60cb37fec3e147bb7b9e938e7cd850080f55d1 kept-0.7.0-history
74ba015bb61d9c7677671b1229f83d58548e18a4 kept-0.7.0-history
d2ff2e9e103dc9280985824093ea5e4b5cac55cb kept-0.7.0-history
56690083252859934f9551824e9a59e667e7c021 kept-0.7.0-history
f74800ade65df97e82defeb5e1aa98826a34bdfb kept-0.7.0-history
438599e34b36e56245522e59a86d2315d2c5882b kept-0.7.0-history
f79560410be779ecb5f26d983f9c6c8bf1340ce5 kept-0.7.0-history
5198e51227e13d9ac262ff33eb014c1742118c8a kept-0.7.0-history
86e34df3840a3c38fca7b785f3e09e07a0daffc5 kept-0.7.0-history
c2b97b7c1e614ff931d421a99b7b81df5c86dbb0 kept-0.7.0-history
2ab5fb741cfd7e7ed75117d43e0309b34aadd8e6 kept-0.7.0-history
972b8226dccbbbaa99284fdf211e4c4f926f2ed0 kept-0.7.0-history
fe166e1accacdd3909a291a66f4df8cda0918168 kept-0.7.0-history
70a03e185df517bda610c3b0a6291d08015121b8 kept-0.7.0-history
0361d03f7128178f6766011fe850eb2505c35938 kept-0.7.0-history
29c5cdfc7deb0f99727714f8a79f6e2b5f73aabd kept-0.7.0-history
ea8dbd0178e93a2d2d1658ea6a60e13a33b8f6bd kept-0.7.0-history
7febf09a428938d954fd01b1cb79b6f2b64ae52b kept-0.7.0-history
a6bd940a6569cc60fe1b303e781f2acfea751b43 kept-0.7.0-history
2efaa07c0565ba7d6efd2339dd9a90e4548aefcb kept-0.7.0-history
a5b0fd73bbecce94e1a86aedd8b9513dfef79511 kept-0.7.0-history
8719d3bae3250d86b8857f6477156caa7694f1a5 kept-0.7.0-history
8715153f73902f10b100981c119566676a8e8932 kept-0.7.0-history
28c39ac24146e1ac9359480da9ddfb8c70bf267b kept-0.7.0-history
a1b9c24ac59ca3d777952622ce3ddeb02bc7876d kept-0.7.0-history
1c223de0ef57c0088a55356d0052e1a56ac1cafc kept-0.7.0-history
fa442d8a12f83fca7a27db65f9b541b9f9613306 kept-0.7.0-history
fdcd0449bfa685f5af1dd0f43f1d7a7144c4cb2d kept-0.7.0-history
232b383c3b1fc51fe417af9ba8740fcdf607b868 kept-0.7.0-history
17af5999c06fe49a1508e68adb50b9be102a4dc0 kept-0.7.0-history
7eeacd61aa4adfb2f0217d5b3db3c9fb0b30ddbc kept-0.7.0-history
97118a586b6388e7ac62f087523fbd0e130e3bf4 kept-0.7.0-history
22d5d865193d1ba58ae1c9448512ed8099479cce kept-0.7.0-history
d998f0eb88e4cc85cd0e4e0f6d33255a13669cb2 kept-0.7.0-history
da9dc352f89b4adefc6c7c0fa1215cba4f4f9975 kept-0.7.0-history
05c4611f8e8ba070e998e748ae6a263cefa21535 kept-0.7.0-history
5ddbbc48c936ccb549b1d431f11884ba7a9af9f7 kept-0.7.0-history
a461b6a96a4f66cf3ede57ef096ae5e98557cf98 kept-0.7.0-history
e4ec2a2ba716b6ce1ccaa92be6270dfd6ddce273 kept-0.7.0-history
300c47fce4d44f09893d2122c8c20c1912fc95e0 kept-0.7.0-history
1386b7a4ce52d0c09d8d41fd715ec83947be5393 kept-0.7.0-history
9d3a4697f5a3befa4416e6a002a51ee9ec005783 kept-0.9.0-history
0f0de2816fe245fe0d708316819b2d10cbf91a1f kept-0.7.0-history
fec9740c12777a999786b45030c1d80cf61efd52 kept-0.9.0-history
b36115475e0583e2ae1b2f4ff35530ff2e95a8f6 kept-0.9.0-history
1c16d7f3b3b6241324412b8fba416bfe44512947 kept-0.8.1-history
c0805d72afde53cb71c69a6ea60481d48f1fa0d8 kept-0.8.1-history
f8f7ef9e0d2b0b0099bd5bff0184b04631b6e231 kept-0.8.1-history
44f8208f4a504ae347c4a30c5c8496b7ce16eb42 kept-0.8.1-history
64271373b3c522336c56893b883ffde3d5b84fe1 kept-0.8.1-history
bd39a24343c6cb6f3827aef9573f04199c7914d9 kept-0.8.1-history
2ef09eb4e3bcc30d2fb25569a05da4d264e7fb38 kept-0.8.1-history
d08f35bd51eba4d89f128ee2d871500a9ca9d87d kept-0.8.1-history
82767fa11f1c5364559ede1efa8417363c70686f kept-0.8.1-history
080a39c9ed597451e3dfc91718032d6beb581945 kept-0.8.1-history
8dc4da5c5800327a11bda5622654686fa9c66603 kept-0.8.1-history
1bc480d545035300d4153a0d85436e395477a229 kept-0.8.1-history
924ab5399d1fd9dca8f7f6519ffa1c197fa29e47 kept-0.8.1-history
dcd7f87f95c3bf54de5f14b26b026e8fb991b504 kept-0.8.1-history
3d956a81d01d884b4fd31e43c1df470334c63067 kept-0.8.1-history
d0c57cd2359bfe909b2ecd0720c36aa61c1e37e1 kept-0.8.1-history
eaf454e89f2f6a2a282353eb5d0e711d17453480 kept-0.8.1-history
c5873c08a0d45eb053c27eb10ca7da0a038a96c0 kept-0.8.1-history
596dc7a7f173a3959be70e3620688bfa30a9a2fa kept-0.8.1-history
142312395283218d1dad4f975bc57b70cbbcc367 kept-0.8.1-history
76ea0b803609533c2eade0cae87e9f558353a7d5 kept-0.8.1-history
872f3da98cc1b24d14c1ac69824bf6d40780fb85 kept-0.8.1-history
7d03e688fc5fcfdf50ddf780fee7c35c65917227 kept-0.8.1-history
21aa419449253bfca9a0b9c3b05e59e330a3a5e1 kept-0.8.1-history
f8113fefbf359ba98899d22ce78e4c8e8137cd2c kept-0.8.1-history
816bd143d19e8642cd37411d45b41d3937f97d6e kept-0.8.1-history
8b7bde10b97096587c1f81199098f0fe415896ef kept-0.8.1-history
81838b8dfbafc83b87f05eb8994b4a4bc21796a4 kept-0.8.1-history
fba947b2b6f61d780fa78de2ebd04dd5df3f59dd kept-0.8.1-history
7ed5b473b3127e39814e803a5406b68a593b9c31 kept-0.8.1-history
e7145e471b2afb121b769628b63cd37060f82292 kept-0.8.1-history
81de038091c9a5fa4c42d4f61e667098b815714d kept-0.8.1-history
3a50dd442e2a13c7c4bfdc131e0b318176dd5842 kept-0.8.1-history
3663a8388aef6b35ebcd434ee443c163327ac437 kept-0.8.1-history
db853ef8e8317f3cbbb247266509855f8b971da2 kept-0.8.1-history
47e3f705da60d91d575bf597748f48d6b67d4ab1 kept-0.8.1-history
e3c28277941963fda4482bb713baead5b5035685 kept-0.8.1-history
d42750aa09231a4b3597712899a0ab76da92c693 kept-0.8.1-history
bf481c73767c4496266772277d25e230518198f8 kept-0.9.0-history
b1c21f77622680cd23ac59c215b63117f89c350c kept-0.8.1-history
361851d84d3dbb2c2cd31388f220672332353168 kept-0.8.1-history
feb35863465ef43a040a180a8efe3a4f34d9fc2b kept-0.9.0-history
b9ec7e24edf0144ebed8fe6b7ac8a645e1ee4ee5 kept-0.9.0-history
684d8daf920620d1d3276329d8c1bb04dcf68203 kept-0.9.0-history
9c727f4f0cd1c189d414e9a2740a5d3ab25511fd kept-0.9.0-history
6d6ed65ba6a40aeea33ac3c7fa6d63d961db22f7 kept-0.9.0-history
93f90852b431e21f89dd8961f37eeb7eb5383be9 kept-0.9.0-history
d44c2a5659b529026e3acfb1ae99712698890b61 kept-0.9.0-history
6c632d00c300aab5b217340d6a237de5db6b1472 kept-0.9.0-history
4cb668eae15354c294457214b4a03d70ab4c8b1b kept-0.9.0-history
f68e000a173fbbdc20d438e775074655750d5062 kept-0.9.0-history
ea432e9c3324d4c7539c1b91126f57ae43cb0807 kept-0.8.1-history
43a6ddac69361e82808ca9992d3dd2cfec88baa9 kept-0.9.0-history
2bae63ddf7fd3d389b11a8c60c8213bb82f0556f kept-0.9.0-history
0be82c1e4726217739adfc0118a555f68413ffd7 kept-0.9.0-history
3864e67caf03dd9d23d9acb45832fb2d7ff06d3e kept-0.9.0-history
c40cb171908511ac0f2668fe861f32b21adbf711 kept-0.8.1-history
ecb135ecfb9685a87a10323702e82fce83858ed7 kept-0.8.1-history
01dffed6b8acc620cc2a0550cccf3ba7254f36f1 kept-0.8.1-history
54735af4a7aebdaea6edf72f1b2b5b48e18772f4 kept-0.9.0-history
a58bbaa060958689f9a0eccab10f381c2ffe2869 kept-0.9.0-history
a4d4983d0589275b95c9fed11eb5ab26c87b8e08 kept-0.9.0-history
d49f72941b26f12321158bddff2d30c5dffc6563 kept-0.9.0-history
64a5656261aa4ae1a2374b01bca73a740a1b91fe kept-0.9.0-history
dff7fe118ec0a526ad0b7876b682ac16ec98bcf8 kept-0.9.0-history
51e01b11688c2d4ed9b37e1beba45c6d180986fa kept-0.9.0-history
ea0d4eb29691998b702bd2f72a2f785fa3e02688 kept-0.9.0-history
7bedb996506a0231023dfcb8217dded808e033c7 kept-0.9.0-history
0082a7cef3f5de146ae3a1fe8af9d4755ccf2e0b kept-0.9.0-history
a012509c58f36c989e154ca96a99605d7a02c976 kept-0.9.0-history
b50add9e175e41aa74128e20cd80ef4d9651df47 kept-0.9.0-history
16ba2bd12792ef43f0e0fdc244832bc63f3c3579 kept-0.9.0-history
c11bd778ebdebe3e38264ed3cd982bab7a144b20 kept-0.9.0-history
ac6b4a2d9097927ece7c29cfcbf7fb37f9dafa3e kept-0.9.0-history
d7a88631e82e7a1bffab40deb7f3e196440bf9e3 kept-0.9.0-history
978feed230a5cc36fb616f81abf8cf05a433cd33 kept-0.9.0-history
a3293a492ace8287f1182b92fa88d94e1959c88f kept-0.9.0-history
8f290846443e574bd0aeda99eb130bde0964411c kept-0.9.0-history
e328f3f0a45da4d06459d54e0ee956ccade3b5b7 kept-0.9.0-history
79d387422090e1ec3c786b147872347d2ec2301c kept-0.9.0-history
aa8e737e614ad461557f834e95ac2cbef1348cb9 kept-0.9.0-history
61768b561e5112f6d5607c7a197ecdb25810e9bd kept-0.9.0-history
f1fc3b6402c789a1ceb571b76541101514d8ce7b kept-0.9.0-history
442504cf32b6373c2d64c99decf3cce646b18aaa kept-0.9.0-history
0467776c721eaddf3af481fd54024367ca4e629c kept-0.9.0-history
c114b9cf811cca31b1ff70ead42c76a9f7d5eb43 kept-0.9.0-history
a3eecceb98e7d1eb862d0c25676122b8666eb8fd kept-0.9.0-history
17edda33a29ec14d7f750bf2d24986993cc4ba60 kept-0.9.0-history
418ca1a3cdf0242eb63e3a0191001308e514cc38 kept-0.9.0-history
a91909a3769ed733ef0410f4561a3e646275b40e kept-0.9.0-history
8e127fdfdc4bea38c665fbb99cd0ec7e9ded2417 kept-0.9.0-history
a31b3fc8a4b4718d36007516020df0f98c6dfc04 kept-0.9.0-history
329f7720834483ebe519f6485c7c7335b405723e kept-0.9.0-history
6fe9f4d56bf4c7b7b78c7434c4140805756a81f2 kept-0.9.0-history
ee817f00a86a6ede9237c32d507a3ea98f39e5b0 kept-0.9.0-history
62909f7fc35d68bcadd511f41f3f6850f448d9de kept-0.9.0-history
7deba23ae3735e2b8ddaf6116c682a55153fcdd6 kept-0.9.0-history
a7d51b382a4ef8854f55612adc75f3aa56ae29bf kept-0.9.0-history
c3df72ca705bf992285d3a3eca93e5301e762774 kept-0.9.0-history
a354498df9bcd2aaf0da3259da4dd32c2a44b445 kept-0.9.0-history
c5a5a0c66dc792995d25d1773bb57b686d010ee7 kept-0.9.0-history
32f1888d5a6f50159c425d2123f4ee2cbc753434 kept-0.9.0-history
353a43032ab45c20c3f45f1e7cc6aaaa838f89a8 kept-0.9.0-history
88eef84a4edc9ab180d3e47c4c6862940d83a008 kept-0.9.0-history
8dfff218cfd4366683eca941e7043e941f6d5e7d kept-0.9.0-history
6c1c9c8f39fa70e2028409cfee00692d762a4868 kept-0.9.0-history
192c2f888db1a1a993f68c4febf71882898b1b25 kept-0.9.0-history
9a47a647c21d5287c9fa9d570beba21f23f970a5 kept-0.9.0-history
e9d93cd6a895aaf5ea6b05da569331280b507511 kept-0.9.0-history
b7c6c67f34df7b8ab0f07835a3f0fc60ef255d69 kept-0.9.0-history
61347486927656ed667978280cce9f452f326ee3 kept-0.9.0-history
a266c2b042936c62dfbc515ac42dd5bc4998b95f kept-0.9.0-history
babd3d5653402da7e2a5864f764917e534e900a7 ci
f37baae033f56684a54aa965d8f56d1e50ee1c93 options
a6da9009fca3ac9932bc9f5b9c1f5d6bb3acd86d counters
c684828ac0b94e8981f853a46e4865dac05d8d7e docs
fde7bbd1f1cc806d21d366045c20ac03c1f559c0 tests
baeb796e37cbbffed7182e7c62432e308ce7318f code-buffer
e1bc7cdd94310a9ea4400826e05f64198d7b6c03 tso-syscalls
8199e3a92d615137185dff3ee3f5b9649a168681 block-lookups
d53a18f60a7605fc7c74d8726cce07ab1b406b71 avx-hide
67d825cab7fc9c6f876f5357e464efa67f9331aa return-lookup
04d877b3cb0bccfee907ef7f5b0b08451f9f0621 guest-address-literal
de4aaae328cf9d22bb368b59513b671d8d28cf47 exit-fpcr
bc1e40722a1d72100cc2321218524438d608a40d branch-fold
4cc4e3aff2354a73245413ad97ddd69f8f68d90a return-site-suspend
f7c1c60b9367825e4c8b2ba822997c75cdbbfae4 abi-flags
c5e6c7e3aa8e6633f61a6d48cee5ac5ae19bbce8 lookup-cache-unmark
fe7a6fe48a814fc77441bc1142505c60eae91e0c exit-doorbell
3b180d45af2e7ca491f20a562ca267247ae124aa inline-calls
86bc2ce2b147c10271e11db43012961b3e059f4e memcpy-tail
3e6603966f87276f8fe1887f5a665f5f0f8ea724 bittest-fold
b6854fd18612df092821684e1428cf24a63c3839 copy-prop
30967f440597d07d44b6ac68196cbf5d226aa901 inline-ret-elide
18a4eb34c4972391e0d8779f4c0ea9c72221e514 tight-cas
e160350178c8a3cd07555ffc12455715983440c9 disk-cache-memory
74ccf639f5e01e748fd5dc07694ae0b02cbf4772 engine-pins
bfe4e203ea51f55e28ac3f80f2f6a2140ced1209 inline-calls
868dca9e5f13e6e9a82b697d53917bb0e53e5cdf indirect-call-cache
713562f1b3c43decc7f7631dab86a6adc6f56384 suspend-no-poll
5bed8c67560e87a01c7a6898a8536aca8eb07216 apple-apflg
c324f3629001dc1f94a40ab5d30de8fc729984b9 block-map
ab0006536d56dec5b8b2ed31d78d2c831004af8a inline-calls
233783134025c45b15c29f90ff03c761877b682d cfg-fold
613a1c43badb9688eb3152240cd8bb8e4f58b564 back-edge-resume
1fb42aa978fdde4ab675adc5b8dc0debdea297c8 slot-and-scalars
34358984dc2eb5b668466ad5ad6c0836f917aae2 native-leaves
003eebd746a31788ea0c213629c1dc97c6215fed tests
31fbc31971f4e264bd25fa51bcb44be70b3d1fb5 cfg-fold
9c8c41a7164e394edba68cf7f06f80c7698288c1 kept-blocks
d0a033d2652545e1500fa4465722db891512446a split-atomic
c64065a7cb67359d18bc862da40fd86c24ebd7e8 return-targets
f99acfb72f1efacaab03f6073bca6aaa151b7e24 l1-2way-stability
f8d5210deb0cd487593609296c4ffbff5e57183b clock-cuts-clones-selects
```

```series-rules
.depot/* ci
.github/* ci
tests/gw2/* tests
FEXCore/unittests/APITests/TestContext.h tests
FEXCore/unittests/APITests/HostCode.h tests
FEXCore/unittests/APITests/APFLG.cpp apple-apflg
FEXCore/unittests/APITests/NativeLeaf.cpp native-leaves
Source/Windows/ARM64EC/NativeLeaves.* native-leaves
docs/gw2/* docs
AGENTS.md docs
CLAUDE.md docs
FEXCore/Source/Interface/Core/DiskCache.h engine-pins
unittests/InstructionCountCI/* engine-pins
FEXCore/Source/Interface/Config/Config.json.in options
FEXCore/Source/Interface/Context/Context.h options
```

```series-order
mode greedy
ci
options
counters
docs
tests
code-buffer
tso-syscalls
block-lookups
avx-hide
return-lookup
guest-address-literal
exit-fpcr
branch-fold
return-site-suspend
abi-flags
lookup-cache-unmark
exit-doorbell
inline-calls
memcpy-tail
bittest-fold
copy-prop
inline-ret-elide
indirect-call-cache
suspend-no-poll
apple-apflg
tight-cas
disk-cache-memory
cfg-fold
back-edge-resume
block-map
slot-and-scalars
native-leaves
kept-blocks
split-atomic
return-targets
l1-2way-stability
clock-cuts-clones-selects
hot-cold-slab
engine-pins
```

```series-skip
kept-0.7.0-history
kept-0.8.1-history
kept-0.9.0-history
```

```series-titles
ci CI: The GW2 workflow builds Mach9's four FEX files and gates them against the engine's
options Options: Every FEX_* switch of mine, declared in Config.json.in and Context.h
counters FEX's counters: A stats slot for every thread, and four new counts
docs Docs: AGENTS.md, SERIES.md and the ADRs
tests Tests: The programs and the cases under tests/gw2
code-buffer Code buffer: The first code buffer can start at 128 MB, behind a switch
tso-syscalls TSO: A thread stays on hardware TSO across guest system calls, behind a switch
block-lookups Block lookups: The dispatcher looks in L1 first and a block entry stores no header, both on by default
avx-hide AVX: A rule can hide it from the game with FEX_HOSTFEATURES=disableavx
return-lookup Returns: A predicted return falls through to its ret, and the L1 lookup moves after the unit, behind a switch
guest-address-literal Guest addresses: An address above 4 GB is one ldr of a literal after the unit's code, behind a switch
exit-fpcr Exits: An exit into native code skips its FPCR read while AFP is off, behind a switch
branch-fold Branches: A compare with zero folds into its jz or jnz past the guest-opcode marker, behind a switch
return-site-suspend Suspend: The block a call returns to doesn't poll the suspend doorbell, behind a switch
abi-flags Flags: Arithmetic flags are dead across a call and a return in the main executable, behind a switch
lookup-cache-unmark Lookup cache: A thread's lookup cache leaves the emulated overcommit before it frees its range, behind a switch
exit-doorbell Exits: An exit into native code reads the suspend doorbell from the frame, behind a switch
inline-calls Calls: Hot direct calls compile into their caller's unit, behind a switch
memcpy-tail MemCpy: A non-overlapping rep movsb finishes without a byte loop, behind a switch
bittest-fold Branches: Single-bit tests and CF branches fold into tbz and tbnz, behind a switch
copy-prop Copy propagation: Intra-block register copies and one-source shufps broadcasts fold, behind a switch
inline-ret-elide Calls: Single-site safe inlined leaves elide the return check, behind a switch
indirect-call-cache Indirect calls: An indirect call or memory jump arms once into a guarded direct branch, behind a switch
suspend-no-poll Suspend: A thread suspends without a poll at every block entry, behind a switch
apple-apflg Flags: Apple hardware PF/AF in NZCV and two reclaimed ARM64EC GPRs, behind a switch
tight-cas Tight CAS: Tight LSE lowering for memory CMPXCHG and XADD
disk-cache-memory Disk cache: A disk hit's copy in memory starts at the blob's header
cfg-fold Indirect calls: A call through the CFG dispatch slot goes straight to rax, behind a switch
back-edge-resume Suspend: A back-edge that polls keeps what its resume needs
block-map Diagnostics: An offline map says which guest code a host address held, behind a switch
slot-and-scalars JIT: Skip the CFG slot's reload and the scalar inserts that change nothing, behind two switches
native-leaves JIT: Run my own bodies of 21 short engine functions, behind a switch
kept-blocks Kept blocks: Never map a unit again that depends on more than its code
split-atomic Split atomics: Find the running block before an emulated write
return-targets Returns: Go on right after the call when the block was dropped
l1-2way-stability LookupCache: 2-way L1 cache, zero-address rejection, and post-v0.9.2 stability fixes
clock-cuts-clones-selects JIT: The CPU index on macOS, shorter code, copied leaves and float selects, behind four switches
hot-cold-slab JIT: A unit's blocks apart from its stubs and literals, and its tail outside of the code buffer, behind a switch
engine-pins Engine pins: Keep the Mach9 v0.9.2 listings and my probes at my disk cache version
```

## Rules

- A commit needs no line in `series-topics` when the rules place every path it changes. That
  covers the commit that adds this file, and later commits that only touch CI, tests or docs.
- Any other commit gets its line in the next pull request after its merge, when its id exists.
  `.github/gw2/series.py` checks that in lint, and the build refuses a commit without a topic.
- The series branch is rebuilt under a new date, never rewritten.
- `gw2-on-mac` is never rewritten.
