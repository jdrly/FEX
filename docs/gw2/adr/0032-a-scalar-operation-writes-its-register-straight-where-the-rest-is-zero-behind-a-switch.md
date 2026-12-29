# A scalar operation writes its register straight where the rest is zero, behind a switch

Decided 2026-12-29. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

An SSE scalar operation such as `addss` keeps the bits of its destination above the element. The ARM one
zeroes them. Without FEAT_AFP, FEX computes into a temporary and inserts the element into the destination,
which adds the insert's two cycles to every step of a chain. After `movss xmm, [mem]`, `movd` or `xorps`
those bits are zero already, and the insert changes nothing.

With `FEX_SCALARUPPER=1`, `ScalarUpperPass.cpp` runs after the other passes and before register allocation:

- It follows the 16 xmm registers through the unit and keeps, for each, whether bits 32 to 127 or bits 64
  to 127 are known to be zero. A block starts with what all its predecessors agree on.
- **Nothing is known at an entry point,** and the instruction after a call is one, so no calling convention
  is assumed. Nothing is known after a thunk either, which can hand back other registers.
- An operation on a 32-bit element needs bits 32 to 127 to be zero, one on a 64-bit element bits 64 to 127.
  Then `ZeroUpperBits` is set, and the JIT writes the ARM instruction's result straight to the destination.
  Every bit of the register is what it was with the insert, so nothing that reads it, a fault handler
  included, can tell.
- `cmpss` and `cmpsd` do so for equal, less and less-or-equal only. The others take several instructions
  and insert their result themselves. FMA keeps its insert.
- On a host with FEAT_AFP the pass doesn't run, as the ARM instruction keeps the bits there.

## Alternatives I rejected

- **Keeping what is known of xmm6 to xmm15 across a call,** as the Windows x64 ABI has it. It removes some
  more inserts, but the return site is an entry point that other code can reach too, and a callee that breaks
  the ABI would give wrong numbers without a crash.
- **Leaving out the insert where nothing reads the bits.** Within a unit that is hard to prove, as they are
  the guest's at every exit and fault. Taking them as dead at a call is wrong: a function can return a whole
  vector in `xmm0`.
- **FEAT_AFP's `FPCR.NEP`.** Every exit to native code would have to change FPCR twice.

## Consequences

- Off, the pass isn't created and the code is the one before this change.
- In a synthetic program on my M5 Max, a prototype took a chain of multiplies from 5 cycles a step to 3. I haven't
  measured a game, or what the pass adds to a compile. Code without scalar operations costs it one look at
  each instruction.
- Tests: `unittests/ASM/FEX_bugs/ScalarUpper.asm`, whose expected values come from an x86 CPU, and
  `unittests/InstructionCountCI/FEXOpt/ScalarUpper.json` with `ScalarUpper_Off.json`. The `asm-cuts` and
  `asm-inline` passes run FEX's assembly suite with the switch on.
