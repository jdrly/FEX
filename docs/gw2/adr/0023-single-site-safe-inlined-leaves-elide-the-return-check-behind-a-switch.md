# Single-site safe inlined leaves elide the return check, behind a switch

Decided 2026-12-04. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

`FEX_INLINECALLS` (ADR 0019) compiles hot direct calls into their caller's unit and removes the
call-return stack traffic, `bl`, `ret` and callee entry poll, but every inlined call site still
emits the full guest `call` and `ret` check: push the return address, run the callee, pop `[rsp]`,
load the 64-bit expected return address literal, subtract, `cbz` back to the return site, and emit a
miss-exit block that reloads `[rsp]` and leaves through L1 lookup. On my M5 Max, 41.9M leaf calls
took 47.54 ms with that glue and 18.72 ms without it (2.54x faster, jdrly/gw2-on-mac#456).

With `FEX_INLINERETELIDE=1` (default `false`), on ARM64EC (`HostTypeEnum::Arm64ec`),
`OpDispatchBuilder::SetInlineInfo` classifies each single-site inlined callee after decoding and
loop analysis, and elides the return check and miss-exit block on read-only leaves proven not to
touch the return-address slot.

## Soundness invariant

Four failure modes shape the invariant:

1. **Return-slot aliasing.** An arbitrary pointer store inside a leaf (such as `mov [rcx], rax`) can
   alias `[rsp_at_entry]` if the caller passed a pointer to the return slot, so a callee that writes
   memory cannot soundly skip checking `[rsp]` at `ret`.
2. **Faults, stack guard pages, `#UD`, and Windows x64 SEH unwinding.** A leaf that reads memory or
   divides can fault; a `call` itself can fault on a stack guard page or stack overflow when pushing
   the return address; and optional-ISA instructions such as `crc32` can raise `#UD` when the host
   feature is hidden. Windows x64 leaf SEH unwinding reads the caller's return address directly from
   `[rsp]`, and VEH resume compiles a fresh non-inlined unit at the resumed RIP that executes a
   normal `ret`.
3. **Linux async signals.** On Linux, an asynchronous signal can interrupt execution inside an
   inlined leaf and `sigreturn` back to the same host PC after a handler modifies `[rsp]`
   (`SignalDelegator.cpp`). ARM64EC Wine does not resume into the middle of a leaf after mutating
   the guest stack in place.
4. **Cooperative suspend inside the leaf.** A backward unconditional `jmp` inside a callee emits
   `EmitSuspendInterruptCheck`, allowing another thread to suspend the leaf, inspect or patch
   `[rsp]`, and resume inside the same unit.

Accordingly, `FEX_INLINERETELIDE=1` applies only in 64-bit multiblock ARM64EC units where the
inlined callee has a single call site (`Sites.size() == 1`), at least one `ret` (`0xC3` or `0xC2`),
no entry points or `SuspendCheck` polls in its blocks, and every instruction comes from an audited
whitelist of `OpDispatchBuilder` handlers with:

- no `LOCK` prefix,
- no calls,
- no writes to memory,
- no writes to `rsp`,
- no backward unconditional `jmp`,
- no backward `Jcc` while threads poll: since Mach9 v0.9.0 it polls the doorbell too (`b36115475`).
  With `FEX_SUSPENDWITHOUTPOLL` active it may have one.

Read-only memory operands such as `mov reg, [mem]`, `cmp [mem], imm`, `test [mem], imm`,
`bt [mem], reg` (`BTNone` only), SSE/FP loads, `div`/`idiv`, and cold `int3`/`int 0x29` traps are
allowed.

Because the callee never writes memory, never changes `rsp`, and cannot suspend or receive an async
Linux signal that resumes in place, `[rsp_at_entry]` still holds the call site's return address at
every `ret`. The call site **always keeps `Push(ReturnRIP)`**, so stack guard-page faults, `#UD`,
Windows x64 leaf SEH unwinding, and VEH resume all observe the exact x86_64 stack frame and pushed
return address. Each `ret` drops `Pop`, the literal load, `Sub`, `CondJump` and the miss-exit block,
emitting `rsp += 8 (+ imm)` and `_Jump(ReturnSite, true)`. Passing `InlinedCall = true` to `_Jump`
keeps `JIT.cpp` from emitting a backward-jump suspend poll after `rsp` has already moved:
`FindLoopsWithInlinedCalls` already polls the header of every loop that holds an inlined call.

Any instruction outside the audited handler whitelist, any memory store (including through a
non-`rsp` pointer), any write to `rsp`, any nested call, any non-ARM64EC host, or any multi-site
callee falls back to ADR 0019's full `Pop + Sub + CondJump + miss-exit`.

## What it does on GW2's code

On the 3,197 units (`3,145` compiled) of #175's busy-span harness (`CodeSizeValidation` under
`HostType=Arm64ec` with dev switches including #393 and #454, `FEX_INLINECALLS=256`, and #175's
1,232 call sites):

| Run | Host instructions | Delta | Elided sites | `0x140a87000` | IRValidation errors |
|---|---|---|---|---|---|
| unset | 993,171 | | 0 / 983 | 1,992 | 0 |
| `FEX_INLINERETELIDE=0` | 993,171 | 0 | 0 / 983 | 1,992 | 0 |
| `FEX_INLINERETELIDE=1` | 990,213 | -2,958 (-0.30%) | 183 / 983 | 1,940 (-52) | 0 |

Unset and `0` match unit for unit across all 3,197 units. In GW2's hottest function `0x140a87000`,
the three single-site read-only leaves (`0x140af9660`, `0x140af9640`, and `0x140aa22e0` with two
returns) drop from 15 host instructions per `ret` to 2 (`add x8, x8, #8; b ReturnSite`), cutting 52
host instructions while keeping `Push` for their memory loads. `0x140aa24f0`, which stores through
`[rdx]`, `[r8]` and `[r9]`, is left unelided. With `FEX_INLINECALLS=64` and no site list, 818 of
11,000 inlined calls elide, cutting 13,296 host instructions (-0.98%, 1,351,095 to 1,337,799) with
0 IRValidation errors.

Nobody has measured this in play yet.

## Tests

- `Source/Tools/CodeSizeValidation/Main.cpp` and `.github/workflows/gw2.yml`: probes a read-only
  inlined leaf (`safe`) and a pointer-writing inlined callee (`write`) under `HostType=Arm64ec` with
  `FEX_INLINECALLS=16` and `FEX_INLINERETELIDE` at `0`, `1` and unset. Asserts `unset` matches `0`,
  `safe` drops from 37 to 22 host instructions with the call-site `str` push intact, zero `cbz` in
  the callee tail, `add xSP, xSP, #0x8` + `b #-...`, and one `udf #0x420f` (caller only) instead of
  two, while `write` stays byte-for-byte identical.
- `unittests/ASM/Primary/Primary_InlineRetElide.asm`: pure leaf, read-only `cmp [mem]` leaf, pure
  `ret 8` leaf, direct `[rsp]` overwrite, indirect `[rdi]` pointer aliasing `[rsp_at_entry]`,
  `pop`/`push` return swap, and balanced `rsp`. Passes in `default`, `asm-cuts`, and `asm-inline`.
- `tests/gw2/inlinecall.c` and `tests/gw2/cases.zsh`: runs under ARM64EC Wine with
  `FEX_INLINERETELIDE=1` (and with `FEX_SMCCHECKS=full`), adding a pure-leaf suspend loop, verifying
  `ContextRecord->Rsp == ex_b_rsp - 8` and `*(DWORD64 *)Rsp == ret` on VEH access violations,
  unwinding 1,000 access violations through an elided faulting leaf via real Windows x64
  `.pdata`/`.xdata` `.seh_proc` / `.seh_handler` + `RtlUnwindEx`, and verifying pure, read-only,
  `ret $8`, direct `[rsp]` overwrite, and indirect `[rcx]`-aliases-`[rsp]` overwrite cases.

## Alternatives I rejected

- **Eliding `Push` on pure register-only leaves (a second "no-push" tier).** Eliminating the push
  suppresses stack guard-page and stack-overflow faults at `call` and breaks `#UD` recovery on
  feature-gated instructions like `crc32`, while saving only ~110 additional host instructions
  across all 3,197 GW2 units (0 in `0x140a87000`). Keeping `Push` always removes an entire class of
  soundness hazards at almost no code-size cost.
- **Enabling on Linux (`HostTypeEnum::Default`).** Asynchronous Linux signals can modify `[rsp]` and
  `sigreturn` into the middle of an inlined leaf, violating the invariant. Gating on
  `HostTypeEnum::Arm64ec` restricts elision to the ARM64EC Wine target this fork serves.
- **Eliding leaves with arbitrary memory stores (`mov [rcx], rax`) without alias proof.** The local
  prototype's mode 2 did this. A caller passing `rsp - 8` in an argument register breaks return-target
  integrity silently.
- **Blacklisting unsafe opcodes in `Frontend.cpp` by `Inst.OP`.** `Inst.OP` collides across x86
  opcode tables (`0F AF` `imul` vs `AF` `scasd`; `0F 5C` `subss` vs `5C` `pop rsp`), and `GPRDirect`
  and `FLAGS_MEM_OFFSET` are easy to miss. Whitelisting exact `OpDispatchBuilder` member pointers
  fails closed on every instruction not audited.

## Evidence

- jdrly/gw2-on-mac#456, #408, ADR 0019.
- Local Docker `fex-hot-build` run on #175's 3,197 GW2 units, `CodeSizeValidation` ARM64EC probes,
  and `Primary_InlineRetElide.asm`.
