# A call to a short engine function runs my own body of it, behind a switch

Decided 2026-12-29, four functions added 2027-01-01. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

A guest call to a function of Wine's DLLs, such as `memcpy`, leaves the JIT: the exit thunk, the switch to the
native stack, the function, and the way back through the dispatcher. That is about 95 instructions around a
function that may need five.

With `FEX_NATIVELEAFCALLS=1`, a call to one of 21 functions compiles to a constant and a `blr` to a body in
`Source/Windows/ARM64EC/NativeLeaves.S`, and the block goes on after it:

- `floorf`, `floor`, `ceilf`, `ceil`, `sqrtf`, `sqrt`, `GetCurrentThreadId`, `GetLastError`
- `memmove`, `memcpy`, `memset`, `memcmp`, `strcmp`, `D3DXMatrixMultiply`, `D3DXVec3TransformCoord`
- `_wcsicmp` and `_stricmp` while the characters are ASCII, `sinf` and `cosf` under 2^28 * pi/2
- `EnterCriticalSection` when the section is free or this thread's, `LeaveCriticalSection` when nobody waits

## When a call gets a body

It takes `FEX_TRUSTREADONLYDATA=1` (ADR 0031) and `FEX_ABIFLAGS=call` or `both` (ADR 0017) as well, as the bodies
change the flags. A block compiled for single-stepping, `SMCChecks=full`, a disk or code cache, an inlined
callee and a host with FEAT_AFP or without LSE rule it out.

- **The call** is `call [rip + slot]`, or `call` to a `jmp [rip + slot]`, with up to two such jumps on the way. Each
  slot is on a read-only page of an image, and each jump on a page that isn't writable.
- **The function** is one whose code I know. When a DLL is mapped, `NativeLeaves.cpp` looks up its exports and hashes
  the ARM64EC code behind each one's x86 entry. A hooked entry, or a DLL of another build, isn't in the table, and
  its calls stay ordinary. The hash is checked again at each compile. Where the result comes from code that the
  function jumps to or calls, as for the four added last, the hash covers that too.
- **A change** of any of those pages drops the block, as they are all in its `CodePages`.

The log has a line for each function whose code I don't know, with its hash, and a count for each DLL. The table has
the hashes of Mach9 v0.9.2, and those of v0.9.0's `ntdll` and of my own `d3dx9_43`, where they differ.

## What a body may do

Arguments are where the ARM64EC JIT keeps the guest's: `x0` to `x3` and `v0` to `v3`. The result goes to `x8` or `v0`.
A body changes only `x0`-`x5`, `x8`, `x10`-`x12`, `v0`-`v5`, `v16`-`v31` and NZCV.

- **It may refuse.** It then returns with Z clear, having changed no memory and no guest register, and the ordinary
  call follows. `sqrt` refuses a NaN and anything with the sign bit set, `memmove` an overlap over 128 bytes, the
  locks anything that would wait or wake.
- **A fault is the call's.** The guest sees it at its `call`, with the arguments in place, not inside the function. The
  call can run again: a body that can fault after its first store gives the same result from the start. That is
  why some refuse an output that crosses a page.
- **A suspend** takes the `blr` for a call of a helper that returns, which it knew already.

**The two D3DX functions use fused multiply-adds.** The C code has none, but the compiler contracted it: the engine's
`d3dx9_43.dll` computes both with `fmadd`. The bodies fuse the same products in the same order, with the same operand
first for NaNs, so their results are the ordinary call's bit for bit. Separate multiplies and adds would round
differently. The hash is what makes this safe: a `d3dx9_43.dll` compiled another way isn't in the table.

**`sinf` and `cosf` do the same.** Wine's are musl's: double arithmetic, two short polynomials and no table up to
2^28 * pi/2, fused by the compiler too. The bodies have the engine's operations in its order, so they agree in every
rounding mode. They refuse what is larger, an infinity and a NaN.

**`_wcsicmp` and `_stricmp` fold A-Z alone,** which is what Wine does with ASCII in every locale: it asks for lower case
without `LCMAP_LINGUISTIC_CASING`, so a Turkish I folds as any other. From 0x80 on the locale counts, and a body that
gets to such a character before the strings differ or end refuses, as it does a null pointer.

## Since Mach9 v0.9.2

- FEX keeps no unit with a body for a later drop (ADR 0029), as the bytes of its instructions don't say what the
  slots and the function's code hold. A unit whose calls all stayed ordinary can be kept, and they stay so until its
  next compile.
- `RtlEnterCriticalSection` and `RtlLeaveCriticalSection` have other hashes. Their instructions are v0.9.0's, and only
  the distances to the functions and strings outside of them differ.
- The two D3DX functions hold such distances too, to their trace strings, so every link of `d3dx9_43` that moves
  them has hashes of its own. The table has the engine's and those of my Wine fork's `973ac7160542`. In the fork's
  builds since `2ac12aac35cb` both calls stay ordinary.

## Alternatives I rejected

- **`bl` in place of the constant and `blr`.** The code buffers can be further than 128 MB from FEX's DLL, and the JIT
  moves its code after it emits it.
- **Calling the engine's own function from the block.** It is compiled for the native ABI, which may change `x9`,
  `x13`-`x17` and `v6`-`v7`, and needs the native stack.
- **A body of `QueryPerformanceCounter`.** Wine's makes the system call `NtQueryPerformanceCounter`, which reads
  `mach_continuous_time`. That counts the time the Mac slept, and code in the guest's address space has neither the
  offset nor the timebase, so the counter register alone would give another time.
- **Emitting the bodies inline.** Each site would grow by the size of the body, and a fault inside would need the state
  at each instruction.

## Consequences

- Off, no call is looked at and the code is the one before this change.
- What differs from the ordinary call when it's on: the return address and `rbx` aren't written to the guest's stack
  below and above `rsp`, a fault's address is the `call`, and Wine's `TRACE` in the D3DX functions prints nothing.
  `_stricmp` stops after 2^31 - 1 characters that are the same, and its body goes on.
- After a refusal the return address isn't an entry point of the block, so the first return compiles a block there.
- The ordinary call after a refusal leaves the unit as a jump and pushes nothing on the call-return stack, whatever the
  inlining options are. The function is native, and its return comes in through `ec_enter` (`Dispatcher.cpp`), which
  pops an entry only when it matches, so one for a return without an entry point would stay for good. Other calls
  without one can reach x86 code, whose `ret` pops an entry on a miss when inlining is off, so they still push it.
- An engine move needs the hashes checked again. A function that changed falls back to the ordinary call until its body
  is compared with the new code.
- I haven't measured a game. `FEX_BLOCKMAP_DIR` lists each body, so a sampler can tell them apart.
- Tests: `FEXCore/unittests/APITests/NativeLeaf.cpp` runs the bodies in the simulator against C++ references, with every
  register checked, and guest calls through the real `InvalidationTracker` and `NativeLeaves`. The simulator has no
  `FPCR.FZ` and only the default rounding mode, and the Windows side (`Module.cpp`) needs a Mac. There
  `tests/gw2/nativeleaf.c` compares `sinf` and `cosf` with the engine's own in all four rounding modes.
