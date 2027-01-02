# A call through the CFG dispatch slot goes straight to rax, behind a switch

Decided 2026-12-27. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

A 64-bit Windows binary built with MSVC's `/guard:cf` makes its indirect calls as
`mov rax, target; call [rip + slot]`, and its indirect tail calls as `jmp [rip + slot]`. The slot is
`GuardCFDispatchFunctionPointer` in the image's load config, a pointer in `.rdata`. Where Control Flow
Guard isn't enforced, as on Wine, it keeps the image's own two bytes, `FF E0`, `jmp rax`. FEX runs
each such call as two indirect exits: the caller to the thunk's block, and that block to the target.
Every site of the image shares the thunk's one exit, and `FEX_INDIRECTCALLCACHE` (ADR 0024) can only
arm a site on the thunk, whose `jmp reg` it leaves alone.

With `FEX_FOLDCFGDISPATCH=1`, `call [rip + slot]` and `jmp [rip + slot]` leave the block once:

- The compile finds the slot's image with `LookupExecutableFileSection` and reads its headers in
  memory: a PE32+ for x86_64 whose load config names this slot, without CHPE metadata, so no ARM64EC
  image. The slot has to point into the same image, at `FF E0` in an executable range that isn't
  writable. Each read is bounded by the image's size and fault-safe. Anything else compiles as before.
- The block loads the slot as before, at the same place, ahead of the push. `CFGDispatchTarget` then
  compares it with the thunk the compile saw, and the block leaves to `rax` when they are equal and
  to what it loaded when they aren't. That is a `sub`, a `cbnz` and a `mov` or two, which leave NZCV
  alone, and the thunk's address.
- There is one exit, with the hint it had, so the return address, the call-return stack and the
  inline cache work as at any other site, and the cache arms on the target.

## What keeps it right

- **The slot changes.** FEX tracks executable pages only, so nothing drops a block when the guest
  writes to `.rdata`. The block compares the slot each time it runs.
- **The thunk changes.** The unit holds a copy of the thunk's meaning, so the thunk's page joins the
  unit's `CodePages`. A new protection, a flush or an unmap of that page drops the unit. A thunk on a
  writable page doesn't fold: the checks for a write during a compile know the unit's own
  instructions only.
- **Single-step and breakpoints.** A block compiled with TF or a debug register set, or for one step,
  keeps the thunk, so a step stops there.
- **Full SMC checks** validate the unit's own instructions, so there is no fold with
  `FEX_SMCCHECKS=full`.
- **Caches.** The disk cache's key covers the unit's code and not the thunk or the slot. As with
  `FEX_INLINECALLS`, nothing folds while the disk cache or code caching is in use.
- **Native targets.** An ARM64EC function in `rax` takes the exit it takes at any other site:
  `ExitFunctionArm` asks `RtlIsEcCode` and leaves the site unarmed.
- **Suspend.** The thunk's block polled at its entry. The target's entry polls now, one block later
  than the caller as before.

A guard page on the image's headers or on the slot's page would lose its guard to the compile's read.
I know of no program that sets one there.

## Since Mach9 v0.9.2

Mach9 v0.9.2's FEX (`41ce83e25`) keeps a block that was compiled again after a drop. When it is
dropped once more and the bytes of its instructions are the same as then, FEX maps it again without a
compile. Those bytes don't say what the slot and the thunk hold, so a unit with a call through the
slot is never kept, and one whose call didn't fold isn't either, as the next compile may fold it.

## Alternatives I rejected

- **Trusting the slot after the compile.** It needs data pages tracked for writes, or a program that
  puts its own dispatch function there, as an instrumented one does, would go unseen.
- **Two exits, one for each answer.** Both would need the call's return block, a second lookup or
  link record and more code. One exit with a chosen target needs none of that.
- **A `csel`.** It needs NZCV, which can hold the guest's flags here, and makes the exit wait for the
  slot's load. The branch is always predicted.
- **Folding every `jmp reg` thunk.** A slot the load config doesn't name can be anything.

## Consequences

- Off, the IR and the code are the ones before this change. `FormatVersion` goes to 80 in the
  branch's last commit, as for each change to code generation.
- `FEXCore/unittests/APITests/FoldCFGDispatch.cpp` runs guest code from a PE image it builds: calls
  and tail jumps, alone and with the inline cache, targets that alternate, one that can't execute, a
  rewritten slot, a patched thunk and one that lost its execute right, and each reason not to fold.
  The core job runs it.
- `tests/gw2/cfgdispatch.c` does the same on the engine, with native targets and single-step, on
  llvm-mingw's own dispatch slot.
