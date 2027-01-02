// SPDX-License-Identifier: MIT
/*
$info$
tags: ir|opts
desc: FEX_IFCONVERSION: turns a branch around moves of scalar floats into fcsel
$end_info$
*/

#include "Interface/IR/IR.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/PassManager.h"
#include "Interface/IR/Passes.h"
#include "Interface/IR/Passes/ScalarUpper.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/fextl/vector.h>

#include <algorithm>
#include <array>
#include <cstdint>

namespace FEXCore::IR {
namespace {
  using Zero = ScalarUpperAnalysis::Zero;

  // A select waits for its condition and both its values, and a predicted branch for none of them, so a long chain of
  // selects is slower than the branches. The limit holds for the selects of a straight line of code, and for those one
  // value goes through.
  constexpr uint32_t MaxSelects = 2;

  // Which value each xmm register has at the end of a path: the one a register had at the end of the head, or zero
  constexpr uint8_t ZeroVector = 16;
  using Moves = std::array<uint8_t, 16>;
  constexpr Moves NoMoves {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

  // A way from the head to the join
  struct Path {
    Ref Join;
    Ref Arm {};
    Moves Regs {NoMoves};
  };

  struct Candidate {
    Ref Head;
    Path True;
    Path False;
  };

  // The number of selects the values of the registers, and of the last float compare, went through
  struct Chains {
    std::array<uint8_t, 17> Regs {}; // ZeroVector is the last
    uint8_t Flags {};
  };

  struct BlockInfo {
    uint32_t Predecessors {};
    bool Passed {};
    // In the straight line of code before the block
    uint32_t Selects {};
    Chains Start;
  };

  // The head ends in a conditional jump whose sides both go to the join, straight or through an arm. An arm only moves xmm
  // registers, and only the head goes to it. Afterwards the head selects the registers' values and jumps to the join.
  //
  // fcsel copies the bits of one source, those of a NaN or a -0.0 too, and zeroes the rest of the register. That is the
  // whole value only where the rest of both sources is zero, so everything else keeps its branch.
  class IfConversion final : public Pass {
  public:
    void Run(IREmitter* IREmit) override;

  private:
    void FindCandidates(const IRListView& CurrentIR);
    Path Follow(const IRListView& CurrentIR, OrderedNodeWrapper Target);
    Chains TrackSelects(const IRListView& CurrentIR, Ref Block);
    void Convert(IREmitter* IREmit, const IRListView& CurrentIR, const Candidate& From, Chains& Chain);

    ScalarUpperAnalysis Analysis;
    fextl::vector<Candidate> Candidates;
    // By block id
    fextl::vector<BlockInfo> Blocks;
    // By SSA id: in Follow what a value of the arm is, in TrackSelects the number of selects it went through
    fextl::vector<uint8_t> Values;
  };

  NodeIterator::value_type GetExit(const IRListView& CurrentIR, Ref Block) {
    auto Exit = CurrentIR.at(CurrentIR.GetOp<IROp_CodeBlock>(Block)->Last);
    --Exit;
    return Exit();
  }

  template<typename F>
  void ForEachSuccessor(const IRListView& CurrentIR, Ref Block, F&& Fn) {
    const auto* ExitOp = GetExit(CurrentIR, Block).Header;
    if (ExitOp->Op == OP_JUMP) {
      Fn(CurrentIR.GetOp<IROp_CodeBlock>(ExitOp->C<IROp_Jump>()->TargetBlock));
    } else if (ExitOp->Op == OP_CONDJUMP) {
      Fn(CurrentIR.GetOp<IROp_CodeBlock>(ExitOp->C<IROp_CondJump>()->TrueBlock));
      Fn(CurrentIR.GetOp<IROp_CodeBlock>(ExitOp->C<IROp_CondJump>()->FalseBlock));
    }
  }

  // A target that isn't an arm is the join itself
  Path IfConversion::Follow(const IRListView& CurrentIR, OrderedNodeWrapper Target) {
    const Path Straight {.Join = CurrentIR.GetNode(Target)};
    const auto* BlockOp = CurrentIR.GetOp<IROp_CodeBlock>(Target);
    const auto& Info = Blocks[BlockOp->ID];
    // The unit's first block can have a single predecessor too, but that one comes after it
    if (Info.Predecessors != 1 || Info.Passed || BlockOp->EntryPoint || BlockOp->SuspendCheck) {
      return Straight;
    }

    Path Result {.Arm = Straight.Join};
    for (auto [Node, IROp] : CurrentIR.GetCode(Result.Arm)) {
      switch (IROp->Op) {
      case OP_BEGINBLOCK:
      case OP_ENDBLOCK:
      // No host code comes from these
      case OP_GUESTOPCODE:
      case OP_INVALIDATEFLAGS:
      case OP_INLINECONSTANT: break;
      case OP_LOADREGISTER: {
        const auto* Op = IROp->C<IROp_LoadRegister>();
        if (Op->Class != RegClass::FPR || Op->Reg >= Result.Regs.size() || IROp->Size != OpSize::i128Bit) {
          return Straight;
        }
        Values[CurrentIR.GetID(Node).Value] = Result.Regs[Op->Reg];
        break;
      }
      case OP_LOADNAMEDVECTORCONSTANT:
        if (IROp->C<IROp_LoadNamedVectorConstant>()->Constant != NamedVectorConstant::NAMED_VECTOR_ZERO) {
          return Straight;
        }
        Values[CurrentIR.GetID(Node).Value] = ZeroVector;
        break;
      case OP_STOREREGISTER: {
        const PhysicalRegister Reg(Node);
        if (Reg.AsRegClass() != RegClass::FPRFixed || Reg.Reg >= Result.Regs.size() || IROp->Size != OpSize::i128Bit) {
          return Straight;
        }
        Result.Regs[Reg.Reg] = Values[IROp->Args[0].ID().Value];
        break;
      }
      case OP_JUMP: Result.Join = CurrentIR.GetNode(IROp->C<IROp_Jump>()->TargetBlock); break;
      default: return Straight;
      }
    }
    return Result;
  }

  void IfConversion::FindCandidates(const IRListView& CurrentIR) {
    Candidates.clear();
    Blocks.assign(CurrentIR.GetHeader()->BlockCount, {});
    Values.assign(CurrentIR.GetSSACount(), 0);

    for (auto [Block, _] : CurrentIR.GetBlocks()) {
      ForEachSuccessor(CurrentIR, Block, [&](const IROp_CodeBlock* Successor) { ++Blocks[Successor->ID].Predecessors; });
    }

    for (auto [Block, BlockHeader] : CurrentIR.GetBlocks()) {
      Blocks[BlockHeader->C<IROp_CodeBlock>()->ID].Passed = true;
      const auto* ExitOp = GetExit(CurrentIR, Block).Header;
      if (ExitOp->Op != OP_CONDJUMP) {
        continue;
      }
      const auto True = Follow(CurrentIR, ExitOp->C<IROp_CondJump>()->TrueBlock);
      const auto False = Follow(CurrentIR, ExitOp->C<IROp_CondJump>()->FalseBlock);
      // A jump back polls for a suspend, which would run the branch again after the moves
      if (True.Join == False.Join && True.Regs != False.Regs && !Blocks[CurrentIR.GetOp<IROp_CodeBlock>(True.Join)->ID].Passed) {
        Candidates.push_back({Block, True, False});
      }
    }
  }

  Chains IfConversion::TrackSelects(const IRListView& CurrentIR, Ref Block) {
    Chains Chain = Blocks[CurrentIR.GetOp<IROp_CodeBlock>(Block)->ID].Start;
    for (auto [Node, IROp] : CurrentIR.GetCode(Block)) {
      uint8_t Length = 0;
      for (int i = 0; i < IR::GetRAArgs(IROp->Op); ++i) {
        if (!IROp->Args[i].IsInvalid()) {
          Length = std::max(Length, Values[IROp->Args[i].ID().Value]);
        }
      }

      if (IROp->Op == OP_LOADREGISTER) {
        const auto* Op = IROp->C<IROp_LoadRegister>();
        Length = Op->Class == RegClass::FPR && Op->Reg < ZeroVector ? Chain.Regs[Op->Reg] : 0;
      } else if (IROp->Op == OP_STOREREGISTER) {
        const PhysicalRegister Reg(Node);
        if (Reg.AsRegClass() == RegClass::FPRFixed && Reg.Reg < ZeroVector) {
          Chain.Regs[Reg.Reg] = Length;
        }
      } else if (IROp->Op == OP_FCMP) {
        Chain.Flags = Length;
      }
      Values[CurrentIR.GetID(Node).Value] = Length;
    }
    return Chain;
  }

  void IfConversion::Convert(IREmitter* IREmit, const IRListView& CurrentIR, const Candidate& From, Chains& Chain) {
    const auto& [Head, True, False] = From;
    const auto* HeadOp = CurrentIR.GetOp<IROp_CodeBlock>(Head);
    const auto* JoinOp = CurrentIR.GetOp<IROp_CodeBlock>(True.Join);
    const auto [Exit, ExitOp] = GetExit(CurrentIR, Head);
    const auto* Branch = ExitOp->C<IROp_CondJump>();

    // Without the flags in NZCV, a test has to write them
    if (!Branch->FromNZCV && JoinOp->HostFlagsLive) {
      return;
    }

    const auto& Known = Analysis.AtEnd(HeadOp);
    const auto ZeroAbove = [&](uint8_t Source) {
      return Source == ZeroVector ? Zero::From32 : Known[Source];
    };

    const uint8_t Condition = Branch->FromNZCV ? Chain.Flags : Values[Branch->Cmp1.ID().Value];
    uint32_t Selects = Blocks[HeadOp->ID].Selects;
    Chains After = Chain;
    for (size_t i = 0; i < NoMoves.size(); ++i) {
      const auto T = True.Regs[i];
      const auto F = False.Regs[i];
      if (T == F) {
        After.Regs[i] = Chain.Regs[T];
        continue;
      }
      After.Regs[i] = 1 + std::max({Condition, Chain.Regs[T], Chain.Regs[F]});
      if (std::min(ZeroAbove(T), ZeroAbove(F)) == Zero::Unknown || ++Selects > MaxSelects || After.Regs[i] > MaxSelects) {
        return;
      }
    }

    IREmit->SetWriteCursorBefore(Exit);

    auto Cond = Branch->Cond;
    if (!Branch->FromNZCV) {
      Ref Value = CurrentIR.GetNode(Branch->Cmp1);
      if (Cond == CondClass::TSTZ || Cond == CondClass::TSTNZ) {
        const auto Bit = CurrentIR.GetOp<IROp_InlineConstant>(Branch->Cmp2)->Constant;
        IREmit->_TestNZ(OpSize::i64Bit, Value, IREmit->_InlineConstant(1ULL << Bit));
      } else {
        // Without a size, a jump compares 64 bits
        const auto Size = Branch->CompareSize == OpSize::iInvalid ? OpSize::i64Bit : Branch->CompareSize;
        IREmit->_TestNZ(Size, Value, Value);
      }
      Cond = Cond == CondClass::EQ || Cond == CondClass::TSTZ ? CondClass::EQ : CondClass::NEQ;
    }

    // Every source is loaded before a register changes, and once: two loads of a register cost a copy
    std::array<Ref, 17> Loaded {};
    const auto Load = [&](uint8_t Source) {
      if (!Loaded[Source]) {
        Loaded[Source] = Source == ZeroVector ?
                           IREmit->_LoadNamedVectorConstant(OpSize::i128Bit, NamedVectorConstant::NAMED_VECTOR_ZERO).Node :
                           IREmit->_LoadRegister(Source, RegClass::FPR, OpSize::i128Bit).Node;
      }
      return Loaded[Source];
    };
    std::array<Ref, 16> Results {};
    for (size_t i = 0; i < Results.size(); ++i) {
      const auto T = True.Regs[i];
      const auto F = False.Regs[i];
      if (T != F) {
        const auto Size = std::min(ZeroAbove(T), ZeroAbove(F)) == Zero::From32 ? OpSize::i32Bit : OpSize::i64Bit;
        Ref TrueVal = Load(T);
        Results[i] = IREmit->_NZCVSelectV(Size, Cond, TrueVal, Load(F));
      } else if (T != i) {
        Results[i] = Load(T);
      }
    }
    for (size_t i = 0; i < Results.size(); ++i) {
      if (Results[i]) {
        Ref Store = IREmit->_StoreRegister(Results[i], OpSize::i128Bit);
        Store->Reg = PhysicalRegister(RegClass::FPRFixed, i).Raw;
      }
    }
    IREmit->_Jump(True.Join);
    IREmit->Remove(Exit);

    for (Ref Arm : {True.Arm, False.Arm}) {
      if (Arm) {
        IREmit->RemoveCodeBlock(Arm);
      }
    }

    Chain = After;
    auto& Join = Blocks[JoinOp->ID];
    if (--Join.Predecessors == 1) {
      Join.Selects = Selects;
    }
  }

  void IfConversion::Run(IREmitter* IREmit) {
    FEXCORE_PROFILE_SCOPED("PassManager::IfConversion");

    auto CurrentIR = IREmit->ViewIR();
    FindCandidates(CurrentIR);
    if (Candidates.empty()) {
      return;
    }

    Analysis.Run(CurrentIR);

    auto Next = Candidates.begin();
    for (auto [Block, _] : CurrentIR.GetBlocks()) {
      auto Chain = TrackSelects(CurrentIR, Block);
      if (Next != Candidates.end() && Next->Head == Block) {
        Convert(IREmit, CurrentIR, *Next++, Chain);
      }
      ForEachSuccessor(CurrentIR, Block, [&](const IROp_CodeBlock* Successor) {
        auto& Start = Blocks[Successor->ID].Start;
        for (size_t i = 0; i < Start.Regs.size(); ++i) {
          Start.Regs[i] = std::max(Start.Regs[i], Chain.Regs[i]);
        }
        Start.Flags = std::max(Start.Flags, Chain.Flags);
      });
    }
  }
} // namespace

fextl::unique_ptr<Pass> CreateIfConversionPass() {
  return fextl::make_unique<IfConversion>();
}
} // namespace FEXCore::IR
