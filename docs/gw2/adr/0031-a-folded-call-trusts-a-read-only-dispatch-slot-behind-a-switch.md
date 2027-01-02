# A folded call trusts a read-only dispatch slot, behind a switch

Decided 2026-12-29. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

With `FEX_FOLDCFGDISPATCH=1` (ADR 0029) a call through an image's Control Flow Guard dispatch slot goes
straight to `rax`, but the block still loads the slot and compares it each time it runs, because
nothing told FEX when a data page changes. The slot is in `.rdata`, which the loader fills and then
makes read-only.

With `FEX_TRUSTREADONLYDATA=1` as well, a call or tail jump that folds takes `rax` and never loads the
slot, if the slot is on a read-only page of an image:

- `InvalidationTracker::TrackReadOnlyData` queries the page in the compile, before the compile reads
  the slot. The page has to be committed memory of an image with exactly `PAGE_READONLY`: not writable,
  not copy-on-write and not a guard page. It then goes in a list.
- The slot's page joins the unit's `CodePages`, so whatever drops code by page drops these units.
- Anything else compiles as with ADR 0029 alone, the compare included.

## What keeps it right

- **A protect or commit of this process.** `ProtectTakesCodeAway` is true when the range meets the list
  and gets any protection but `PAGE_READONLY`. The hook then holds the code invalidation mutex from
  before the system call until after it, and `UntrapForProtect` takes the page off the list and drops
  the units before the call. So no thread starts a unit that trusts the slot once the page is writable,
  and no compile trusts it again before the new protection is there to see.
- **An unmap.** The section's pages leave the list and its units go before the system call. Until it
  has returned, no page of the section is trusted.
- **Another process.** Its protect is queued, and the units go when this process handles the queue, as
  for code. If Wine dropped queued work, the list is emptied and all code goes.
- **A flush** of the slot's page drops the units, and the next compile reads the slot again.
- **DEP off.** `PAGE_READONLY` can then be FEX's own trap on a page the guest can write to, so nothing
  is trusted.
- **Everything ADR 0029 doesn't fold** isn't trusted either: single-step, breakpoints, full SMC checks
  and code caches.

What stays open: the hook decides on the mutex before the system call. If the first unit to trust the page
compiles right after that, it only goes when the call has returned, before `VirtualProtect` returns to the
guest. Until then a third thread could write the slot unseen, as it could under a thread that is already
in a unit. And between another process's write to the slot and this process handling its queue, a call
still goes to `rax`, where ADR 0029 alone sees the write at once. The same is true for a section that the
image itself shares between processes. macOS protects 16 KB at a time, so a write to a read-only 4 KB page
next to a writable one may not fault as it does on Windows, and then goes unseen. I know of no program
that does any of this to its dispatch slot.

## Since Mach9 v0.9.2

FEX keeps no unit with a call through the slot for a later drop (ADR 0029). A trusted slot needs that
more than a compared one: nothing in the unit would see that the slot changed while it was dropped.

## Alternatives I rejected

- **Dropping the units after the system call,** as for a page that isn't code today. Another thread could
  write the slot and call through it first.
- **Trusting any read-only page.** Another mapping of a file or a section can write to it with no change of
  protection here.
- **Building import addresses and other constants into the code.** The list allows it, but I expect too
  little from it.

## Consequences

- Off, the list stays empty and the code is the one before this change.
- Almost every function with a virtual call relies on the one page. A program that made it writable during
  play would have them all compiled again, so each such change is logged at info level.
- In a synthetic program on my M5 Max, a prototype without the load and compare saved 2 to 3 cycles per
  virtual call. I haven't measured this in a game.
- `FEXCore/unittests/APITests/FoldCFGDispatch.cpp` runs guest code against the real `InvalidationTracker`,
  over a small stand-in for the memory manager in `FakeNT`. `cfgdispatch-trust` runs
  `tests/gw2/cfgdispatch.c` on the engine.
