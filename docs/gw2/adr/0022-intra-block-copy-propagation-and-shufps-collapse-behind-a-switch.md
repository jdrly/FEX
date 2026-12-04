# Intra-block copy propagation and one-source shufps collapse, behind a switch

Decided 2026-12-04. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

`Core.cpp` flushes the register cache before every guest instruction, so register-to-register copies
always materialize as `LoadRegister` and `StoreRegister` pairs in the IR. In Guild Wars 2's hot
frustum-culling loop (`0x14017ee70`, 0.44% of the busy game thread), `movaps xmm1, xmm0; shufps
xmm1, xmm0, 0x00` lowers to `mov` + `dup` + `dup` + `zip1` because `shufps` sees two distinct
register operands even though `xmm1` holds a fresh copy of `xmm0`. Dead GPR and FPR copy stores
before a later overwrite stay in the IR for the same reason.

With `FEX_COPYPROP=1`, `DeadFlagCalculationEliminination` runs a local `PropagateCopies` pass over
each basic block after dead-flag elimination and before register allocation:

1. **Guest register identity.** `LoadRegister` identifies its guest register via
   `IROp_LoadRegister::Class` and `Reg` (never `Node->Reg`, which is unpopulated before register
   allocation). `StoreRegister` carries its fixed destination `PhysicalRegister` in `Node->Reg`,
   populated at IR emission time (`OpcodeDispatcher.h`, matching
   `RegisterAllocationPass::DecodeSRAReg`).
2. **Fault and side-effect barriers.** Every `IR::HasSideEffects` op outside the pure non-faulting
   register, flag, and marker ops, plus the non-`HasSideEffects` guest-memory loads and host-syscall
   op (`OP_VBROADCASTFROMMEM`, `OP_LOADMEMX87SVEOPTPREDICATE`, `OP_PROCESSORID`), acts as a full
   barrier. It clears all active copies and advances the block's epoch so neither dead-store
   removal, copy propagation, nor `VZip` collapse crosses a faulting or state-observing instruction.
   A fault or signal handler always sees the architectural register state, and any mutation it
   writes to the context is read after resumption.
3. **Epochs and partial-width writes.** Per-register epochs prevent a `StoreRegister` whose
   `LoadRegister` source was overwritten before the store (such as `xchg`) from recording a stale
   alias, and ensure `VZip` collapse only merges loads from the same register epoch. Propagation
   and dead-store removal require exact class and `OpSize` matches. Dead-store removal skips
   overwrites produced by partial-width or scalar-insert ops (`Bfi`, `Bfxil`, `VInsElement`,
   `VInsGPR`, `VF*ScalarInsert`), and load rewrites whose copy store survived are reverted at the
   end of the block so two-address ops such as `mulss` after `movaps` do not emit duplicate moves.
4. **One-source `shufps` collapse.** `VZip(i128, i64, VDupElement(i128, i32, S0, idx),
   VDupElement(i128, i32, S1, idx))` collapses to a single `VDupElement` when `S0` and `S1` are the
   same SSA node or same-register, same-size, same-epoch `LoadRegister`s.

On the 3,109 units of #175's busy span compiled with the hot-code study's harness and the dev
switches (`FEX_RETURNLOOKUPOUTOFLINE=1`, `FEX_ENTRYHEADERLOOKUP=1`, `FEX_GUESTADDRESSLITERALS=1`,
`FEX_FOLDBRANCHPASTMARKERS=1`, `FEX_ABIFLAGS=both`):

| | Off | On |
|---|---|---|
| Total host instructions (3,109 units) | 896,728 | 893,300 (-3,428) |
| `0x14017ee70` host instructions | 328 | 264 (-64) |
| `IRValidation` errors | 0 | 0 |

228 units shrink (-3,436 instructions) and 4 grow by 2 instructions each (+8). With
`FEX_EXTENDEDDEBUGINFO=1`, the total is identical (893,300, 0 `IRValidation` errors). Unset and `0`
emit the same counts for all 3,109 units.

## Consequences

- Off by default, the pass does not run and code generation is unchanged.
- The option affects code generation, so `DiskCache.h::FormatVersion` goes from 68 to 69 in the
  branch's final commit, along with `BinaryCacheVersion` in every listing under
  `unittests/InstructionCountCI`.
- No `CPUState` field moves, so `GW2Contract.h` stays as it is.
- Tests:
  - `unittests/InstructionCountCI/FEXOpt/CopyProp.json` and `CopyProp_Off.json` and `CopyProp_SVE256.json` lock in the ARM64
    codegen for `shufps` broadcasts (`0x00`/`0x55`/`0xAA`/`0xFF`), GPR copy elimination, faulting
    load barriers, partial-width writes, scalar inserts, and `xchg`.
  - `unittests/ASM/FEX_bugs/CopyProp.asm` runs those cases under `TestHarnessRunner`, and the core
    job's `asm-cuts` and `asm-inline` passes run FEX's assembly suite with `FEX_COPYPROP=1`.
  - `tests/gw2/copyprop.c` runs the SSE broadcast, GPR/FPR copy chain, `xchg`, partial-width, and
    vectored-exception fault-barrier cases under Mach9's engine, off, on, with
    `FEX_EXTENDEDDEBUGINFO=1`, and in the `dev`, `engine-like`, and `inline` sets.

## Alternatives I rejected

- **Propagating across faulting loads while keeping the copy store.** A fault handler can modify
  either the copied or source register before resuming; reading the pre-fault alias after the load
  would ignore that mutation, and keeping the copy store while redirecting reads caused two-address
  scalar-insert ops to emit a duplicate `mov`.
- **Rewriting `OpcodeDispatcher`'s register cache flush.** Keeping the optimization in a local
  pre-RA pass behind `FEX_COPYPROP` isolates it from instruction decoding and guarantees zero change
  when the switch is off.

## Evidence

- jdrly/gw2-on-mac #455.
- Local prototype (`explore/turbo` commit `9658db51c`) measured 1.48x speedup on `0x14017ee70` on my
  M5 Max (73.50 ms to 49.53 ms over 82M iterations).
- Full 7,692-test assembly suite under the vixl simulator with `asm-cuts` switches: identical 24
  failures with `FEX_COPYPROP=0` and `FEX_COPYPROP=1` (0 new failures), plus 3/3 pass on
  `FEX_bugs/CopyProp.asm`.
