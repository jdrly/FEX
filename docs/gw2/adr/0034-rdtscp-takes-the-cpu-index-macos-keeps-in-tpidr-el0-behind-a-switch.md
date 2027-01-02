# `rdtscp` takes the CPU index macOS keeps in `TPIDR_EL0`, behind a switch

Decided 2027-01-02. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

`rdtscp` reads the time stamp counter once every instruction before it has run, and puts the index of the CPU
into `ecx`. `rdpid` reads the index alone. On Windows FEX takes the index from `TPIDRRO_EL0`, which doesn't
hold it on macOS. So CPUID leaves both instructions out, one that runs is illegal, and a program that wants an
ordered clock puts a barrier before `rdtsc`.

With `FEX_RDTSCP=1`:

- **The index comes from `TPIDR_EL0`,** whose low 12 bits hold it on macOS: one `mrs` and one `and`. CPUID's
  answers that depend on the CPU, such as its APIC ID, take it from there too. FEX never looks for it in
  `TPIDRRO_EL0` there, as that is the address of the thread's pthread data.
- **FEXUnixLib checks the register once, when the process starts.** Its low 12 bits have to be below
  `hw.logicalcpu`, and the two registers have to differ. Otherwise both instructions stay out, as no public
  interface promises where the index is.
- **The counter is `CNTVCTSS_EL0`** on a CPU with FEAT_ECV. That read waits for the instructions before it, so
  the `isb` ahead of `CNTVCT_EL0` isn't needed. FEX asks for an ECV field of 2, which is FEAT_ECV_POFF, an offset
  for hypervisors. The counter comes with 1, and that is what Wine reports for Apple's CPUs. FEX-Emu fixed the
  same check in `d549e247a`.
- **Programs can find out.** CPUID has RDTSCP and RDPID, and `IsProcessorFeaturePresent` says yes to
  `PF_RDTSCP_INSTRUCTION_AVAILABLE`.

## Alternatives I rejected

- **Fixing the ECV check without the switch.** The bit is in the disk cache's key, and the option's off value has to
  leave that as it was.
- **Comparing the register with `pthread_cpu_number_np`,** which is public. A thread can move to another CPU between the
  two reads, so a start would have to try several times. `tests/gw2/rdtscp.c` does it on a Mac instead.
- **Offering `rdtscp` with an index of 0.** A program compares two times only when both are from the same CPU, and
  would then compare those of different ones.

## Consequences

- Off, CPUID, `IsProcessorFeaturePresent`, the code and the cache key are what they were.
- On, a program that looks for RDTSCP takes another path than it did, which is the point. I haven't measured a
  game.
- If a macOS moves the index, the check at the start fails and the two instructions are gone again. A register that
  holds another small number would pass it, and then `ecx` is wrong but the time is right.
- Tests: `FEXCore/unittests/APITests/CodegenSwitches.cpp` checks the registers and barriers with and without FEAT_ECV
  and the index, and what each ECV value turns on. On a Mac, `tests/gw2/rdtscp.c` checks what CPUID and Windows say,
  and compares the index with macOS's own answer on every CPU. Two threads also each load the time the other one read
  last and then read it themselves, and may never get an earlier one. On my M5 Max a plain `rdtsc` did about 4,400 times
  in 1.2 million, and `rdtscp` never. Passing a ticket lock between two threads wouldn't do as a test, since `rdtsc`
  didn't go back there either.
