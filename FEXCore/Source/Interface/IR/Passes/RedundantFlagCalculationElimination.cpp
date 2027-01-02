// SPDX-License-Identifier: MIT
/*
$info$
tags: ir|opts
$end_info$
*/

#include "Interface/IR/IR.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/Passes.h"
#include "Interface/IR/Passes/ScalarUpper.h"
#include "Interface/IR/PassManager.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/fextl/deque.h>
#include <FEXCore/fextl/vector.h>

#include <bit>
#include <optional>

// Flag bit flags
#define FLAG_V (1U << 0)
#define FLAG_C (1U << 1)
#define FLAG_Z (1U << 2)
#define FLAG_N (1U << 3)
#define FLAG_P (1U << 4)
#define FLAG_A (1U << 5)

#define FLAG_ZCV (FLAG_Z | FLAG_C | FLAG_V)
#define FLAG_NZCV (FLAG_N | FLAG_ZCV)
#define FLAG_ALL (FLAG_NZCV | FLAG_A | FLAG_P)

namespace FEXCore::IR {

struct FlagInfoUnpacked {
  // Set of flags read by the instruction.
  unsigned Read;

  // Set of flags written by the instruction. Happens AFTER the reads.
  unsigned Write;

  // If true, the instruction can be be eliminated if its flag writes can all be
  // eliminated.
  bool CanEliminate;

  // If set, the opcode can be replaced with Replacement if its flag writes can
  // all be eliminated, or ReplacementNoWrite if its register write can be
  // eliminated.
  IROps Replacement;
  IROps ReplacementNoWrite;

  // Needs speical handling
  bool Special;
};

struct FlagInfo {
  uint64_t Raw;

  static constexpr struct FlagInfo Pack(struct FlagInfoUnpacked F) {
    uint64_t R = F.Read | (F.Write << 8) | (F.CanEliminate << 16) | (((uint64_t)F.Replacement) << 32) |
                 ((uint64_t)F.ReplacementNoWrite << 48) | (F.Special ? (1ull << 63) : 0);
    return {.Raw = R};
  }

  bool Trivial() const {
    return Raw == 0;
  }

  unsigned Read() const {
    return Bits(0, 8);
  }

  unsigned Write() const {
    return Bits(8, 8);
  }

  bool CanEliminate() const {
    return Bits(16, 1);
  }

  bool Special() const {
    return Bits(63, 1);
  }

  IROps Replacement() const {
    return (IROps)Bits(32, 16);
  }

  IROps ReplacementNoWrite() const {
    return (IROps)Bits(48, 16);
  }

private:
  unsigned Bits(unsigned Start, unsigned Count) const {
    return (Raw >> Start) & ((1u << Count) - 1);
  }
};

struct BlockInfo {
  fextl::vector<uint32_t> Predecessors;
  Ref Node;
  uint8_t Flags;
  bool InWorklist;
};

struct ControlFlowGraph {
  fextl::vector<BlockInfo> BlockMap;
  IRListView& IR;

  void Init(fextl::deque<uint32_t>& Worklist, uint32_t BlockCount) {
    BlockMap.resize(BlockCount);

    for (unsigned ID = 0; ID < BlockCount; ++ID) {
      // Add the block with conservative flags and already in the worklist.
      auto Info = BlockInfo {{}, nullptr, FLAG_ALL, true};

      // Add some initial capacity
      Info.Predecessors.reserve(2);

      BlockMap[ID] = std::move(Info);
      Worklist.push_back(ID);
    }
  }

  BlockInfo* Get(uint32_t Block) {
    return &BlockMap[Block];
  }

  BlockInfo* Get(IROp_CodeBlock* Block) {
    return &BlockMap[Block->ID];
  }

  BlockInfo* Get(OrderedNodeWrapper Block) {
    return Get(IR.GetOp<IR::IROp_CodeBlock>(Block));
  }

  void RecordEdge(uint32_t From, OrderedNodeWrapper To) {
    auto Info = Get(To);
    Info->Predecessors.push_back(From);
  }

  void AddWorklist(fextl::deque<uint32_t>& Worklist, uint32_t Block) {
    auto Info = Get(Block);
    if (!Info->InWorklist) {
      Info->InWorklist = true;
      Worklist.push_front(Block);
    }
  }
};

// Per-node state of one ProcessBlock call in SolveFromNothingLive, valid where
// Gen == Run (values are block local). Seen/NeedPA collect the RMIF/BFE users
// of each LoadNZCV. A dry run tracks removals in Uses instead of the IR.
struct APFLGScratch {
  fextl::vector<uint32_t> Gen;
  fextl::vector<uint32_t> Uses;
  fextl::vector<uint32_t> Seen;
  fextl::vector<uint8_t> NeedPA;
  uint32_t Run = 0;
  // A kept StoreAPFLG writes back PF/AF its block read, before an in-unit branch.
  bool WriteBack = false;
};

class DeadFlagCalculationEliminination final : public FEXCore::IR::Pass {
public:
  DeadFlagCalculationEliminination(bool APFLG, bool BackEdgesPoll)
    : APFLG {APFLG}
    , BackEdgesPoll {BackEdgesPoll} { }

  void Run(IREmitter* IREmit) override;

private:
  template<bool kAPFLG>
  [[gnu::always_inline]] FlagInfo Classify(IROp_Header* Node);
  unsigned FlagsForCondClassType(CondClass Cond);
  template<bool kDryRun>
  [[gnu::always_inline]] bool EliminateDeadCode(IREmitter* IREmit, IRListView& CurrentIR, Ref CodeNode, IROp_Header* IROp);
  void FoldBranch(IREmitter* IREmit, IRListView& CurrentIR, IROp_CondJump* Op, Ref CodeNode, bool Polls);
  void FoldAndBitTest(IREmitter* IREmit, IRListView& CurrentIR, IROp_CondJump* Op, Ref ExitNode);
  CondClass X86ToArmFloatCond(CondClass X86);
  // kSolve: SolveFromNothingLive, which also narrows LoadNZCV reads and, with
  // kDryRun, computes the result without changing the IR (APFLG only).
  template<bool kAPFLG, bool kSolve, bool kDryRun>
  bool ProcessBlock(IREmitter* IREmit, IRListView& CurrentIR, Ref Block, ControlFlowGraph& CFG);
  void SolveFromNothingLive(IREmitter* IREmit, IRListView& CurrentIR, ControlFlowGraph& CFG);
  bool IsPFAFWriteBack(IRListView& CurrentIR, IROp_Header* IROp);
  void OptimizeParity(IREmitter* IREmit, IRListView& CurrentIR, ControlFlowGraph& CFG);
  void PropagateCopies(IREmitter* IREmit, IRListView& CurrentIR);

  // Apple APFLG: x86 PF/AF are host NZCV bits 26/27, which every host flag
  // write also writes (computing or clobbering them).
  const bool APFLG;
  // Whether a branch back in the code checks for a suspend (Mach9 0.9.0).
  const bool BackEdgesPoll;
  [[gnu::always_inline]] FlagInfo ClassifyAPFLG(IROp_Header* IROp, FlagInfo Info);
  FlagInfo ClassifySpecial(IROp_Header* IROp);

  APFLGScratch Scratch;
  [[gnu::always_inline]] void Touch(uint32_t ID, Ref Node);
  template<bool kDryRun>
  [[gnu::always_inline]] uint32_t Uses(IRListView& CurrentIR, Ref Node);
  template<bool kDryRun>
  [[gnu::always_inline]] void RemoveNode(IREmitter* IREmit, IRListView& CurrentIR, Ref Node, IROp_Header* IROp);
  void NoteLoadNZCVUses(IRListView& CurrentIR, IROp_Header* IROp);

  // GW2 on Mac (jdrly/gw2-on-mac#395, #454, #455)
  FEX_CONFIG_OPT(FoldBranchPastMarkers, FOLDBRANCHPASTMARKERS);
  FEX_CONFIG_OPT(BitTestFold, BITTESTFOLD);
  FEX_CONFIG_OPT(CopyProp, COPYPROP);
  FEX_CONFIG_OPT(CodegenCuts, CODEGENCUTS);
};

unsigned DeadFlagCalculationEliminination::FlagsForCondClassType(CondClass Cond) {
  switch (Cond) {
  case CondClass::AL: return 0;

  case CondClass::MI:
  case CondClass::PL: return FLAG_N;

  case CondClass::EQ:
  case CondClass::NEQ: return FLAG_Z;

  case CondClass::UGE:
  case CondClass::ULT: return FLAG_C;

  case CondClass::VS:
  case CondClass::VC:
  case CondClass::FU:
  case CondClass::FNU: return FLAG_V;

  case CondClass::UGT:
  case CondClass::ULE: return FLAG_Z | FLAG_C;

  case CondClass::SGE:
  case CondClass::SLT:
  case CondClass::FLU:
  case CondClass::FGE: return FLAG_N | FLAG_V;

  case CondClass::SGT:
  case CondClass::SLE:
  case CondClass::FLEU:
  case CondClass::FGT: return FLAG_N | FLAG_Z | FLAG_V;

  default: LOGMAN_THROW_A_FMT(false, "unknown cond class type"); return FLAG_NZCV;
  }
}

static constexpr FlagInfo ClassifyConst(IROps Op) {
  switch (Op) {
  case OP_ANDWITHFLAGS:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .Replacement = OP_AND,
      .ReplacementNoWrite = OP_TESTNZ,
    });

  case OP_ADDWITHFLAGS:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .Replacement = OP_ADD,
      .ReplacementNoWrite = OP_ADDNZCV,
    });

  case OP_SUBWITHFLAGS:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .Replacement = OP_SUB,
      .ReplacementNoWrite = OP_SUBNZCV,
    });

  case OP_ADCWITHFLAGS:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .Replacement = OP_ADC,
      .ReplacementNoWrite = OP_ADCNZCV,
    });

  case OP_ADCZEROWITHFLAGS:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .Replacement = OP_ADCZERO,
    });

  case OP_SBBWITHFLAGS:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .Replacement = OP_SBB,
      .ReplacementNoWrite = OP_SBBNZCV,
    });

  case OP_SHIFTFLAGS:
    // _ShiftFlags conditionally sets NZCV+PF, which we model here as a
    // read-modify-write. Logically, it also conditionally makes AF undefined,
    // which we model by omitting AF from both Read and Write sets (since
    // "cond ? AF : undef" may be optimized to "AF").
    return FlagInfo::Pack({
      .Read = FLAG_NZCV | FLAG_P,
      .Write = FLAG_NZCV | FLAG_P,
      .CanEliminate = true,
    });

  case OP_ROTATEFLAGS:
    // _RotateFlags conditionally sets CV, again modeled as RMW.
    return FlagInfo::Pack({
      .Read = FLAG_C | FLAG_V,
      .Write = FLAG_C | FLAG_V,
      .CanEliminate = true,
    });

  case OP_NATIVELEAFCALL:
  case OP_RDRAND: return FlagInfo::Pack({.Write = FLAG_NZCV});

  case OP_ADDNZCV:
  case OP_SUBNZCV:
  case OP_TESTNZ:
  case OP_FCMP:
  case OP_X87PCCMP:
  case OP_STORENZCV:
    return FlagInfo::Pack({
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });

  case OP_AXFLAG:
    // Per the Arm spec, axflag reads Z/V/C but not N. It writes all flags.
    return FlagInfo::Pack({
      .Read = FLAG_ZCV,
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });

  case OP_CMPPAIRZ:
    return FlagInfo::Pack({
      .Write = FLAG_Z,
      .CanEliminate = true,
    });

  case OP_CARRYINVERT:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_C,
      .CanEliminate = true,
    });

  case OP_SETSMALLNZV:
    return FlagInfo::Pack({
      .Write = FLAG_N | FLAG_Z | FLAG_V,
      .CanEliminate = true,
    });

  case OP_LOADNZCV:
  case OP_LOADNZCVONLY: return FlagInfo::Pack({.Read = FLAG_NZCV});

  case OP_ADC:
  case OP_ADCZERO:
  case OP_SBB: return FlagInfo::Pack({.Read = FLAG_C});

  case OP_ADCNZCV:
  case OP_SBBNZCV:
    return FlagInfo::Pack({
      .Read = FLAG_C,
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });

  case OP_LOADPF: return FlagInfo::Pack({.Read = FLAG_P});
  case OP_LOADAF: return FlagInfo::Pack({.Read = FLAG_A});
  case OP_STOREPF: return FlagInfo::Pack({.Write = FLAG_P, .CanEliminate = true});
  case OP_STOREAF: return FlagInfo::Pack({.Write = FLAG_A, .CanEliminate = true});

  case OP_NZCVSELECT:
  case OP_NZCVSELECTV:
  case OP_NZCVSELECTINCREMENT:
  case OP_NEG:
  case OP_CONDJUMP:
  case OP_CONDSUBNZCV:
  case OP_CONDADDNZCV:
  case OP_RMIFNZCV:
  case OP_STOREAPFLG:
  case OP_INVALIDATEFLAGS: return FlagInfo::Pack({.Special = true});

  case OP_APFLGFROMCOMPARE:
    // Writes only PF/AF and keeps NZCV, so it goes when they are dead.
    return FlagInfo::Pack({
      .Write = FLAG_P | FLAG_A,
      .CanEliminate = true,
    });
  default: return FlagInfo::Pack({});
  }
}

constexpr auto FlagInfos = [] {
  std::array<FlagInfo, OP_LAST> ret = {};

  for (unsigned i = 0; i < OP_LAST; ++i) {
    ret[i] = ClassifyConst(IROps(i));
  }

  return ret;
}();

FlagInfo DeadFlagCalculationEliminination::ClassifyAPFLG(IROp_Header* IROp, FlagInfo Info) {
  unsigned Read = Info.Read();
  unsigned Write = Info.Write();

  switch (IROp->Op) {
  case OP_RMIFNZCV:
  case OP_CARRYINVERT:
  case OP_ROTATEFLAGS:
  case OP_CMPPAIRZ:
    // RMIF/CFINV keep bits 26/27; CmpPairZ restores them.
    return Info;

  case OP_LOADNZCV: Read |= FLAG_P | FLAG_A; break;

  case OP_CONDADDNZCV:
  case OP_CONDSUBNZCV:
  case OP_SHIFTFLAGS:
    // Conditionally computes PF/AF, else keeps them.
    Read |= FLAG_P | FLAG_A;
    Write |= FLAG_P | FLAG_A;
    break;

  default:
    if (Write & FLAG_NZCV) {
      Write |= FLAG_P | FLAG_A;
    }
    break;
  }

  if (Read == Info.Read() && Write == Info.Write()) {
    return Info;
  }

  return FlagInfo::Pack({
    .Read = Read,
    .Write = Write,
    .CanEliminate = Info.CanEliminate(),
    .Replacement = Info.Replacement(),
    .ReplacementNoWrite = Info.ReplacementNoWrite(),
  });
}

template<bool kAPFLG>
FlagInfo DeadFlagCalculationEliminination::Classify(IROp_Header* IROp) {
  FlagInfo Info = FlagInfos[IROp->Op];
  if (!Info.Special()) {
    return kAPFLG ? ClassifyAPFLG(IROp, Info) : Info;
  }

  Info = ClassifySpecial(IROp);
  return kAPFLG ? ClassifyAPFLG(IROp, Info) : Info;
}

FlagInfo DeadFlagCalculationEliminination::ClassifySpecial(IROp_Header* IROp) {

  switch (IROp->Op) {
  case OP_NZCVSELECT:
  case OP_NZCVSELECTINCREMENT: {
    auto Op = IROp->C<IR::IROp_NZCVSelect>();
    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_NZCVSELECTV: {
    auto Op = IROp->C<IR::IROp_NZCVSelectV>();
    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_NEG: {
    auto Op = IROp->C<IR::IROp_Neg>();
    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_CONDJUMP: {
    auto Op = IROp->C<IR::IROp_CondJump>();
    if (!Op->FromNZCV) {
      return FlagInfo::Pack({});
    }

    return FlagInfo::Pack({.Read = FlagsForCondClassType(Op->Cond)});
  }

  case OP_CONDSUBNZCV:
  case OP_CONDADDNZCV: {
    auto Op = IROp->C<IR::IROp_CondAddNZCV>();
    return FlagInfo::Pack({
      .Read = FlagsForCondClassType(Op->Cond),
      .Write = FLAG_NZCV,
      .CanEliminate = true,
    });
  }

  case OP_RMIFNZCV: {
    auto Op = IROp->C<IR::IROp_RmifNZCV>();

    static_assert(FLAG_N == (1 << 3), "rmif mask lines up with our bits");
    static_assert(FLAG_Z == (1 << 2), "rmif mask lines up with our bits");
    static_assert(FLAG_C == (1 << 1), "rmif mask lines up with our bits");
    static_assert(FLAG_V == (1 << 0), "rmif mask lines up with our bits");

    return FlagInfo::Pack({
      .Write = Op->Mask,
      .CanEliminate = true,
    });
  }

  case OP_INVALIDATEFLAGS: {
    auto Op = IROp->C<IR::IROp_InvalidateFlags>();
    unsigned Flags = 0;

    // TODO: Make this translation less silly
    if (Op->Flags & (1u << X86State::RFLAG_SF_RAW_LOC)) {
      Flags |= FLAG_N;
    }

    if (Op->Flags & (1u << X86State::RFLAG_ZF_RAW_LOC)) {
      Flags |= FLAG_Z;
    }

    if (Op->Flags & (1u << X86State::RFLAG_CF_RAW_LOC)) {
      Flags |= FLAG_C;
    }

    if (Op->Flags & (1u << X86State::RFLAG_OF_RAW_LOC)) {
      Flags |= FLAG_V;
    }

    if (Op->Flags & (1u << X86State::RFLAG_PF_RAW_LOC)) {
      Flags |= FLAG_P;
    }

    if (Op->Flags & (1u << X86State::RFLAG_AF_RAW_LOC)) {
      Flags |= FLAG_A;
    }

    // The mental model of InvalidateFlags is writing undefined values to all
    // of the selected flags, allowing the write-after-write optimizations to
    // optimize invalidate-after-write for free.
    return FlagInfo::Pack({
      .Write = Flags,
      .CanEliminate = true,
    });
  }

  case OP_STOREAPFLG: {
    // Writes only PF/AF and keeps NZCV, so it goes when they are dead.
    auto Op = IROp->C<IR::IROp_StoreAPFLG>();
    return FlagInfo::Pack({
      .Write = ((Op->Mask & 1) ? FLAG_P : 0u) | ((Op->Mask & 2) ? FLAG_A : 0u),
      .CanEliminate = true,
    });
  }

  default: LOGMAN_THROW_A_FMT(false, "invalid special op"); FEX_UNREACHABLE;
  }

  FEX_UNREACHABLE;
}

// General purpose dead code elimination. Returns whether flag handling should
// be skipped (because it was removed or could not possibly affect flags).
template<bool kDryRun>
bool DeadFlagCalculationEliminination::EliminateDeadCode(IREmitter* IREmit, IRListView& CurrentIR, Ref CodeNode, IROp_Header* IROp) {
  // Can't remove anything used or with side effects.
  if (Uses<kDryRun>(CurrentIR, CodeNode) > 0 || IR::HasSideEffects(IROp->Op)) {
    return false;
  }

  RemoveNode<kDryRun>(IREmit, CurrentIR, CodeNode, IROp);
  return true;
}

void DeadFlagCalculationEliminination::Touch(uint32_t ID, Ref Node) {
  if (Scratch.Gen[ID] != Scratch.Run) {
    Scratch.Gen[ID] = Scratch.Run;
    Scratch.Uses[ID] = Node->GetUses();
    Scratch.Seen[ID] = 0;
    Scratch.NeedPA[ID] = 0;
  }
}

template<bool kDryRun>
uint32_t DeadFlagCalculationEliminination::Uses(IRListView& CurrentIR, Ref Node) {
  if constexpr (kDryRun) {
    const auto ID = CurrentIR.GetID(Node).Value;
    Touch(ID, Node);
    return Scratch.Uses[ID];
  }

  return Node->GetUses();
}

template<bool kDryRun>
void DeadFlagCalculationEliminination::RemoveNode(IREmitter* IREmit, IRListView& CurrentIR, Ref Node, IROp_Header* IROp) {
  if constexpr (!kDryRun) {
    IREmit->Remove(Node);
    return;
  }

  // Dry run: drop the uses of the arguments, as Remove would.
  const uint8_t NumArgs = IR::GetArgs(IROp->Op);
  for (uint8_t i = 0; i < NumArgs; ++i) {
    if (IROp->Args[i].IsInvalid() || IROp->Args[i].IsImmediate()) {
      continue;
    }
    const auto ID = IROp->Args[i].ID().Value;
    Touch(ID, CurrentIR.GetNode(IROp->Args[i]));
    if (Scratch.Uses[ID] > 0) {
      --Scratch.Uses[ID];
    }
  }
}

// PF/AF bits (FLAG_P/FLAG_A) of its source that an RMIF/BFE/SBFE reads.
static unsigned APFLGBitsUsed(IROp_Header* User) {
  constexpr unsigned PFBit = 26;
  constexpr unsigned AFBit = 27;
  auto Covers = [](unsigned Lo, unsigned Hi, unsigned Bit) {
    return Lo <= Bit && Bit < Hi;
  };

  switch (User->Op) {
  case OP_RMIFNZCV: {
    auto Op = User->C<IR::IROp_RmifNZCV>();
    unsigned Bits = 0;
    for (unsigned i = 0; i < 4; ++i) {
      if (Op->Mask & (1u << i)) {
        const unsigned SrcBit = (i + Op->Rotate) & 63;
        Bits |= SrcBit == PFBit ? FLAG_P : SrcBit == AFBit ? FLAG_A : 0;
      }
    }
    return Bits;
  }
  case OP_BFE:
  case OP_SBFE: {
    // Same field layout for both.
    auto Op = User->C<IR::IROp_Bfe>();
    const unsigned Lo = Op->lsb, Hi = Op->lsb + Op->Width;
    return (Covers(Lo, Hi, PFBit) ? FLAG_P : 0u) | (Covers(Lo, Hi, AFBit) ? FLAG_A : 0u);
  }
  default: return FLAG_P | FLAG_A;
  }
}

void DeadFlagCalculationEliminination::NoteLoadNZCVUses(IRListView& CurrentIR, IROp_Header* IROp) {
  // Called for RMIF/BFE/SBFE only. Any other user of a LoadNZCV leaves its use
  // count above Seen, which keeps the PF/AF read.
  auto Src = IROp->Args[0];
  if (CurrentIR.GetOp<IROp_Header>(Src)->Op != OP_LOADNZCV) {
    return;
  }

  const auto ID = Src.ID().Value;
  Touch(ID, CurrentIR.GetNode(Src));
  ++Scratch.Seen[ID];
  Scratch.NeedPA[ID] |= APFLGBitsUsed(IROp);
}

CondClass DeadFlagCalculationEliminination::X86ToArmFloatCond(CondClass X86) {
  // Table of x86 condition codes that map to arm64 condition codes, in the
  // sense that fcmp+axflag+branch(x86) is equivalent to fcmp+branch(arm).
  //
  // E would be "equal or unordered", no condition code.
  // G would be "greater than or less than", no condition code.
  //
  // SF/OF conditions are trivial and therefore shouldn't actually be generated
  //
  // GW2 on Mac (jdrly/gw2-on-mac#395): LE isn't in the table. After ucomiss SF and OF are clear, so
  // x86's jle is ZF, "equal or unordered", while arm64's LE after fcmp is also true for less than.
  // FoldBranchPastMarkers makes this table reachable.
  switch (X86) {
  case CondClass::UGE /* AE */: return CondClass::FGE /* GE */;
  case CondClass::UGT /* A  */: return CondClass::FGT /* GT */;
  case CondClass::ULT /* B  */: return CondClass::SLT /* LT */;
  case CondClass::ULE /* BE */: return CondClass::SLE /* LE */;
  default: return CondClass::AL;
  }
}

static bool IsBitTestReg(IROps Op) {
  return Op != OP_INLINECONSTANT && Op != OP_INLINEENTRYPOINTOFFSET;
}

static std::optional<uint64_t> SingleBitIndex(uint64_t Constant, OpSize Size) {
  if (Size < OpSize::i8Bit || Size > OpSize::i64Bit) {
    return std::nullopt;
  }

  const uint64_t Bits = IR::OpSizeAsBits(Size);
  const uint64_t WidthMask = Bits == 64 ? ~0ULL : ((1ULL << Bits) - 1);
  const uint64_t Mask = Constant & WidthMask;
  if (Mask == 0 || (Mask & (Mask - 1)) != 0) {
    return std::nullopt;
  }

  return std::countr_zero(Mask);
}

void DeadFlagCalculationEliminination::FoldBranch(IREmitter* IREmit, IRListView& CurrentIR, IROp_CondJump* Op, Ref CodeNode, bool Polls) {
  // Skip past StoreRegisters at the end -- they don't touch flags.
  //
  // GW2 on Mac (jdrly/gw2-on-mac#395), from aurora-silicon/fex edd71e9 (MIT): Core.cpp emits a GuestOpcode marker
  // before every Jcc, since it sets RIP, and TEST invalidates AF. With FoldBranchPastMarkers the scan skips both:
  // neither emits a flag-setting instruction or changes a register. Without it a compare and a Jcc never fold.
  // With BitTestFold (jdrly/gw2-on-mac#454) the scan skips them for single-bit tests and CF bit branches only.
  // A Jcc that polls keeps its compare: a suspend there resumes at the Jcc, which reads the flags again.
  const bool PastMarkers = FoldBranchPastMarkers();
  const bool BitFold = BitTestFold();
  const bool SkipMarkers = (PastMarkers || BitFold) && !Polls;
  bool SkippedMarker = false;
  auto PrevWrap = CodeNode->Header.Previous;
  while (true) {
    const auto PrevOp = CurrentIR.GetOp<IR::IROp_Header>(PrevWrap)->Op;
    if (PrevOp == OP_STOREREGISTER || PrevOp == OP_STOREPF || PrevOp == OP_STOREAF) {
      PrevWrap = CurrentIR.GetNode(PrevWrap)->Header.Previous;
      continue;
    }
    if (SkipMarkers && (PrevOp == OP_GUESTOPCODE || PrevOp == OP_INVALIDATEFLAGS)) {
      SkippedMarker = true;
      PrevWrap = CurrentIR.GetNode(PrevWrap)->Header.Previous;
      continue;
    }
    break;
  }

  auto Prev = CurrentIR.GetOp<IR::IROp_Header>(PrevWrap);
  if (Prev->Op == OP_AXFLAG) {
    if (SkippedMarker && !PastMarkers) {
      return;
    }
    // Pattern match a branch fed by AXFLAG.
    CondClass ArmCond = X86ToArmFloatCond(Op->Cond);
    if (ArmCond == CondClass::AL) {
      return;
    }

    Op->Cond = ArmCond;
  } else if (BitFold && (Prev->Op == OP_TESTNZ || Prev->Op == OP_TESTZ) &&
             (Op->Cond == CondClass::NEQ || Op->Cond == CondClass::EQ)) {
    // GW2 on Mac (jdrly/gw2-on-mac#454): fold single-bit TestNZ/TestZ + EQ/NEQ into TSTZ/TSTNZ (tbz/tbnz).
    auto SecondArg = CurrentIR.GetOp<IR::IROp_Header>(Prev->Args[1]);
    const auto FirstArg = CurrentIR.GetOp<IR::IROp_Header>(Prev->Args[0])->Op;
    if (SecondArg->Op != OP_INLINECONSTANT || !IsBitTestReg(FirstArg)) {
      return;
    }

    const auto Bit = SingleBitIndex(SecondArg->C<IR::IROp_InlineConstant>()->Constant, Prev->Size);
    if (!Bit) {
      return;
    }

    IREmit->SetWriteCursorBefore(CodeNode);
    IREmit->ReplaceNodeArgument(CodeNode, 0, CurrentIR.GetNode(Prev->Args[0]));
    IREmit->ReplaceNodeArgument(CodeNode, 1, IREmit->_InlineConstant(*Bit));
    Op->FromNZCV = false;
    Op->CompareSize = OpSize::iInvalid;
    Op->Cond = (Op->Cond == CondClass::EQ) ? CondClass::TSTZ : CondClass::TSTNZ;
  } else if (BitFold && CodegenCuts() && (Op->Cond == CondClass::MI || Op->Cond == CondClass::PL)) {
    // GW2 on Mac (jdrly/gw2-on-mac#739): NF is one bit of the first argument, its sign when a compare with zero or a test
    // that keeps it set the flags, or the bit that RmifNZCV inserted.
    uint64_t Bit;
    if (Prev->Op == OP_TESTNZ || Prev->Op == OP_SUBNZCV) {
      Bit = IR::OpSizeAsBits(Prev->Size) - 1;
      const auto SecondArg = CurrentIR.GetOp<IR::IROp_Header>(Prev->Args[1]);
      const auto* Constant = SecondArg->Op == OP_INLINECONSTANT ? SecondArg->C<IR::IROp_InlineConstant>() : nullptr;
      const bool IsSign = Prev->Op == OP_SUBNZCV ? Constant && Constant->Constant == 0 :
                                                   Prev->Args[0] == Prev->Args[1] || (Constant && ((Constant->Constant >> Bit) & 1));
      if (!IsSign) {
        return;
      }
    } else if (Prev->Op == OP_RMIFNZCV && (Prev->C<IR::IROp_RmifNZCV>()->Mask & 0b1000)) {
      Bit = (Prev->C<IR::IROp_RmifNZCV>()->Rotate + 3) & 63;
    } else {
      return;
    }
    if (!IsBitTestReg(CurrentIR.GetOp<IR::IROp_Header>(Prev->Args[0])->Op)) {
      return;
    }

    IREmit->SetWriteCursorBefore(CodeNode);
    IREmit->ReplaceNodeArgument(CodeNode, 0, CurrentIR.GetNode(Prev->Args[0]));
    IREmit->ReplaceNodeArgument(CodeNode, 1, IREmit->_InlineConstant(Bit));
    Op->FromNZCV = false;
    Op->CompareSize = OpSize::iInvalid;
    Op->Cond = (Op->Cond == CondClass::MI) ? CondClass::TSTNZ : CondClass::TSTZ;
  } else if (BitFold && (Op->Cond == CondClass::ULT || Op->Cond == CondClass::UGE) &&
             (Prev->Op == OP_CARRYINVERT || Prev->Op == OP_RMIFNZCV)) {
    // GW2 on Mac (jdrly/gw2-on-mac#454): fold CF-writing RmifNZCV (+ optional CarryInvert) + ULT/UGE into tbz/tbnz.
    bool Inverted = false;
    auto RmifWrap = PrevWrap;
    Ref CarryNode = nullptr;
    if (Prev->Op == OP_CARRYINVERT) {
      Inverted = true;
      CarryNode = CurrentIR.GetNode(PrevWrap);
      RmifWrap = CarryNode->Header.Previous;
      while (true) {
        const auto RO = CurrentIR.GetOp<IR::IROp_Header>(RmifWrap)->Op;
        if (!(RO == OP_STOREREGISTER || RO == OP_STOREPF || RO == OP_STOREAF ||
              (SkipMarkers && (RO == OP_GUESTOPCODE || RO == OP_INVALIDATEFLAGS)))) {
          break;
        }
        RmifWrap = CurrentIR.GetNode(RmifWrap)->Header.Previous;
      }
    }

    auto RmifHdr = CurrentIR.GetOp<IR::IROp_Header>(RmifWrap);
    if (RmifHdr->Op != OP_RMIFNZCV) {
      return;
    }
    auto RmifOp = RmifHdr->C<IR::IROp_RmifNZCV>();
    if ((RmifOp->Mask & 0b0010) == 0) {
      return;
    }
    const auto SrcOp = CurrentIR.GetOp<IR::IROp_Header>(RmifOp->Src)->Op;
    if (!IsBitTestReg(SrcOp)) {
      return;
    }

    const uint64_t Bit = (RmifOp->Rotate + 1) & 63;
    // Before CarryInvert: C = bit, so UGE (C==1) tests bit!=0 and ULT (C==0) tests bit==0. CarryInvert flips C.
    const bool WantNZ = (Op->Cond == CondClass::UGE) ^ Inverted;
    IREmit->SetWriteCursorBefore(CodeNode);
    IREmit->ReplaceNodeArgument(CodeNode, 0, CurrentIR.GetNode(RmifOp->Src));
    IREmit->ReplaceNodeArgument(CodeNode, 1, IREmit->_InlineConstant(Bit));
    Op->FromNZCV = false;
    Op->CompareSize = OpSize::iInvalid;
    Op->Cond = WantNZ ? CondClass::TSTNZ : CondClass::TSTZ;
    if (CarryNode) {
      IREmit->Remove(CarryNode);
    }
    IREmit->Remove(CurrentIR.GetNode(RmifWrap));
    return;
  } else if (Prev->Op == OP_SUBNZCV) {
    // Pattern match a branch fed by a compare.
    if (!(Op->Cond == CondClass::NEQ || Op->Cond == CondClass::EQ) || (Prev->Size < OpSize::i32Bit)) {
      return;
    }

    auto SecondArg = CurrentIR.GetOp<IR::IROp_Header>(Prev->Args[1]);
    if (SecondArg->Op != OP_INLINECONSTANT || SecondArg->C<IR::IROp_InlineConstant>()->Constant != 0) {
      return;
    }

    // SubNZCV inlines a zero first source ("Inline": ["Zero", ...]), as after "xor eax, eax; cmp eax, 0", and CondJump
    // needs a register there (aurora-silicon/fex edd71e9 checks the same).
    Ref FirstNode = CurrentIR.GetNode(Prev->Args[0]);
    auto FirstHdr = CurrentIR.GetOp<IR::IROp_Header>(Prev->Args[0]);
    if (!IsBitTestReg(FirstHdr->Op)) {
      return;
    }

    if (SkippedMarker && !PastMarkers) {
      // Under BitTestFold alone, only fold SubNZCV past markers when its source is a single-use single-bit And
      // (as 8/16-bit TEST with a non-sign bit emits), which FoldAndBitTest turns into tbz/tbnz right after.
      if (!BitFold || FirstHdr->Op != OP_AND || FirstNode->GetUses() != 1 || FirstHdr->Size != Prev->Size) {
        return;
      }
      auto AndSrc0 = CurrentIR.GetOp<IR::IROp_Header>(FirstHdr->Args[0]);
      auto AndSrc1 = CurrentIR.GetOp<IR::IROp_Header>(FirstHdr->Args[1]);
      if (AndSrc1->Op != OP_INLINECONSTANT || !IsBitTestReg(AndSrc0->Op) ||
          !SingleBitIndex(AndSrc1->C<IR::IROp_InlineConstant>()->Constant, FirstHdr->Size)) {
        return;
      }
    }

    // We've matched. Fold the compare into branch.
    IREmit->ReplaceNodeArgument(CodeNode, 0, FirstNode);
    IREmit->ReplaceNodeArgument(CodeNode, 1, CurrentIR.GetNode(Prev->Args[1]));
    Op->FromNZCV = false;
    Op->CompareSize = Prev->Size;
  } else {
    return;
  }

  // The compare/test/axflag sets flags but does not write registers. Flags are
  // dead after the jump. The jump does not read flags anymore.  There is no
  // intervening instruction. Therefore the compare is dead.
  IREmit->Remove(CurrentIR.GetNode(PrevWrap));
}

void DeadFlagCalculationEliminination::FoldAndBitTest(IREmitter* IREmit, IRListView& CurrentIR, IROp_CondJump* Op, Ref ExitNode) {
  // GW2 on Mac (jdrly/gw2-on-mac#454): fold single-use And(reg, 1<<k) + CondJump(EQ/NEQ, 0) into TSTZ/TSTNZ.
  if (Op->FromNZCV || (Op->Cond != CondClass::EQ && Op->Cond != CondClass::NEQ) || Op->CompareSize < OpSize::i32Bit) {
    return;
  }

  auto Cmp2Hdr = CurrentIR.GetOp<IR::IROp_Header>(Op->Cmp2);
  if (Cmp2Hdr->Op != OP_INLINECONSTANT || Cmp2Hdr->C<IR::IROp_InlineConstant>()->Constant != 0) {
    return;
  }

  Ref Cmp1Node = CurrentIR.GetNode(Op->Cmp1);
  auto Cmp1Hdr = CurrentIR.GetOp<IR::IROp_Header>(Op->Cmp1);
  if (Cmp1Hdr->Op != OP_AND || Cmp1Node->GetUses() != 1 || Cmp1Hdr->Size != Op->CompareSize) {
    return;
  }

  auto AndSrc0 = CurrentIR.GetOp<IR::IROp_Header>(Cmp1Hdr->Args[0]);
  auto AndSrc1 = CurrentIR.GetOp<IR::IROp_Header>(Cmp1Hdr->Args[1]);
  if (AndSrc1->Op != OP_INLINECONSTANT || !IsBitTestReg(AndSrc0->Op)) {
    return;
  }

  const auto Bit = SingleBitIndex(AndSrc1->C<IR::IROp_InlineConstant>()->Constant, Cmp1Hdr->Size);
  if (!Bit) {
    return;
  }

  IREmit->SetWriteCursorBefore(ExitNode);
  IREmit->ReplaceNodeArgument(ExitNode, 0, CurrentIR.GetNode(Cmp1Hdr->Args[0]));
  IREmit->ReplaceNodeArgument(ExitNode, 1, IREmit->_InlineConstant(*Bit));
  Op->CompareSize = OpSize::iInvalid;
  Op->Cond = (Op->Cond == CondClass::EQ) ? CondClass::TSTZ : CondClass::TSTNZ;
  IREmit->Remove(Cmp1Node);
}

/**
 * @brief This pass removes dead code locally.
 */
template<bool kAPFLG, bool kSolve, bool kDryRun>
bool DeadFlagCalculationEliminination::ProcessBlock(IREmitter* IREmit, IRListView& CurrentIR, Ref Block, ControlFlowGraph& CFG) {
  uint32_t FlagsRead = FLAG_ALL;

  // Reverse iteration is not yet working with the iterators
  auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Block);

  // We grab these nodes this way so we can iterate easily
  auto CodeBegin = CurrentIR.at(BlockIROp->Begin);
  auto CodeLast = CurrentIR.at(BlockIROp->Last);

  // Advance past EndBlock to get at the exit.
  --CodeLast;

  if (kSolve && ++Scratch.Run == 0) {
    std::fill(Scratch.Gen.begin(), Scratch.Gen.end(), 0);
    Scratch.Run = 1;
  }

  // Initialize the FlagsRead mask according to the exit instruction.
  auto [ExitNode, ExitOp] = CodeLast();
  if (ExitOp->Op == IR::OP_CONDJUMP) {
    auto Op = ExitOp->C<IR::IROp_CondJump>();
    FlagsRead = CFG.Get(Op->TrueBlock)->Flags | CFG.Get(Op->FalseBlock)->Flags;
  } else if (ExitOp->Op == IR::OP_JUMP) {
    FlagsRead = CFG.Get(ExitOp->Args[0])->Flags;
  }

  // Iterate the block in reverse
  while (true) {
    auto [CodeNode, IROp] = CodeLast();

    // Optimizing flags can cause earlier flag reads to become dead but dead
    // flag reads should not impede optimiation of earlier dead flag writes.
    // We must DCE as we go to ensure we converge in a single iteration.
    if (!EliminateDeadCode<kDryRun>(IREmit, CurrentIR, CodeNode, IROp)) {
      // Optimiation algorithm: For each flag written...
      //
      //  If the flag has a later read (per FlagsRead), remove the flag from
      //  FlagsRead, since the reader is covered by this write.
      //
      //  Else, there is no later read, so remove the flag write (if we can).
      //  This is the active part of the optimization.
      //
      // Then, add each flag read to FlagsRead.
      //
      // This order is important: instructions that read-modify-write flags
      // (like adcs) first read flags, then write flags. Since we're iterating
      // the block backwards, that means we handle the write first.
      struct FlagInfo Info = Classify<kAPFLG>(IROp);

      // APFLG: these keep PF/AF when their condition fails, and PF/AF feed
      // only their own PF/AF, so they read PF/AF only if those are needed later.
      if (kAPFLG && !(FlagsRead & (FLAG_P | FLAG_A)) &&
          (IROp->Op == OP_CONDADDNZCV || IROp->Op == OP_CONDSUBNZCV || IROp->Op == OP_SHIFTFLAGS)) {
        Info = FlagInfo::Pack({
          .Read = Info.Read() & ~(FLAG_P | FLAG_A),
          .Write = Info.Write(),
          .CanEliminate = Info.CanEliminate(),
          .Replacement = Info.Replacement(),
          .ReplacementNoWrite = Info.ReplacementNoWrite(),
        });
      }

      // APFLG: a LoadNZCV reads PF/AF only for users of bits 26/27, such as
      // the PF/AF a following ADCX/ADOX keeps. RMIF #28 reads bits 28-31.
      if (kSolve && IROp->Op == OP_LOADNZCV) {
        const auto ID = CurrentIR.GetID(CodeNode).Value;
        Touch(ID, CodeNode);
        if (Scratch.Seen[ID] == Uses<kDryRun>(CurrentIR, CodeNode)) {
          Info = FlagInfo::Pack({.Read = FLAG_NZCV | Scratch.NeedPA[ID]});
          if (!kDryRun && !Scratch.NeedPA[ID]) {
            IROp->Op = OP_LOADNZCVONLY;
          }
        }
      }

      bool Eliminated = false;
      if (!Info.Trivial()) {
        if ((FlagsRead & Info.Write()) == 0) {
          if ((Info.CanEliminate() || Info.Replacement()) && Uses<kDryRun>(CurrentIR, CodeNode) == 0) {
            RemoveNode<kDryRun>(IREmit, CurrentIR, CodeNode, IROp);
            Eliminated = true;
          } else if (Info.Replacement() && !kDryRun) {
            IROp->Op = Info.Replacement();
          }
        } else if (Info.ReplacementNoWrite() && CodeNode->GetUses() == 0 && !kDryRun) {
          IROp->Op = Info.ReplacementNoWrite();
        }

        // If we don't care about the sign or carry, we can optimize testnz.
        // Carry is inverted between testz and testnz so we check that too. Note
        // this flag is outside of the if, since the TestNZ might result from
        // optimizing AndWithFlags, and we need to converge locally in a single
        // iteration.
        if (IROp->Op == OP_TESTNZ && IROp->Size < OpSize::i32Bit && !(FlagsRead & (FLAG_N | FLAG_C)) && !kDryRun) {
          IROp->Op = OP_TESTZ;
        }

        FlagsRead &= ~Info.Write();

        // If we eliminated the instruction, we eliminate its read too. This
        // check is required to ensure the pass converges locally in a single
        // iteration.
        if (!Eliminated) {
          FlagsRead |= Info.Read();
        }
      }

      if (kSolve && !Eliminated && (IROp->Op == OP_RMIFNZCV || IROp->Op == OP_BFE || IROp->Op == OP_SBFE)) {
        NoteLoadNZCVUses(CurrentIR, IROp);
      } else if (kAPFLG && !kSolve && !Eliminated && IROp->Op == OP_STOREAPFLG && (ExitOp->Op == OP_JUMP || ExitOp->Op == OP_CONDJUMP)) {
        Scratch.WriteBack |= IsPFAFWriteBack(CurrentIR, IROp);
      }
    }

    // Iterate in reverse
    if (CodeLast == CodeBegin) {
      break;
    }
    --CodeLast;
  }

  // For the purposes of global propagation, the content of our progress doesn't
  // matter -- only the difference in our final FlagsRead contributes to changes
  // in the predecessors.
  // GW2 on Mac (jdrly/gw2-on-mac#408): a block that polls the suspend doorbell at its start, the header of a loop
  // with an inlined call, reads every flag there: a suspended thread's context shows them
  if (BlockIROp->SuspendCheck) {
    FlagsRead = FLAG_ALL;
  }

  uint32_t OldFlagsRead = CFG.Get(BlockIROp->ID)->Flags;
  CFG.Get(BlockIROp->ID)->Flags = FlagsRead;
  return (OldFlagsRead != FlagsRead);
}

void DeadFlagCalculationEliminination::OptimizeParity(IREmitter* IREmit, IRListView& CurrentIR, ControlFlowGraph& CFG) {
  // Mapping for flags inside this pass.
  const uint8_t PARTIAL = 0;
  const uint8_t FULL = 1;

  // Initialize conservatively: all blocks need full parity. This initialization
  // matters for proper handling of backedges.
  for (auto [Block, BlockHeader] : CurrentIR.GetBlocks()) {
    auto ID = BlockHeader->C<IROp_CodeBlock>()->ID;
    CFG.Get(ID)->Flags = FULL;
  }

  for (auto [Block, BlockHeader] : CurrentIR.GetBlocks()) {
    const auto ID = BlockHeader->C<IROp_CodeBlock>()->ID;
    const auto& Predecessors = CFG.Get(ID)->Predecessors;
    bool Full = false;

    if (Predecessors.empty()) {
      // Conservatively assume there was full parity before the start block
      Full = true;
    } else {
      // If any predecessor needs full parity at the end, we need full parity.
      for (auto Pred : Predecessors) {
        Full |= (CFG.Get(Pred)->Flags == FULL);
      }
    }

    for (auto [CodeNode, IROp] : CurrentIR.GetCode(Block)) {
      if (IROp->Op == OP_STOREPF) {
        auto Op = IROp->C<IR::IROp_StorePF>();
        auto Generator = CurrentIR.GetOp<IR::IROp_Header>(Op->Value);

        // Determine if we only write 0/1 to the parity flag.
        Full = true;
        if (Generator->Op == OP_NZCVSELECT) {
          auto C0 = CurrentIR.GetOp<IR::IROp_Header>(Generator->Args[0]);
          auto C1 = CurrentIR.GetOp<IR::IROp_Header>(Generator->Args[1]);
          if (C0->Op == C1->Op && C0->Op == OP_INLINECONSTANT) {
            auto IC0 = CurrentIR.GetOp<IR::IROp_InlineConstant>(Generator->Args[0]);
            auto IC1 = CurrentIR.GetOp<IR::IROp_InlineConstant>(Generator->Args[1]);

            // We need the full 8 if the constant has upper bits set.
            Full = (IC0->Constant | IC1->Constant) & ~1;
          }
        }
      } else if (IROp->Op == OP_PARITY && !Full) {
        // Eliminate parity calculations if it's only 1-bit.
        auto Parity = IROp->C<IROp_Parity>();
        Ref Value = CurrentIR.GetNode(Parity->Raw);

        if (Parity->Invert) {
          IREmit->SetWriteCursor(CodeNode);
          Value = IREmit->_Xor(OpSize::i32Bit, Value, IREmit->_InlineConstant(1));
        }

        IREmit->ReplaceUsesWithAfter(CodeNode, Value, CurrentIR.at(CodeNode));
        IREmit->Remove(CodeNode);
      }
    }

    // Record our final state for our successors to read.
    CFG.Get(ID)->Flags = Full ? FULL : PARTIAL;
  }
}

// Whether a StoreAPFLG writes back the PF/AF that a LoadNZCV of its block
// read, the pattern SolveFromNothingLive can remove from loops.
bool DeadFlagCalculationEliminination::IsPFAFWriteBack(IRListView& CurrentIR, IROp_Header* IROp) {
  auto IsLoadedBit = [&](OrderedNodeWrapper Arg, unsigned Bit) {
    auto Op = CurrentIR.GetOp<IROp_Header>(Arg);
    if (Op->Op != OP_BFE) {
      return false;
    }
    auto Bfe = Op->C<IR::IROp_Bfe>();
    return Bfe->Width == 1 && Bfe->lsb == Bit && CurrentIR.GetOp<IROp_Header>(Bfe->Src)->Op == OP_LOADNZCV;
  };

  auto Op = IROp->C<IR::IROp_StoreAPFLG>();
  return (!(Op->Mask & 1) || IsLoadedBit(Op->PF, 26)) && (!(Op->Mask & 2) || IsLoadedBit(Op->AF, 27));
}

void DeadFlagCalculationEliminination::SolveFromNothingLive(IREmitter* IREmit, IRListView& CurrentIR, ControlFlowGraph& CFG) {
  // The worklist above starts from "all flags live", so flags that only go
  // around a loop stay live: ADCX/ADOX keep PF/AF, and each block then writes
  // back the PF/AF the next one reads. Solve again starting from "nothing
  // live", without changing the IR, then apply the result. Unit exits still
  // read every flag. This also counts a LoadNZCV as reading PF/AF only for
  // RMIF/BFE users of bits 26/27, so the PF/AF that ADCX/ADOX keep do not
  // count as read when they are dead afterwards.
  const auto Count = CurrentIR.GetSSACount();
  if (Scratch.Gen.size() < Count) {
    Scratch.Gen.resize(Count);
    Scratch.Uses.resize(Count);
    Scratch.Seen.resize(Count);
    Scratch.NeedPA.resize(Count);
  }

  fextl::deque<uint32_t> Worklist;
  for (uint32_t ID = 0; ID < CFG.BlockMap.size(); ++ID) {
    CFG.BlockMap[ID].Flags = 0;
    CFG.BlockMap[ID].InWorklist = true;
    Worklist.push_back(ID);
  }

  for (; !Worklist.empty(); Worklist.pop_back()) {
    auto Block = Worklist.back();
    auto Info = CFG.Get(Block);
    Info->InWorklist = false;

    if (ProcessBlock<true, true, true>(IREmit, CurrentIR, Info->Node, CFG)) {
      for (auto Pred : Info->Predecessors) {
        CFG.AddWorklist(Worklist, Pred);
      }
    }
  }

  for (uint32_t ID = 0; ID < CFG.BlockMap.size(); ++ID) {
    ProcessBlock<true, true, false>(IREmit, CurrentIR, CFG.BlockMap[ID].Node, CFG);
  }
}

void DeadFlagCalculationEliminination::Run(IREmitter* IREmit) {
  FEXCORE_PROFILE_SCOPED("PassManager::DFE");

  auto CurrentIR = IREmit->ViewIR();
  fextl::deque<uint32_t> Worklist;

  Scratch.WriteBack = false;

  // Initialize CFG
  ControlFlowGraph CFG {.IR = CurrentIR};
  CFG.Init(Worklist, CurrentIR.GetHeader()->BlockCount);

  // Gather CFG
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    auto Block = BlockHeader->C<IROp_CodeBlock>();
    auto CodeLast = CurrentIR.at(Block->Last);
    --CodeLast;
    auto [ExitNode, ExitOp] = CodeLast();
    if (ExitOp->Op == IR::OP_CONDJUMP) {
      auto Op = ExitOp->C<IR::IROp_CondJump>();

      CFG.RecordEdge(Block->ID, Op->TrueBlock);
      CFG.RecordEdge(Block->ID, Op->FalseBlock);
    } else if (ExitOp->Op == IR::OP_JUMP) {
      CFG.RecordEdge(Block->ID, ExitOp->Args[0]);
    }

    CFG.Get(Block->ID)->Node = BlockNode;
  }

  // After processing a block, if we made progress, we must process its
  // predecessors to propagate globally. A block will be reprocessed only if
  // there is a loop backedge.
  for (; !Worklist.empty(); Worklist.pop_back()) {
    auto Block = Worklist.back();
    auto Info = CFG.Get(Block);
    Info->InWorklist = false;

    if (APFLG ? ProcessBlock<true, false, false>(IREmit, CurrentIR, Info->Node, CFG) :
                ProcessBlock<false, false, false>(IREmit, CurrentIR, Info->Node, CFG)) {
      for (auto Pred : Info->Predecessors) {
        CFG.AddWorklist(Worklist, Pred);
      }
    }
  }

  if (APFLG && Scratch.WriteBack && CFG.BlockMap.size() > 1) {
    SolveFromNothingLive(IREmit, CurrentIR, CFG);
  }

  // Fold compares into branches now that we're otherwise optimized. This needs
  // to run after eliminating carries etc and it needs the global flag metadata.
  // But it only needs to run once, we don't do it in the loop.
  const bool TrackBackEdges = BackEdgesPoll && (FoldBranchPastMarkers() || BitTestFold());
  // The JIT emits the blocks in this order.
  fextl::vector<bool> Emitted(TrackBackEdges ? CFG.BlockMap.size() : 0);
  auto IsBackEdge = [&](OrderedNodeWrapper Target) {
    return TrackBackEdges && Emitted[CurrentIR.GetOp<IR::IROp_CodeBlock>(Target)->ID];
  };
  const unsigned LiveHostFlags = FLAG_NZCV | (APFLG ? (FLAG_P | FLAG_A) : 0);
  for (auto [Block, _] : CurrentIR.GetBlocks()) {
    // Grab the jump
    auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Block);
    BlockIROp->HostFlagsLive = (CFG.Get(BlockIROp)->Flags & LiveHostFlags) != 0;
    if (TrackBackEdges) {
      Emitted[BlockIROp->ID] = true;
    }
    auto CodeLast = CurrentIR.at(BlockIROp->Last);
    --CodeLast;

    auto [ExitNode, ExitOp] = CodeLast();
    if (ExitOp->Op == IR::OP_CONDJUMP) {
      auto Op = ExitOp->CW<IR::IROp_CondJump>();
      uint32_t FlagsOut = CFG.Get(Op->TrueBlock)->Flags | CFG.Get(Op->FalseBlock)->Flags;

      if ((FlagsOut & LiveHostFlags) == 0 && Op->FromNZCV) {
        FoldBranch(IREmit, CurrentIR, Op, ExitNode, IsBackEdge(Op->TrueBlock) || IsBackEdge(Op->FalseBlock));
      }

      if (BitTestFold() && !Op->FromNZCV) {
        FoldAndBitTest(IREmit, CurrentIR, Op, ExitNode);
      }
    }
  }

  // The parity optimization works on the deferred raw PF, which APFLG
  // replaces with NZCV bit 26.
  if (CurrentIR.GetHeader()->ReadsParity && !APFLG) {
    OptimizeParity(IREmit, CurrentIR, CFG);
  }

  if (CopyProp()) {
    PropagateCopies(IREmit, CurrentIR);
  }
}

// GW2 on Mac (jdrly/gw2-on-mac#455): intra-block copy propagation, dead copy-store
// elimination, and one-source VZip(VDupElement, VDupElement) broadcast collapse.
//
// Before RegisterAllocationPass, OP_LOADREGISTER's guest register lives in
// IROp_LoadRegister::Class/Reg (Node->Reg is unpopulated), whereas OP_STOREREGISTER's
// destination PhysicalRegister is written to Node->Reg at IR emission time (matching
// RegisterAllocationPass::DecodeSRAReg). Any op that can fault, trap, call out, or
// touch non-SRA state is a full barrier so neither dead-store removal nor copy
// propagation nor VZip collapse crosses a fault or signal boundary.
static PhysicalRegister DecodeLoadReg(const IROp_Header* H) {
  const auto* L = H->C<IR::IROp_LoadRegister>();
  if (L->Reg >= 32) {
    return PhysicalRegister::Invalid();
  }
  if (L->Class == RegClass::FPR) {
    return PhysicalRegister {RegClass::FPRFixed, static_cast<uint8_t>(L->Reg)};
  }
  if (L->Class == RegClass::GPR) {
    return PhysicalRegister {RegClass::GPRFixed, static_cast<uint8_t>(L->Reg)};
  }
  return PhysicalRegister::Invalid();
}

static PhysicalRegister DecodeStoreReg(Ref N) {
  const PhysicalRegister Reg(N);
  const auto Class = Reg.AsRegClass();
  if (Class == RegClass::GPRFixed || Class == RegClass::FPRFixed) {
    return Reg;
  }
  return PhysicalRegister::Invalid();
}

static bool IsCopyPropBarrier(IROps Op) {
  // Guest memory loads and host-syscall ops that IR.json does not mark HasSideEffects
  // can still fault or expose guest register state on syscall return.
  if (Op == OP_VBROADCASTFROMMEM || Op == OP_LOADMEMX87SVEOPTPREDICATE || Op == OP_PROCESSORID) {
    return true;
  }

  if (!IR::HasSideEffects(Op)) {
    return false;
  }

  // Pure register/flag updates and zero-code metadata markers cannot fault or
  // observe guest registers. Every other HasSideEffects op is a full barrier.
  switch (Op) {
  case OP_STOREREGISTER:
  case OP_STOREPF:
  case OP_STOREAF:
  case OP_GUESTOPCODE:
  case OP_INVALIDATEFLAGS:
  case OP_INLINECONSTANT:
  case OP_INLINEENTRYPOINTOFFSET:
  case OP_TESTNZ:
  case OP_TESTZ:
  case OP_SUBNZCV:
  case OP_ADDNZCV:
  case OP_ADCNZCV:
  case OP_SBBNZCV:
  case OP_CONDADDNZCV:
  case OP_CONDSUBNZCV:
  case OP_CMPPAIRZ:
  case OP_RMIFNZCV:
  case OP_CARRYINVERT:
  case OP_AXFLAG:
  case OP_ANDWITHFLAGS:
  case OP_ADDWITHFLAGS:
  case OP_SUBWITHFLAGS:
  case OP_ADCWITHFLAGS:
  case OP_ADCZEROWITHFLAGS:
  case OP_SBBWITHFLAGS:
  case OP_SHIFTFLAGS:
  case OP_ROTATEFLAGS:
  case OP_STORENZCV:
  case OP_STOREAPFLG:
  case OP_APFLGFROMCOMPARE:
  case OP_SETSMALLNZV: return false;
  default: return true;
  }
}

static bool IsPartialInsertOp(IROp_Header* IROp) {
  // Partial-width and scalar-insert ops preserve upper bits of their destination,
  // so deleting an earlier copy store into that destination just forces the insert
  // op (or RA when both inputs read the same source) to emit a copy of its own.
  // One that ScalarUpper marked writes the whole register. With CodegenCuts that pass runs before this one.
  if (const bool* Direct = ScalarUpperAnalysis::DirectWriteFlag(IROp); Direct && *Direct) {
    return false;
  }
  switch (IROp->Op) {
  case OP_BFI:
  case OP_BFXIL:
  case OP_VINSELEMENT:
  case OP_VINSGPR:
  case OP_VFADDSCALARINSERT:
  case OP_VFSUBSCALARINSERT:
  case OP_VFMULSCALARINSERT:
  case OP_VFDIVSCALARINSERT:
  case OP_VFMINSCALARINSERT:
  case OP_VFMAXSCALARINSERT:
  case OP_VFSQRTSCALARINSERT:
  case OP_VFRSQRTSCALARINSERT:
  case OP_VFRECPSCALARINSERT:
  case OP_VFTOFSCALARINSERT:
  case OP_VSTOFVECTORINSERT:
  case OP_VSTOFGPRINSERT:
  case OP_VFTOISCALARINSERT:
  case OP_VFCMPSCALARINSERT:
  case OP_VFMLASCALARINSERT:
  case OP_VFMLSSCALARINSERT:
  case OP_VFNMLASCALARINSERT:
  case OP_VFNMLSSCALARINSERT: return true;
  default: return false;
  }
}

void DeadFlagCalculationEliminination::PropagateCopies(IREmitter* IREmit, IRListView& CurrentIR) {
  struct CopyInfo {
    Ref StoreNode {};
    uint32_t CopyId {};
    uint8_t SrcRegRaw {};
    uint8_t SrcIndex {};
    OpSize Size {OpSize::iInvalid};
  };

  struct RewriteEntry {
    Ref LoadNode;
    uint32_t CopyId;
    uint8_t OrigReg;
  };

  fextl::vector<uint32_t> LoadEpoch(CurrentIR.GetSSACount(), 0);
  fextl::vector<bool> CopyEliminated;
  fextl::vector<RewriteEntry> Rewrites;
  uint32_t CurrentEpoch = 1;

  for (auto [Block, _] : CurrentIR.GetBlocks()) {
    auto BlockIROp = CurrentIR.GetOp<IR::IROp_CodeBlock>(Block);
    std::array<CopyInfo, 256> Copies {};
    std::array<uint32_t, 256> RegEpoch {};
    uint32_t BarrierEpoch = ++CurrentEpoch;
    CopyEliminated.clear();
    Rewrites.clear();

    auto CurrentRegEpoch = [&](uint8_t RegRaw) -> uint32_t {
      return std::max(RegEpoch[RegRaw], BarrierEpoch);
    };

    auto ClearAllCopies = [&]() {
      for (auto& C : Copies) {
        C.StoreNode = nullptr;
      }
    };

    auto ClearCopiesTouching = [&](uint8_t RegRaw) {
      Copies[RegRaw].StoreNode = nullptr;
      for (auto& C : Copies) {
        if (C.StoreNode && C.SrcRegRaw == RegRaw) {
          C.StoreNode = nullptr;
        }
      }
    };

    auto It = CurrentIR.at(BlockIROp->Begin);
    auto End = CurrentIR.at(BlockIROp->Last);
    while (It != End) {
      auto [Node, Hdr] = It();
      auto NextIt = It;
      ++NextIt;
      const auto Op = Hdr->Op;

      if (IsCopyPropBarrier(Op)) {
        ClearAllCopies();
        BarrierEpoch = ++CurrentEpoch;
        It = NextIt;
        continue;
      }

      // Rewrite OP_LOADREGISTER of a copied fixed register to read the source directly.
      // On a size mismatch, drop the copy entry so the copy StoreRegister stays live.
      if (Op == OP_LOADREGISTER) {
        PhysicalRegister R = DecodeLoadReg(Hdr);
        if (!R.IsInvalid()) {
          if (Copies[R.Raw].StoreNode) {
            if (Copies[R.Raw].Size == Hdr->Size) {
              Rewrites.push_back({Node, Copies[R.Raw].CopyId, R.Reg});
              Hdr->CW<IR::IROp_LoadRegister>()->Reg = Copies[R.Raw].SrcIndex;
              R = PhysicalRegister {R.AsRegClass(), Copies[R.Raw].SrcIndex};
            } else {
              Copies[R.Raw].StoreNode = nullptr;
            }
          }
          LoadEpoch[CurrentIR.GetID(Node).Value] = CurrentRegEpoch(R.Raw);
        }
        It = NextIt;
        continue;
      }

      // Collapse VZip(i128, i64, VDupElement(i128, i32, S0, idx), VDupElement(i128, i32, S1, idx))
      // into a single VDupElement when S0 and S1 hold the same vector value.
      if (Op == OP_VZIP && Hdr->Size == OpSize::i128Bit && Hdr->ElementSize == OpSize::i64Bit) {
        Ref N0 = CurrentIR.GetNode(Hdr->Args[0]);
        Ref N1 = CurrentIR.GetNode(Hdr->Args[1]);
        auto H0 = CurrentIR.GetOp<IR::IROp_Header>(Hdr->Args[0]);
        auto H1 = CurrentIR.GetOp<IR::IROp_Header>(Hdr->Args[1]);
        if (H0->Op == OP_VDUPELEMENT && H1->Op == OP_VDUPELEMENT && H0->Size == OpSize::i128Bit &&
            H1->Size == OpSize::i128Bit && H0->ElementSize == OpSize::i32Bit && H1->ElementSize == OpSize::i32Bit) {
          auto D0 = H0->C<IR::IROp_VDupElement>();
          auto D1 = H1->C<IR::IROp_VDupElement>();
          if (D0->Index == D1->Index) {
            Ref S0 = CurrentIR.GetNode(D0->Vector);
            Ref S1 = CurrentIR.GetNode(D1->Vector);
            auto SH0 = CurrentIR.GetOp<IR::IROp_Header>(D0->Vector);
            auto SH1 = CurrentIR.GetOp<IR::IROp_Header>(D1->Vector);
            bool SameVec = (S0 == S1);
            if (!SameVec && SH0->Op == OP_LOADREGISTER && SH1->Op == OP_LOADREGISTER && SH0->Size == SH1->Size) {
              const PhysicalRegister R0 = DecodeLoadReg(SH0);
              const PhysicalRegister R1 = DecodeLoadReg(SH1);
              const uint32_t E0 = LoadEpoch[CurrentIR.GetID(S0).Value];
              const uint32_t E1 = LoadEpoch[CurrentIR.GetID(S1).Value];
              SameVec = !R0.IsInvalid() && R0.Raw == R1.Raw && E0 != 0 && E0 == E1;
            }
            if (SameVec && Node->GetUses() > 0) {
              IREmit->ReplaceAllUsesWithRange(Node, N1, NextIt, End);
              IREmit->Remove(Node);
              if (N0->GetUses() == 0) {
                IREmit->Remove(N0);
                if (SH0->Op == OP_LOADREGISTER && S0->GetUses() == 0) {
                  IREmit->Remove(S0);
                }
              }
              It = NextIt;
              continue;
            }
          }
        }
      }

      if (Op == OP_STOREREGISTER) {
        const PhysicalRegister Dst = DecodeStoreReg(Node);
        if (Dst.IsInvalid()) {
          ClearAllCopies();
          BarrierEpoch = ++CurrentEpoch;
          It = NextIt;
          continue;
        }

        const uint8_t DstReg = Dst.Raw;
        Ref ValNode = CurrentIR.GetNode(Hdr->Args[0]);
        auto ValHdr = CurrentIR.GetOp<IR::IROp_Header>(Hdr->Args[0]);

        // Overwriting DstReg with a full-width non-inserting value kills a prior copy store
        // when no barrier or unmatched read intervened.
        if (Copies[DstReg].StoreNode && Copies[DstReg].Size == Hdr->Size && Copies[DstReg].StoreNode->GetUses() == 0 &&
            !IsPartialInsertOp(ValHdr)) {
          Ref OldStore = Copies[DstReg].StoreNode;
          auto OldHdr = CurrentIR.GetOp<IR::IROp_Header>(OldStore);
          Ref OldVal = CurrentIR.GetNode(OldHdr->Args[0]);
          auto OldValHdr = CurrentIR.GetOp<IR::IROp_Header>(OldHdr->Args[0]);
          CopyEliminated[Copies[DstReg].CopyId] = true;
          IREmit->Remove(OldStore);
          if (OldValHdr->Op == OP_LOADREGISTER && OldVal->GetUses() == 0) {
            IREmit->Remove(OldVal);
          }
        }
        ClearCopiesTouching(DstReg);
        RegEpoch[DstReg] = ++CurrentEpoch;

        // Record a new copy if this StoreRegister stores an up-to-date LoadRegister of a
        // different fixed register with the same class and size.
        if (ValHdr->Op == OP_LOADREGISTER && ValHdr->Size == Hdr->Size) {
          const PhysicalRegister Src = DecodeLoadReg(ValHdr);
          const uint32_t ValEpoch = LoadEpoch[CurrentIR.GetID(ValNode).Value];
          if (!Src.IsInvalid() && Src.AsRegClass() == Dst.AsRegClass() && Src.Raw != DstReg &&
              ValEpoch != 0 && ValEpoch == CurrentRegEpoch(Src.Raw)) {
            const uint32_t CopyId = static_cast<uint32_t>(CopyEliminated.size());
            CopyEliminated.push_back(false);
            Copies[DstReg] = {Node, CopyId, Src.Raw, Src.Reg, Hdr->Size};
          }
        }
      }

      It = NextIt;
    }

    // Revert load rewrites whose copy StoreRegister survived, so two-address ops such as
    // scalar-insert keep reading their tied destination instead of emitting a duplicate mov.
    for (const auto& RW : Rewrites) {
      if (!CopyEliminated[RW.CopyId] && RW.LoadNode->GetUses() > 0) {
        CurrentIR.GetOp<IR::IROp_Header>(RW.LoadNode)->CW<IR::IROp_LoadRegister>()->Reg = RW.OrigReg;
      }
    }

    // GW2 on Mac (jdrly/gw2-on-mac#739): a vector register that is loaded again unchanged is the first load's value. An
    // operation that reads both loads, such as a square, would make RA copy the register.
    if (CodegenCuts()) {
      std::array<Ref, 32> Loaded {};
      for (auto LIt = CurrentIR.at(BlockIROp->Begin); LIt != End;) {
        auto [LNode, LHdr] = LIt();
        ++LIt;
        if (LHdr->Op == OP_LOADREGISTER) {
          const PhysicalRegister Reg = DecodeLoadReg(LHdr);
          if (Reg.AsRegClass() != RegClass::FPRFixed) {
            continue;
          }
          Ref& First = Loaded[Reg.Reg];
          if (First && CurrentIR.GetOp<IR::IROp_Header>(First)->Size == LHdr->Size) {
            IREmit->ReplaceAllUsesWithRange(LNode, First, LIt, End);
          } else {
            First = LNode;
          }
        } else if (LHdr->Op == OP_STOREREGISTER) {
          const PhysicalRegister Reg = DecodeStoreReg(LNode);
          if (Reg.AsRegClass() == RegClass::FPRFixed) {
            Loaded[Reg.Reg] = nullptr;
          }
        } else if (IsCopyPropBarrier(LHdr->Op)) {
          Loaded.fill(nullptr);
        }
      }
    }

    // Clean up any 0-use OP_LOADREGISTER left in this block.
    for (auto CIt = CurrentIR.at(BlockIROp->Begin); CIt != End;) {
      auto [CNode, CHdr] = CIt();
      ++CIt;
      if (CHdr->Op == OP_LOADREGISTER && CNode->GetUses() == 0) {
        IREmit->Remove(CNode);
      }
    }
  }
}

fextl::unique_ptr<Pass> CreateDeadFlagCalculationEliminination(bool APFLG, bool BackEdgesPoll) {
  return fextl::make_unique<DeadFlagCalculationEliminination>(APFLG, BackEdgesPoll);
}

} // namespace FEXCore::IR
