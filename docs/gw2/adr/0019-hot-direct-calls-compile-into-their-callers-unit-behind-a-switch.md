# Hot direct calls compile into their caller's unit, behind a switch

Decided 2026-11-30. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

GW2's game thread spends its time in small functions that call each other. Each direct call pays
FEX's call protocol: the return address on the guest stack, an entry on the call-return stack
(`stp` before the `bl`), the callee's entry poll of the suspend doorbell, and at the `ret` the
call-return stack's pop, its compare and an indirect `ret`. In #175's busy span that protocol holds
7.2% of the game thread's samples, 4.8% where the callee is closed: it leaves only by its `ret` or
by calls of its own (the advisor report of 2026-11-30, `advisor-plans/2026-11-30-fex-bold/REPORT.md`,
item 1).

With `FEX_INLINECALLS=N` (default 0, off) a direct call to a closed callee of at most N guest
instructions compiles into the caller's unit. `FEX_INLINECALLSITES` names the call sites that may.

## The call and the ret

The call pushes its return address and jumps to the callee's block. The callee's `ret` pops it,
compares it with the return address of each call to that callee in the unit, and jumps to the
return site it matches. Anything else, where the guest changed its return address, leaves the unit
through the lookup as a plain jump: the call pushed no call-return stack entry, so the `ret` pops
none. The return site is no entry point of the unit.

A call from `0x14016c2ad` to the 3-instruction leaf `0x14016be70` (`xchg [rcx], edx; mov eax, edx;
ret`), from the harness below, with every-site inlining at 16:

```
call    ldr x6, pc+580              ; the return address (#391's literal)
        str x6, [x23, #-8]!
        b   <the callee's block>
xchg    swpal w1, w1, [x0]
mov     mov w8, w1
ret     ldr x6, [x23], #8
        ldr x7, pc+232              ; the call site's return address
        sub x6, x6, x7
        cbz x6, <the return site>
```

7 host instructions of protocol in place of 12, no poll, no call-return stack traffic, no `bl` or
`ret`. With `FEX_ABIFLAGS` the flags are dead at the inlined call and `ret` as at the ordinary ones
(ADR 0017).

## Which calls

The decoder follows a direct `call` whose return address is a listed site (or any, without a list)
to its target and decodes the callee into the unit, its blocks marked with the callee as their
origin. Nested calls inside a callee stay ordinary calls, and their return sites are entry points
as before. Once the unit is decoded, `Decoder::CheckInlinedCallees` keeps a callee only if:

- every edge out of each of its blocks goes to a block of the same callee: a conditional branch, a
  jump, a fallthrough, or the return site of an ordinary call. A jump out of the unit, an indirect
  jump, `loop`, `jrcxz`, `popf` and every `int` that goes on after it (on ARM64EC `int 0x2e`, a
  system call, `int 0x81`, the cycle counter, and `int 0x2d`, the debug services) reject it. An
  `int3` or `__fastfail`'s `int 0x29` ends a path with an exception that doesn't come back, as any
  instruction can. The return site of an ordinary call to a function that doesn't return may be
  missing where its first instruction is invalid, but not where the decoder dropped it for a
  later one or for its zero bytes, or ran out of instructions before it got there;
- no other code branches or falls into it, after any instruction that can go on in the unit (a
  `loop` or `jrcxz` of the caller's that reaches one of its blocks among them), and its entry is
  its own: shared code rejects both sides;
- it has at most N instructions, all within 2 GB of the unit's entry, where the IR's `i32` guest
  offsets reach;
- if it lies below the unit's entry, none of its instructions is in memory the guest can write (see
  below).

A rejected callee goes into a list for this entry and the unit is decoded again without it, up to 8
times, after which the unit inlines nothing. Inlining is off in a 32-bit process, without
multiblock, for a one-instruction compile and while the disk cache or code caching
(`FEX_ENABLECODECACHINGWIP`, generating or validating a cache) is in use.

### The list

`FEX_INLINECALLSITES` is a text file: one call site a line, the hex offset from the main
executable's image base of the byte after the call (the return address), `#` comments and blank
lines allowed. Each has to lie within the image's `SizeOfImage`. The ARM64EC frontend reads it once it has registered the main image, as it does
`.text` for `FEX_ABIFLAGS`, and logs `FEX: InlineCalls N at <n> call sites from <path>, image base
<base>`. A file that can't be read, has a line that isn't a hex offset or lies outside the image,
or lists nothing logs why and turns inlining off: a bad path in the app can't grow the code past what a list allows. Unset,
every direct call whose callee qualifies inlines, which the tests use.

The reviewer and I settled on a list because of the harness's numbers: inlining every eligible call
costs 48 to 115% more host code for 3.5 to 4.5% of the game thread, the profiled list 11% for 4.8%
(the report's table). Correctness doesn't depend on the list: every callee goes through the checks
above, so a list from an older build of the game inlines other calls or none. Offsets and not
addresses, because a test program can be relocated, and because the offsets don't change with where
the image lands. GW2 loads at `0x140000000`, so a sampler session's addresses less that base are the
list.

## Suspend

The callee's entry polled the suspend doorbell. A loop whose only polls were in its callees stops
polling once they are inlined, and `SuspendThread` on it goes unanswered (ADR 0012, 0016). So the
header of every loop that contains an inlined call polls: `Decoder::FindLoopsWithInlinedCalls`
walks the unit's blocks depth first from the entry, and for each back edge whose loop (the blocks
that reach the edge's source without passing its target) holds a block that ends in an inlined
call, the target polls at its start (`CodeBlock`'s `SuspendCheck`). Every cycle has a back edge,
and that edge's loop holds the whole cycle, so every cycle through an inlined call passes a poll.
The `ret` of a callee called from several sites is taken to go to each return site, which can only
add a poll. The poll has a RIP entry of its own, so a suspended thread's context names the header.

The header polls once an iteration, two instructions, where the callee's entry polled once a call.
The dead-flag pass takes every flag as read at such a header, since a suspended thread's context
shows them there: without that, a flag the header writes before it reads it could be stale in
`GetThreadContext`. That costs 422 instructions on the harness's units at 256.
The inlined call's jump doesn't poll, though it goes back in the code when the callee lies between
the unit's entry and the call: that jump is no loop's back edge.

## Exceptions and the call-return stack

Every guest instruction of an inlined callee keeps its RIP entry, and the guest stack holds the real
return addresses, so a fault names the callee's instruction and unwinding sees the real frames.

An inlined call pushes no call-return stack entry. If a thread leaves the unit inside an inlined
callee and comes back at the same place, after an exception that resumes there or a suspend, the
callee's `ret` runs in a unit compiled at that address. It pops the caller's entry, misses, and every
`ret` below it would miss too. So with `FEX_INLINECALLS` on, a miss puts the popped entry back:
one `sub x17, x17, #16` in the out-of-line lookup of `FEX_RETURNLOOKUPOUTOFLINE` (and in the inline
one without it). A miss always pops an entry that isn't the one returned to, so the rule is simply
that a miss doesn't pop. That heals every case where the stack holds one entry too few, a `push;
ret` used as a jump among them. Where it holds too many (a `longjmp`, a catch several frames up), the
stale entries stay on top, where before they went one a miss. Both orders miss at every return
below them, and the stale entries wait under the new calls. One case gets worse: a function that
replaces its own return address on the stack and returns. Its entry used to go with the miss, and
its caller's return then hit. Now the entry stays on top, and every return below it misses. Compiled code doesn't do that; hand-written trampolines can.

A call whose return address has no entry point in the unit used to push an entry of two zeros for its return to pop.
That entry matches nothing, so with a miss put back it would stay for good. With inlining on such a call pushes
nothing. The one after a native leaf refuses pushes nothing with inlining off either (ADR 0033).

A throw from an inlined callee caught in its caller leaves the stack right: the call pushed nothing
the catch would have to discard. Without inlining that case leaves a stale entry.

## Signed guest offsets

More than half of the hot callees lie below their caller's entry. `CodeBlock`'s and
`GuestOpcode`'s `GuestEntryOffset` are `i32` now, and `DebugDataGuestOpcode`'s is `int64_t`. A
unit's own code spans less than the 2 GB that `i32` holds above the entry (at most 65,536
instructions, each block within 16 KB of a branch), and a callee further than that isn't inlined. The RIP
map already encodes signed deltas. The IR's block list starts at the entry's block, so blocks below
the entry are linked after the others. Without the switch every offset is what it was, and the
units are the base's.

What the unit's tail says stays as it was, for the sampler: `JITCodeTail::RIP` is the entry and
`GuestSize` the decoded span. Inline SMC detection asks whether a write's page lies within
`[RIP, RIP + GuestSize)`, which holds every callee above the entry but none below it. That is why a
callee below the entry in writable memory isn't inlined. Every page of a callee is one of the
unit's code pages, so a write to it invalidates the unit as for any other code. FEX's assembly
tests run from writable memory, so the rule matters there: their callees lie above the entry.

## What it does on GW2's code

The hot-code study's harness (`CodeSizeValidation` on the 3,109 units of #175's busy span, with
dev.7's switches; `work/fex-hot/inl408/` in my workspace, which git ignores):

| Run | Host instructions | Code | Inlined edges |
|---|---|---|---|
| unset, and `FEX_INLINECALLS=0` with the list | 908,145 | | 0 |
| list, 64 | 952,944 | +4.9% | 699 |
| list, 256 | 1,015,586 | +11.8% | 931 |

Unset and 0 give the base's units unit for unit, apart from literal words that hold host addresses.
The prototype on `explore/bold` inlined 702 and 954 edges for +4.1% and +11.0%. Mine inlines a
subset of its edges. The 23 it doesn't take at 256 fail a check the prototype didn't make: a
branch into the callee from other code, or an edge from the callee out of the unit. 3,647 of my
instructions at 256 are the `sub` in each return's out-of-line lookup, 864 are the polls of 288
loop headers, and 422 the flags those headers read. The prototype had no header polls and 848 more polls than the base. 25 of its units
came out smaller than the base's, none of mine, and I didn't look further into its numbers. With
those 25 at the base's size, the prototype's code is 11.1% more. Mine is 11.4% more without the
`sub`s. Jan accepted 931 edges and +11.8% in place of the issue's 954 and 11% on 2026-11-30.

Nobody has measured this in play.

## Tests

- `tests/gw2/inlinecall.c`: two loops whose only call is to a 3-instruction leaf, one above and one
  below the loop's function, each suspended 1,000 times; and two callees, above and below their
  caller, that fault 1,000 times each, caught in the caller by a vectored handler that moves the
  thread to a landing pad, and 1,000 times each resumed after the load. Inlined at 8, every suspend
  is at the loop's top with the flags the loop's compare left, every fault names the callee's
  load, and every call returns what it should. Off, under both FEXes; on; with a list of three of the four sites, where the fourth stays
  an ordinary call; with a list that can't be read.
- The inline set reruns Mach9's smoke test, `entryfault`, `retlookup`, `ripaddr`, `foldbranch`,
  `abiflags`, `singlestep`, `exitbell` and `inlinecall` with the dev switches and `FEX_INLINECALLS=64`, no list,
  so the CRT's small functions inline too.
- The core job's `asm-inline` pass runs FEX's assembly tests with the `asm-cuts` switches and
  `FEX_INLINECALLS=64`, and has to fail what `asm-cuts` fails. Under the vixl simulator on x86_64 the 7,692 runs
  fail the same 786 with and without it (x87, VEX and others the simulator build can't run).

On the rented M1, with a build of this branch and the engine's Wine, every case above passes. Two
checks there needed a local build I didn't commit:

- Without the header polls, the first suspend of `inlinecall.exe`'s loop isn't answered within
  10 s. Without the header's flags, with the dev set's branch fold and `FEX_ABIFLAGS=both`, the
  first suspend shows stale flags (`0x283`). The suspend test catches both.
- With a count of the out-of-line lookup's misses, over `inlinecall.exe`'s 4,000 faulting calls
  and 4,000 others: 10,002 misses off, 8,002 inlined at 8, and 10,002 inlined without the push-back,
  the same in three runs each. Inlining leaves the call-return stack's hit rate better than off,
  and the push-back is why.

## What it doesn't do

- **Indirect calls.** The report's item 4, guarded inlining of an indirect site's dominant target.
- **A second tier.** FEX compiles a unit once; the list stands in for a profile.
- **Tail jumps.** The prototype's `5d4bd1fdc` follows direct jumps into other functions; not here.
- **The disk cache.** A unit that starts below its entry would need the offset serialized
  (`Core.cpp`'s assert says so). Nothing inlines while the cache is in use, which my builds don't.
- **The sampler.** My Wine fork's sampler drops a sample whose RIP lies below the unit's entry or
  more than 1 MB above it (`heatprof.c`, `heat_prof_resolve`), so a session with inlining on loses
  the samples in such callees and in units whose span passes 1 MB. Cycles a frame don't depend on
  it.

## Since Mach9 v0.9.0

Mach9 v0.9.0's FEX (`b36115475`) polls the suspend doorbell on a conditional branch back in the code,
which an inlined `ret` is when its call site comes before the callee. It would poll after `rsp` has
moved, and the resumed `ret` would pop again. So that branch carries `InlinedRet` and doesn't poll.
The header of a loop that holds an inlined call still does.

## Alternatives I rejected

- **A poll at each inlined call.** Two instructions a call, which is most of what inlining saves on
  the smallest callees. The header polls once an iteration.
- **A poll on each guest-backward branch whose range holds an inlined call.** Cheaper to compute,
  but a cycle can run through two backward branches neither of whose ranges holds the call.
- **The size rule alone.** No file for the app to ship, but every-site inlining costs the code above.
- **The prototype's shortcuts.** Its `getenv` switches, the relaxed `StartAddr` assert and the
  missing `FormatVersion` bump. The options are FEX's, the assert holds unless a callee lies below
  the entry and no cache is in use, and the version goes up.

## Evidence

- jdrly/gw2-on-mac#408, #175 (the sample), the advisor report of 2026-11-30.
- `explore/bold` in my workspace: `dce2b57f3`, `7cacd0b33` (the prototype), `5a967f683` (the harness).
