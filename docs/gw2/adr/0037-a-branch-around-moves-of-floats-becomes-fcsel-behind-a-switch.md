# A branch around moves of floats becomes `fcsel`, behind a switch

Decided 2027-01-02. Status: accepted, off by default until it wins in play (ADR 0002, 0008).

Compiled x86 code picks the larger of two floats, clamps one or puts two in order with `comiss`, a jump and a
`movaps`. Where the data decides, the CPU guesses such a jump wrong often, and each time throws away what it did since.
`fcsel` picks one of two registers without a jump.

With `FEX_IFCONVERSION=1`, `IfConversionPass.cpp` runs after the flag pass and looks for a block that ends in a
conditional jump whose two sides meet again at once, straight or through a block of their own that only moves xmm
registers or zeroes them. The block then selects the registers' values, and the moves and the jump are gone.

## When it is the same

- **The whole register counts.** `fcsel` zeroes what is above the float. So both values have to be known to be zero there,
  from bit 32 for an `fcsel` of a float or from bit 64 for one of a double. That is ADR 0032's analysis, which assumes
  nothing at an entry point or after a call. The pass runs it itself, so `FEX_SCALARUPPER` needn't be on.
- **The bits stay.** `fcsel` copies, so a NaN keeps its payload and -0.0 its sign. The condition is the jump's own, on the
  same flags, an unordered compare included.
- **All moves at once.** Every value is read before a register is written, so a swap comes out right.
- **Flags.** A select by NZCV leaves it alone. Where the jump tested a register or a bit, the pass needs a `tst`, and then
  it only converts if nothing afterwards reads a flag that is in NZCV.
- **Loads stay behind their branch.** One that x86 wouldn't do could fault, so a side with anything but moves keeps the
  jump. So do sides that go back in the code, since such a jump polls for a suspend.

## Two selects at most

A select waits for its condition and both its values, and a branch that is predicted waits for none of them. A chain
of selects is then slower than the branches. So the pass makes at most two in a straight line of code, and no value
goes through more than two on its way through a unit. A loop counts anew in each round.

## Alternatives I rejected

- **`bsl` of the whole register** where the bits above aren't known to be zero. It takes the condition through a
  general register first.
- **`csel` in a binary search.** It makes each load wait for the compare before it, which the predictor avoids. Both this
  and the `bsl` were slower in #739's prototype.
- **Loading on both sides.** A page that only one side may read would fault.

## Consequences

- Off, the pass isn't created and the code is the one before this change.
- A jump the CPU always predicts is slower as a select. The pass can't tell which one it has, so only play can show if
  the option wins.
- On a host with FEAT_AFP the pass doesn't run, as the analysis takes an ARM scalar operation to zero the upper bits.
- The issue's numbers (jdrly/gw2-on-mac#739) are a prototype's. I haven't measured this code, in a game or outside one.
- Tests: `FEXCore/unittests/APITests/CodegenSwitches.cpp` compares every jump on a float compare with the same choice
  in C++, over all 16 pairs of 0.0, -0.0, a NaN and a number, and checks what is converted and what isn't.
  `unittests/InstructionCountCI/FEXOpt/IfConversion.json` and `IfConversion_Off.json` have the code. The `asm-cuts`
  and `asm-inline` passes run FEX's assembly suite with the switch on, and on a Mac Mach9's smoke test does.
