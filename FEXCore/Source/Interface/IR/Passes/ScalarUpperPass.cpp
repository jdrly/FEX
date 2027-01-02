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
#include "Interface/IR/Passes/ScalarUpper.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <FEXCore/Utils/Profiler.h>

#include <algorithm>

namespace FEXCore::IR {
namespace {
  using Zero = ScalarUpperAnalysis::Zero;
  constexpr auto Unknown = Zero::Unknown;
  constexpr auto From64 = Zero::From64;
  constexpr auto From32 = Zero::From32;

  // An operation that writes one element of Size and zeroes the rest
  Zero ZeroAbove(OpSize Size) {
    if (Size == OpSize::i8Bit || Size == OpSize::i16Bit || Size == OpSize::i32Bit) {
      return From32;
    }
    return Size == OpSize::i64Bit ? From64 : Unknown;
  }
} // namespace

bool* ScalarUpperAnalysis::DirectWriteFlag(IROp_Header* IROp) {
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

ScalarUpperAnalysis::Zero ScalarUpperAnalysis::Result(IROp_Header* IROp, const Registers& Regs) const {
  const auto Arg = [&](size_t i) {
    return Of(IROp->Args[i]);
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
    if (CodegenCuts() && IROp->Size == OpSize::i128Bit && IROp->ElementSize == OpSize::i32Bit && Op->DestIdx == 1) {
      return std::min(Arg(0), From64);
    }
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
  case OP_VANDN: return CodegenCuts() ? Arg(0) : Unknown;
  case OP_VOR:
  case OP_VXOR: return std::min(Arg(0), Arg(1));
  case OP_VZIP:
    if (CodegenCuts() && IROp->Size == OpSize::i128Bit && IROp->ElementSize == OpSize::i32Bit) {
      return std::min(Arg(0), Arg(1)) == From32 ? From64 : Unknown;
    }
    return Unknown;
  case OP_VSXTL: return CodegenCuts() && IROp->Size == OpSize::i128Bit && Arg(0) == From32 ? From64 : Unknown;
  case OP_VECTOR_STOF:
    if (CodegenCuts() && IROp->Size == OpSize::i128Bit && IROp->ElementSize == OpSize::i64Bit) {
      return std::min(Arg(0), From64);
    }
    return IROp->Size == OpSize::i128Bit && IROp->ElementSize == OpSize::i32Bit ? Arg(0) : Unknown;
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

void ScalarUpperAnalysis::Run(const IRListView& CurrentIR) {
  Starts.assign(CurrentIR.GetHeader()->BlockCount, {});
  Ends.assign(CurrentIR.GetHeader()->BlockCount, {});
  Values.assign(CurrentIR.GetSSACount(), Unknown);

  // Every block but an entry point starts with everything known, and its predecessors take away what they don't know
  bool First = true;
  for (auto [Block, IROp] : CurrentIR.GetBlocks()) {
    const auto* BlockOp = IROp->C<IROp_CodeBlock>();
    Starts[BlockOp->ID].fill(First || BlockOp->EntryPoint ? Unknown : From32);
    First = false;
  }

  bool Changed;
  const auto Meet = [&](OrderedNodeWrapper Successor, const Registers& Regs) {
    auto& In = Starts[CurrentIR.GetOp<IROp_CodeBlock>(Successor)->ID];
    for (size_t i = 0; i < In.size(); ++i) {
      if (Regs[i] < In[i]) {
        In[i] = Regs[i];
        Changed = true;
      }
    }
  };

  // The last round changes no block's start, so Values and Ends hold the solution
  do {
    Changed = false;
    for (auto [Block, BlockHeader] : CurrentIR.GetBlocks()) {
      const auto ID = BlockHeader->C<IROp_CodeBlock>()->ID;
      Registers Regs = Starts[ID];
      for (auto [Node, IROp] : CurrentIR.GetCode(Block)) {
        switch (IROp->Op) {
        case OP_STOREREGISTER: {
          const PhysicalRegister Reg(Node);
          if (Reg.AsRegClass() == RegClass::FPRFixed && Reg.Reg < Regs.size()) {
            Regs[Reg.Reg] = Of(IROp->Args[0]);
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
      Ends[ID] = Regs;
    }
  } while (Changed);
}

namespace {
  // Whether the kept bits are zero, given what is known of the operand they come from
  bool KeepsZero(const IROp_Header* IROp, Zero Destination) {
    return Destination >= (IROp->ElementSize == OpSize::i32Bit ? From32 : From64);
  }

  // An SSE scalar operation keeps its destination's bits above the element. An ARM one zeroes them, so without FEAT_AFP the
  // backend computes into a temporary and inserts the element. Where the bits that would be kept are zero, the ARM
  // instruction can write the destination itself, and every bit of the register is the same. This finds those operations.
  class ScalarUpper final : public Pass {
  public:
    void Run(IREmitter* IREmit) override;

  private:
    ScalarUpperAnalysis Analysis;
  };

  void ScalarUpper::Run(IREmitter* IREmit) {
    FEXCORE_PROFILE_SCOPED("PassManager::ScalarUpper");

    auto CurrentIR = IREmit->ViewIR();

    bool HasCandidate = false;
    for (auto [Block, _] : CurrentIR.GetBlocks()) {
      for (auto [Node, IROp] : CurrentIR.GetCode(Block)) {
        HasCandidate |= ScalarUpperAnalysis::DirectWriteFlag(IROp) != nullptr;
      }
    }
    if (!HasCandidate) {
      return;
    }

    Analysis.Run(CurrentIR);

    for (auto [Block, _] : CurrentIR.GetBlocks()) {
      for (auto [Node, IROp] : CurrentIR.GetCode(Block)) {
        if (bool* Flag = ScalarUpperAnalysis::DirectWriteFlag(IROp); Flag && KeepsZero(IROp, Analysis.Of(IROp->Args[0]))) {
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
