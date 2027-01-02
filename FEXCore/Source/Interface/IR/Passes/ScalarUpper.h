// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/IR/IR.h"
#include "Interface/IR/IntrusiveIRList.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/fextl/vector.h>

#include <array>
#include <cstdint>

namespace FEXCore::IR {
// What is known to be zero in the 16 xmm registers and the values of a unit. A forward dataflow that assumes nothing at an
// entry point, a call's return site included, so it relies on no calling convention.
class ScalarUpperAnalysis final {
public:
  // Which bits up to 127 are known to be zero. The order is that of the lattice.
  enum Zero : uint8_t {
    Unknown = 0,
    From64 = 1, // Bits 64 to 127
    From32 = 2, // Bits 32 to 127
  };
  using Registers = std::array<Zero, 16>;

  void Run(const IRListView& CurrentIR);

  // A value, by SSA id
  Zero Of(OrderedNodeWrapper Value) const {
    return Values[Value.ID().Value];
  }
  // The registers at the end of a block
  const Registers& AtEnd(const IROp_CodeBlock* Block) const {
    return Ends[Block->ID];
  }

  // The ZeroUpperBits argument of a 128-bit scalar insert the backend can write straight to its destination, or null
  static bool* DirectWriteFlag(IROp_Header* IROp);

private:
  Zero Result(IROp_Header* IROp, const Registers& Regs) const;

  FEX_CONFIG_OPT(CodegenCuts, CODEGENCUTS);

  // By block id
  fextl::vector<Registers> Starts;
  fextl::vector<Registers> Ends;
  // By SSA id. Values are local to their block.
  fextl::vector<Zero> Values;
};
} // namespace FEXCore::IR
