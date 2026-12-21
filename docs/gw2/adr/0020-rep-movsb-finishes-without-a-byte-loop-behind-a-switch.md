# A non-overlapping `rep movsb` finishes without a byte loop, behind a switch

Decided 2026-12-04. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

GW2's `memcpy` takes MSVC's `rep movsb` stub (`0x1418eb290` in `Gw2-64.exe`, nine instructions:
`push rdi; push rsi; mov rdi, rcx; mov rsi, rdx; mov rcx, r8; rep movsb; pop rsi; pop rdi; ret`),
because FEX's CPUID advertises ERMS. In #175's busy Lion's Arch sample, FEX's inline `MemCpy`
holds 1.0% of the game thread (1,124 samples), and 232 of those samples sit on the byte-by-byte
tail loop (`ldrb; strb; sub; cbnz`) that copies the 1 to 31 bytes left after the 32-byte `ldp`/`stp`
loop.

After FEX's overlap check (`|dst - src| >= 32`) and its 64-byte and 32-byte loops, `TMP1` holds
1 to 31 remaining bytes and the remaining source and destination ranges are disjoint. With
`FEX_MEMCPYTAIL=1`, non-atomic `rep movsb` (`Size == 1`) finishes that tail with a five-step
16/8/4/2/1 `tbz` ladder in place of falling through to the byte loop, in both directions:

- Forward: `tbz` on bits 4, 3, 2, 1 and 0 of `TMP1`, using post-indexed `ldr`/`str` (`Q`, `X`, `W`,
  `ldrh`/`strh`, `ldrb`/`strb`) with `+16`, `+8`, `+4`, `+2` and `+1`, then `b` to `DoneInternal`.
- Backward: `add TMP2, TMP2, #32` and `add TMP3, TMP3, #32` (moving both pointers from `cur - 31`
  to `cur + 1`, one byte past the highest remaining byte), then the same `tbz` ladder using
  pre-indexed loads and stores with `-16`, `-8`, `-4`, `-2` and `-1`, then `b` to `DoneInternal`.

Copies with `|dst - src| < 32` still branch to the byte-by-byte loop (`AgainInternal`), so
overlapping `rep movsb` keeps exact x86 byte-smearing semantics in both directions. Measured on my
M5 Max before wiring the switch, this ladder runs 3.7x to 6.15x faster than the byte loop on tails.

Across the 3,109 hot units of #175's busy span, `0x1418eb290` is the only unit that compiles a
`rep movsb`. Off, its body in `CodeSizeValidation` is 89 host instructions (108 in the full unit
with entry and return). On, its body is 121 host instructions (140 in the full unit, +16 per
direction), and neither non-overlapping path reaches `ldrb; strb; sub; cbnz`.

## Consequences

- Off, `MemoryOps.cpp` emits the exact same instructions as before, and every existing
  `InstructionCountCI` listing keeps its code.
- Only `Size == 1` (`rep movsb`) and non-atomic copies (`!IsAtomic`) take the ladder. Software-TSO
  copies and `rep movsw`, `rep movsd`, `rep movsq` and `rep stos` are unchanged.
- Every byte in the remaining tail is read once and written once inside `[src, src + len)` and
  `[dst, dst + len)`. The ladder writes no flags, so NZCV stays intact across `rep movsb`.
- `AgainInternal` stays in the unit as the `|dst - src| < 32` overlap fallback. Removing it would
  break x86 byte-smearing copies such as `dst = src + 1` or `dst = src - 1`.
- The option affects code generation, so the disk cache keeps blocks of each value apart, and
  `FormatVersion` goes from 66 to 67 in the branch's last commit.
- No `CPUState` field moves, so `GW2Contract.h` stays as it is.
- Tests:
  - `unittests/ASM/Primary/Primary_A4_REP_Tail.asm` tests forward and backward `rep movsb` across
    every delta from `-64` to `+64` and every count from `0` to `130` (33,798 cases) against a
    byte-by-byte reference loop, checking guard bytes and final `rdi`, `rsi` and `rcx`. The core
    job runs all assembly tests with `FEX_MEMCPYTAIL=1` in `asm-cuts` and `asm-inline`.
  - `tests/gw2/memcpytail.c` runs the same matrix plus all 16x16 alignments on disjoint copies,
    arithmetic flag and `DF` preservation, MSVC's `0x1418eb290` stub shape, `rep movsw/d/q` and
    `rep stosb` (88,423 cases) under Wine on macOS, off, on and in the rerun sets.
  - `unittests/InstructionCountCI/FEXOpt/MemCpyTail.json` and `MemCpyTail_Off.json` pin the
    arm64 disassembly of `cld; rep movsb`, `std; rep movsb` and `0x1418eb290` on and unset.
- Dev builds turn it on for `Gw2-64.exe` once the app has its row (`dev-switches.conf`).

## Alternatives I rejected

- **Hiding ERMS from CPUID.** We skipped this experiment after measuring the 16/8/4/2/1 ladder on
  my M5 Max at 3.7x to 6.15x faster than the byte loop.
- **Overlapping 16-byte tail moves.** An overlapping 16-byte load/store only helps when the count is
  at least 16, still needs another path for 1 to 15 bytes, and reads and writes tail bytes twice.
  The 16/8/4/2/1 `tbz` ladder covers every count from 1 to 31 in one pass with no redundant memory
  accesses.
- **Extending the ladder to `rep movsw`, `rep movsd` and `rep movsq`.** GW2's hot `memcpy` stub
  uses `rep movsb`, and the wider forms already copy 2, 4 or 8 bytes per iteration (at most 15, 7
  or 3 iterations). Adding ladders for them would grow code size without a measured hot site.

## Evidence

- jdrly/gw2-on-mac #393.
- Local M5 Max measurements of the 16/8/4/2/1 `tbz` ladder (3.7x to 6.15x faster than the byte
  loop) and the local prototype on `work/fex-turbo` (`9658db51c`).
- `CodeSizeValidation` on `unittests/InstructionCountCI/FEXOpt/MemCpyTail.json` and
  `MemCpyTail_Off.json`, and on the 3,109 hot units of `rips-real.txt`.
