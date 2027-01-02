// SPDX-License-Identifier: MIT
/*
 * GW2 on Mac (jdrly/gw2-on-mac#410): per-thread ARM64 execute-out-of-line (XOL)
 * relocator for FEX_SUSPENDWITHOUTPOLL.
 *
 * When SIGUSR1 interrupts a thread in the middle of a JIT basic block, we copy
 * a window of instructions from that block into a private per-thread executable
 * scratch buffer, relocate every PC-relative instruction, keep intra-block
 * branches (such as LL/SC loops and rep movsb) inside the scratch buffer, and
 * redirect every safe-point branch, block exit, and indirect branch to a
 * 1-instruction `brk #0xCAF1` trap stub (or, in ContinueCheckMode, a shared
 * doorbell check stub). Shared JIT code is never mutated.
 */
#pragma once

#include <FEXCore/Core/Context.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace FEX::Windows::SuspendRelocator {

static constexpr uint32_t kNopInsn = 0xD503201FU;
static constexpr uint16_t kXOLTrapImm = 0xCAF1U;
static constexpr uint16_t kHelperRetTrapImm = 0xCAF3U;

static constexpr uint32_t EncodeBrk(uint16_t Imm) {
  return 0xD4200000U | (static_cast<uint32_t>(Imm) << 5);
}

static constexpr uint32_t kXOLTrapInsn = EncodeBrk(kXOLTrapImm);
static constexpr uint32_t kHelperRetTrapInsn = EncodeBrk(kHelperRetTrapImm);

static constexpr size_t kScratchBufferSize = 64 * 1024;
static constexpr size_t kMaxWindowInsts = 2048;
static constexpr size_t kBacktrackBytes = 2048;

enum class Mode : uint8_t {
  // Every safe-point and exit traps via `brk #0xCAF1` so the thread suspends.
  Suspend,
  // Used when resuming JIT execution after a transparent fault: safe-point exits
  // check CpuStateFrame::SuspendDoorbell and return directly to JIT code if 0,
  // closing the NtContinueNative signal race window.
  ContinueCheck,
};

enum class TrapKind : uint8_t {
  DirectBranch,   // TargetHostPC is the branch target or fallthrough address
  DirectCall,     // TargetHostPC is the BL target; OrigPC is the BL instruction
  IndirectBranch, // Reg is Rn of BR Xn
  IndirectCall,   // Reg is Rn of BLR Xn; ScratchNextPC is where a C++ helper returns
  IndirectRet,    // Reg is Rn of RET Xn
  ContinueTarget, // SharedContinueTrap: X10 holds TargetHostPC
};

struct TrapEntry {
  uint64_t StubPC {};
  uint64_t TargetHostPC {};
  uint64_t OrigPC {};
  uint64_t ScratchNextPC {};
  TrapKind Kind {TrapKind::DirectBranch};
  uint8_t Reg {};
};

struct RelocateResult {
  uint64_t ScratchEntryPC {};
  uint64_t CodeBegin {};
  uint64_t CodeEnd {};
  uint64_t TrapsBegin {};
  uint64_t TrapsEnd {};
  uint64_t CheckWindowBegin {};
  uint64_t CheckWindowEnd {};
  uint64_t SharedContinueTrapPC {};
  uint64_t TotalBytesWritten {};
  // Parallel to instructions in [CodeBegin, CodeEnd): OrigPCForInsn[i] is the
  // original JIT PC for the instruction at CodeBegin + i * 4.
  std::vector<uint64_t> OrigPCForInsn;
  std::vector<TrapEntry> Traps;

  const TrapEntry* FindTrap(uint64_t PC) const {
    if (PC < TrapsBegin || PC >= TrapsEnd) {
      return nullptr;
    }
    for (const auto& Entry : Traps) {
      if (Entry.StubPC == PC) {
        return &Entry;
      }
    }
    return nullptr;
  }

  uint64_t LookupOrigPC(uint64_t ScratchPC) const {
    if (ScratchPC < CodeBegin || ScratchPC >= CodeEnd || ((ScratchPC - CodeBegin) & 3U)) {
      return 0;
    }
    const size_t Idx = static_cast<size_t>((ScratchPC - CodeBegin) >> 2);
    return Idx < OrigPCForInsn.size() ? OrigPCForInsn[Idx] : 0;
  }
};

namespace detail {

constexpr int64_t SignExtend(uint64_t Value, unsigned Bits) {
  const uint64_t Shift = 64U - Bits;
  return static_cast<int64_t>(Value << Shift) >> Shift;
}

constexpr bool IsADR(uint32_t Insn) {
  return (Insn & 0x9F000000U) == 0x10000000U;
}

constexpr bool IsADRP(uint32_t Insn) {
  return (Insn & 0x9F000000U) == 0x90000000U;
}

constexpr bool IsLDRLiteral(uint32_t Insn) {
  return (Insn & 0x3B000000U) == 0x18000000U;
}

constexpr bool IsB(uint32_t Insn) {
  return (Insn & 0xFC000000U) == 0x14000000U;
}

constexpr bool IsBL(uint32_t Insn) {
  return (Insn & 0xFC000000U) == 0x94000000U;
}

constexpr bool IsBCond(uint32_t Insn) {
  // Matches B.cond (bit 4 == 0) and BC.cond (bit 4 == 1)
  return (Insn & 0xFF000000U) == 0x54000000U;
}

constexpr bool IsCBZOrCBNZ(uint32_t Insn) {
  return (Insn & 0x7E000000U) == 0x34000000U;
}

constexpr bool IsTBZOrTBNZ(uint32_t Insn) {
  return (Insn & 0x7E000000U) == 0x36000000U;
}

constexpr bool IsBR(uint32_t Insn) {
  return (Insn & 0xFFFFFC1FU) == 0xD61F0000U;
}

constexpr bool IsBLR(uint32_t Insn) {
  return (Insn & 0xFFFFFC1FU) == 0xD63F0000U;
}

constexpr bool IsRET(uint32_t Insn) {
  return (Insn & 0xFFFFFC1FU) == 0xD65F0000U;
}

// Exclusive load: LDXR, LDAXR, LDXP, LDAXP (size[31:30] 001000 o2=0 L=1 o1=0/1)
constexpr bool IsLoadExclusive(uint32_t Insn) {
  return (Insn & 0x3FC00000U) == 0x08400000U;
}

// Exclusive store: STXR, STLXR, STXP, STLXP (size[31:30] 001000 o2=0 L=0 o1=0/1)
constexpr bool IsStoreExclusive(uint32_t Insn) {
  return (Insn & 0x3FC00000U) == 0x08000000U;
}

constexpr bool EncodeB(int64_t DispInsts, uint32_t& Out) {
  if (DispInsts < -(1LL << 25) || DispInsts >= (1LL << 25)) {
    return false;
  }
  Out = 0x14000000U | (static_cast<uint32_t>(DispInsts) & 0x03FFFFFFU);
  return true;
}

constexpr bool EncodeImm19Branch(uint32_t OrigInsn, int64_t DispInsts, uint32_t& Out) {
  if (DispInsts < -(1LL << 18) || DispInsts >= (1LL << 18)) {
    return false;
  }
  Out = (OrigInsn & 0xFF00001FU) | ((static_cast<uint32_t>(DispInsts) & 0x7FFFFU) << 5);
  return true;
}

constexpr bool EncodeTBZBranch(uint32_t OrigInsn, int64_t DispInsts, uint32_t& Out) {
  if (DispInsts < -(1LL << 13) || DispInsts >= (1LL << 13)) {
    return false;
  }
  Out = (OrigInsn & 0xFFF8001FU) | ((static_cast<uint32_t>(DispInsts) & 0x3FFFU) << 5);
  return true;
}

constexpr bool EncodeLDRLiteral64(uint8_t Rd, int64_t DispInsts, uint32_t& Out) {
  if (DispInsts < -(1LL << 18) || DispInsts >= (1LL << 18)) {
    return false;
  }
  Out = 0x58000000U | ((static_cast<uint32_t>(DispInsts) & 0x7FFFFU) << 5) | (Rd & 0x1FU);
  return true;
}

constexpr uint32_t EncodeLDR32UnsignedOffset(uint8_t Rt, uint8_t Rn, uint32_t ByteOffset) {
  return 0xB9400000U | (((ByteOffset >> 2) & 0xFFFU) << 10) | ((static_cast<uint32_t>(Rn) & 0x1FU) << 5) | (Rt & 0x1FU);
}

constexpr uint32_t EncodeBR(uint8_t Rn) {
  return 0xD61F0000U | ((static_cast<uint32_t>(Rn) & 0x1FU) << 5);
}

inline bool ContainsSorted(std::span<const uint64_t> Sorted, uint64_t Addr) {
  return std::binary_search(Sorted.begin(), Sorted.end(), Addr);
}

} // namespace detail

struct Region {
  uint64_t Begin {};
  uint64_t End {};
};

// The executable region enclosing TargetPC, which is in Info's block, without crossing into literal data or, with
// FEX_HOTCOLDSLAB, from the block's hot code to its cold code.
inline Region FindRegion(uint64_t TargetPC, const FEXCore::Context::Context::SuspendBlockInfo& Info) {
  if (TargetPC >= Info.OutOfLineBegin && TargetPC < Info.JumpThunksBegin) {
    return {Info.OutOfLineBegin, Info.JumpThunksBegin};
  }
  if (TargetPC < Info.JumpThunksBegin || TargetPC >= Info.CodeOnlyEnd) {
    return {Info.CodeBegin, Info.SubblocksEnd};
  }

  // Out-of-line stubs with interleaved literal data: PendingIndirectSites (LookupLabel, ArmLabel + dc32,
  // ThunkLabel + 24B ExitFunctionLinkData) and PendingJumpThunks (4 insns + 24B ExitFunctionLinkData).
  // Execution only moves forward inside a stub; stop at the stub's terminating branch so RelocateWindow never
  // reads trailing literal words.
  uint64_t End = TargetPC;
  const uint64_t Limit = std::min<uint64_t>(TargetPC + 80ULL, Info.CodeOnlyEnd);
  while (End < Limit) {
    const uint32_t Insn = *reinterpret_cast<const uint32_t*>(End);
    End += 4;
    if (detail::IsBLR(Insn)) {
      break;
    }
    if (detail::IsBR(Insn)) {
      const uint8_t Rn = static_cast<uint8_t>((Insn >> 5) & 0x1FU);
      // LookupLabel ends at `br TMP2` (x11); ThunkLabel / PendingJumpThunk only stop at `br TMP1` (x10) when
      // started directly on it (an earlier `b l_DoLink` branches past `br TMP1` to `l_DoLink..blr TMP1`).
      if (Rn != 10 || End == TargetPC + 4) {
        break;
      }
    }
    if (End == TargetPC + 4 && detail::IsB(Insn)) {
      break;
    }
  }
  return {TargetPC, End};
}

// Computes the non-safe-point window [WindowBegin, WindowEnd) enclosing OrigPC
// inside [RegionBegin, RegionEnd). Guarantees OrigPC is inside the returned
// window and avoids splitting an LL/SC exclusive pair at WindowEnd.
inline bool ComputeWindow(uint64_t OrigPC, uint64_t RegionBegin, uint64_t RegionEnd, std::span<const uint64_t> SafePoints,
                          uint64_t& OutWindowBegin, uint64_t& OutWindowEnd) {
  if (OrigPC < RegionBegin || OrigPC >= RegionEnd || ((OrigPC | RegionBegin | RegionEnd) & 3ULL)) {
    return false;
  }

  // Clamp to the enclosing safe-point interval (PrevSP, NextSP).
  uint64_t Lo = RegionBegin;
  uint64_t Hi = RegionEnd;
  auto It = std::upper_bound(SafePoints.begin(), SafePoints.end(), OrigPC);
  if (It != SafePoints.end() && *It < Hi) {
    Hi = *It;
  }
  if (It != SafePoints.begin()) {
    const uint64_t PrevSP = *(It - 1);
    const uint64_t Bound = (PrevSP < OrigPC) ? (PrevSP + 4) : PrevSP;
    if (Bound > Lo) {
      Lo = Bound;
    }
  }

  // Keep up to kBacktrackBytes before OrigPC (for intra-block loops like rep movsb or LL/SC).
  uint64_t WinBegin = Lo;
  if (OrigPC - WinBegin > kBacktrackBytes) {
    WinBegin = OrigPC - kBacktrackBytes;
  }

  uint64_t WinEnd = std::min<uint64_t>(Hi, WinBegin + static_cast<uint64_t>(kMaxWindowInsts) * 4ULL);
  if (WinEnd <= OrigPC) {
    WinBegin = OrigPC;
    WinEnd = std::min<uint64_t>(Hi, WinBegin + static_cast<uint64_t>(kMaxWindowInsts) * 4ULL);
  }

  // If the window stops before Hi, ensure we do not cut between an exclusive load and its store.
  if (WinEnd < Hi) {
    const uint64_t ScanStart = (WinEnd - WinBegin > 128ULL) ? (WinEnd - 128ULL) : WinBegin;
    bool OpenExclusive = false;
    for (uint64_t PC = ScanStart; PC < WinEnd; PC += 4) {
      const uint32_t Insn = *reinterpret_cast<const uint32_t*>(PC);
      if (detail::IsLoadExclusive(Insn)) {
        OpenExclusive = true;
      } else if (detail::IsStoreExclusive(Insn)) {
        OpenExclusive = false;
      }
    }
    if (OpenExclusive) {
      const uint64_t ExtraLimit = std::min<uint64_t>(Hi, WinEnd + 128ULL);
      while (WinEnd < ExtraLimit) {
        const uint32_t Insn = *reinterpret_cast<const uint32_t*>(WinEnd);
        WinEnd += 4;
        if (detail::IsStoreExclusive(Insn)) {
          // Include a trailing cbnz/cbz retry branch if present.
          if (WinEnd < ExtraLimit && detail::IsCBZOrCBNZ(*reinterpret_cast<const uint32_t*>(WinEnd))) {
            WinEnd += 4;
          }
          break;
        }
      }
    }
  }

  OutWindowBegin = WinBegin;
  OutWindowEnd = WinEnd;
  return WinBegin <= OrigPC && OrigPC < WinEnd;
}

// Relocates instructions in [WindowBegin, WindowEnd) into ScratchBuf (capacity
// ScratchCapacity bytes, typically 64 KB).
//
// `DoorbellOffset` is offsetof(CpuStateFrame, SuspendDoorbell), used only in
// Mode::ContinueCheck (for `ldr w11, [x28, #DoorbellOffset]`).
//
// Caller must hold ScopedJITWrite around this call when ScratchBuf is MAP_JIT,
// and flush I-cache on [ScratchBuf, ScratchBuf + Out.TotalBytesWritten) after.
inline bool RelocateWindow(uint64_t OrigPC, uint64_t WindowBegin, uint64_t WindowEnd, std::span<const uint64_t> SafePoints,
                           uint8_t* ScratchBuf, size_t ScratchCapacity, Mode RelocMode, uint32_t DoorbellOffset, RelocateResult& Out) {
  Out = {};
  if (!ScratchBuf || ScratchCapacity < 4096 || (reinterpret_cast<uintptr_t>(ScratchBuf) & 15ULL)) {
    return false;
  }
  if (OrigPC < WindowBegin || OrigPC >= WindowEnd || ((OrigPC | WindowBegin | WindowEnd) & 3ULL)) {
    return false;
  }

  const size_t NumOrigInsts = static_cast<size_t>((WindowEnd - WindowBegin) >> 2);
  if (NumOrigInsts == 0 || NumOrigInsts > kMaxWindowInsts + 64) {
    return false;
  }

  const auto IsInternalTarget = [&](uint64_t Target) -> bool {
    return Target >= WindowBegin && Target < WindowEnd && ((Target - WindowBegin) & 3ULL) == 0 &&
           !detail::ContainsSorted(SafePoints, Target);
  };

  struct LitItem {
    uint8_t Bytes[16] {};
    uint8_t Size {}; // 4, 8, or 16
    uint8_t Align {};
    uint64_t ScratchOffset {};
  };

  struct PendingStub {
    TrapKind Kind;
    uint64_t TargetHostPC;
    uint64_t OrigPC;
    uint64_t ScratchNextPC;
    uint8_t Reg;
    bool UseContinueCheck; // Emit `ldr x10, =TargetHostPC; b SharedCheck` instead of `brk #0xCAF1`
    uint32_t LitIdx;       // Index into Literals when UseContinueCheck is true
    uint64_t StubOffset;
  };

  std::vector<LitItem> Literals;
  std::vector<PendingStub> Stubs;

  auto AddLit8 = [&](uint64_t Val) -> uint32_t {
    LitItem Item {};
    std::memcpy(Item.Bytes, &Val, 8);
    Item.Size = 8;
    Item.Align = 8;
    Literals.push_back(Item);
    return static_cast<uint32_t>(Literals.size() - 1);
  };

  auto AddDirectStub = [&](TrapKind Kind, uint64_t TargetHostPC, uint64_t OrigBranchPC) -> uint32_t {
    const bool UseCheck = (RelocMode == Mode::ContinueCheck) && (Kind == TrapKind::DirectBranch) &&
                          detail::ContainsSorted(SafePoints, TargetHostPC);
    for (uint32_t i = 0; i < Stubs.size(); ++i) {
      if (Stubs[i].Kind == Kind && Stubs[i].TargetHostPC == TargetHostPC && Stubs[i].UseContinueCheck == UseCheck &&
          (Kind != TrapKind::DirectCall || Stubs[i].OrigPC == OrigBranchPC)) {
        return i;
      }
    }
    PendingStub S {};
    S.Kind = Kind;
    S.TargetHostPC = TargetHostPC;
    S.OrigPC = OrigBranchPC;
    S.UseContinueCheck = UseCheck;
    S.LitIdx = UseCheck ? AddLit8(TargetHostPC) : UINT32_MAX;
    Stubs.push_back(S);
    return static_cast<uint32_t>(Stubs.size() - 1);
  };

  // Pass 1: classify each original instruction, compute its scratch code offset,
  // and allocate literals and exit stubs.
  //
  // Every TBZ/TBNZ reserves 2 instructions so it can always expand to inverted
  // TBZ/TBNZ + B if its target ever exceeds +/-32 KB. All other instructions
  // emit 1 instruction.
  struct InstPlan {
    uint64_t OrigPC;
    uint32_t OrigInsn;
    uint32_t ScratchInsnOffset; // in instructions from ScratchBuf
    uint8_t SlotCount;          // 1 or 2
    uint32_t AuxIdx;            // LitIdx or StubIdx or target orig inst idx
    enum class Action : uint8_t {
      CopyVerbatim,
      Nop,
      LoadLit64,      // ADR / ADRP -> LDR Xd, [pc, #lit]
      LoadLitCopy,    // LDR (literal) -> LDR same opc/V/Rt, [pc, #lit]
      BranchInternal, // B / B.cond / CBZ / CBNZ / TBZ / TBNZ to internal orig inst
      BranchStub,     // B / BL / B.cond / CBZ / CBNZ / TBZ / TBNZ to stub
      IndirectStub,   // BR / BLR / RET -> B stub
    } Kind;
  };

  std::vector<InstPlan> Plan;
  Plan.reserve(NumOrigInsts);
  uint32_t CurInsnOffset = 0;

  for (size_t i = 0; i < NumOrigInsts; ++i) {
    const uint64_t PC = WindowBegin + static_cast<uint64_t>(i) * 4ULL;
    const uint32_t Insn = *reinterpret_cast<const uint32_t*>(PC);
    InstPlan P {.OrigPC = PC, .OrigInsn = Insn, .ScratchInsnOffset = CurInsnOffset, .SlotCount = 1, .AuxIdx = 0, .Kind = InstPlan::Action::CopyVerbatim};

    if (detail::IsADR(Insn) || detail::IsADRP(Insn)) {
      const uint8_t Rd = static_cast<uint8_t>(Insn & 0x1FU);
      if (Rd == 31) {
        P.Kind = InstPlan::Action::Nop;
      } else {
        const uint64_t ImmLo = (Insn >> 29) & 0x3ULL;
        const uint64_t ImmHi = (Insn >> 5) & 0x7FFFFULL;
        const int64_t Imm = detail::SignExtend((ImmHi << 2) | ImmLo, 21);
        const uint64_t Target = detail::IsADRP(Insn) ? ((PC & ~0xFFFULL) + static_cast<uint64_t>(Imm << 12))
                                                     : (PC + static_cast<uint64_t>(Imm));
        P.Kind = InstPlan::Action::LoadLit64;
        P.AuxIdx = AddLit8(Target);
      }
    } else if (detail::IsLDRLiteral(Insn)) {
      const uint32_t Opc = (Insn >> 30) & 0x3U;
      const uint32_t V = (Insn >> 26) & 0x1U;
      if (V == 0 && Opc == 3) {
        // PRFM (literal)
        P.Kind = InstPlan::Action::Nop;
      } else if (V == 1 && Opc == 3) {
        return false; // Unallocated encoding
      } else {
        const int64_t Imm19 = detail::SignExtend((Insn >> 5) & 0x7FFFFULL, 19);
        const uint64_t Target = PC + static_cast<uint64_t>(Imm19 << 2);
        LitItem Item {};
        if (V == 0) {
          if (Opc == 0 || Opc == 2) {
            Item.Size = 4;
            Item.Align = 4;
            std::memcpy(Item.Bytes, reinterpret_cast<const void*>(Target), 4);
          } else {
            Item.Size = 8;
            Item.Align = 8;
            const uint64_t Val = __atomic_load_n(reinterpret_cast<const uint64_t*>(Target), __ATOMIC_ACQUIRE);
            std::memcpy(Item.Bytes, &Val, 8);
          }
        } else {
          if (Opc == 0) {
            Item.Size = 4;
            Item.Align = 4;
            std::memcpy(Item.Bytes, reinterpret_cast<const void*>(Target), 4);
          } else if (Opc == 1) {
            Item.Size = 8;
            Item.Align = 8;
            std::memcpy(Item.Bytes, reinterpret_cast<const void*>(Target), 8);
          } else {
            Item.Size = 16;
            Item.Align = 16;
            std::memcpy(Item.Bytes, reinterpret_cast<const void*>(Target), 16);
          }
        }
        Literals.push_back(Item);
        P.Kind = InstPlan::Action::LoadLitCopy;
        P.AuxIdx = static_cast<uint32_t>(Literals.size() - 1);
      }
    } else if (detail::IsB(Insn)) {
      const int64_t Imm26 = detail::SignExtend(Insn & 0x03FFFFFFULL, 26);
      const uint64_t Target = PC + static_cast<uint64_t>(Imm26 << 2);
      if (IsInternalTarget(Target)) {
        P.Kind = InstPlan::Action::BranchInternal;
        P.AuxIdx = static_cast<uint32_t>((Target - WindowBegin) >> 2);
      } else {
        P.Kind = InstPlan::Action::BranchStub;
        P.AuxIdx = AddDirectStub(TrapKind::DirectBranch, Target, PC);
      }
    } else if (detail::IsBL(Insn)) {
      const int64_t Imm26 = detail::SignExtend(Insn & 0x03FFFFFFULL, 26);
      const uint64_t Target = PC + static_cast<uint64_t>(Imm26 << 2);
      P.Kind = InstPlan::Action::BranchStub;
      P.AuxIdx = AddDirectStub(TrapKind::DirectCall, Target, PC);
    } else if (detail::IsBCond(Insn) || detail::IsCBZOrCBNZ(Insn)) {
      const int64_t Imm19 = detail::SignExtend((Insn >> 5) & 0x7FFFFULL, 19);
      const uint64_t Target = PC + static_cast<uint64_t>(Imm19 << 2);
      if (IsInternalTarget(Target)) {
        P.Kind = InstPlan::Action::BranchInternal;
        P.AuxIdx = static_cast<uint32_t>((Target - WindowBegin) >> 2);
      } else {
        P.Kind = InstPlan::Action::BranchStub;
        P.AuxIdx = AddDirectStub(TrapKind::DirectBranch, Target, PC);
      }
    } else if (detail::IsTBZOrTBNZ(Insn)) {
      const int64_t Imm14 = detail::SignExtend((Insn >> 5) & 0x3FFFULL, 14);
      const uint64_t Target = PC + static_cast<uint64_t>(Imm14 << 2);
      P.SlotCount = 2;
      if (IsInternalTarget(Target)) {
        P.Kind = InstPlan::Action::BranchInternal;
        P.AuxIdx = static_cast<uint32_t>((Target - WindowBegin) >> 2);
      } else {
        P.Kind = InstPlan::Action::BranchStub;
        P.AuxIdx = AddDirectStub(TrapKind::DirectBranch, Target, PC);
      }
    } else if (detail::IsBR(Insn) || detail::IsBLR(Insn) || detail::IsRET(Insn)) {
      const uint8_t Rn = static_cast<uint8_t>((Insn >> 5) & 0x1FU);
      PendingStub S {};
      S.Kind = detail::IsBR(Insn) ? TrapKind::IndirectBranch : (detail::IsBLR(Insn) ? TrapKind::IndirectCall : TrapKind::IndirectRet);
      S.OrigPC = PC;
      S.Reg = Rn;
      S.LitIdx = UINT32_MAX;
      Stubs.push_back(S);
      P.Kind = InstPlan::Action::IndirectStub;
      P.AuxIdx = static_cast<uint32_t>(Stubs.size() - 1);
    }

    Plan.push_back(P);
    CurInsnOffset += P.SlotCount;
  }

  // Fallthrough branch to WindowEnd right after the relocated code.
  const uint32_t FallthroughInsnOffset = CurInsnOffset;
  const uint32_t FallthroughStubIdx = AddDirectStub(TrapKind::DirectBranch, WindowEnd, WindowEnd - 4);
  CurInsnOffset += 1;

  const uint32_t CodeEndInsnOffset = CurInsnOffset;

  // Layout stubs right after relocated code.
  const uint32_t TrapsBeginInsnOffset = CurInsnOffset;
  bool AnyContinueCheck = false;
  for (auto& S : Stubs) {
    S.StubOffset = static_cast<uint64_t>(CurInsnOffset) * 4ULL;
    if (S.UseContinueCheck) {
      AnyContinueCheck = true;
      CurInsnOffset += 2; // ldr x10, =TargetHostPC; b SharedCheck
    } else {
      CurInsnOffset += 1; // brk #0xCAF1
    }
  }

  uint32_t CheckWindowBeginInsn = 0;
  uint32_t CheckWindowEndInsn = 0;
  uint32_t SharedContinueTrapInsn = 0;
  if (AnyContinueCheck) {
    CheckWindowBeginInsn = CurInsnOffset;
    CurInsnOffset += 3; // ldr w11, [x28, #DoorbellOffset]; cbnz w11, +8; br x10
    CheckWindowEndInsn = CurInsnOffset;
    SharedContinueTrapInsn = CurInsnOffset;
    CurInsnOffset += 1; // brk #0xCAF1
  }
  const uint32_t TrapsEndInsnOffset = CurInsnOffset;

  // Layout literals after stubs (16-byte aligned first, then 8-byte, then 4-byte).
  uint64_t CursorByte = static_cast<uint64_t>(CurInsnOffset) * 4ULL;
  for (uint8_t Align : {uint8_t {16}, uint8_t {8}, uint8_t {4}}) {
    for (auto& L : Literals) {
      if (L.Align != Align) {
        continue;
      }
      CursorByte = (CursorByte + Align - 1ULL) & ~(static_cast<uint64_t>(Align) - 1ULL);
      L.ScratchOffset = CursorByte;
      CursorByte += L.Size;
    }
  }
  CursorByte = (CursorByte + 15ULL) & ~15ULL;
  if (CursorByte > ScratchCapacity) {
    return false;
  }

  // Pass 2: emit instructions and literals into ScratchBuf.
  const uint64_t Base = reinterpret_cast<uint64_t>(ScratchBuf);
  auto* Words = reinterpret_cast<uint32_t*>(ScratchBuf);
  Out.CodeBegin = Base;
  Out.CodeEnd = Base + static_cast<uint64_t>(CodeEndInsnOffset) * 4ULL;
  Out.TrapsBegin = Base + static_cast<uint64_t>(TrapsBeginInsnOffset) * 4ULL;
  Out.TrapsEnd = Base + static_cast<uint64_t>(TrapsEndInsnOffset) * 4ULL;
  Out.TotalBytesWritten = CursorByte;
  Out.OrigPCForInsn.assign(CodeEndInsnOffset, 0);

  const size_t EntryOrigIdx = static_cast<size_t>((OrigPC - WindowBegin) >> 2);
  Out.ScratchEntryPC = Base + static_cast<uint64_t>(Plan[EntryOrigIdx].ScratchInsnOffset) * 4ULL;

  for (size_t i = 0; i < Plan.size(); ++i) {
    const auto& P = Plan[i];
    const uint32_t Slot = P.ScratchInsnOffset;
    const uint64_t SlotPC = Base + static_cast<uint64_t>(Slot) * 4ULL;
    Out.OrigPCForInsn[Slot] = P.OrigPC;
    if (P.SlotCount == 2) {
      Out.OrigPCForInsn[Slot + 1] = P.OrigPC;
    }

    switch (P.Kind) {
    case InstPlan::Action::CopyVerbatim: Words[Slot] = P.OrigInsn; break;
    case InstPlan::Action::Nop: Words[Slot] = kNopInsn; break;
    case InstPlan::Action::LoadLit64: {
      const uint8_t Rd = static_cast<uint8_t>(P.OrigInsn & 0x1FU);
      const int64_t Disp = static_cast<int64_t>(Literals[P.AuxIdx].ScratchOffset - static_cast<uint64_t>(Slot) * 4ULL) >> 2;
      if (!detail::EncodeLDRLiteral64(Rd, Disp, Words[Slot])) {
        return false;
      }
      break;
    }
    case InstPlan::Action::LoadLitCopy: {
      const int64_t Disp = static_cast<int64_t>(Literals[P.AuxIdx].ScratchOffset - static_cast<uint64_t>(Slot) * 4ULL) >> 2;
      if (!detail::EncodeImm19Branch(P.OrigInsn, Disp, Words[Slot])) {
        return false;
      }
      break;
    }
    case InstPlan::Action::BranchInternal:
    case InstPlan::Action::BranchStub: {
      const uint64_t DestOffsetBytes =
        (P.Kind == InstPlan::Action::BranchInternal) ? (static_cast<uint64_t>(Plan[P.AuxIdx].ScratchInsnOffset) * 4ULL) : Stubs[P.AuxIdx].StubOffset;
      const int64_t Disp = static_cast<int64_t>(DestOffsetBytes - static_cast<uint64_t>(Slot) * 4ULL) >> 2;
      if (detail::IsB(P.OrigInsn) || detail::IsBL(P.OrigInsn)) {
        if (!detail::EncodeB(Disp, Words[Slot])) {
          return false;
        }
      } else if (detail::IsBCond(P.OrigInsn) || detail::IsCBZOrCBNZ(P.OrigInsn)) {
        if (!detail::EncodeImm19Branch(P.OrigInsn, Disp, Words[Slot])) {
          return false;
        }
      } else if (detail::IsTBZOrTBNZ(P.OrigInsn)) {
        if (detail::EncodeTBZBranch(P.OrigInsn, Disp, Words[Slot])) {
          Words[Slot + 1] = kNopInsn;
        } else {
          // Invert TBZ <-> TBNZ (bit 24) to skip the B instruction when not taken.
          const uint32_t Inverted = P.OrigInsn ^ (1U << 24);
          if (!detail::EncodeTBZBranch(Inverted, 2, Words[Slot]) || !detail::EncodeB(Disp - 1, Words[Slot + 1])) {
            return false;
          }
        }
      } else {
        return false;
      }
      break;
    }
    case InstPlan::Action::IndirectStub: {
      Stubs[P.AuxIdx].ScratchNextPC = SlotPC + 4ULL;
      const int64_t Disp = static_cast<int64_t>(Stubs[P.AuxIdx].StubOffset - static_cast<uint64_t>(Slot) * 4ULL) >> 2;
      if (!detail::EncodeB(Disp, Words[Slot])) {
        return false;
      }
      break;
    }
    }
  }

  // Emit fallthrough jump to FallthroughStubIdx.
  Out.OrigPCForInsn[FallthroughInsnOffset] = WindowEnd - 4;
  {
    const int64_t Disp = static_cast<int64_t>(Stubs[FallthroughStubIdx].StubOffset - static_cast<uint64_t>(FallthroughInsnOffset) * 4ULL) >> 2;
    if (!detail::EncodeB(Disp, Words[FallthroughInsnOffset])) {
      return false;
    }
  }

  // Emit trap stubs and optional shared continue-check window.
  Out.Traps.reserve(Stubs.size() + (AnyContinueCheck ? 1 : 0));
  for (const auto& S : Stubs) {
    const uint32_t Slot = static_cast<uint32_t>(S.StubOffset >> 2);
    if (S.UseContinueCheck) {
      const int64_t LitDisp = static_cast<int64_t>(Literals[S.LitIdx].ScratchOffset - S.StubOffset) >> 2;
      const int64_t CheckDisp = static_cast<int64_t>(CheckWindowBeginInsn) - static_cast<int64_t>(Slot + 1);
      if (!detail::EncodeLDRLiteral64(10, LitDisp, Words[Slot]) || !detail::EncodeB(CheckDisp, Words[Slot + 1])) {
        return false;
      }
    } else {
      Words[Slot] = kXOLTrapInsn;
      Out.Traps.push_back(TrapEntry {
        .StubPC = Base + S.StubOffset,
        .TargetHostPC = S.TargetHostPC,
        .OrigPC = S.OrigPC,
        .ScratchNextPC = S.ScratchNextPC,
        .Kind = S.Kind,
        .Reg = S.Reg,
      });
    }
  }

  if (AnyContinueCheck) {
    // CheckWindowBegin:
    //   ldr w11, [x28, #DoorbellOffset]
    //   cbnz w11, SharedContinueTrap  (+2 instructions)
    //   br x10
    // SharedContinueTrap:
    //   brk #0xCAF1
    if ((DoorbellOffset & 3U) != 0 || (DoorbellOffset >> 2) > 0xFFFU) {
      return false;
    }
    Words[CheckWindowBeginInsn + 0] = detail::EncodeLDR32UnsignedOffset(11, 28, DoorbellOffset);
    Words[CheckWindowBeginInsn + 1] = 0x3500004BU; // cbnz w11, #+8 (+2 insns)
    Words[CheckWindowBeginInsn + 2] = detail::EncodeBR(10);
    Words[SharedContinueTrapInsn] = kXOLTrapInsn;

    Out.CheckWindowBegin = Base + static_cast<uint64_t>(CheckWindowBeginInsn) * 4ULL;
    Out.CheckWindowEnd = Base + static_cast<uint64_t>(CheckWindowEndInsn) * 4ULL;
    Out.SharedContinueTrapPC = Base + static_cast<uint64_t>(SharedContinueTrapInsn) * 4ULL;
    Out.Traps.push_back(TrapEntry {
      .StubPC = Out.SharedContinueTrapPC,
      .TargetHostPC = 0,
      .OrigPC = 0,
      .ScratchNextPC = 0,
      .Kind = TrapKind::ContinueTarget,
      .Reg = 10,
    });
  }

  // Emit literal pool.
  for (const auto& L : Literals) {
    std::memcpy(ScratchBuf + L.ScratchOffset, L.Bytes, L.Size);
  }

  return true;
}

} // namespace FEX::Windows::SuspendRelocator
