# Each call of a small leaf gets its own inlined copy, behind a switch

Decided 2027-01-02. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

`FEX_INLINECALLS` (ADR 0019) compiles a callee into its caller's unit once. Where the unit calls it several times, the
calls share that code, which costs in three places:

- The `ret` compares the return address with each call's in turn and loads it from the guest's stack again for each.
- Neither `FEX_INLINERETELIDE` (ADR 0023) nor `FEX_INLINECALLS_FALLTHROUGH` applies, as both need a single return site.
- The `ret` counts as a way to every return site. So two calls one after the other look like a loop through the
  callee, which then polls the suspend doorbell at its start.

With `FEX_INLINECALLS_CLONELEAF=1` the decoder still decodes the callee once, and then makes a copy of its blocks for
each call. A copy has one return site, so everything that holds for a callee with a single call holds for it, and the
loop analysis goes straight from the call to what follows it.

- **Which callees.** At most 16 instructions, none of them a call, with 2 to 6 calls in the unit.
- **`FEX_INLINECALLS_SMALL`** gives up a callee with a second call because of those loads. It keeps one that can be
  copied, and a seventh call to it stays an ordinary one.
- **A callee that isn't copied** still has the chain of compares. Its return address now stays in `TMP4` from one to the
  next, in place of a load each. A block with x87 code keeps the loads, since a helper it calls can overwrite the
  register.

## What keeps it right

- A block is known by the call its copy is for and its guest address. A branch inside a copy stays in it, and nothing
  outside goes to it but its call.
- The guest's stack is what it was: the call pushes its return address, and every instruction of a copy reports its
  own guest address in a fault. A callee that changes its return address leaves the unit as before.
- A thread that is suspended in a copy or returns into a dropped block goes on at the guest's address. Nothing it needs
  says which copy it was in.
- The copies come after all other blocks of the decoded unit, so the ones the decoder looks up by address stay sorted.

## Alternatives I rejected

- **Decoding the callee again for each call.** The same bytes, and the checks of a callee would run for each.
- **Larger callees or more calls.** The code grows with their product. At 16 and 6 it is at most 80 more guest
  instructions for a callee.
- **Keeping the address in `TMP4` across guest instructions.** Only the compares of one `ret` follow each other with
  nothing in between that can use the register.

## Consequences

- Off, no block is copied and the code is the one before this change.
- The host code of a unit grows by what the copies add, less the compares.
- The issue's numbers (jdrly/gw2-on-mac#739) are a prototype's. I haven't measured this code, in a game or outside one.
- Tests in `FEXCore/unittests/APITests`: `CodegenSwitches.cpp` runs callees with 2 to 7 calls shared and copied, among
  them one that changes its return address, and compares what they leave. `APFLG.cpp` checks that copies add no poll
  and no wrong safe point, and `DroppedBlocks.cpp` changes a copied callee while the loop that calls it twice runs.
  On a Mac, `tests/gw2/inlinecall.c` suspends a loop that calls one leaf twice 1,000 times, with and without polls.
  The `asm-inline` pass has the switch on.
