# Single-bit tests and CF branches fold into tbz and tbnz, behind a switch

Decided 2026-12-04. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

GW2's compiled arm64 code has thousands of two- and three-instruction single-bit branch sequences
that arm64 encodes in one `tbz` or `tbnz`:

- `and wTmp, wSrc, #(1<<k)` followed by `cbz` or `cbnz` (from 8-bit and 16-bit non-sign-bit `test`
  with a single-bit immediate once `SubNZCV` folds, or `and + cmp + b.eq/b.ne` without
  `FEX_FOLDBRANCHPASTMARKERS`).
- `tst wSrc/xSrc, #(1<<k)` followed by `b.eq` or `b.ne` (from 32-bit and 64-bit `test`, and 8-bit
  and 16-bit sign-bit `test` via `TestZ`, when `AndWithFlags` has no register uses).
- `rmif xSrc, #rot, #nzCv` with an optional `cfinv` followed by `b.lo` or `b.hs` (from constant-bit
  `bt` and `btc` when only `CF` is read).

With `FEX_BITTESTFOLD=1` (`BitTestFold`, default `false` in `Config.json.in`),
`DeadFlagCalculationEliminination` folds all three into `CondJump` with `CondClass::TSTZ` or
`CondClass::TSTNZ` when NZCV is dead on both exits. `BranchOps.cpp` already lowers `TSTZ` and
`TSTNZ` through `tbz_OrRestart` and `tbnz_OrRestart`, which restart compilation with a far branch
when the target exceeds `tbz`'s 32 KB range.

## How it works

- `FoldBranch` scans past `GuestOpcode` and `InvalidateFlags` markers when either
  `FEX_FOLDBRANCHPASTMARKERS` or `FEX_BITTESTFOLD` is set. When only `FEX_BITTESTFOLD` is set,
  `axflag` and plain `SubNZCV` compares with zero stay unfolded unless `SubNZCV`'s source is a
  single-use single-bit `And` of the same width, so `FEX_BITTESTFOLD=1` works on its own without
  pulling in `FEX_FOLDBRANCHPASTMARKERS`.
- `OP_TESTNZ` and `OP_TESTZ` with an inline constant whose width-masked value has exactly one bit
  set fold into `TSTZ` (`EQ`) or `TSTNZ` (`NEQ`). On x86_64, `test rcx, 0x80000000` sign-extends
  its 32-bit immediate to `0xffffffff80000000`, which has 33 bits set and stays unfolded.
- `OP_RMIFNZCV` (with bit 1 of `Mask`, `CF`, set) and an optional `OP_CARRYINVERT` fold into
  `TSTNZ` or `TSTZ` on bit `(Rotate + 1) & 63`, flipping polarity when `CarryInvert` is present.
- `FoldAndBitTest` folds a non-NZCV `CondJump` (`EQ`/`NEQ` against zero) fed by a single-use
  `OP_AND` with a single-bit inline constant mask into `TSTZ`/`TSTNZ` and removes the `OP_AND`.
- Any new `_InlineConstant` for the bit index is emitted after `SetWriteCursorBefore` on the
  `CondJump` so the block exit stays immediately before `EndBlock` and `IRValidation` stays clean.
- When `SF`, `OF`, `CF` or `ZF` is live on either exit, `FlagsOut & FLAG_NZCV` is non-zero and
  `FoldBranch` does not run. When `PF` is live, `StorePF` keeps a use on `AndWithFlags` or `And`,
  so neither is folded away.

## What it does on GW2's code

On the 3,109 units of #175's busy span through the local `CodeSizeValidation` harness with
assertions and `IRValidation` enabled:

| Run | Off | On | Delta |
|---|---|---|---|
| Dev switches + `#408` inlining (`FEX_INLINECALLS=256`, list) | 1,015,586 | 1,013,056 | -2,530 (-0.25%) |
| Dev switches without inlining | 908,145 | 905,877 | -2,268 (-0.25%) |
| Standalone (`FEX_BITTESTFOLD` only) | 1,030,759 | 1,028,600 | -2,159 (-0.21%) |

With inlining on, `tbz`/`tbnz` grows by 2,133 while `tst` drops by 214, `rmif` by 379, `cfinv` by
375 and `and` by 1,540. Zero assertions and zero `IRValidation` errors across all 3,109 units.
Unset and `FEX_BITTESTFOLD=0` match the baseline unit for unit.

## Consequences

- Off by default (`FEX_BITTESTFOLD=0` or unset emits baseline code).
- As with ADR 0015, a fault on the first instruction after a folded branch does not report x86's
  arithmetic flags, because the dead-flag pass does not count loads as flag readers. RIP stays exact.
- The option affects code generation, so `DiskCache::FormatVersion` bumps from 67 to 68 in its own
  final commit.
- No `CPUState` field moves, so `GW2Contract.h` is unchanged.
- Tests:
  - `unittests/InstructionCountCI/FEXOpt/BitTestFold.json` and `BitTestFold_Off.json` cover 8/16/32/64-bit
    `test` (including sign bits and high 8-bit `ah`), `bt`, `btc`, non-power-of-two masks, 64-bit
    sign-extended `0x80000000`, live `SF` and `PF`, and plain `cmp` with zero.
  - `unittests/ASM/FEX_bugs/BitTestFold.asm` exercises all bit positions 0..63 across 8/16/32/64-bit
    `test` and 16/32/64-bit `bt`/`btc`, late register overwrites, live `SF`/`PF`/`OF`/`CF`/`ZF`,
    and negative cases. `BitTestFold_FarBranch.asm` exercises `tbz_OrRestart`/`tbnz_OrRestart` past
    32 KB.
  - `tests/gw2/bittestfold.c` runs the same cases under ARM64EC Wine and faults at the first load of
    both exits, off, on, on with `FEX_EXTENDEDDEBUGINFO=1`, and in the `dev`, `engine-like` and
    `inline` rerun sets.
  - The core job's `asm-cuts` and `asm-inline` passes run FEX's assembly tests with `FEX_BITTESTFOLD=1`.

## Since Mach9 v0.9.0

Mach9 v0.9.0's FEX (`b36115475`) polls the suspend doorbell on a conditional branch back in the code,
and the thread resumes at the `Jcc`, which reads the flags again. So the folds that skip the marker
leave a `Jcc` with a target that is already emitted alone, as in ADR 0015.

## Evidence

- jdrly/gw2-on-mac#454.
- Prototype on `explore/turbo` (`9658db51c`) and the local 3,109-unit harness on `gw2.img`.
