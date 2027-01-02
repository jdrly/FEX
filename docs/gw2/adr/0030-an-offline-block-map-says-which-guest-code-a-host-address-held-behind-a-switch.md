# An offline block map says which guest code a host address held, behind a switch

Decided 2026-12-29. Status: accepted, a diagnostic that stays off by default (ADR 0002, 0008).

A sampling profiler gets a host PC in a signal handler and can't ask FEX there which guest code it is
in: `FindBlock` takes locks the interrupted thread can hold. Reading the block's header from the
handler finds only part of the samples, and `FEX_ENTRYHEADERLOOKUP=0`, which makes that easier,
changes the code under measurement.

With `FEX_BLOCKMAP_DIR=<dir>` the ARM64EC FEX appends what it knows to
`<dir>/fex-blockmap-<pid>.bin`, a sparse 64 MiB file it maps once: each code buffer's start and end
of life, each block's range with its RIP pairs, the labelled ranges of the dispatcher and
`Module.S`, and each guest image's load and unload. The sampler stores raw PCs next to the file's
cursor, and a decoder joins the two after the game has ended. `FEXCore/Utils/BlockMap.h` has the
format, version 1, which `GW2Contract.h` includes, so a moved field fails the build.

## What keeps it right

- **Off, nothing happens.** No file, no mapping, and one test of a pointer per compile. The generated
  code is the same on and off: no emitted instruction depends on the option.
- **Writers don't lock.** A writer reserves its bytes with one `fetch_add`, fills them and stores the
  record's `commit` last. A decoder stops at the first record without one.
- **A block is in the map before it can run**, and a buffer's end of life is there before its memory
  goes back, so an address used twice has two lifetimes that don't overlap.
- **It gives up quietly.** The directory has to be the user's own, no symbolic link and writable by
  nobody else, the file has to be new, and the volume needs twice the file's size free, since a full
  disk would turn a write to the mapping into a `SIGBUS`. Otherwise there is no map and FEX runs on. A
  full map drops records, counts them and says so in its header.
- **No user's path is in it**, only the base names of images.

## Alternatives I rejected

- **A lookup in the signal handler**, for the locks.
- **Writing at exit.** By then retired buffers and unloaded images are gone, and a killed process
  leaves nothing.
- **Ticks from the counter register.** Wine's sampler uses `mach_continuous_time`, which FEX's PE side
  can't call. Each compile makes Unix calls already, so one more per record is cheap next to it.

## Consequences

- A copied block from the disk cache has no stored bounds for its subblocks and jump thunks, so its
  record has the tail's offset for all three, and RIP pairs only if the whole stream checks out.
- The WoW64 FEX doesn't write a map. Blocks mapped from a code cache file (`EnableCodeCachingWIP`)
  and the scratch code of `FEX_SUSPENDWITHOUTPOLL` have no record.
- `tests/gw2/native/blockmap.cpp` tests the writer and the file in lint.
  `FEXCore/unittests/APITests/BlockMap.cpp` compiles guest code and resolves its host addresses from
  the map. The core job runs it.
