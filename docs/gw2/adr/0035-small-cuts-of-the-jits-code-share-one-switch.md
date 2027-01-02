# Small cuts of the JIT's code share one switch

Decided 2027-01-02. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

ADR 0013 dropped a shorter 32-bit `lea`, as no evening of play can show one instruction at 0.82% of the sites. That
holds for each of the cuts here too. So they share `FEX_CODEGENCUTS`: I measure them together, and they stay or go
together.

Four of them work on their own:

- **A forward `rep movs` copies byte by byte only where it has to.** FEX did so whenever the two addresses are less than
  32 bytes apart. A forward copy reads what it wrote only with the destination above the source, so one that goes down
  takes the 32-byte loop now. So does one onto itself. It changes nothing but still writes, and faults on a page that
  can't be written.
- **A shuffle of one register that replaces a single lane** (`pshufd`, or `shufps` with itself) is an `ins`, where it
  was a constant from memory and a `tbl`.
- **`punpcklqdq` and `punpckhqdq` of a register with itself** are a `dup`, where they were a `zip1` or `zip2`.
- **A 32-bit `lea`** adds in 32 bits, which clears the upper half by itself. It was a 64-bit add and a `mov`.

Three extend an option of mine, and do something only where that one is on:

- **`FEX_SCALARUPPER`** (ADR 0032) also knows what `andnps`, `unpcklps`, `cvtdq2pd` and an `insertps` into lane 1 leave
  zero. Its pass runs before the flag pass, so `FEX_COPYPROP` sees which scalar operations write their whole
  register and drops the copy ahead of them.
- **`FEX_COPYPROP`** (ADR 0022) takes two loads of an xmm register with no write in between for one value. Without
  that, `movaps xmm1, xmm0; mulps xmm1, xmm0` copies the register to square it.
- **`FEX_BITTESTFOLD`** (ADR 0021) folds a jump on the sign into `tbnz` or `tbz`: after a `test` or a compare with zero,
  and after `sahf`. It needs FEAT_FlagM, which Apple's CPUs have.

## Alternatives I rejected

- **An option for each.** Seven more in `Config.json.in`, and none of them could win by itself.
- **Trusting the return address of more inlined callees.** `FEX_INLINERETELIDE` (ADR 0023) leaves out the check only
  where the callee can't have changed the address. #739's prototype did so for callees that write memory too. It was
  slower, and it is wrong where one of them does change the address.
- **Leaving out a copy onto itself.** It changes no byte, but a page that can't be written has to fault, and one whose
  writes FEX or the program watches has to be seen.

## Consequences

- Off, the code is the one before this change, and the passes run in their old order.
- `FEX_MEMCPYTAIL`'s ladder (ADR 0020) can now run on a copy that goes down by less than 32 bytes. Each of its steps loads
  all its bytes before it stores them, and the later ones read above what it wrote.
- A fault in the middle of such a copy finds up to 63 bytes fewer written than the byte loop left, as in any other copy.
- The issue's numbers (jdrly/gw2-on-mac#739) are a prototype's. I haven't measured this code, in a game or outside one.
- Tests: `FEXCore/unittests/APITests/CodegenSwitches.cpp` compares what the code leaves with the switch off and on,
  tries all 256 orders of a shuffle and every distance of a copy from -64 to 64, and copies a read-only page onto
  itself. On a Mac, `tests/gw2/cases.zsh` runs the programs for copies and shuffles with it.
  `unittests/InstructionCountCI/FEXOpt/CodegenCuts.json` and `CodegenCuts_Off.json` have the code. The `asm-cuts` and
  `asm-inline` passes run FEX's assembly suite with the switch on.
