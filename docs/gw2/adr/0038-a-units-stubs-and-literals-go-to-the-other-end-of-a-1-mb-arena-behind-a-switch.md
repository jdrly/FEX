# A unit's stubs and literals go to the other end of a 1 MB arena, behind a switch

Decided 2027-01-02. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

In the code buffer a unit is its header and blocks, then the code behind the blocks, which runs rarely or once: the L1
lookup of a missed return, the thunks that link a call, the x87 operations whose operand isn't exact. Then come the
literals, and last a tail that isn't code: RIP pairs, safe points and x87 maps. The next unit starts after all that. So
the instruction cache and the instruction TLB also hold what the CPU doesn't run.

With `FEX_HOTCOLDSLAB=1` each part has a place of its own (`HotColdSlab.cpp`):

- **The hot code**, which is the header and the blocks, goes up from the start of a 1 MB arena of the code buffer.
- **The cold code**, all that is behind the blocks with the literals, goes down from the end of the same arena.
- **The tail** goes to a second buffer as large as the code buffer, which is never executable. Only the pages in use
  take memory.

## What keeps it right

- **Reach.** A conditional branch, an `ldr` of a literal and an `adr` reach 1 MB, and no two places in an arena are
  farther apart. A unit larger than an arena gets arenas of its own, with its cold code right behind its hot code.
- **The code is emitted once.** The JIT still writes a unit in one piece into its temporary buffer, and notes every
  instruction that refers from one part to the other and every thunk's distance to its call. Once both parts have an
  address, it adds the distance between them to those. An instruction it doesn't know there ends the process.
- **Offsets go on from the hot code to the cold code,** as if the two were in one piece. So the entries of the tail,
  `JITCodeHeader` and `JITCodeTail` are what they were. A fault, a suspend and an unaligned access first turn the host PC
  into such an offset. An unaligned access then patches the code under the lock in the tail.
- **Threads allocate without a lock.** One 64-bit word has what is in use at both ends of an arena, so one exchange takes
  both parts of a unit.
- **A suspend without a poll** (ADR 0025) runs a copy of the code around the PC. It copies only from the part that the PC
  is in.
- **The block map** (ADR 0030) keeps its format. A record is about one piece of code, so such a unit has two.

## Where it does nothing

- With the disk cache and with a code cache (`FEX_ENABLECODECACHINGWIP`), which store a unit in one piece with its tail.
- With `FEX_ENTRYHEADERLOOKUP=0`. My Wine's sampler sets it to read the header that a block entry then stores, and looks
  for the tail behind that (`GW2Contract.h`).

## Alternatives I rejected

- **Two buffers to emit into.** Every label, offset and size check of the JIT would have to know which one it is in.
- **A second index for the cold code.** In an arena the units' cold code is in the reverse order of their hot code, so the
  sorted list of starts that finds a unit by its hot code finds it by its cold code too.
- **Blocks that rarely run in the cold code.** It needs to know which ones those are, from a profile or a guess. The
  arenas are ready for it, and it can be a change of its own.

## Consequences

- Off, the code and where it goes are what they were before this change.
- The issue's numbers (jdrly/gw2-on-mac#745) are a model's. I haven't measured the speed of this code, in a game or
  outside one.
- The rest of an arena stays empty when the next unit doesn't fit in it, so large units with little behind their blocks
  lie less densely than before. Mach9's smoke test makes such units, of 15 to 19 KB on average: 99% of the range they are
  spread over is blocks without the switch, and 96% with it.
- A code buffer takes twice its size of address space.
- FEX's JIT symbols for a profiler and its line table for GDB have the hot code only.
- Tests: `FEXCore/unittests/APITests/HotColdSlab.cpp` fills arenas up to the guard page, has eight threads allocate at
  once, and compares a unit in two parts with the same one in one piece: its references, what every host PC resolves to,
  the window of a suspend and what the guest code leaves. The `asm-cuts` and `asm-inline` passes run FEX's assembly suite
  with the switch on, and on a Mac Mach9's smoke test does, also without hardware TSO.
