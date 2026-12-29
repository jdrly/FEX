// SPDX-License-Identifier: MIT
/*
$info$
tags: ir|opts
desc: FEX_SCALARUPPER: finds the scalar SSE operations whose destination is zero above the element
$end_info$
*/

#include "Interface/IR/IR.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/PassManager.h"
#include "Interface/IR/Passes.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/fextl/vector.h>

#include <algorithm>
#include <array>
#include <cstdint>

namespace FEXCore::IR {
namespace {
  // An SSE scalar operation keeps its destination's bits above the element. An ARM one zeroes them, so without FEAT_AFP the
  // backend computes into a temporary and inserts the element. Where the bits that would be kept are zero, the ARM
  // instruction can write the destination itself, and every bit of the register is the same.
  //
  // This finds those operations. It is a forward dataflow over the 16 xmm registers that assumes nothing at an entry
  // point, a call's return site included, so it relies on no calling convention.

  // Which bits up to 127 are known to be zero. The order is that of the lattice.
  enum Zero : uint8_t {
    Unknown = 0,
    From64 = 1, // Bits 64 to 127
    From32 = 2, // Bits 32 to 127
  };
  using Registers = std::array<Zero, 16>;

  // An operation that writes one element of Size and zeroes the rest
  Zero ZeroAbove(OpSize Size) {
    if (Size == OpSize::i8Bit || Size == OpSize::i16Bit || Size == OpSize::i32Bit) {
      return From32;
    }
    return Size == OpSize::i64Bit ? From64 : Unknown;
  }

  // The ZeroUpperBits argument of a 128-bit scalar insert the backend can write straight to its destination, or null
  bool* DirectWriteFlag(IROp_Header* IROp) {
    if (IROp->Size != OpSize::i128Bit || (IROp->ElementSize != OpSize::i32Bit && IROp->ElementSize != OpSize::i64Bit)) {
      return nullptr;
    }
    switch (IROp->Op) {
    case OP_VFADDSCALARINSERT: return &IROp->CW<IROp_VFAddScalarInsert>()->ZeroUpperBits;
    case OP_VFSUBSCALARINSERT: return &IROp->CW<IROp_VFSubScalarInsert>()->ZeroUpperBits;
    case OP_VFMULSCALARINSERT: return &IROp->CW<IROp_VFMulScalarInsert>()->ZeroUpperBits;
    case OP_VFDIVSCALARINSERT: return &IROp->CW<IROp_VFDivScalarInsert>()->ZeroUpperBits;
    case OP_VFMINSCALARINSERT: return &IROp->CW<IROp_VFMinScalarInsert>()->ZeroUpperBits;
    case OP_VFMAXSCALARINSERT: return &IROp->CW<IROp_VFMaxScalarInsert>()->ZeroUpperBits;
    case OP_VFSQRTSCALARINSERT: return &IROp->CW<IROp_VFSqrtScalarInsert>()->ZeroUpperBits;
    case OP_VFRSQRTSCALARINSERT: return &IROp->CW<IROp_VFRSqrtScalarInsert>()->ZeroUpperBits;
    case OP_VFRECPSCALARINSERT: return &IROp->CW<IROp_VFRecpScalarInsert>()->ZeroUpperBits;
    case OP_VFTOFSCALARINSERT: return &IROp->CW<IROp_VFToFScalarInsert>()->ZeroUpperBits;
    case OP_VSTOFGPRINSERT: return &IROp->CW<IROp_VSToFGPRInsert>()->ZeroUpperBits;
    case OP_VFTOISCALARINSERT: return &IROp->CW<IROp_VFToIScalarInsert>()->ZeroUpperBits;
    case OP_VSTOFVECTORINSERT: {
      auto* Op = IROp->CW<IROp_VSToFVectorInsert>();
      return Op->HasTwoElements ? nullptr : &Op->ZeroUpperBits;
    }
    case OP_VFCMPSCALARINSERT: {
      // The other comparisons take several instructions and insert their result themselves
      auto* Op = IROp->CW<IROp_VFCMPScalarInsert>();
      return Op->Op == FloatCompareOp::EQ || Op->Op == FloatCompareOp::LT || Op->Op == FloatCompareOp::LE ? &Op->ZeroUpperBits : nullptr;
    }
    default: return nullptr;
    }
  }

  // Whether the kept bits are zero, given what is known of the operand they come from
  bool KeepsZero(const IROp_Header* IROp, Zero Destination) {
    return Destination >= (IROp->ElementSize == OpSize::i32Bit ? From32 : From64);
  }

  class ScalarUpper final : public Pass {
  public:
    void Run(IREmitter* IREmit) override;

  private:
    Zero Result(IROp_Header* IROp, const Registers& Regs) const;

    // What is known at the start of each block, by block id
    fextl::vector<Registers> Blocks;
    // By SSA id. Values are local to their block.
    fextl::vector<Zero> Values;
  };

  Zero ScalarUpper::Result(IROp_Header* IROp, const Registers& Regs) const {
    const auto Arg = [&](size_t i) {
      return Values[IROp->Args[i].ID().Value];
    };
    if (DirectWriteFlag(IROp)) {
      return IROp->ElementSize == OpSize::i32Bit ? Arg(0) : std::min(Arg(0), From64);
    }

    switch (IROp->Op) {
    case OP_LOADREGISTER: {
      const auto* Op = IROp->C<IROp_LoadRegister>();
      return Op->Class == RegClass::FPR && Op->Reg < Regs.size() ? Regs[Op->Reg] : Unknown;
    }
    case OP_LOADMEM: return IROp->C<IROp_LoadMem>()->Class == RegClass::FPR ? ZeroAbove(IROp->Size) : Unknown;
    case OP_LOADMEMTSO: return IROp->C<IROp_LoadMemTSO>()->Class == RegClass::FPR ? ZeroAbove(IROp->Size) : Unknown;
    case OP_VCASTFROMGPR: return ZeroAbove(IROp->ElementSize);
    case OP_VMOV: return std::max(Arg(0), ZeroAbove(IROp->Size));
    case OP_FLOAT_FTOF:
    case OP_FLOAT_FROMGPR_S: return ZeroAbove(IROp->Size);
    case OP_LOADNAMEDVECTORCONSTANT:
      return IROp->C<IROp_LoadNamedVectorConstant>()->Constant == NamedVectorConstant::NAMED_VECTOR_ZERO ? From32 : Unknown;
    case OP_VINSELEMENT: {
      const auto* Op = IROp->C<IROp_VInsElement>();
      if (IROp->Size != OpSize::i128Bit || Op->DestIdx != 0) {
        return Unknown;
      }
      if (IROp->ElementSize == OpSize::i32Bit) {
        return Arg(0);
      }
      if (IROp->ElementSize == OpSize::i64Bit && Arg(0) != Unknown) {
        return Op->SrcIdx == 0 && Arg(1) == From32 ? From32 : From64;
      }
      return Unknown;
    }
    case OP_VAND: return std::max(Arg(0), Arg(1));
    case OP_VOR:
    case OP_VXOR: return std::min(Arg(0), Arg(1));
    case OP_VECTOR_STOF: return IROp->Size == OpSize::i128Bit && IROp->ElementSize == OpSize::i32Bit ? Arg(0) : Unknown;
    case OP_VECTOR_FTOF: {
      // cvtps2pd and cvtpd2ps
      const auto SrcElementSize = IROp->C<IROp_Vector_FToF>()->SrcElementSize;
      if (IROp->Size == OpSize::i128Bit && IROp->ElementSize == OpSize::i64Bit && SrcElementSize == OpSize::i32Bit) {
        return Arg(0) == From32 ? From64 : Unknown;
      }
      return Unknown;
    }
    default: return Unknown;
    }
  }

  void ScalarUpper::Run(IREmitter* IREmit) {
    FEXCORE_PROFILE_SCOPED("PassManager::ScalarUpper");

    auto CurrentIR = IREmit->ViewIR();

    bool HasCandidate = false;
    for (auto [Block, _] : CurrentIR.GetBlocks()) {
      for (auto [Node, IROp] : CurrentIR.GetCode(Block)) {
        HasCandidate |= DirectWriteFlag(IROp) != nullptr;
      }
    }
    if (!HasCandidate) {
      return;
    }

    Blocks.assign(CurrentIR.GetHeader()->BlockCount, {});
    Values.assign(CurrentIR.GetSSACount(), Unknown);

    // Every block but an entry point starts with everything known, and its predecessors take away what they don't know
    bool First = true;
    for (auto [Block, IROp] : CurrentIR.GetBlocks()) {
      const auto* BlockOp = IROp->C<IROp_CodeBlock>();
      Blocks[BlockOp->ID].fill(First || BlockOp->EntryPoint ? Unknown : From32);
      First = false;
    }

    bool Changed;
    const auto Meet = [&](OrderedNodeWrapper Successor, const Registers& Regs) {
      auto& In = Blocks[CurrentIR.GetOp<IROp_CodeBlock>(Successor)->ID];
      for (size_t i = 0; i < In.size(); ++i) {
        if (Regs[i] < In[i]) {
          In[i] = Regs[i];
          Changed = true;
        }
      }
    };

    do {
      Changed = false;
      for (auto [Block, BlockHeader] : CurrentIR.GetBlocks()) {
        Registers Regs = Blocks[BlockHeader->C<IROp_CodeBlock>()->ID];
        for (auto [Node, IROp] : CurrentIR.GetCode(Block)) {
          switch (IROp->Op) {
          case OP_STOREREGISTER: {
            const PhysicalRegister Reg(Node);
            if (Reg.AsRegClass() == RegClass::FPRFixed && Reg.Reg < Regs.size()) {
              Regs[Reg.Reg] = Values[IROp->Args[0].ID().Value];
            }
            break;
          }
          case OP_THUNK:
          case OP_NATIVELEAFCALL:
            // Comes back with the guest registers host code left. No other operation that hands them out returns here.
            Regs.fill(Unknown);
            break;
          case OP_JUMP: Meet(IROp->C<IROp_Jump>()->TargetBlock, Regs); break;
          case OP_CONDJUMP: {
            const auto* Op = IROp->C<IROp_CondJump>();
            Meet(Op->TrueBlock, Regs);
            Meet(Op->FalseBlock, Regs);
            break;
          }
          default: Values[CurrentIR.GetID(Node).Value] = Result(IROp, Regs); break;
          }
        }
      }
    } while (Changed);

    // The last round changed no block's start, so Values holds the solution
    for (auto [Block, _] : CurrentIR.GetBlocks()) {
      for (auto [Node, IROp] : CurrentIR.GetCode(Block)) {
        if (bool* Flag = DirectWriteFlag(IROp); Flag && KeepsZero(IROp, Values[IROp->Args[0].ID().Value])) {
          *Flag = true;
        }
      }
    }
  }
} // namespace

fextl::unique_ptr<Pass> CreateScalarUpperPass() {
  return fextl::make_unique<ScalarUpper>();
}
} // namespace FEXCore::IR
