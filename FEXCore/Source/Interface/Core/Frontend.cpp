// SPDX-License-Identifier: MIT
/*
$info$
tags: frontend|x86-meta-blocks
desc: Extracts instruction & block meta info, frontend multiblock logic
$end_info$
*/

#include "Interface/Context/Context.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/Core/X86Tables/X86Tables.h"
#include "Interface/Core/LookupCache.h"

#include <array>
#include <algorithm>
#include <cstring>
#include <utility>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/Utils/Telemetry.h>
#include <FEXCore/Utils/TypeDefines.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/fextl/set.h>

namespace FEXCore::Frontend {
#include "Interface/Core/VSyscall/VSyscall.inc"

using namespace FEXCore::X86Tables;

static uint32_t MapModRMToReg(uint8_t REX, uint8_t bits, bool HighBits, bool HasREX, bool HasXMM, bool HasMM, uint8_t InvalidOffset = 16) {
  using GPRArray = std::array<uint32_t, 16>;

  static constexpr GPRArray GPR8BitHighIndexes = {
    // Classical ordering?
    FEXCore::X86State::REG_RAX, FEXCore::X86State::REG_RCX, FEXCore::X86State::REG_RDX, FEXCore::X86State::REG_RBX,
    FEXCore::X86State::REG_RAX, FEXCore::X86State::REG_RCX, FEXCore::X86State::REG_RDX, FEXCore::X86State::REG_RBX,
    FEXCore::X86State::REG_R8,  FEXCore::X86State::REG_R9,  FEXCore::X86State::REG_R10, FEXCore::X86State::REG_R11,
    FEXCore::X86State::REG_R12, FEXCore::X86State::REG_R13, FEXCore::X86State::REG_R14, FEXCore::X86State::REG_R15,
  };

  uint8_t Offset = (REX << 3) | bits;

  if (Offset == InvalidOffset) {
    return FEXCore::X86State::REG_INVALID;
  }

  if (HasXMM) {
    return FEXCore::X86State::REG_XMM_0 + Offset;
  } else if (HasMM) {
    return FEXCore::X86State::REG_MM_0 + bits; // Ignore REX extension for MMX registers
  } else if (!(HighBits && !HasREX)) {
    return FEXCore::X86State::REG_RAX + Offset;
  }

  return GPR8BitHighIndexes[Offset];
}

static uint32_t MapVEXToReg(uint8_t vvvv, bool HasXMM) {
  if (HasXMM) {
    return FEXCore::X86State::REG_XMM_0 + vvvv;
  } else {
    return FEXCore::X86State::REG_RAX + vvvv;
  }
}

Decoder::Decoder(FEXCore::Core::InternalThreadState* Thread)
  : Thread {Thread}
  , CTX {static_cast<FEXCore::Context::ContextImpl*>(Thread->CTX)}
  , PoolObject {CTX->FrontendAllocator, sizeof(FEXCore::X86Tables::DecodedInst) * DefaultDecodedBufferSize} {

  FEX_CONFIG_OPT(ReducedPrecision, X87REDUCEDPRECISION);
  if (ReducedPrecision) {
    X87Table = &FEXCore::X86Tables::X87F64Ops;
  } else {
    X87Table = &FEXCore::X86Tables::X87F80Ops;
  }

  if (CTX->HostFeatures.SupportsAVX() && CTX->HostFeatures.SupportsSVE256()) {
    VEXTable = &FEXCore::X86Tables::VEXTableOps;
    VEXTableGroup = &FEXCore::X86Tables::VEXTableGroupOps;
  } else if (CTX->HostFeatures.SupportsAVX()) {
    VEXTable = &FEXCore::X86Tables::VEXTableOps_AVX128;
    VEXTableGroup = &FEXCore::X86Tables::VEXTableGroupOps_AVX128;
  }
}

int32_t Decoder::CheckRangeExecutable(uint64_t Address, uint64_t Size) {
  // Check for wraparound
  if (Address + Size < Address) {
    // Say that any bytes that wrapped around are unreadable
    return -(Address + Size);
  }

  if (Thread->CurrentFrame->State.Dr7) [[unlikely]] {
    // If Dr7 has anything enabled then check it.
    for (size_t i = 0; i < Core::CPUState::NUM_DEBUG_ADDRESSES; ++i) {
      if (Core::CPUState::IsInstructionBPEnabled(i, Thread->CurrentFrame->State.Dr7)) {
        size_t DrSize = Core::CPUState::BreakpointSize(i, Thread->CurrentFrame->State.Dr7);
        if (Address >= Thread->CurrentFrame->State.Dr[i] && (Address + Size - 1) < (Thread->CurrentFrame->State.Dr[i] + DrSize)) {
          HitBreakpoint = i;
          return false;
        }
      }
    }
  }

  uint64_t RemainingSize = Size;
  while (Address < ExecutableRangeBase || Address + RemainingSize > ExecutableRangeEnd) {
    auto RangeInfo = CTX->SyscallHandler->QueryGuestExecutableRange(Thread, Address);
    ExecutableRangeBase = RangeInfo.Base;
    ExecutableRangeEnd = RangeInfo.Base + RangeInfo.Size;
    ExecutableRangeWritable = RangeInfo.Writable;
    ExecutableRangeValidated = RangeInfo.ValidateCode;

    if (RangeInfo.Size == 0) {
      // Return the number of bytes that couldn't be decoded.
      return -(Size - RemainingSize);
    }

    // An instruction can start in one range and end in the next
    BlockInfo.InWritableRange |= RangeInfo.Writable;
    InstInValidatedRange |= RangeInfo.ValidateCode;

    uint64_t RangeRemainingSize = ExecutableRangeEnd - Address;
    if (RemainingSize > RangeRemainingSize) {
      RemainingSize -= RangeRemainingSize;
      Address += RangeRemainingSize;
    }
  }

  BlockInfo.InWritableRange |= ExecutableRangeWritable;
  InstInValidatedRange |= ExecutableRangeValidated;
  // Say all bytes are readable.
  return Size;
}

// A byte that couldn't be fetched ends the reads of the instruction: another process can make the page readable again
// before the next read, which would then go on past that byte and move where the fetch fault is reported.
uint8_t Decoder::ReadByte() {
  if (HitNonExecutableRange) {
    return 0;
  }
  std::optional<uint8_t> Byte = PeekByte(0);
  if (!Byte || InstructionSize == MAX_INST_SIZE) {
    HitNonExecutableRange = true;
    // Pretend we read 0, the main decode loop will see HitNonExecutableRange and rollback the instruction.
    return 0;
  }

  Instruction[InstructionSize] = *Byte;
  InstructionSize++;
  return *Byte;
}

// Returns how many of the Size bytes at Offset into the current instruction are in InstBytes, copying them from the
// guest's memory on the first call for the instruction or the page. The intervals say what was executable when the
// decoder asked, but another process can take the page away at any moment, as it doesn't wait for the code
// invalidation mutex this compile holds. So the copy is fault-safe: a fault stops it, and the bytes from there on can't
// be fetched, as outside the executable ranges. Only bytes CheckRangeExecutable passed are asked for, and a copy stops
// at the end of their page: the next one can be a guard page, which a read would use up. So each copy starts at the
// instruction or at a page, and its bytes are used only once it returns.
uint8_t Decoder::FetchInstBytes(uint8_t Offset, uint8_t Size) {
  const uint8_t* Start = InstStream.AdjustedInstStream;
  if (Start != InstBytesStart) {
    InstBytesStart = Start;
    InstBytesSize = 0;
    InstBytesFaulted = false;
  }

  const size_t End = std::min<size_t>(size_t {Offset} + Size, InstBytes.size());
  while (InstBytesSize < End && !InstBytesFaulted) {
    const auto From = reinterpret_cast<uint64_t>(Start) + InstBytesSize;
    const auto PageEnd = (From & FEXCore::Utils::FEX_PAGE_MASK) + FEXCore::Utils::FEX_PAGE_SIZE;
    const auto Want = std::min<uint64_t>(InstBytes.size() - InstBytesSize, PageEnd - From);
    const auto Copied = FEXCore::ArchHelpers::Arm64::FaultSafeCopy(&InstBytes[InstBytesSize], reinterpret_cast<const void*>(From), Want);
    InstBytesFaulted = Copied != Want;
    // A copy that faults after some reads lost the page while it ran: none of the page can be fetched, as on hardware
    if (!InstBytesFaulted) {
      InstBytesSize += Copied;
    }
  }

  return InstBytesSize > Offset ? std::min<size_t>(End, InstBytesSize) - Offset : 0;
}

std::optional<uint8_t> Decoder::PeekByte(uint8_t Offset) {
  uint64_t ByteAddress = reinterpret_cast<uint64_t>(InstStream.InstStream + InstructionSize + Offset);
  if (CheckRangeExecutable(ByteAddress, 1) == 1 && FetchInstBytes(InstructionSize + Offset, 1) == 1) {
    return InstBytes[InstructionSize + Offset];
  } else {
    return std::nullopt;
  }
}

std::pair<uint64_t, bool> Decoder::ReadData(uint8_t Size) {
  LOGMAN_THROW_A_FMT(Size != 0 && Size <= sizeof(uint64_t), "Unknown data size to read");

  uint64_t Res = 0;
  uint64_t Address = reinterpret_cast<uint64_t>(InstStream.InstStream + InstructionSize);
  const uint8_t FieldOffset = InstructionSize;
  LastFieldReadOffset = FieldOffset;
  LastFieldReadSize = Size;
  // See ReadByte
  auto ReadableSize = HitNonExecutableRange ? 0 : CheckRangeExecutable(Address, Size);
  if (ReadableSize == Size) {
    if (const auto Fetched = FetchInstBytes(InstructionSize, Size); Fetched != Size) {
      ReadableSize = -int32_t {Fetched};
    }
  }
  if (ReadableSize == Size) {
    std::memcpy(&Res, &InstBytes[InstructionSize], Size);
  } else {
    // See PeekByte, this specific case may cause some executable memory to read as 0 but it doesn't matter as the entire instruction will be rolled back anyway.
    Res = 0;
  }

  // Skip the number of decoded bytes regardless to get instruction size.
  // Even partially decoded instruction.
#if defined(ASSERTIONS_ENABLED) && ASSERTIONS_ENABLED
  for (size_t i = 0; i < std::abs(ReadableSize); ++i) {
    ReadByte();
  }
#else
  SkipBytes(std::abs(ReadableSize));
#endif
  // Only once the readable bytes are skipped, as ReadByte reads nothing more after it
  if (ReadableSize != Size) {
    HitNonExecutableRange = true;
  }

  // WritableCodeUnchanged and CodeMatchesDecoded compare Instruction with the guest's memory, so it gets the bytes this
  // read took, not a second read of them. A field that wasn't read, or that ends past the length limit, ends what is
  // compared. All of Res is stored, which needs no call: the bytes past the field are zero, as they were, until a later
  // read stores them.
  if (ReadableSize == Size && size_t {FieldOffset} + Size <= MAX_INST_SIZE) [[likely]] {
    std::memcpy(&Instruction[FieldOffset], &Res, sizeof(Res));
  } else {
    UnfetchedOffset = std::min(UnfetchedOffset, FieldOffset);
  }

  if (Relocations) {
    uint32_t SectionOffset = static_cast<uint32_t>(Address - SectionMinAddress);
    if (auto It = Relocations->find(SectionOffset); It != Relocations->end()) {
      if (It->second == GuestRelocationType::Rel32 && Size == 4) {
        return {static_cast<int64_t>(static_cast<int32_t>(Res) - static_cast<int32_t>(EntryPoint)), true};
      } else if (It->second == GuestRelocationType::Rel64 && Size == 8) {
        return {static_cast<int64_t>(Res) - static_cast<int64_t>(EntryPoint), true};
      } else {
        HitBadRelocation = true;
        Res = 0;
      }
    }
  }

  return {Res, false};
}

void Decoder::DecodeModRM_16(X86Tables::DecodedOperand* Operand, X86Tables::ModRMDecoded ModRM) {
  // 16bit modrm behaves similar to SIB but encoded directly in modrm
  // mod != 0b11 case
  // RM    | Result
  // ===============
  // 0b000 | [BX + SI]
  // 0b001 | [BX + DI]
  // 0b010 | [BP + SI]
  // 0b011 | [BP + DI]
  // 0b100 | [SI]
  // 0b101 | [DI]
  // 0b110 | {[BP], disp16}
  // 0b111 | [BX]
  // if mod = 0b00
  //    0b110 = disp16
  // if mod = 0b01
  //    All encodings gain 8bit displacement
  //    0b110 = [BP] + disp8
  // if mod = 0b10
  //    All encodings gain 16bit displacement
  //    0b110 = [BP] + disp16
  uint32_t Literal {};
  uint8_t DisplacementSize {};
  if ((ModRM.mod == 0 && ModRM.rm == 0b110) || ModRM.mod == 0b10) {
    DisplacementSize = 2;
  } else if (ModRM.mod == 0b01) {
    DisplacementSize = 1;
  }
  if (DisplacementSize) {
    bool IsRelocation = false;
    std::tie(Literal, IsRelocation) = ReadData(DisplacementSize);
    LOGMAN_THROW_A_FMT(!IsRelocation, "1/2 byte relocations unsupported");
    if (DisplacementSize == 1) {
      Literal = static_cast<int8_t>(Literal);
    }
  }

  Operand->Type = DecodedOperand::OpType::SIB;
  Operand->Data.SIB.Scale = 1;
  Operand->Data.SIB.Offset = Literal;
  Operand->Data.SIB.PatchableDisp = false;

  // Only called when ModRM.mod != 0b11
  struct Encodings {
    uint8_t Base;
    uint8_t Index;
  };
  constexpr static std::array<Encodings, 24> Lookup = {{
    // Mod = 0b00
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_RSI},
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_RDI},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_RSI},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_RDI},
    {FEXCore::X86State::REG_RSI, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RDI, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_INVALID, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_INVALID},
    // Mod = 0b01
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_RSI},
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_RDI},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_RSI},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_RDI},
    {FEXCore::X86State::REG_RSI, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RDI, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_INVALID},
    // Mod = 0b10
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_RSI},
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_RDI},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_RSI},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_RDI},
    {FEXCore::X86State::REG_RSI, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RDI, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RBP, FEXCore::X86State::REG_INVALID},
    {FEXCore::X86State::REG_RBX, FEXCore::X86State::REG_INVALID},
  }};

  uint8_t LookupIndex = ModRM.mod << 3 | ModRM.rm;
  auto it = Lookup[LookupIndex];
  Operand->Data.SIB.Base = it.Base;
  Operand->Data.SIB.Index = it.Index;
}

void Decoder::DecodeModRM_64(X86Tables::DecodedOperand* Operand, X86Tables::ModRMDecoded ModRM) {
  uint8_t Displacement {};
  // Do we have an offset?
  if (ModRM.mod == 0b01) {
    Displacement = 1;
  } else if (ModRM.mod == 0b10) {
    Displacement = 4;
  } else if (ModRM.mod == 0 && ModRM.rm == 0b101) {
    Displacement = 4;
  }

  // Calculate SIB
  bool HasSIB = ((ModRM.mod != 0b11) && (ModRM.rm == 0b100));

  if (HasSIB) {
    FEXCore::X86Tables::SIBDecoded SIB;
    if (DecodeInst->Flags & DecodeFlags::FLAG_DECODED_SIB) {
      SIB.Hex = DecodeInst->SIB;
    } else {
      // Haven't yet grabbed SIB, pull it now
      DecodeInst->SIB = ReadByte();
      SIB.Hex = DecodeInst->SIB;
      DecodeInst->Flags |= DecodeFlags::FLAG_DECODED_SIB;
    }

    // If the SIB base is 0b101, aka BP or R13 then we have a 32bit displacement
    if (ModRM.mod == 0b00 && ModRM.rm == 0b100 && SIB.base == 0b101) {
      Displacement = 4;
    }

    // SIB
    Operand->Type = DecodedOperand::OpType::SIB;
    Operand->Data.SIB.Scale = 1 << SIB.scale;
    Operand->Data.SIB.PatchableDisp = false;

    // The invalid encoding types are described at Table 1-12. "promoted nsigned is always non-zero"
    {
      // If we have a VSIB byte (as opposed to SIB), then the index register is a vector.
      // DecodeInst->TableInfo may be null in the case of 3DNow! ModRM decoding.
      const bool IsIndexVector = DecodeInst->TableInfo && (DecodeInst->TableInfo->Flags & InstFlags::FLAGS_VEX_VSIB) != 0;
      uint8_t InvalidSIBIndex = 0b100; ///< SIB Index where there is no register encoding.
      if (IsIndexVector) {
        DecodeInst->Flags |= X86Tables::DecodeFlags::FLAG_VSIB_BYTE;
        InvalidSIBIndex = ~0; ///< No Invalid SIB Index with Index Vectors.
      }

      const uint8_t IndexREX = (DecodeInst->Flags & DecodeFlags::FLAG_REX_XGPR_X) != 0 ? 1 : 0;
      const uint8_t BaseREX = (DecodeInst->Flags & DecodeFlags::FLAG_REX_XGPR_B) != 0 ? 1 : 0;

      Operand->Data.SIB.Index = MapModRMToReg(IndexREX, SIB.index, false, false, IsIndexVector, false, InvalidSIBIndex);
      Operand->Data.SIB.Base = MapModRMToReg(BaseREX, SIB.base, false, false, false, false, ModRM.mod == 0 ? 0b101 : 16);
    }

    LOGMAN_THROW_A_FMT(Displacement <= 4, "Number of bytes should be <= 4 for literal src");

    if (Displacement) {
      auto [Literal, IsRelocation] = ReadData(Displacement);
      if (IsRelocation) {
        Operand->Type = DecodedOperand::OpType::SIBRelocation;
      }
      if (Displacement == 1) {
        Literal = static_cast<int8_t>(Literal);
      }
      Operand->Data.SIB.Offset = Literal;
    }
  } else if (ModRM.mod == 0) {
    // Explained in Table 1-14. "Operand Addressing Using ModRM and SIB Bytes"
    if (ModRM.rm == 0b101) {
      // 32bit Displacement
      auto [Literal, IsRelocation] = ReadData(4);
      Operand->Type = IsRelocation ? DecodedOperand::OpType::RIPRelativeRelocation : DecodedOperand::OpType::RIPRelative;
      Operand->Data.RIPLiteral.Value = Literal;
      Operand->Data.RIPLiteral.PatchableDisp = false;
    } else {
      // Register-direct addressing
      Operand->Type = DecodedOperand::OpType::GPRDirect;
      Operand->Data.GPR.GPR = MapModRMToReg(DecodeInst->Flags & DecodeFlags::FLAG_REX_XGPR_B ? 1 : 0, ModRM.rm, false, false, false, false);
    }
  } else {
    uint8_t DisplacementSize = ModRM.mod == 1 ? 1 : 4;
    auto [Literal, IsRelocation] = ReadData(DisplacementSize);
    if (DisplacementSize == 1) {
      Literal = static_cast<int8_t>(Literal);
    }

    Operand->Type = IsRelocation ? DecodedOperand::OpType::GPRIndirectRelocation : DecodedOperand::OpType::GPRIndirect;
    Operand->Data.GPRIndirect.GPR = MapModRMToReg(DecodeInst->Flags & DecodeFlags::FLAG_REX_XGPR_B ? 1 : 0, ModRM.rm, false, false, false, false);
    Operand->Data.GPRIndirect.Displacement = Literal;
    Operand->Data.GPRIndirect.PatchableDisp = false;
  }
}

Decoder::DecodedBlockStatus Decoder::NormalOp(const FEXCore::X86Tables::X86InstInfo* Info, uint16_t Op, DecodedHeader Options) {
  if (Info->Type == FEXCore::X86Tables::TYPE_ARCH_DISPATCHER) [[unlikely]] {
    // Dispatcher Op.
    // TODO: Move this in to `NormalOpHeader`, Dispatch tables have a bug currently where some subtables don't inherit flags correctly.
    // Can be seen by running FEX asm tests if this is removed.
    return NormalOp(&Info->OpcodeDispatcher.Indirect[BlockInfo.Is64BitMode ? 1 : 0], Op);
  }

  DecodeInst->OP = Op;
  DecodeInst->TableInfo = Info;

  if (Info->Type == FEXCore::X86Tables::TYPE_UNKNOWN) {
    return DecodedBlockStatus::INVALID_INST;
  }

  if (Info->Type == FEXCore::X86Tables::TYPE_INVALID) {
    return DecodedBlockStatus::INVALID_INST;
  }

  if (Info->Type == FEXCore::X86Tables::TYPE_UNIMPLEMENTED) {
    return DecodedBlockStatus::UNIMPLEMENTED_INST;
  }

  if (!(Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SUPPORTS_LOCK) && (DecodeInst->Flags & DecodeFlags::FLAG_LOCK)) {
    // Instruction has lock prefix but doesn't support lock.
    return DecodedBlockStatus::UNIMPLEMENTED_INST;
  }

  LOGMAN_THROW_A_FMT(!(Info->Type >= FEXCore::X86Tables::TYPE_GROUP_1 && Info->Type <= FEXCore::X86Tables::TYPE_GROUP_P), "Group Ops "
                                                                                                                          "should have "
                                                                                                                          "been decoded "
                                                                                                                          "before this!");

  uint8_t DestSize {};
  const bool HasWideningDisplacement =
    (FEXCore::X86Tables::DecodeFlags::GetOpAddr(DecodeInst->Flags, 0) & FEXCore::X86Tables::DecodeFlags::FLAG_WIDENING_SIZE_LAST) != 0 ||
    (Options.w && BlockInfo.Is64BitMode);
  const bool HasNarrowingDisplacement =
    (FEXCore::X86Tables::DecodeFlags::GetOpAddr(DecodeInst->Flags, 0) & FEXCore::X86Tables::DecodeFlags::FLAG_OPERAND_SIZE_LAST) != 0;

  const bool HasXMMFlags = (Info->Flags & InstFlags::FLAGS_XMM_FLAGS) != 0;
  bool HasXMMSrc =
    HasXMMFlags && !HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_SRC_GPR) && !HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_MMX_SRC);
  bool HasXMMDst =
    HasXMMFlags && !HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_DST_GPR) && !HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_MMX_DST);
  bool HasMMSrc =
    HasXMMFlags && !HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_SRC_GPR) && HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_MMX_SRC);
  bool HasMMDst =
    HasXMMFlags && !HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_DST_GPR) && HAS_XMM_SUBFLAG(Info->Flags, InstFlags::FLAGS_SF_MMX_DST);

  // Is ModRM present via explicit instruction encoded or REX?
  const bool HasMODRM = !!(Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_MODRM);

  const bool HasREX = !!(DecodeInst->Flags & DecodeFlags::FLAG_REX_PREFIX);
  const bool Has16BitAddressing = !BlockInfo.Is64BitMode && DecodeInst->Flags & DecodeFlags::FLAG_ADDRESS_SIZE;

  if (Options.w && (Info->Flags & InstFlags::FLAGS_REX_W_0)) {
    return DecodedBlockStatus::INVALID_INST;
  } else if (!Options.w && (Info->Flags & InstFlags::FLAGS_REX_W_1)) {
    return DecodedBlockStatus::INVALID_INST;
  }

  if (Options.L && (Info->Flags & InstFlags::FLAGS_VEX_L_0)) {
    return DecodedBlockStatus::INVALID_INST;
  } else if (!Options.L && (Info->Flags & InstFlags::FLAGS_VEX_L_1)) {
    return DecodedBlockStatus::INVALID_INST;
  }

  const bool UseVEXL = Options.L && !(Info->Flags & InstFlags::FLAGS_VEX_L_IGNORE);

  // This is used for ModRM register modification
  // For both modrm.reg and modrm.rm(when mod == 0b11) when value is >= 0b100
  // then it changes from expected registers to the high 8bits of the lower registers
  // Bit annoying to support
  // In the case of no modrm (REX in byte situation) then it is unaffected
  bool Is8BitSrc {};
  bool Is8BitDest {};

  // If we require ModRM and haven't decoded it yet, do it now
  // Some instructions have to read modrm upfront, others do it later
  if (HasMODRM && !(DecodeInst->Flags & DecodeFlags::FLAG_DECODED_MODRM)) {
    DecodeInst->ModRM = ReadByte();
    DecodeInst->Flags |= DecodeFlags::FLAG_DECODED_MODRM;
  }

  // New instruction size decoding
  {
    // Decode destinations first
    const auto DstSizeFlag = FEXCore::X86Tables::InstFlags::GetSizeDstFlags(Info->Flags);
    const auto SrcSizeFlag = FEXCore::X86Tables::InstFlags::GetSizeSrcFlags(Info->Flags);

    if (DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_8BIT) {
      DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_8BIT);
      DestSize = 1;
      Is8BitDest = true;
    } else if (DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_16BIT) {
      DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_16BIT);
      DestSize = 2;
    } else if (DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_128BIT) {
      if (UseVEXL) {
        DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_256BIT);
        DestSize = 32;
      } else {
        DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_128BIT);
        DestSize = 16;
      }
    } else if (DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_256BIT) {
      DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_256BIT);
      DestSize = 32;
    } else if (HasNarrowingDisplacement &&
               (DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_DEF || DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_64BITDEF)) {
      // See table 1-2. Operand-Size Overrides for this decoding
      // If the default operating mode is 32bit and we have the operand size flag then the operating size drops to 16bit
      DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_16BIT);
      DestSize = 2;
    } else if ((HasXMMDst || HasMMDst || BlockInfo.Is64BitMode) && (HasWideningDisplacement || DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_64BIT ||
                                                                    DstSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_64BITDEF)) {
      DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_64BIT);
      DestSize = 8;
    } else {
      DecodeInst->Flags |= DecodeFlags::GenSizeDstSize(DecodeFlags::SIZE_32BIT);
      DestSize = 4;
    }

    // Decode sources
    if (SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_8BIT) {
      DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_8BIT);
      Is8BitSrc = true;
    } else if (SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_16BIT) {
      DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_16BIT);
    } else if (SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_128BIT) {
      if (UseVEXL) {
        DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_256BIT);
      } else {
        DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_128BIT);
      }
    } else if (SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_256BIT) {
      DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_256BIT);
    } else if (HasNarrowingDisplacement &&
               (SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_DEF || SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_64BITDEF)) {
      // See table 1-2. Operand-Size Overrides for this decoding
      // If the default operating mode is 32bit and we have the operand size flag then the operating size drops to 16bit
      DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_16BIT);
    } else if ((HasXMMSrc || HasMMSrc || BlockInfo.Is64BitMode) && (HasWideningDisplacement || SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_64BIT ||
                                                                    SrcSizeFlag == FEXCore::X86Tables::InstFlags::SIZE_64BITDEF)) {
      DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_64BIT);
    } else {
      DecodeInst->Flags |= DecodeFlags::GenSizeSrcSize(DecodeFlags::SIZE_32BIT);
    }
  }

  auto* CurrentDest = &DecodeInst->Dest;

  if (HAS_NON_XMM_SUBFLAG(Info->Flags, FEXCore::X86Tables::InstFlags::FLAGS_SF_REX_IN_BYTE)) {
    LOGMAN_THROW_A_FMT(!HasMODRM, "This instruction shouldn't have ModRM!");

    // If the REX is in the byte that means the lower nibble of the OP contains the destination GPR
    // This also means that the destination is always a GPR on these ones
    // ADDITIONALLY:
    // If there is a REX prefix then that allows extended GPR usage
    CurrentDest->Type = DecodedOperand::OpType::GPR;
    DecodeInst->Dest.Data.GPR.HighBits = (Is8BitDest && !HasREX && (Op & 0b111) >= 0b100);
    CurrentDest->Data.GPR.GPR =
      MapModRMToReg(DecodeInst->Flags & DecodeFlags::FLAG_REX_XGPR_B ? 1 : 0, Op & 0b111, Is8BitDest, HasREX, false, false);

    if (CurrentDest->Data.GPR.GPR == FEXCore::X86State::REG_INVALID) {
      return DecodedBlockStatus::INVALID_INST;
    }
  }

  uint8_t Bytes = Info->MoreBytes;

  if ((Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_DISPLACE_SIZE_MUL_2) && HasWideningDisplacement) {
    Bytes <<= 1;
  }
  if ((Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_DISPLACE_SIZE_DIV_2) && HasNarrowingDisplacement) {
    Bytes >>= 1;
  }

  if ((Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_MEM_OFFSET) && (DecodeInst->Flags & DecodeFlags::FLAG_ADDRESS_SIZE)) {
    // If we have a memory offset and have the address size override then divide it just like narrowing displacement
    Bytes >>= 1;
  }

  auto ModRMOperand = [&](FEXCore::X86Tables::DecodedOperand& GPR, FEXCore::X86Tables::DecodedOperand& NonGPR, bool HasXMMGPR,
                          bool HasXMMNonGPR, bool HasMMGPR, bool HasMMNonGPR, bool GPR8Bit, bool NonGPR8Bit) {
    FEXCore::X86Tables::ModRMDecoded ModRM;
    ModRM.Hex = DecodeInst->ModRM;

    if (ModRM.reg != 0b000 && (Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SF_MOD_ZERO_REG)) {
      return false;
    }

    if (ModRM.mod == 0b11 && (Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SF_MOD_MEM_ONLY)) {
      return false;
    }

    if (ModRM.mod != 0b11 && (Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SF_MOD_REG_ONLY)) {
      return false;
    }

    // Decode the GPR source first
    GPR.Type = DecodedOperand::OpType::GPR;
    GPR.Data.GPR.HighBits = (GPR8Bit && ModRM.reg >= 0b100 && !HasREX);
    GPR.Data.GPR.GPR = MapModRMToReg(DecodeInst->Flags & DecodeFlags::FLAG_REX_XGPR_R ? 1 : 0, ModRM.reg, GPR8Bit, HasREX, HasXMMGPR, HasMMGPR);

    if (GPR.Data.GPR.GPR == FEXCore::X86State::REG_INVALID) {
      return false;
    }

    // ModRM.mod == 0b11 == Register
    // ModRM.Mod != 0b11 == Register-direct addressing
    if (ModRM.mod == 0b11) {
      NonGPR.Type = DecodedOperand::OpType::GPR;
      NonGPR.Data.GPR.HighBits = (NonGPR8Bit && ModRM.rm >= 0b100 && !HasREX);
      NonGPR.Data.GPR.GPR =
        MapModRMToReg(DecodeInst->Flags & DecodeFlags::FLAG_REX_XGPR_B ? 1 : 0, ModRM.rm, NonGPR8Bit, HasREX, HasXMMNonGPR, HasMMNonGPR);
      if (NonGPR.Data.GPR.GPR == FEXCore::X86State::REG_INVALID) {
        return false;
      }
    } else {
      // Only decode if we haven't pre-decoded
      if (NonGPR.IsNone()) {
        auto Disp = DecodeModRMs_Disp[Has16BitAddressing];
        (this->*Disp)(&NonGPR, ModRM);
      }
    }

    return true;
  };

  size_t CurrentSrc = 0;

  const auto VEXOperand = Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_VEX_SRC_MASK;
  if (VEXOperand == FEXCore::X86Tables::InstFlags::FLAGS_VEX_NO_OPERAND && Options.vvvv) {
    return DecodedBlockStatus::INVALID_INST;
  }

  if (VEXOperand == FEXCore::X86Tables::InstFlags::FLAGS_VEX_1ST_SRC) {
    DecodeInst->Src[CurrentSrc].Type = DecodedOperand::OpType::GPR;
    DecodeInst->Src[CurrentSrc].Data.GPR.HighBits = false;

    // If we have XMM flags at all, then SRC 1 cannot be a GPR. The only case where
    // this is possible is with BMI1 and BMI2 instructions (which are all GPR-based
    // and don't use XMM flags)
    DecodeInst->Src[CurrentSrc].Data.GPR.GPR = MapVEXToReg(Options.vvvv, HasXMMFlags);

    ++CurrentSrc;
  }

  if (Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_MODRM) {
    if (Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SF_MOD_DST) {
      if (!ModRMOperand(DecodeInst->Src[CurrentSrc], DecodeInst->Dest, HasXMMSrc, HasXMMDst, HasMMSrc, HasMMDst, Is8BitSrc, Is8BitDest)) {
        return DecodedBlockStatus::INVALID_INST;
      }
    } else {
      if (!ModRMOperand(DecodeInst->Dest, DecodeInst->Src[CurrentSrc], HasXMMDst, HasXMMSrc, HasMMDst, HasMMSrc, Is8BitDest, Is8BitSrc)) {
        return DecodedBlockStatus::INVALID_INST;
      }
    }
    ++CurrentSrc;
  }

  if (VEXOperand == FEXCore::X86Tables::InstFlags::FLAGS_VEX_2ND_SRC) {
    DecodeInst->Src[CurrentSrc].Type = DecodedOperand::OpType::GPR;
    DecodeInst->Src[CurrentSrc].Data.GPR.HighBits = false;
    DecodeInst->Src[CurrentSrc].Data.GPR.GPR = MapVEXToReg(Options.vvvv, HasXMMSrc);
    ++CurrentSrc;
  }

  if (VEXOperand == FEXCore::X86Tables::InstFlags::FLAGS_VEX_DST) {
    CurrentDest->Type = DecodedOperand::OpType::GPR;
    CurrentDest->Data.GPR.HighBits = false;
    CurrentDest->Data.GPR.GPR = MapVEXToReg(Options.vvvv, HasXMMDst);
  }

  if (Bytes <= 8 && Bytes > 0) {
    auto [Literal, IsRelocation] = ReadData(Bytes);
    if (IsRelocation) {
      DecodeInst->Src[CurrentSrc].Type = DecodedOperand::OpType::LiteralRelocation;
      DecodeInst->Src[CurrentSrc].Data.LiteralRelocation.EntrypointOffset = Literal;
    } else {
      DecodeInst->Src[CurrentSrc].Data.Literal.Size = Bytes;

      if ((Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SRC_SEXT) ||
          (DecodeFlags::GetSizeDstFlags(DecodeInst->Flags) == DecodeFlags::SIZE_64BIT &&
           Info->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SRC_SEXT64BIT)) {
        if (Bytes == 1) {
          Literal = static_cast<int8_t>(Literal);
        } else if (Bytes == 2) {
          Literal = static_cast<int16_t>(Literal);
        } else {
          Literal = static_cast<int32_t>(Literal);
        }
        DecodeInst->Src[CurrentSrc].Data.Literal.Size = DestSize;
      }

      DecodeInst->Src[CurrentSrc].Type = DecodedOperand::OpType::Literal;
      DecodeInst->Src[CurrentSrc].Data.Literal.Value = Literal;
    }

    Bytes = 0;
  } else {
    // All real x86 instructions have byte sizes that are 8-bytes or less.
    // Thunk instruction has an additional 32-byte SHA256 payload that needs to be accounted for.
    UnfetchedOffset = std::min(UnfetchedOffset, InstructionSize);
    InstructionSize += Bytes;
    Bytes = 0;
  }

  if ((DecodeInst->Flags & DecodeFlags::FLAG_LOCK) && DecodeInst->Dest.IsGPR()) {
    // Instruction has lock prefix, but the destination isn't memory, this is invalid.
    return DecodedBlockStatus::UNIMPLEMENTED_INST;
  }

  LOGMAN_THROW_A_FMT(Bytes == 0, "Inst at 0x{:x}: 0x{:04x} '{}' Had an instruction of size {} with {} remaining", DecodeInst->PC,
                     DecodeInst->OP, DecodeInst->TableInfo->Name ?: "UND", InstructionSize, Bytes);
  DecodeInst->InstSize = InstructionSize;
  return DecodedBlockStatus::SUCCESS;
}

Decoder::DecodedBlockStatus Decoder::NormalOpHeader(const FEXCore::X86Tables::X86InstInfo* Info, uint16_t Op) {
  DecodeInst->OPRaw = DecodeInst->OP = Op;
  DecodeInst->TableInfo = Info;

  if (Info->Type == FEXCore::X86Tables::TYPE_UNKNOWN) {
    return DecodedBlockStatus::INVALID_INST;
  }

  if (Info->Type == FEXCore::X86Tables::TYPE_INVALID) {
    return DecodedBlockStatus::INVALID_INST;
  }

  if (Info->Type == FEXCore::X86Tables::TYPE_UNIMPLEMENTED) {
    return DecodedBlockStatus::UNIMPLEMENTED_INST;
  }

  LOGMAN_THROW_A_FMT(Info->Type != FEXCore::X86Tables::TYPE_REX_PREFIX, "REX PREFIX should have been decoded before this!");

  // A normal instruction is the most likely.
  if (Info->Type == FEXCore::X86Tables::TYPE_INST) [[likely]] {
    return NormalOp(Info, Op);
  } else if (Info->Type == FEXCore::X86Tables::TYPE_ARCH_DISPATCHER) [[unlikely]] {
    // Dispatcher Op.
    return NormalOp(&Info->OpcodeDispatcher.Indirect[BlockInfo.Is64BitMode ? 1 : 0], Op);
  } else if (Info->Type >= FEXCore::X86Tables::TYPE_GROUP_1 && Info->Type <= FEXCore::X86Tables::TYPE_GROUP_11) {
    uint8_t ModRMByte = ReadByte();
    DecodeInst->ModRM = ModRMByte;
    DecodeInst->Flags |= DecodeFlags::FLAG_DECODED_MODRM;

    FEXCore::X86Tables::ModRMDecoded ModRM;
    ModRM.Hex = DecodeInst->ModRM;

#define OPD(group, prefix, Reg) (((group - FEXCore::X86Tables::TYPE_GROUP_1) << 6) | (prefix) << 3 | (Reg))
    Op = OPD(Info->Type, Info->MoreBytes, ModRM.reg);
    return NormalOp(&PrimaryInstGroupOps[Op], Op);
#undef OPD
  } else if (Info->Type >= FEXCore::X86Tables::TYPE_GROUP_6 && Info->Type <= FEXCore::X86Tables::TYPE_GROUP_P) {
#define OPD(group, prefix, Reg) (((group - FEXCore::X86Tables::TYPE_GROUP_6) << 5) | (prefix) << 3 | (Reg))
    constexpr uint16_t PF_NONE = 0;
    constexpr uint16_t PF_F3 = 1;
    constexpr uint16_t PF_66 = 2;
    constexpr uint16_t PF_F2 = 3;

    uint16_t PrefixType = PF_NONE;
    if (LastEscapePrefix == 0xF3) {
      PrefixType = PF_F3;
    } else if (LastEscapePrefix == 0xF2) {
      PrefixType = PF_F2;
    } else if (LastEscapePrefix == 0x66) {
      PrefixType = PF_66;
    }

    // We have ModRM
    uint8_t ModRMByte = ReadByte();
    DecodeInst->ModRM = ModRMByte;
    DecodeInst->Flags |= DecodeFlags::FLAG_DECODED_MODRM;

    FEXCore::X86Tables::ModRMDecoded ModRM;
    ModRM.Hex = DecodeInst->ModRM;

    uint16_t LocalOp = OPD(Info->Type, PrefixType, ModRM.reg);
    const FEXCore::X86Tables::X86InstInfo* LocalInfo = &SecondInstGroupOps[LocalOp];
#undef OPD
    if (LocalInfo->Type == FEXCore::X86Tables::TYPE_SECOND_GROUP_MODRM && ModRM.mod == 0b11) {
      // Everything in this group is privileged instructions aside from XGETBV
      constexpr std::array<uint8_t, 8> RegToField = {
        255, 0, 1, 2, 255, 3, 255, 4,
      };
      uint8_t Field = RegToField[ModRM.reg];
      if (Field == 255) {
        return DecodedBlockStatus::INVALID_INST;
      }

      LocalOp = (Field << 3) | ModRM.rm;
      return NormalOp(&SecondModRMTableOps[LocalOp], LocalOp);
    } else if (LocalInfo->Type == FEXCore::X86Tables::TYPE_SECOND_GROUP_MODRM && ModRM.reg == 5) {
      // Special case 0x0F 0x01 /5 group as they are currently all reserved.
      return DecodedBlockStatus::UNIMPLEMENTED_INST;
    } else {
      return NormalOp(&SecondInstGroupOps[LocalOp], LocalOp);
    }
  } else if (Info->Type == FEXCore::X86Tables::TYPE_X87_TABLE_PREFIX) {
    // We have ModRM
    uint8_t ModRMByte = ReadByte();
    DecodeInst->ModRM = ModRMByte;
    DecodeInst->Flags |= DecodeFlags::FLAG_DECODED_MODRM;

    uint16_t X87Op = ((Op - 0xD8) << 8) | ModRMByte;
    return NormalOp(&(*X87Table)[X87Op], X87Op);
  } else if (Info->Type == FEXCore::X86Tables::TYPE_VEX_TABLE_PREFIX) {
    if (!VEXTable) {
      // AVX not enabled.
      return DecodedBlockStatus::INVALID_INST;
    }

    uint16_t map_select = 1;
    uint16_t pp = 0;
    const uint8_t Byte1 = ReadByte();
    DecodedHeader options {};

    if ((Byte1 & 0b10000000) == 0) {
      if (!BlockInfo.Is64BitMode) {
        return DecodedBlockStatus::INVALID_INST;
      }

      DecodeInst->Flags |= DecodeFlags::FLAG_REX_XGPR_R;
    }

    if (Op == 0xC5) { // Two byte VEX
      pp = Byte1 & 0b11;
      const uint8_t vvvv = ((Byte1 & 0b01111000) >> 3);
      if (!BlockInfo.Is64BitMode && vvvv <= 0b0111) {
        // Invalid on 32-bit, can't use the high registers.
        return DecodedBlockStatus::INVALID_INST;
      }
      options.vvvv = 15 - vvvv;
      options.L = (Byte1 & 0b100) != 0;
    } else { // 0xC4 = Three byte VEX
      const uint8_t Byte2 = ReadByte();
      pp = Byte2 & 0b11;
      map_select = Byte1 & 0b11111;
      const uint8_t vvvv = ((Byte2 & 0b01111000) >> 3);
      if (!BlockInfo.Is64BitMode && vvvv <= 0b0111) {
        // Invalid on 32-bit, can't use the high registers.
        return DecodedBlockStatus::INVALID_INST;
      }
      options.vvvv = 15 - vvvv;
      options.w = (Byte2 & 0b10000000) != 0;
      options.L = (Byte2 & 0b100) != 0;
      if ((Byte1 & 0b01000000) == 0) {
        if (!BlockInfo.Is64BitMode) {
          return DecodedBlockStatus::INVALID_INST;
        }
        DecodeInst->Flags |= DecodeFlags::FLAG_REX_XGPR_X;
      }
      if (BlockInfo.Is64BitMode && (Byte1 & 0b00100000) == 0) {
        DecodeInst->Flags |= DecodeFlags::FLAG_REX_XGPR_B;
      }
      if (options.w) {
        DecodeInst->Flags |= DecodeFlags::FLAG_OPTION_AVX_W;
      }
      if (!(map_select >= 1 && map_select <= 3)) {
        return DecodedBlockStatus::INVALID_INST;
      }
    }

    uint16_t VEXOp = ReadByte();
#define OPD(map_select, pp, opcode) (((map_select - 1) << 10) | (pp << 8) | (opcode))
    Op = OPD(map_select, pp, VEXOp);
#undef OPD

    const FEXCore::X86Tables::X86InstInfo* LocalInfo = &(*VEXTable)[Op];

    if (LocalInfo->Type >= FEXCore::X86Tables::TYPE_VEX_GROUP_12 && LocalInfo->Type <= FEXCore::X86Tables::TYPE_VEX_GROUP_17) {
      // We have ModRM
      uint8_t ModRMByte = ReadByte();
      DecodeInst->ModRM = ModRMByte;
      DecodeInst->Flags |= DecodeFlags::FLAG_DECODED_MODRM;

      FEXCore::X86Tables::ModRMDecoded ModRM;
      ModRM.Hex = DecodeInst->ModRM;

#define OPD(group, pp, opcode) (((group - TYPE_VEX_GROUP_12) << 4) | (pp << 3) | (opcode))
      Op = OPD(LocalInfo->Type, pp, ModRM.reg);
#undef OPD
      return NormalOp(&(*VEXTableGroup)[Op], Op, options);
    } else {
      return NormalOp(LocalInfo, Op, options);
    }
  } else if (Info->Type == FEXCore::X86Tables::TYPE_GROUP_EVEX) {
    FEXCORE_TELEMETRY_SET(TYPE_USES_EVEX_OPS, 1);
    // EVEX unsupported
    return DecodedBlockStatus::INVALID_INST;
  }

  LOGMAN_MSG_A_FMT("Invalid instruction decoding type");
  FEX_UNREACHABLE;
}

Decoder::DecodedBlockStatus Decoder::DecodeInstructionImpl(uint64_t PC) {
  InstructionSize = 0;
  UnfetchedOffset = MAX_INST_SIZE;
  LastEscapePrefix = 0;
  Instruction.fill(0);

  memset(DecodeInst, 0, sizeof(DecodedInst));
  DecodeInst->PC = PC;

  for (;;) {
    if (InstructionSize >= MAX_INST_SIZE) {
      return DecodedBlockStatus::INVALID_INST;
    }
    uint8_t Op = ReadByte();
    switch (Op) {
    case 0x0F: { // Escape Op
      uint8_t EscapeOp = ReadByte();
      switch (EscapeOp) {
      case 0x0F:
        [[unlikely]] { // 3DNow!
          DecodeREXIfValid(-2);
          // 3DNow! Instruction Encoding: 0F 0F [ModRM] [SIB] [Displacement] [Opcode]
          // Decode ModRM
          uint8_t ModRMByte = ReadByte();
          DecodeInst->ModRM = ModRMByte;
          DecodeInst->Flags |= DecodeFlags::FLAG_DECODED_MODRM;

          FEXCore::X86Tables::ModRMDecoded ModRM;
          ModRM.Hex = DecodeInst->ModRM;

          const bool Has16BitAddressing = !BlockInfo.Is64BitMode && DecodeInst->Flags & DecodeFlags::FLAG_ADDRESS_SIZE;

          // All 3DNow! instructions have the second argument as the rm handler
          // We need to decode it upfront to get the displacement out of the way
          if (ModRM.mod != 0b11) {
            auto Disp = DecodeModRMs_Disp[Has16BitAddressing];
            (this->*Disp)(&DecodeInst->Src[0], ModRM);
          }

          // Take a peek at the op just past the displacement
          uint8_t LocalOp = ReadByte();
          return NormalOpHeader(&FEXCore::X86Tables::DDDNowOps[LocalOp], LocalOp);
          break;
        }
      case 0x38: { // F38 Table!
        DecodeREXIfValid(-2);
        constexpr uint16_t PF_38_NONE = 0;
        constexpr uint16_t PF_38_66 = (1U << 0);
        constexpr uint16_t PF_38_F2 = (1U << 1);
        constexpr uint16_t PF_38_F3 = (1U << 2);

        uint16_t Prefix = PF_38_NONE;
        if (DecodeInst->Flags & DecodeFlags::FLAG_OPERAND_SIZE) {
          Prefix |= PF_38_66;
        }
        if (DecodeInst->Flags & DecodeFlags::FLAG_REPNE_PREFIX) {
          Prefix |= PF_38_F2;
        }
        if (DecodeInst->Flags & DecodeFlags::FLAG_REP_PREFIX) {
          Prefix |= PF_38_F3;
        }

        uint16_t LocalOp = (Prefix << 8) | ReadByte();

        bool NoOverlay66 = (FEXCore::X86Tables::H0F38TableOps[LocalOp].Flags & InstFlags::FLAGS_NO_OVERLAY66) != 0;
        if (LastEscapePrefix == 0x66 && NoOverlay66) { // Operand Size
          // Remove prefix so it doesn't effect calculations.
          // This is only an escape prefix rather than modifier now
          DecodeInst->Flags &= ~DecodeFlags::FLAG_OPERAND_SIZE;
          DecodeFlags::PopOpAddrIf(&DecodeInst->Flags, DecodeFlags::FLAG_OPERAND_SIZE_LAST);
        }
        return NormalOpHeader(&FEXCore::X86Tables::H0F38TableOps[LocalOp], LocalOp);
        break;
      }
      case 0x3A: { // F3A Table!
        DecodeREXIfValid(-2);
        constexpr uint16_t PF_3A_NONE = 0;
        constexpr uint16_t PF_3A_66 = (1 << 0);
        constexpr uint16_t PF_3A_REX = (1 << 1);

        uint16_t Prefix = PF_3A_NONE;
        if (LastEscapePrefix == 0x66) { // Operand Size
          Prefix = PF_3A_66;
        }

        if (DecodeInst->Flags & DecodeFlags::FLAG_REX_WIDENING) {
          Prefix |= PF_3A_REX;
        }

        uint16_t LocalOp = (Prefix << 8) | ReadByte();
        return NormalOpHeader(&FEXCore::X86Tables::H0F3ATableOps[LocalOp], LocalOp);
        break;
      }
      default:
        [[likely]] { // Two byte table!
          // x86-64 abuses three legacy prefixes to extend the table encodings
          // 0x66 - Operand Size prefix
          // 0xF2 - REPNE prefix
          // 0xF3 - REP prefix
          // If any of these three prefixes are used then it falls down the subtable
          // Additionally: If you hit repeat of differnt prefixes then only the LAST one before this one works for subtable selection

          const bool NoOverlay = (FEXCore::X86Tables::SecondBaseOps[EscapeOp].Flags & InstFlags::FLAGS_NO_OVERLAY) != 0;
          const bool NoOverlay66 = (FEXCore::X86Tables::SecondBaseOps[EscapeOp].Flags & InstFlags::FLAGS_NO_OVERLAY66) != 0;
          const bool NoPrefixOrder = (FEXCore::X86Tables::SecondBaseOps[EscapeOp].Flags & InstFlags::FLAGS_NO_PREFIX_ORDER) != 0;

          DecodeREXIfValid(-2);
          if (NoOverlay) { // This section of the table ignores prefix extention
            return NormalOpHeader(&FEXCore::X86Tables::SecondBaseOps[EscapeOp], EscapeOp);
          } else if (LastEscapePrefix == 0xF3 || (NoPrefixOrder && DecodeInst->Flags & DecodeFlags::FLAG_REP_PREFIX)) { // REP
            // Remove prefix so it doesn't effect calculations.
            // This is only an escape prefix rather tan modifier now
            DecodeInst->Flags &= ~DecodeFlags::FLAG_REP_PREFIX;
            return NormalOpHeader(&FEXCore::X86Tables::RepModOps[EscapeOp], EscapeOp);
          } else if (LastEscapePrefix == 0xF2 || (NoPrefixOrder && DecodeInst->Flags & DecodeFlags::FLAG_REPNE_PREFIX)) { // REPNE
            // Remove prefix so it doesn't effect calculations.
            // This is only an escape prefix rather tan modifier now
            DecodeInst->Flags &= ~DecodeFlags::FLAG_REPNE_PREFIX;
            return NormalOpHeader(&FEXCore::X86Tables::RepNEModOps[EscapeOp], EscapeOp);
          } else if ((LastEscapePrefix == 0x66 || (NoPrefixOrder && DecodeInst->Flags & DecodeFlags::FLAG_OPERAND_SIZE)) && !NoOverlay66) { // Operand Size
            // Remove prefix so it doesn't effect calculations.
            // This is only an escape prefix rather tan modifier now
            DecodeInst->Flags &= ~DecodeFlags::FLAG_OPERAND_SIZE;
            DecodeFlags::PopOpAddrIf(&DecodeInst->Flags, DecodeFlags::FLAG_OPERAND_SIZE_LAST);
            return NormalOpHeader(&FEXCore::X86Tables::OpSizeModOps[EscapeOp], EscapeOp);
          } else {
            return NormalOpHeader(&FEXCore::X86Tables::SecondBaseOps[EscapeOp], EscapeOp);
          }
          break;
        }
      }
      break;
    }
    case 0x66: // Operand Size prefix
      DecodeInst->Flags |= DecodeFlags::FLAG_OPERAND_SIZE;
      LastEscapePrefix = Op;
      DecodeFlags::PushOpAddr(&DecodeInst->Flags, DecodeFlags::FLAG_OPERAND_SIZE_LAST);
      break;
    case 0x67: // Address Size override prefix
      DecodeInst->Flags |= DecodeFlags::FLAG_ADDRESS_SIZE;
      break;
    case 0x26: // ES legacy prefix
      if (!BlockInfo.Is64BitMode) {
        DecodeInst->Flags = (DecodeInst->Flags & ~FEXCore::X86Tables::DecodeFlags::FLAG_SEGMENTS) | DecodeFlags::FLAG_ES_PREFIX;
      }
      break;
    case 0x2E: // CS legacy prefix
      if (!BlockInfo.Is64BitMode) {
        DecodeInst->Flags = (DecodeInst->Flags & ~FEXCore::X86Tables::DecodeFlags::FLAG_SEGMENTS) | DecodeFlags::FLAG_CS_PREFIX;
      }
      break;
    case 0x36: // SS legacy prefix
      if (!BlockInfo.Is64BitMode) {
        DecodeInst->Flags = (DecodeInst->Flags & ~FEXCore::X86Tables::DecodeFlags::FLAG_SEGMENTS) | DecodeFlags::FLAG_SS_PREFIX;
      }
      break;
    case 0x3E: // DS legacy prefix
      if (!BlockInfo.Is64BitMode) {
        DecodeInst->Flags = (DecodeInst->Flags & ~FEXCore::X86Tables::DecodeFlags::FLAG_SEGMENTS) | DecodeFlags::FLAG_DS_PREFIX;
      }
      break;
    case 0xF0: // LOCK prefix
      DecodeInst->Flags |= DecodeFlags::FLAG_LOCK;
      break;
    case 0xF2: // REPNE prefix
      DecodeInst->Flags |= DecodeFlags::FLAG_REPNE_PREFIX;
      LastEscapePrefix = Op;
      break;
    case 0xF3: // REP prefix
      DecodeInst->Flags |= DecodeFlags::FLAG_REP_PREFIX;
      LastEscapePrefix = Op;
      break;
    case 0x64: // FS prefix
      DecodeInst->Flags = (DecodeInst->Flags & ~FEXCore::X86Tables::DecodeFlags::FLAG_SEGMENTS) | DecodeFlags::FLAG_FS_PREFIX;
      break;
    case 0x65: // GS prefix
      DecodeInst->Flags = (DecodeInst->Flags & ~FEXCore::X86Tables::DecodeFlags::FLAG_SEGMENTS) | DecodeFlags::FLAG_GS_PREFIX;
      break;
    default:
      [[likely]] { // Default base table
        const X86InstInfo* Info = &FEXCore::X86Tables::BaseOps[Op];
        if (Info->Type == FEXCore::X86Tables::TYPE_ARCH_DISPATCHER) {
          Info = &Info->OpcodeDispatcher.Indirect[BlockInfo.Is64BitMode ? 1 : 0];
        }

        if (Info->Type == FEXCore::X86Tables::TYPE_REX_PREFIX) {
          DecodeInst->REXIndex = InstructionSize;
        } else {
          DecodeREXIfValid();
          return NormalOpHeader(Info, Op);
        }

        break;
      }
    }
  }

  if (DecodeInst->Dest.IsGPR()) {
    return DecodedBlockStatus::INVALID_INST;
  }

  return DecodedBlockStatus::SUCCESS;
}

void Decoder::DecodeREXIfValid(int8_t ExpectedOffset) {
  LOGMAN_THROW_A_FMT(ExpectedOffset < 0, "Expecting an negative offset for the REX offset!");
  const int8_t REXIndex = InstructionSize + ExpectedOffset;

  if (DecodeInst->REXIndex != 0 && DecodeInst->REXIndex == REXIndex) {
    const uint8_t Op = Instruction[REXIndex - 1];
    DecodeInst->Flags |= DecodeFlags::FLAG_REX_PREFIX;

    // Widening displacement
    if (Op & 0b1000) {
      DecodeInst->Flags |= DecodeFlags::FLAG_REX_WIDENING;
      DecodeFlags::PushOpAddr(&DecodeInst->Flags, DecodeFlags::FLAG_WIDENING_SIZE_LAST);
    }

    // XGPR_B bit set
    if (Op & 0b0001) {
      DecodeInst->Flags |= DecodeFlags::FLAG_REX_XGPR_B;
    }

    // XGPR_X bit set
    if (Op & 0b0010) {
      DecodeInst->Flags |= DecodeFlags::FLAG_REX_XGPR_X;
    }

    // XGPR_R bit set
    if (Op & 0b0100) {
      DecodeInst->Flags |= DecodeFlags::FLAG_REX_XGPR_R;
    }
  }
}

Decoder::DecodedBlockStatus Decoder::DecodeInstructionInto(uint64_t PC, FEXCore::X86Tables::DecodedInst* Out) {
  DecodeInst = Out;
  // Will be set if DecodeInstructionImpl tries to read non-executable memory
  HitNonExecutableRange = false;
  HitBadRelocation = false;
  HitBreakpoint = ~0U;
  auto ErrorDuringDecoding = DecodeInstructionImpl(PC);

  if (ErrorDuringDecoding != DecodedBlockStatus::SUCCESS || HitNonExecutableRange || HitBadRelocation) [[unlikely]] {
    // Put an invalid instruction in the stream so the core can raise SIGILL if hit
    // Error while decoding instruction. We don't know the table or instruction size
    DecodeInst->TableInfo = nullptr;

    if (HitBreakpoint != ~0U) {
      return static_cast<Decoder::DecodedBlockStatus>(FEXCore::ToUnderlying(DecodedBlockStatus::BREAKPOINT_0) + HitBreakpoint);
    }

    // A decode error can be caused by substituting zero for an inaccessible
    // instruction byte, so the instruction fetch fault takes priority.
    if (HitNonExecutableRange) {
      // ReadByte and ReadData stop at the first byte they can't fetch, so InstructionSize is its offset. InstSize is only
      // set once the instruction decoded, and the zeros read in place of that byte can make it invalid before. The length
      // limit is not a fetch failure and is reported at the start of the instruction.
      DecodeInst->InstSize = InstructionSize == MAX_INST_SIZE ? 0 : InstructionSize;
      return DecodeInst->InstSize ? DecodedBlockStatus::PARTIAL_DECODE_INST : DecodedBlockStatus::NOEXEC_INST;
    }

    // Keep InstSize around for PARTIAL_DECODE_INST so we can get the offset where it partial decoded.
    DecodeInst->InstSize = 0;

    if (HitBadRelocation) {
      return DecodedBlockStatus::BAD_RELOCATION;
    }

    return ErrorDuringDecoding;
  } else if (!DecodeInst->TableInfo || (DecodeInst->TableInfo->Type == TYPE_INST && !DecodeInst->TableInfo->OpcodeDispatcher.OpDispatch)) {
    // If there wasn't an error during decoding but we have no dispatcher for the instruction then claim invalid instruction.
    return DecodedBlockStatus::INVALID_INST;
  }

  if (CTX->AreMonoHacksActive()) {
    // Unity uses a standard SPSC ringbuffer with cached read/write pointers and thread waiting flags at the following
    // offsets, which are consistent between 32-bit and 64-bit Unity versions from 2015 onwards.
    auto IsKnownAtomicDisplacement = [](uint64_t Displacement) {
      return Displacement == 0x80 || Displacement == 0x84 || Displacement == 0xC0 || Displacement == 0xC4;
    };

    if (DecodeInst->OP == 0x8b && DecodeInst->Src[0].IsGPRIndirect() &&
        IsKnownAtomicDisplacement(DecodeInst->Src[0].Data.GPRIndirect.Displacement)) {
      DecodeInst->Flags |= X86Tables::DecodeFlags::FLAG_FORCE_TSO;
    }
    if (DecodeInst->OP == 0x89 && DecodeInst->Dest.IsGPRIndirect() && IsKnownAtomicDisplacement(DecodeInst->Dest.Data.GPRIndirect.Displacement)) {
      DecodeInst->Flags |= X86Tables::DecodeFlags::FLAG_FORCE_TSO;
    }
  }

  return DecodedBlockStatus::SUCCESS;
}

Decoder::DecodedBlockStatus Decoder::DecodeInstruction(uint64_t PC) {
  return DecodeInstructionInto(PC, &DecodedBuffer[DecodedSize]);
}

void Decoder::BranchTargetInMultiblockRange() {
  if (!CTX->Config.Multiblock) {
    return;
  }

  // If the RIP setting is conditional AND within our symbol range then it can be considered for multiblock
  uint64_t TargetRIP = 0;
  const auto GPRSize = GetGPROpSize();
  bool Conditional = true;
  const auto InstEnd = DecodeInst->PC + DecodeInst->InstSize;

  if (DecodeInst->TableInfo->Flags & FEXCore::X86Tables::InstFlags::FLAGS_CALL) {
    if (ExecutableRangeWritable && CTX->AreMonoHacksActive()) {
      // Mono generated code often contains noreturn calls with garbage following them, and calls are always backpatched
      // after CIL compilation leading to n recompiles for a multiblock with n calls. Choose to minimize stutters over
      // raw performance and disable tracking past calls for mono generated code.
      return;
    }

    // GW2 on Mac (jdrly/gw2-on-mac#408): a direct call to a callee that compiles into this unit. Its ret jumps back to
    // the return site, which is no entry point then: a return that comes back another way finds it through the lookup.
    if (InlineEnabled && !CurrentOrigin && DecodeInst->OP == 0xE8 && TryInlineCall(InstEnd + DecodeInst->Src[0].Literal(), InstEnd)) {
      AddBranchTarget(InstEnd);
      return;
    }

    AddBranchTarget(InstEnd);
    BlockInfo.EntryPoints.emplace(InstEnd);
    return;
  }

  // Calls are handled above
  switch (DecodeInst->OP) {
  case 0x70 ... 0x7F:   // Conditional JUMP
  case 0x80 ... 0x8F: { // More conditional
    // Source is a literal
    // auto RIPOffset = LoadSource(Op, Op->Src[0], Op->Flags);
    // auto RIPTargetConst = Constant(Op->PC + Op->InstSize);
    // Target offset is PC + InstSize + Literal
    TargetRIP = InstEnd + DecodeInst->Src[0].Literal();
    break;
  }
  case 0xE0 ... 0xE3: // LOOPNE, LOOPE, LOOP, JrCXZ
    // With APFLG, every unit exit writes PF/AF back into NZCV, so a loop split
    // into units at its LOOP/JrCXZ pays that on each iteration. Keep it inside the
    // multiblock and mark any loop header it closes as a suspend check.
    if (!CTX->HostFeatures.SupportsAPFLG) {
      return;
    }
    HasMultiblockLoopOp = true;
    TargetRIP = InstEnd + DecodeInst->Src[0].Literal();
    break;
  case 0xE9:
  case 0xEB: // Both are unconditional JMP instructions
    TargetRIP = InstEnd + DecodeInst->Src[0].Literal();
    Conditional = false;
    break;
  case 0xC2: // RET imm
  case 0xC3: // RET
  default: return; break;
  }

  if (GPRSize == IR::OpSize::i32Bit) {
    // If we are running a 32bit guest then wrap around addresses that go above 32bit
    TargetRIP &= 0xFFFFFFFFU;
  }

  if (Conditional) {
    // If we are conditional then a target can be the instruction past the conditional instruction
    AddBranchTarget(InstEnd);
  }

  // If the target RIP is x86 code within the symbol ranges then we are golden
  // Forbid distant branches to have the cost code better match the guest code layout, avoiding massive (range-wise) code
  // blocks in highly fragmented guest code. Such branches are often not-taken branches to garbage in obfuscated code.
  constexpr uint64_t MAX_FORWARD_BRANCH_DIST = FEXCore::Utils::FEX_PAGE_SIZE * 4;
  // An inlined callee can lie below the unit's entry, and its branches within it are members too
  const uint64_t RangeStart = CurrentOrigin ? std::min(EntryPoint, CurrentOrigin) : EntryPoint;
  bool ValidMultiblockMember = TargetRIP >= RangeStart && TargetRIP < std::min(InstEnd + MAX_FORWARD_BRANCH_DIST, SectionMaxAddress);

#ifdef ARCHITECTURE_arm64ec
  ValidMultiblockMember = ValidMultiblockMember && !RtlIsEcCode(TargetRIP);
#endif

  if (ValidMultiblockMember) {
    // Update our conditional branch ranges before we return
    if (Conditional) {
      MaxCondBranchForward = std::max(MaxCondBranchForward, TargetRIP);
      MaxCondBranchBackwards = std::min(MaxCondBranchBackwards, TargetRIP);
    }

    AddBranchTarget(TargetRIP);
  } else {
    if (ExternalBranches) {
      ExternalBranches->insert(TargetRIP);
    }
  }
}

bool Decoder::IsBranchMonoTailcall(uint64_t NumInstructions) const {
  // While the mono call backpatching block can easily be detected due it being the only one to contain SMC-faulting
  // atomics, that can't be said for the tailcall jump backpatcher which has changed several times across versions and
  // can be partially inlined. To work around this, instead detect the tailcall site itself and force full non-signal-based
  // SMC detection for that single block.
  if (!ExecutableRangeWritable) {
    // We only care about jitted code
    return false;
  }

  // See mini-{amd64,x86}.c in the mono codebase, specifically where METHOD_JUMP patches are emitted.
  if (GetGPROpSize() == IR::OpSize::i32Bit) {
    // Matches:
    // LEAVE
    // <none> / NOP / MOV EAX, EAX / LEA EBP, [EBP+0]
    // JMP imm32
    if (DecodeInst->OP != 0xE9 || NumInstructions < 2) {
      return false;
    }

    auto PrevInst = std::prev(DecodeInst);
    if (PrevInst->OP == 0xC9) {
      return true;
    }

    if (NumInstructions < 3 || std::prev(PrevInst)->OP != 0xC9) {
      return false;
    }

    return PrevInst->OP == 0x90 || (PrevInst->OP == 0x8B && PrevInst->ModRM == 0xC0) ||
           (PrevInst->OP == 0x8D && PrevInst->ModRM == 0x6D && PrevInst->Src[1].IsLiteral() && PrevInst->Src[1].Literal() == 0);
  } else {
    FEXCore::X86Tables::ModRMDecoded ModRM;
    ModRM.Hex = DecodeInst->ModRM;
    if (DecodeInst->OPRaw == 0xFF && ModRM.reg == 4 && DecodeInst->Src[0].IsGPR()) {
      if (DecodeInst->Src[0].Data.GPR.GPR == FEXCore::X86State::REG_RAX) {
        // Found in versions of mono from 2024 onwards - matches:
        // REX.W JMP rax
        return (DecodeInst->Flags & (DecodeFlags::FLAG_REX_PREFIX | DecodeFlags::FLAG_REX_WIDENING | DecodeFlags::FLAG_REX_XGPR_B |
                                     DecodeFlags::FLAG_REX_XGPR_X | DecodeFlags::FLAG_REX_XGPR_R)) ==
               (DecodeFlags::FLAG_REX_PREFIX | DecodeFlags::FLAG_REX_WIDENING);
      } else if (NumInstructions > 1 && DecodeInst->Src[0].Data.GPR.GPR == FEXCore::X86State::REG_R11) {
        // Found in older versions of mono - match:
        // MOV r11, imm64
        // JMP r11
        auto PrevInst = std::prev(DecodeInst);
        return PrevInst->OP == 0xBB && PrevInst->Dest.IsGPR() && PrevInst->Dest.Data.GPR.GPR == FEXCore::X86State::REG_R11;
      }
    }
  }

  return false;
}

bool Decoder::InstCanContinue() const {
  if (DecodeInst->PC + DecodeInst->InstSize == NextBlockStartAddress) {
    return false;
  }

  if (!(DecodeInst->TableInfo->Flags & (FEXCore::X86Tables::InstFlags::FLAGS_BLOCK_END | FEXCore::X86Tables::InstFlags::FLAGS_SETS_RIP))) {
    return true;
  }

  // It comes straight back
  if (BlockInfo.NativeLeafCalls.contains(DecodeInst->PC)) {
    return true;
  }

  uint64_t TargetRIP = 0;
  const auto GPRSize = GetGPROpSize();

  if (DecodeInst->OP == 0xE8) { // Call - immediate target
    const uint64_t NextRIP = DecodeInst->PC + DecodeInst->InstSize;
    TargetRIP = DecodeInst->PC + DecodeInst->InstSize + DecodeInst->Src[0].Literal();

    if (GPRSize == IR::OpSize::i32Bit) {
      // If we are running a 32bit guest then wrap around addresses that go above 32bit
      TargetRIP &= 0xFFFFFFFFU;
    }

    if (TargetRIP == NextRIP) {
      // Optimize the case that the instruction is jumping just after itself.
      // This is a GOT calculation which we can optimize out.
      // Optimization occurs inside of the OpDispatcher implementation
      return true;
    }
  }

  return false;
}

uint32_t Decoder::SmallInlineBudget() const {
  const uint32_t Small = CTX->Config.InlineCallsSmall();
  const uint32_t Full = CTX->Config.InlineCalls();
  return Full ? std::min(Full, Small) : Small;
}

bool Decoder::IsSmallOnlyCallee(uint64_t Origin) const {
  if (!Origin || !SmallInlineCandidates.contains(Origin)) {
    return false;
  }
  auto It = BlockInfo.InlinedCalls.find(Origin);
  if (It == BlockInfo.InlinedCalls.end()) {
    return true;
  }
  return std::ranges::none_of(It->second, [this](uint64_t Site) { return CTX->InlineCallSite(Site); });
}

bool Decoder::IsSmallInlineNegCached(uint64_t Target) const {
  if (!Target || SmallInlineNegCache.empty()) {
    return false;
  }
  const size_t Set = ((Target * 0x9E3779B97F4A7C15ULL) >> 53) & (SmallInlineNegCacheSets - 1);
  const auto& Ways = SmallInlineNegCache[Set];
  return Ways[0] == Target || Ways[1] == Target;
}

void Decoder::AddSmallInlineNegCache(uint64_t Target) {
  if (!Target) {
    return;
  }
  if (SmallInlineNegCache.empty()) {
    SmallInlineNegCache.resize(SmallInlineNegCacheSets, {0, 0});
  }
  const size_t Set = ((Target * 0x9E3779B97F4A7C15ULL) >> 53) & (SmallInlineNegCacheSets - 1);
  auto& Ways = SmallInlineNegCache[Set];
  if (Ways[0] == Target) {
    return;
  }
  if (Ways[1] == Target) {
    std::swap(Ways[0], Ways[1]);
    return;
  }
  Ways[1] = Ways[0];
  Ways[0] = Target;
}

void Decoder::ClearSmallInlineNegativeCache() {
  SmallInlineNegCache.clear();
}

Decoder::SmallPreScanResult Decoder::PreScanSmallCallee(uint64_t Target, uint64_t ReturnRIP) {
  const uint32_t Budget = SmallInlineBudget();
  if (!Budget || !LoopInstStream) {
    return SmallPreScanResult::RejectUnit;
  }

  const auto FitsOffset = [this](uint64_t Address) {
    const auto Offset = static_cast<int64_t>(Address - EntryPoint);
    return Offset == static_cast<int32_t>(Offset);
  };

  auto OverlapsUnit = [this, ReturnRIP](uint64_t Start, uint64_t End) -> bool {
    if ((Start <= ReturnRIP && ReturnRIP < End) || VisitedBlocks.contains(Start) || BlocksToDecode.contains(Start) ||
        CurrentBlockTargets.contains(Start)) {
      return true;
    }
    auto It = std::upper_bound(BlockInfo.Blocks.begin(), BlockInfo.Blocks.end(), Start,
                               [](uint64_t Addr, const auto& B) { return Addr < B.Entry; });
    if (It != BlockInfo.Blocks.begin()) {
      const auto& Prev = *std::prev(It);
      if (Prev.Entry + Prev.Size > Start) {
        return true;
      }
    }
    if (It != BlockInfo.Blocks.end() && It->Entry < End) {
      return true;
    }
    if (auto NextQueued = BlocksToDecode.lower_bound(Start); NextQueued != BlocksToDecode.end() && *NextQueued < End) {
      return true;
    }
    if (auto NextCur = CurrentBlockTargets.lower_bound(Start); NextCur != CurrentBlockTargets.end() && *NextCur < End) {
      return true;
    }
    return false;
  };

  if (!FitsOffset(Target) || Target >= SectionMaxAddress || OverlapsUnit(Target, Target + 1)) {
    return SmallPreScanResult::RejectUnit;
  }

  // Save and restore transient decode cursor state so the pre-scan has zero side effects on the caller unit.
  struct StateGuard {
    Decoder* Self;
    FEXCore::X86Tables::DecodedInst* SavedDecodeInst;
    DecodeStream SavedInstStream;
    uint8_t SavedInstructionSize;
    uint8_t SavedUnfetchedOffset;
    uint8_t SavedLastEscapePrefix;
    uint8_t SavedLastFieldReadOffset;
    uint8_t SavedLastFieldReadSize;
    bool SavedInWritableRange;
    bool SavedInstInValidatedRange;
    bool SavedHitNonExecutableRange;
    bool SavedHitBadRelocation;
    uint32_t SavedHitBreakpoint;

    explicit StateGuard(Decoder* D)
      : Self(D)
      , SavedDecodeInst(D->DecodeInst)
      , SavedInstStream(D->InstStream)
      , SavedInstructionSize(D->InstructionSize)
      , SavedUnfetchedOffset(D->UnfetchedOffset)
      , SavedLastEscapePrefix(D->LastEscapePrefix)
      , SavedLastFieldReadOffset(D->LastFieldReadOffset)
      , SavedLastFieldReadSize(D->LastFieldReadSize)
      , SavedInWritableRange(D->BlockInfo.InWritableRange)
      , SavedInstInValidatedRange(D->InstInValidatedRange)
      , SavedHitNonExecutableRange(D->HitNonExecutableRange)
      , SavedHitBadRelocation(D->HitBadRelocation)
      , SavedHitBreakpoint(D->HitBreakpoint) {}

    ~StateGuard() {
      Self->DecodeInst = SavedDecodeInst;
      Self->InstStream = SavedInstStream;
      Self->InstBytesStart = nullptr;
      Self->InstructionSize = SavedInstructionSize;
      Self->UnfetchedOffset = SavedUnfetchedOffset;
      Self->LastEscapePrefix = SavedLastEscapePrefix;
      Self->LastFieldReadOffset = SavedLastFieldReadOffset;
      Self->LastFieldReadSize = SavedLastFieldReadSize;
      Self->BlockInfo.InWritableRange = SavedInWritableRange;
      Self->InstInValidatedRange = SavedInstInValidatedRange;
      Self->HitNonExecutableRange = SavedHitNonExecutableRange;
      Self->HitBadRelocation = SavedHitBadRelocation;
      Self->HitBreakpoint = SavedHitBreakpoint;
    }
  } Guard(this);

  struct ScannedInst {
    uint8_t Size {};
    uint8_t NumSuccs {};
    std::array<uint64_t, 2> Succ {};
  };
  struct WorkItem {
    uint64_t PC;
    bool IsEntryBlock;
    bool IsColdCallReturn;
  };

  constexpr uint64_t MAX_FORWARD_BRANCH_DIST = FEXCore::Utils::FEX_PAGE_SIZE * 4;
  const uint64_t RangeStart = std::min(EntryPoint, Target);

  fextl::map<uint64_t, ScannedInst> Scanned;
  bool HasCall = false;
  fextl::vector<WorkItem> Work;
  Work.push_back({Target, true, false});

  X86Tables::DecodedInst TempInst {};

  while (!Work.empty()) {
    const auto Item = Work.back();
    Work.pop_back();
    uint64_t CurPC = Item.PC;
    bool AtBlockStart = true;

    InstStream = AdjustAddrForSpecialRegion(LoopInstStream, EntryPoint, CurPC);

    while (true) {
      auto NextIt = Scanned.lower_bound(CurPC);
      if (NextIt != Scanned.end() && NextIt->first == CurPC) {
        break;
      }
      if (NextIt != Scanned.begin()) {
        const auto PrevIt = std::prev(NextIt);
        if (PrevIt->first + PrevIt->second.Size > CurPC) {
          return SmallPreScanResult::RejectIntrinsic;
        }
      }
      if (Scanned.size() >= Budget) {
        return SmallPreScanResult::RejectIntrinsic;
      }
      if (!FitsOffset(CurPC) || CurPC >= SectionMaxAddress) {
        return SmallPreScanResult::RejectUnit;
      }

      const auto OpMinPage = CurPC & FEXCore::Utils::FEX_PAGE_MASK;
      const auto OpMaxPage = (CurPC + MAX_INST_SIZE) & FEXCore::Utils::FEX_PAGE_MASK;
      InstructionSize = 0;
      BlockInfo.InWritableRange = false;
      InstInValidatedRange = false;
      if (OpMinPage == OpMaxPage) {
        const auto B0 = PeekByte(0);
        const auto B1 = B0 ? PeekByte(1) : std::nullopt;
        if ((!B0 || *B0 == 0) && (!B1 || *B1 == 0)) {
          return (!B0 || !B1) ? SmallPreScanResult::RejectUnit : SmallPreScanResult::RejectIntrinsic;
        }
      }

      BlockInfo.InWritableRange = false;
      InstInValidatedRange = false;
      const auto Status = DecodeInstructionInto(CurPC, &TempInst);
      if (Status != DecodedBlockStatus::SUCCESS) {
        if (Item.IsColdCallReturn && AtBlockStart &&
            (Status == DecodedBlockStatus::INVALID_INST || Status == DecodedBlockStatus::UNIMPLEMENTED_INST)) {
          break;
        }
        if (Status == DecodedBlockStatus::INVALID_INST || Status == DecodedBlockStatus::UNIMPLEMENTED_INST) {
          return SmallPreScanResult::RejectIntrinsic;
        }
        return SmallPreScanResult::RejectUnit;
      }
      if (BlockInfo.InWritableRange) {
        return SmallPreScanResult::RejectIntrinsic;
      }

      const uint64_t End = CurPC + TempInst.InstSize;
      if (!FitsOffset(End)) {
        return SmallPreScanResult::RejectUnit;
      }
      if (NextIt != Scanned.end() && NextIt->first < End) {
        return SmallPreScanResult::RejectIntrinsic;
      }
      if (OverlapsUnit(CurPC, End)) {
        return SmallPreScanResult::RejectUnit;
      }

      const auto* Info = TempInst.TableInfo;
      const auto Handler = Info->OpcodeDispatcher.OpDispatch;
      const auto Flags = Info->Flags;
      const bool IsAllowedTrap =
        TempInst.OP == 0xCC || (TempInst.OP == 0xCD && TempInst.Src[0].IsLiteral() && TempInst.Src[0].Literal() == 0x29);

      if (Handler == &IR::OpDispatchBuilder::UnimplementedOp || Handler == &IR::OpDispatchBuilder::PermissionRestrictedOp ||
          (Handler == &IR::OpDispatchBuilder::INTOp && !IsAllowedTrap)) {
        return SmallPreScanResult::RejectIntrinsic;
      }

      ScannedInst Node {.Size = TempInst.InstSize};

      if (!(Flags & (X86Tables::InstFlags::FLAGS_SETS_RIP | X86Tables::InstFlags::FLAGS_BLOCK_END))) {
        Node.NumSuccs = 1;
        Node.Succ[0] = End;
        Scanned.emplace(CurPC, Node);
        CurPC = End;
        InstStream += TempInst.InstSize;
        AtBlockStart = false;
        continue;
      }

      if (Flags & X86Tables::InstFlags::FLAGS_CALL) {
        if (Item.IsEntryBlock) {
          return SmallPreScanResult::RejectIntrinsic;
        }
        Node.NumSuccs = 1;
        Node.Succ[0] = End;
        Scanned.emplace(CurPC, Node);
        if (TempInst.OP == 0xE8 && End + TempInst.Src[0].Literal() == End) {
          CurPC = End;
          InstStream += TempInst.InstSize;
          AtBlockStart = false;
          continue;
        }
        HasCall = true;
        Work.push_back({End, false, true});
        break;
      }

      if (IsAllowedTrap) {
        Scanned.emplace(CurPC, Node);
        break;
      }

      if (Handler == &IR::OpDispatchBuilder::RETOp &&
          (TempInst.OP == 0xC3 || (TempInst.OP == 0xC2 && TempInst.Src[0].IsLiteral()))) {
        Scanned.emplace(CurPC, Node);
        break;
      }

      auto CheckBranchTarget = [&](uint64_t BranchTarget) -> SmallPreScanResult {
        if (BranchTarget >= End && BranchTarget - End >= MAX_FORWARD_BRANCH_DIST) {
          return SmallPreScanResult::RejectIntrinsic;
        }
#ifdef ARCHITECTURE_arm64ec
        if (RtlIsEcCode(BranchTarget)) {
          return SmallPreScanResult::RejectIntrinsic;
        }
#endif
        if (BranchTarget < RangeStart || BranchTarget >= SectionMaxAddress) {
          return SmallPreScanResult::RejectUnit;
        }
        return SmallPreScanResult::Accept;
      };

      if (Handler == &IR::OpDispatchBuilder::CondJUMPOp) {
        const uint64_t BranchTarget = End + TempInst.Src[0].Literal();
        if (const auto Res = CheckBranchTarget(BranchTarget); Res != SmallPreScanResult::Accept) {
          return Res;
        }
        Node.NumSuccs = 2;
        Node.Succ = {BranchTarget, End};
        Scanned.emplace(CurPC, Node);
        Work.push_back({End, false, false});
        Work.push_back({BranchTarget, false, false});
        break;
      }

      if (Handler == &IR::OpDispatchBuilder::JUMPOp && TempInst.Src[0].IsLiteral()) {
        const uint64_t BranchTarget = End + TempInst.Src[0].Literal();
        if (const auto Res = CheckBranchTarget(BranchTarget); Res != SmallPreScanResult::Accept) {
          return Res;
        }
        Node.NumSuccs = 1;
        Node.Succ[0] = BranchTarget;
        Scanned.emplace(CurPC, Node);
        Work.push_back({BranchTarget, false, false});
        break;
      }

      return SmallPreScanResult::RejectIntrinsic;
    }
  }

  if (Scanned.empty()) {
    return SmallPreScanResult::RejectIntrinsic;
  }

  if (TotalInstructions + Scanned.size() > MaxInst) {
    return SmallPreScanResult::RejectUnit;
  }

  // Reject any internal cycle in the scanned callee CFG.
  fextl::map<uint64_t, uint8_t> Color;
  fextl::vector<std::pair<uint64_t, uint8_t>> Stack;
  Color[Target] = 1;
  Stack.emplace_back(Target, 0);
  while (!Stack.empty()) {
    auto& [PC, NextIdx] = Stack.back();
    const auto& Node = Scanned.at(PC);
    if (NextIdx >= Node.NumSuccs) {
      Color[PC] = 2;
      Stack.pop_back();
      continue;
    }
    const uint64_t SuccPC = Node.Succ[NextIdx++];
    if (!Scanned.contains(SuccPC)) {
      continue;
    }
    const uint8_t SuccColor = Color[SuccPC];
    if (SuccColor == 1) {
      return SmallPreScanResult::RejectIntrinsic;
    }
    if (SuccColor == 0) {
      Color[SuccPC] = 1;
      Stack.emplace_back(SuccPC, 0);
    }
  }

  if (CTX->Config.InlineCallsCloneLeaf() && !HasCall && Scanned.size() <= MaxCloneInstructions) {
    SmallCloneCandidates.insert(Target);
  }
  return SmallPreScanResult::Accept;
}

bool Decoder::TryInlineCall(uint64_t Target, uint64_t ReturnRIP) {
  if (Target == ReturnRIP || Target == EntryPoint || InlineRejected.contains(Target) || Target >= SectionMaxAddress) {
    return false;
  }
  const bool Small = !CTX->InlineCallSite(ReturnRIP);
  const auto Inlined = BlockInfo.InlinedCalls.find(Target);
  const bool IsInlined = Inlined != BlockInfo.InlinedCalls.end();
  if (Small) {
    if (!Target || !SmallInlineEnabled || !SmallInlineBudget() || SmallInlineRejected.contains(Target) ||
        IsSmallInlineNegCached(Target) ||
        (IsInlined && (!SmallCloneCandidates.contains(Target) || Inlined->second.size() >= MaxCloneSites))) {
      return false;
    }
  }
#ifdef ARCHITECTURE_arm64ec
  if (RtlIsEcCode(Target)) {
    return false;
  }
#endif
  if (Small && !IsInlined) {
    const auto Scan = PreScanSmallCallee(Target, ReturnRIP);
    if (Scan != SmallPreScanResult::Accept) {
      if (Scan == SmallPreScanResult::RejectIntrinsic) {
        AddSmallInlineNegCache(Target);
      }
      return false;
    }
    SmallInlineCandidates.insert(Target);
  }
  // Whether the callee qualifies is checked once the unit is decoded (CheckInlinedCallees)
  BlockInfo.InlinedCalls[Target].push_back(ReturnRIP);
  BlockInfo.InlinedCallSites.emplace(ReturnRIP, Target);
  const auto Caller = std::exchange(CurrentOrigin, Target);
  AddBranchTarget(Target);
  CurrentOrigin = Caller;
  return true;
}

void Decoder::RejectInline(uint64_t Origin) {
  if (!Origin) {
    return;
  }
  if (IsSmallOnlyCallee(Origin)) {
    RejectSmallInline(Origin);
    return;
  }
  if (InlineRejected.insert(Origin).second) {
    InlineRetry = true;
  }
}

void Decoder::RejectSmallInline(uint64_t Origin, bool CacheIntrinsic) {
  if (!SmallInlineCandidates.contains(Origin)) {
    return;
  }
  if (CacheIntrinsic) {
    AddSmallInlineNegCache(Origin);
  }
  if (SmallInlineRejected.insert(Origin).second) {
    SmallInlineRetry = true;
  }
}

// A callee compiles into the unit only if its code is its own and leaves only by its ret or by calls: every edge out
// of one of its blocks goes to a block of the same callee, and no other code branches into it. Its instructions are
// at most FEX_INLINECALLS, within 2 GB of the unit's entry, and none below the entry is in memory the guest can write:
// inline SMC looks for a write within the unit's range from its entry up. Anything else rejects the callee, and the
// unit is decoded again without it.
void Decoder::CheckInlinedCallees() {
  auto FindBlock = [this](uint64_t Address) -> const DecodedBlocks* {
    auto It = std::lower_bound(BlockInfo.Blocks.begin(), BlockInfo.Blocks.end(), Address,
                               [](const auto& a, uint64_t Address) { return a.Entry < Address; });
    return It != BlockInfo.Blocks.end() && It->Entry == Address ? &*It : nullptr;
  };

  fextl::map<uint64_t, uint64_t> Instructions;
  fextl::set<uint64_t> Callers;
  for (const auto& Block : BlockInfo.Blocks) {
    const uint64_t Origin = BlockOriginOf(Block.Entry);
    if (Origin) {
      Instructions[Origin] += Block.NumInstructions;
    }
    // An edge to Address. Without a block there it leaves the unit, unless MayEnd: the return site of an ordinary call
    // to a function that doesn't return, whose first instruction the decoder found invalid, or the code after an
    // instruction that doesn't go on. A return site the decoder didn't reach, or dropped for its zero bytes, is a way
    // out. A block there has to be of the same origin either way.
    auto Edge = [&](uint64_t Address, bool MayEnd = false) {
      const auto Succ = FindBlock(Address);
      if (!Succ) {
        if (!MayEnd) {
          RejectInline(Origin);
        }
        return;
      }
      const uint64_t SuccOrigin = BlockOriginOf(Succ->Entry);
      if (SuccOrigin != Origin) {
        RejectInline(Origin);
        RejectInline(SuccOrigin);
      }
    };

    const uint64_t End = Block.Entry + Block.Size;
    if (Block.BlockStatus != DecodedBlockStatus::SUCCESS || !Block.NumInstructions) {
      RejectInline(Origin);
      continue;
    }
    // The IR's guest offsets from the unit's entry are i32
    const auto FitsOffset = [this](uint64_t Address) {
      const auto Offset = static_cast<int64_t>(Address - EntryPoint);
      return Offset == static_cast<int32_t>(Offset);
    };
    if (Origin && (!FitsOffset(Block.Entry) || !FitsOffset(End))) {
      RejectInline(Origin);
      continue;
    }
    if (SmallInlineCandidates.contains(Origin)) {
      for (size_t i = 0; i < Block.NumInstructions; ++i) {
        const auto& Inst = Block.DecodedInstructions[i];
        const auto* Info = Inst.TableInfo;
        const auto Handler = Info->OpcodeDispatcher.OpDispatch;
        const bool IsAllowedTrap =
          Inst.OP == 0xCC || (Inst.OP == 0xCD && Inst.Src[0].IsLiteral() && Inst.Src[0].Literal() == 0x29);
        if (((Info->Flags & X86Tables::InstFlags::FLAGS_CALL) && Block.Entry == Origin) ||
            (Handler == &IR::OpDispatchBuilder::INTOp && !IsAllowedTrap) ||
            Handler == &IR::OpDispatchBuilder::UnimplementedOp || Handler == &IR::OpDispatchBuilder::PermissionRestrictedOp) {
          RejectSmallInline(Origin, true);
          break;
        }
      }
    }
    const auto& Last = Block.DecodedInstructions[Block.NumInstructions - 1];
    const auto Flags = Last.TableInfo ? Last.TableInfo->Flags : 0;
    if (!(Flags & (FEXCore::X86Tables::InstFlags::FLAGS_SETS_RIP | FEXCore::X86Tables::InstFlags::FLAGS_BLOCK_END))) {
      Edge(End);
      continue;
    }
    if (Flags & FEXCore::X86Tables::InstFlags::FLAGS_CALL) {
      Callers.insert(Origin);
      if (auto Site = BlockInfo.InlinedCallSites.find(End); Site != BlockInfo.InlinedCallSites.end() && Last.OP == 0xE8) {
        // The callee's entry is its own block, and the ret has a return site to go back to
        const auto Callee = FindBlock(Site->second);
        if (Origin || !Callee || BlockOriginOf(Callee->Entry) != Site->second) {
          RejectInline(Site->second);
        } else if (!FindBlock(End)) {
          if (CTX->InlineCallSite(End)) {
            RejectInline(Site->second);
          } else {
            RejectSmallInline(Site->second);
          }
        }
      }
      // The return site, of an inlined call or of an ordinary one
      Edge(End, !BlockInfo.InlinedCallSites.contains(End) && InvalidBlocks.contains(End));
      continue;
    }
    if (Last.OP == 0xCC || (Last.OP == 0xCD && Last.Src[0].IsLiteral() && Last.Src[0].Literal() == 0x29)) {
      // int3 and __fastfail's int 0x29 raise an exception that doesn't come back, which leaves the unit as one would
      // from any instruction. Every other instruction that ends a block without a branch, popf, an int that Windows
      // services and goes on after, a system call, rejects the callee below.
      Edge(End, true);
      continue;
    }
    switch (Last.OP) {
    case 0xC2:
    case 0xC3:
      // An inlined callee's ret goes to the return sites of its calls, which the calls checked
      break;
    case 0x70 ... 0x7F:
    case 0x80 ... 0x8F:
      Edge(End + Last.Src[0].Literal());
      Edge(End);
      break;
    case 0xE9:
    case 0xEB: Edge(End + Last.Src[0].Literal()); break;
    case 0xE0 ... 0xE3:
      // loop and jrcxz leave the unit unless their target is a block of it, which then has to be of the same origin,
      // as the block after them
      RejectInline(Origin);
      Edge(End + Last.Src[0].Literal(), true);
      Edge(End, true);
      break;
    default:
      // An indirect jump, any other int, popf: a way out other than the ret. What can go on after it in the unit, from
      // the unit's own code too, has to be of the same origin.
      RejectInline(Origin);
      Edge(End, true);
      break;
    }
  }

  // Skip Small inlining for multi-site targets in the same unit so tiny shared leaves never hit ReloadRIP(). A cloned
  // callee's ret has a single return site.
  for (const auto& [Callee, Sites] : BlockInfo.InlinedCalls) {
    if (Sites.size() == 1) {
      continue;
    }
    if (CTX->Config.InlineCallsCloneLeaf() && Sites.size() <= MaxCloneSites && Instructions[Callee] <= MaxCloneInstructions &&
        !Callers.contains(Callee)) {
      BlockInfo.ClonedCallees.insert(Callee);
    } else if (SmallInlineCandidates.contains(Callee)) {
      RejectSmallInline(Callee);
    }
  }

  const uint64_t FullBudget = CTX->Config.InlineCalls();
  const uint64_t SmallBudget = SmallInlineBudget();
  for (const auto& [Callee, Count] : Instructions) {
    if (IsSmallOnlyCallee(Callee)) {
      if (Count > SmallBudget) {
        RejectSmallInline(Callee, true);
      }
    } else if (FullBudget && Count > FullBudget) {
      RejectInline(Callee);
    } else if (SmallInlineCandidates.contains(Callee) && Count > SmallBudget) {
      RejectSmallInline(Callee, true);
    }
  }

  for (const auto& Inst : FetchedInsts) {
    if (!Inst.Writable || (Inst.Address >= EntryPoint && SmallInlineCandidates.empty())) {
      continue;
    }
    auto It = std::upper_bound(BlockInfo.Blocks.begin(), BlockInfo.Blocks.end(), Inst.Address,
                               [](uint64_t Address, const auto& a) { return Address < a.Entry; });
    if (It != BlockInfo.Blocks.begin()) {
      const auto Origin = BlockOriginOf(std::prev(It)->Entry);
      if (Inst.Address < EntryPoint) {
        RejectInline(Origin);
      } else {
        RejectSmallInline(Origin, true);
      }
    }
  }
}

// The callee's entry polled the suspend doorbell, and an inlined call doesn't. Under APFLG, LOOP/JrCXZ also stays
// inside the multiblock instead of polling on unit re-entry. So any loop containing an inlined call or an APFLG
// LOOP/JrCXZ polls at its header (and keeps flags live there for GetThreadContext under FEX_SUSPENDWITHOUTPOLL):
// the target of each back edge, from a depth-first walk of the unit's blocks, whose loop holds such a block. Every
// cycle has a back edge, and its loop, the blocks that reach the edge's source without passing its target, holds the
// whole cycle. The ret of a callee with several calls in the unit is taken to go back to each of their return sites,
// which can only add a poll. A cloned callee's goes back to the one its copy is for, so a call to it goes straight on to
// its return site here.
void Decoder::FindLoopsNeedingSuspendCheck() {
  auto& Blocks = BlockInfo.Blocks;
  const size_t Count = Blocks.size();
  const bool Is32Bit = GetGPROpSize() == IR::OpSize::i32Bit;
  auto MaskRIP = [&](uint64_t Address) -> uint64_t {
    return Is32Bit ? (Address & 0xFFFFFFFFU) : Address;
  };
  auto Index = [&](uint64_t Address) -> std::optional<size_t> {
    auto It = std::lower_bound(Blocks.begin(), Blocks.end(), Address, [](const auto& a, uint64_t Address) { return a.Entry < Address; });
    if (It == Blocks.end() || It->Entry != Address) {
      return std::nullopt;
    }
    return It - Blocks.begin();
  };

  fextl::vector<fextl::vector<size_t>> Succs(Count), Preds(Count);
  fextl::vector<bool> NeedsLoopPoll(Count);
  for (size_t i = 0; i < Count; ++i) {
    const auto& Block = Blocks[i];
    auto Add = [&](uint64_t Address) {
      if (auto j = Index(MaskRIP(Address))) {
        Succs[i].push_back(*j);
        Preds[*j].push_back(i);
      }
    };
    const uint64_t End = Block.Entry + Block.Size;
    if (!Block.NumInstructions) {
      continue;
    }
    const auto& Last = Block.DecodedInstructions[Block.NumInstructions - 1];
    const auto Flags = Last.TableInfo ? Last.TableInfo->Flags : 0;
    if (!(Flags & (FEXCore::X86Tables::InstFlags::FLAGS_SETS_RIP | FEXCore::X86Tables::InstFlags::FLAGS_BLOCK_END))) {
      Add(End);
    } else if (Flags & FEXCore::X86Tables::InstFlags::FLAGS_CALL) {
      if (auto Site = BlockInfo.InlinedCallSites.find(End); Site != BlockInfo.InlinedCallSites.end() && Last.OP == 0xE8) {
        NeedsLoopPoll[i] = true;
        Add(BlockInfo.ClonedCallees.contains(Site->second) ? End : Site->second);
      } else {
        Add(End);
      }
    } else {
      switch (Last.OP) {
      case 0xC2:
      case 0xC3:
        if (auto Sites = BlockInfo.InlinedCalls.find(Block.InlineOrigin);
            Block.InlineOrigin && Sites != BlockInfo.InlinedCalls.end() && !BlockInfo.ClonedCallees.contains(Block.InlineOrigin)) {
          for (auto Site : Sites->second) {
            Add(Site);
          }
        }
        break;
      case 0xE9:
      case 0xEB: Add(End + Last.Src[0].Literal()); break;
      case 0xE0 ... 0xE3:
        if (CTX->HostFeatures.SupportsAPFLG) {
          NeedsLoopPoll[i] = true;
          if (CTX->IsSuspendWithoutPollActive()) {
            // Under FEX_SUSPENDWITHOUTPOLL, every internal GuestBlock entry is a suspend safe point.
            // Previously LOOP/JrCXZ exited the unit so both successors kept all flags live for
            // GetThreadContext; mark both internal successors so DFE preserves flags across it.
            if (auto Taken = Index(MaskRIP(End + Last.Src[0].Literal()))) {
              Blocks[*Taken].SuspendCheck = true;
            }
            if (auto Fallthrough = Index(MaskRIP(End))) {
              Blocks[*Fallthrough].SuspendCheck = true;
            }
          }
        }
        Add(End + Last.Src[0].Literal());
        Add(End);
        break;
      case 0x70 ... 0x7F:
      case 0x80 ... 0x8F:
        // A conditional branch goes to its target or on
        Add(End + Last.Src[0].Literal());
        Add(End);
        break;
      default:
        // Anything else at worst has an edge too many
        Add(End);
        break;
      }
    }
  }

  // Depth-first from the entry, then from any block it doesn't reach. 0 unvisited, 1 on the walk's stack, 2 done.
  fextl::vector<uint8_t> State(Count);
  fextl::vector<std::pair<size_t, size_t>> BackEdges;
  fextl::vector<std::pair<size_t, size_t>> Stack;
  auto Walk = [&](size_t Root) {
    if (State[Root]) {
      return;
    }
    State[Root] = 1;
    Stack.push_back({Root, 0});
    while (!Stack.empty()) {
      auto& [Node, Next] = Stack.back();
      if (Next == Succs[Node].size()) {
        State[Node] = 2;
        Stack.pop_back();
        continue;
      }
      const size_t Succ = Succs[Node][Next++];
      if (State[Succ] == 1) {
        if (Blocks[Node].InlineOrigin && Blocks[Node].InlineOrigin == Blocks[Succ].InlineOrigin) {
          RejectSmallInline(Blocks[Node].InlineOrigin, true);
        }
        BackEdges.push_back({Node, Succ});
      } else if (!State[Succ]) {
        State[Succ] = 1;
        Stack.push_back({Succ, 0});
      }
    }
  };
  if (auto Entry = Index(EntryPoint)) {
    Walk(*Entry);
  }
  for (size_t i = 0; i < Count; ++i) {
    Walk(i);
  }

  fextl::vector<bool> InLoop(Count);
  fextl::vector<size_t> Work;
  for (auto [Source, Header] : BackEdges) {
    if (Blocks[Header].SuspendCheck) {
      continue;
    }
    std::fill(InLoop.begin(), InLoop.end(), false);
    InLoop[Header] = true;
    bool NeedsPoll = NeedsLoopPoll[Header];
    Work.assign(1, Source);
    while (!Work.empty() && !NeedsPoll) {
      const size_t Node = Work.back();
      Work.pop_back();
      if (InLoop[Node]) {
        continue;
      }
      InLoop[Node] = true;
      NeedsPoll = NeedsLoopPoll[Node];
      Work.insert(Work.end(), Preds[Node].begin(), Preds[Node].end());
    }
    Blocks[Header].SuspendCheck = NeedsPoll;
  }
}

// The blocks the decoder made for a cloned callee become the copy for the first call to it. The copies for the others
// follow all blocks of the unit, so the ones before them stay sorted.
void Decoder::CloneCallees() {
  const size_t Count = BlockInfo.Blocks.size();
  for (const uint64_t Callee : BlockInfo.ClonedCallees) {
    const auto& Sites = BlockInfo.InlinedCalls.at(Callee);
    for (const uint64_t Site : Sites) {
      for (size_t i = 0; i < Count; ++i) {
        if (BlockInfo.Blocks[i].InlineOrigin != Callee) {
          continue;
        }
        if (Site == Sites.front()) {
          BlockInfo.Blocks[i].CloneSite = Site;
        } else {
          auto Copy = BlockInfo.Blocks[i];
          Copy.CloneSite = Site;
          BlockInfo.Blocks.push_back(std::move(Copy));
        }
      }
    }
  }
}

void Decoder::AddBranchTarget(uint64_t Target) {
  if (InlineEnabled) {
    BlockOrigin.try_emplace(Target, CurrentOrigin);
  }
  if (VisitedBlocks.contains(Target)) {
    return;
  }

  auto BlockSuccIt = std::lower_bound(BlockInfo.Blocks.begin(), BlockInfo.Blocks.end(), Target,
                                      [](const auto& a, uint64_t Address) { return a.Entry < Address; });

  LOGMAN_THROW_A_FMT(BlockSuccIt == BlockInfo.Blocks.end() || BlockSuccIt->Entry != Target, "unexpected");

  if (BlockSuccIt != BlockInfo.Blocks.begin()) {
    auto BlockIt = std::prev(BlockSuccIt);
    if (BlockIt->Entry + BlockIt->Size > Target) {
      uint64_t SplitIdx = 0;
      uint64_t SplitAddr = BlockIt->Entry;
      // Find the instruction boundary of the split
      for (; SplitIdx < BlockIt->NumInstructions && SplitAddr < Target; SplitIdx++) {
        SplitAddr += BlockIt->DecodedInstructions[SplitIdx].InstSize;
      }
      uint64_t SplitOffset = SplitAddr - BlockIt->Entry;

      LOGMAN_THROW_A_FMT(SplitIdx != 0, "unexpected");

      if (InlineEnabled) {
        // The second half is the code of whatever the block was. A branch from other code makes CheckInlinedCallees
        // reject the callee involved.
        BlockOrigin[Target] = BlockOriginOf(BlockIt->Entry);
      }

      if (SplitAddr == Target) {
        // Split at the boundary
        DecodedBlocks SplitBlock {
          .Entry = SplitAddr,
          .Size = BlockIt->Size - SplitOffset,
          .NumInstructions = BlockIt->NumInstructions - SplitIdx,
          .DecodedInstructions = BlockIt->DecodedInstructions + SplitIdx,
          .BlockStatus = BlockIt->BlockStatus,
        };

        if (BlockIt->DataMasks.size()) {
          auto MaskIt = std::lower_bound(BlockIt->DataMasks.begin(), BlockIt->DataMasks.end(), SplitAddr,
                                         [](const DataMask& Mask, uint64_t Addr) { return Mask.FieldAddress < Addr; });
          SplitBlock.DataMasks.assign(MaskIt, BlockIt->DataMasks.end());
          BlockIt->DataMasks.erase(MaskIt, BlockIt->DataMasks.end());
        }

        BlockIt->Size = SplitOffset;
        BlockIt->NumInstructions = SplitIdx;

        BlockInfo.Blocks.insert(BlockSuccIt, SplitBlock);
      } // else misaligned, leave as a branch out of the block

      // If we split a block then the target has already been visited as part of that, if it was
      // misaligned the jump will just leave the multiblock, mark it as visited to avoid running
      // this code path again and just bail out early.
      VisitedBlocks.insert(Target);
      return;
    }
  }

  CurrentBlockTargets.insert(Target);
  if (Target >= DecodeInst->PC + DecodeInst->InstSize && Target < NextBlockStartAddress) {
    NextBlockStartAddress = Target;
  }
}

const Decoder::DecodeStream Decoder::AdjustAddrForSpecialRegion(const uint8_t* _InstStream, uint64_t EntryPoint, uint64_t RIP) {
  constexpr uint64_t VSyscall_Base = 0xFFFF'FFFF'FF60'0000ULL;
  constexpr uint64_t VSyscall_End = VSyscall_Base + 0x1000;

  if (BlockInfo.Is64BitMode && CTX->HostFeatures.ProcessFeatures.HostType == FEXCore::HostFeatures::HostTypeEnum::Linux &&
      RIP >= VSyscall_Base && RIP < VSyscall_End) {
    // VSyscall
    // This doesn't exist on AArch64 and on x86_64 hosts this is emulated with faults to a region mapped with --xp permissions
    // Offset     0: vgettimeofday
    // Offset 0x400: vtime
    // Offset 0x800: vgetcpu
    uint64_t Offset = RIP - VSyscall_Base;
    return DecodeStream {
      .InstStream = _InstStream - EntryPoint + RIP,
      .AdjustedInstStream = VSyscallData + Offset,
    };
  }

  return DecodeStream {
    .InstStream = _InstStream - EntryPoint + RIP,
    .AdjustedInstStream = _InstStream - EntryPoint + RIP,
  };
}

bool Decoder::CheckIfCacheable(FEXCore::Core::InternalThreadState& Thread, const uint8_t* InstStream, uint64_t PC, uint64_t MaxInst) {
  SetupDecodeInstructionsAtEntry(&Thread, PC, MaxInst);
  DecodeLoop(InstStream);
  bool Uncacheable = HitBadRelocation;
  DelayedDisownBuffer();
  return !Uncacheable;
}

void Decoder::DetectDataMasks(uint64_t OpAddress, DecodedBlocks& Block) {
  FEXCore::X86Tables::DecodedOperand* LiteralToPatch = nullptr;

  // cmp *, imm8 - seen varying in mono jitted code
  {
    FEXCore::X86Tables::ModRMDecoded ModRM;
    ModRM.Hex = DecodeInst->ModRM;
    if ((DecodeInst->OPRaw == 0x80 || DecodeInst->OPRaw == 0x83) && ModRM.reg == 7 && LastFieldReadSize == 1) {
      for (auto& Src : DecodeInst->Src) {
        if (Src.IsLiteral()) {
          LiteralToPatch = &Src;
          break;
        }
      }
      if (LiteralToPatch && LiteralToPatch->Literal() != 0) {
        Block.DataMasks.push_back({OpAddress + LastFieldReadOffset, DataMaskType::MOV, LastFieldReadSize});

        LiteralToPatch->Type = X86Tables::DecodedOperand::OpType::LiteralPatchable;
        LiteralToPatch->Data.LiteralPatchable.FieldOffset = LastFieldReadOffset;
        LiteralToPatch->Data.LiteralPatchable.Width = LastFieldReadSize;
      }
    }
  }

  if (LastFieldReadSize < 4) {
    return;
  }

  DataMaskType Type = DataMaskType::NONE;

  // imm32 or imm64 at the end type instructions
  if (DecodeInst->TableInfo->Flags & X86Tables::InstFlags::FLAGS_LITERAL_PATCHABLE) {
    for (auto& Src : DecodeInst->Src) {
      if (Src.IsLiteral()) {
        LiteralToPatch = &Src;
        break;
      }
    }
    if (DecodeInst->Dest.IsLiteral()) {
      LiteralToPatch = &DecodeInst->Dest;
    }

    // heuristic: if it's a small value, assume it's more likely to be part of the code around it
    bool IsMOV = (DecodeInst->OPRaw >= 0xB8 && DecodeInst->OPRaw <= 0xBF) || DecodeInst->OPRaw == 0xC7;
    if (LiteralToPatch && IsMOV && LiteralToPatch->Literal() < 0x10000ULL) {
      LiteralToPatch = nullptr;
    }
    if (LiteralToPatch && LiteralToPatch->Literal() != 0) {
      Type = DataMaskType::MOV;
    }
  }

  // anything that has a patchable disp32
  bool TryDisp = DecodeInst->Flags & X86Tables::DecodeFlags::FLAG_DECODED_MODRM;
  if (TryDisp) {
    FEXCore::X86Tables::ModRMDecoded ModRM;
    ModRM.Hex = DecodeInst->ModRM;
    {
      // todo we could handle both imm + disp with more load tracking
      bool FoundLiteral = false;
      FEXCore::X86Tables::DecodedOperand* OpToPatch = nullptr;
      for (auto& Src : DecodeInst->Src) {
        if (Src.IsLiteral()) {
          FoundLiteral = true;
          break;
        }
        if (Src.IsRIPRelative() || Src.IsGPRIndirect() || Src.IsSIB()) {
          OpToPatch = &Src;
        }
      }
      if (DecodeInst->Dest.IsLiteral()) {
        FoundLiteral = true;
      }
      if (DecodeInst->Dest.IsRIPRelative() || DecodeInst->Dest.IsGPRIndirect() || DecodeInst->Dest.IsSIB()) {
        OpToPatch = &DecodeInst->Dest;
      }
      if (!FoundLiteral && OpToPatch) {
        if (DecodeInst->TableInfo->OpcodeDispatcher.OpDispatch == &IR::OpDispatchBuilder::NOPOp) {
          // if it's a nop disp, only mask data out, no other action required
          Type = DataMaskType::NOP;
        } else if (OpToPatch->IsRIPRelative()) {
          Type = DataMaskType::DISP;
          OpToPatch->Data.RIPLiteral.PatchableDisp = true;
          OpToPatch->Data.RIPLiteral.DispOffset = LastFieldReadOffset;
        } else if (OpToPatch->IsGPRIndirect()) {
          // filter out disp8
          if (!(ModRM.mod == 1)) {
            Type = DataMaskType::DISP;
            OpToPatch->Data.GPRIndirect.PatchableDisp = true;
            OpToPatch->Data.GPRIndirect.DispOffset = LastFieldReadOffset;
          }
        } else if (OpToPatch->IsSIB()) {
          FEXCore::X86Tables::SIBDecoded SIB;
          SIB.Hex = DecodeInst->SIB;
          // two disp32 cases here
          if (ModRM.mod == 0b10 || (ModRM.mod == 0 && SIB.base == 0b101)) {
            Type = DataMaskType::DISP;
            OpToPatch->Data.SIB.PatchableDisp = true;
            OpToPatch->Data.SIB.DispOffset = LastFieldReadOffset;
          }
        }
      }
    }
  }
  // jmp/call branches that use a literal rip-relative offset
  // some of those may be inlined by multiblock and will be cleaned up at decode end
  if (DecodeInst->TableInfo->Flags & X86Tables::InstFlags::FLAGS_SETS_RIP && DecodeInst->Src[0].IsLiteral() && DecodeInst->Src[0].Literal() != 0) {
    LiteralToPatch = &DecodeInst->Src[0];
    Type = DataMaskType::BRANCH;
  }

  // todo add a bunch more

  if (Type != DataMaskType::NONE) {
    Block.DataMasks.push_back({OpAddress + LastFieldReadOffset, Type, LastFieldReadSize});

    if (LiteralToPatch) {
      LiteralToPatch->Type = X86Tables::DecodedOperand::OpType::LiteralPatchable;
      LiteralToPatch->Data.LiteralPatchable.FieldOffset = LastFieldReadOffset;
      LiteralToPatch->Data.LiteralPatchable.Width = LastFieldReadSize;
    }
  }
}

void Decoder::PruneInlinedBranchDataMasks() {
  for (auto& Block : BlockInfo.Blocks) {
    if (!Block.DataMasks.size()) {
      continue;
    }
    const auto& LastInst = Block.DecodedInstructions[Block.NumInstructions - 1];
    const auto& LastMask = Block.DataMasks.back();

    if (LastMask.Type != DataMaskType::BRANCH) {
      continue;
    }

    const uint64_t NextInst = LastInst.PC + LastInst.InstSize;
    if (LastMask.FieldAddress < LastInst.PC || LastMask.FieldAddress + LastMask.ValueSize > NextInst) {
      continue;
    }

    if (std::ranges::binary_search(BlockInfo.Blocks, NextInst + LastInst.Src[0].Data.LiteralPatchable.Value, std::less {}, &DecodedBlocks::Entry)) {
      Block.DataMasks.pop_back();
    }
  }
}

void Decoder::DecodeLoop(const uint8_t* _InstStream, uint64_t GuestSizePause) {
  LoopInstStream = _InstStream;
  // counter-intuitively, the masks are also needed for lookup on anon prefix decodes, not just stores
  bool WantsDataMasks = CTX->DiskCache.IsReadingDiskCache() || CTX->DiskCache.IsWritingDiskCache();
  // For DiskCache::Store, see CodeMatchesDecoded
  const bool KeepsAllInsts = KeepsCode || CTX->DiskCache.IsWritingDiskCache();

  while (!FinalInstruction && (Paused || !BlocksToDecode.empty())) {
    bool Pausing = false;
    fextl::vector<DecodedBlocks>::iterator BlockIt;
    if (!Paused || BlockResume == -1) {
      auto BlockDecodeIt = BlocksToDecode.begin();
      uint64_t RIPToDecode = *BlockDecodeIt;
      BlocksToDecode.erase(BlockDecodeIt);
      VisitedBlocks.emplace(RIPToDecode);

      auto BlockSuccIt = std::lower_bound(BlockInfo.Blocks.begin(), BlockInfo.Blocks.end(), RIPToDecode,
                                          [](const auto& a, uint64_t Address) { return a.Entry < Address; });

      LOGMAN_THROW_A_FMT(BlockSuccIt == BlockInfo.Blocks.end() || BlockSuccIt->Entry != RIPToDecode, "unexpected");

      NextBlockStartAddress = ~0ULL;
      if (!BlocksToDecode.empty()) {
        // We just erased the lowest, the front is then the second lowest
        NextBlockStartAddress = *BlocksToDecode.begin();
      }
      if (BlockSuccIt != BlockInfo.Blocks.end() && BlockSuccIt->Entry < NextBlockStartAddress) {
        NextBlockStartAddress = BlockSuccIt->Entry;
      }

      LOGMAN_THROW_A_FMT(NextBlockStartAddress == ~0ULL || NextBlockStartAddress > RIPToDecode, "unexpected");

      // Insert the block now so it can be looked up and split if necessary on a backward edge
      BlockIt = BlockInfo.Blocks.emplace(BlockSuccIt);

      BlockIt->Entry = RIPToDecode;
      BlockIt->Size = 0;
      BlockIt->IsEntryPoint = EntryBlock;
      CurrentOrigin = InlineEnabled ? BlockOriginOf(RIPToDecode) : 0;

      PCOffset = 0;
      BlockStartOffset = DecodedSize;
      EraseBlock = true; // Unset once the block contains an instruction

      BlockIt->DecodedInstructions = &DecodedBuffer[BlockStartOffset];
      BlockIt->NumInstructions = 0;

      // Do a bit of pointer math to figure out where we are in code
      InstStream = AdjustAddrForSpecialRegion(_InstStream, EntryPoint, RIPToDecode);
    } else if (BlockResume != -1) {
      BlockIt = BlockInfo.Blocks.begin() + BlockResume;
      BlockResume = -1;
    }

    Paused = false;

    while (1) {
      InstructionSize = 0;

      // MAX_INST_SIZE assumes worst case
      auto OpAddress = BlockIt->Entry + PCOffset;
      auto OpMaxAddress = OpAddress + MAX_INST_SIZE;

      auto OpMinPage = OpAddress & FEXCore::Utils::FEX_PAGE_MASK;
      auto OpMaxPage = OpMaxAddress & FEXCore::Utils::FEX_PAGE_MASK;

      if (!EntryBlock && OpMinPage == OpMaxPage && PeekByte(0).value_or(0) == 0 && PeekByte(1).value_or(0) == 0) [[unlikely]] {
        // End the multiblock early if we hit 2 consecutive null bytes (add [rax], al) in the same page with the
        // assumption we are most likely trying to explore garbage code.
        break;
      }

      if (OpMinPage != CurrentCodePage) {
        CurrentCodePage = OpMinPage;
        BlockInfo.CodePages.insert(CurrentCodePage);
      }

      if (OpMaxPage != CurrentCodePage) {
        CurrentCodePage = OpMaxPage;
        BlockInfo.CodePages.insert(CurrentCodePage);
      }

      LastFieldReadSize = 0;
      // Cleared so that it says after the decode whether this instruction has a byte in a writable range
      const bool WasInWritableRange = std::exchange(BlockInfo.InWritableRange, false);
      InstInValidatedRange = false;
      BlockIt->BlockStatus = DecodeInstruction(OpAddress);
      // Writes to the range don't fault, so the block checks its instructions as FEX_SMCCHECKS=full does
      if (InstInValidatedRange) {
        BlockIt->ForceFullSMCDetection = true;
        BlockInfo.InValidatedRange = true;
      }
      if (BlockInfo.InWritableRange || KeepsAllInsts) {
        auto& Inst = FetchedInsts.emplace_back();
        FetchedInstsSorted = false;
        Inst.Address = OpAddress;
        Inst.Size = std::min(InstructionSize, UnfetchedOffset);
        Inst.Writable = BlockInfo.InWritableRange;
        std::copy_n(Instruction.begin(), Inst.Bytes.size(), Inst.Bytes.begin());
      }
      BlockInfo.InWritableRange |= WasInWritableRange;
      if (HitBadRelocation) {
        BlockInfo.TotalInstructionCount = 0;
        BlockInfo.Blocks = {*BlockIt};
        BlockInfo.EntryPoints.clear();
        BlockInfo.CodePages.clear();
        return;
      }
      uint64_t OpEndAddress = OpAddress + DecodeInst->InstSize;

      DecodedMinAddress = std::min(DecodedMinAddress, OpAddress);
      DecodedMaxAddress = std::max(DecodedMaxAddress, OpEndAddress);

      if (OpEndAddress > NextBlockStartAddress) {
        // This instruction would overlap with another so skip adding it to the multiblock
        break;
      }

      EraseBlock = false; // Block contains at least one valid instruction, so unset erase
      ++TotalInstructions;
      ++DecodedSize;
      ++BlockIt->NumInstructions;
      BlockIt->Size += DecodeInst->InstSize;

      // if we weren't provided relocations (guest JIT), try to detect what we can
      if (WantsDataMasks && BlockIt->BlockStatus == DecodedBlockStatus::SUCCESS && BlockInfo.Is64BitMode && !Relocations) {
        DetectDataMasks(OpAddress, *BlockIt);
      }

      // Can not continue this block at all on invalid instruction
      if (BlockIt->BlockStatus != DecodedBlockStatus::SUCCESS) [[unlikely]] {
        if (!EntryBlock && BlockIt->BlockStatus != DecodedBlockStatus::BAD_RELOCATION) {
          // In multiblock configurations, we can early terminate any non-entrypoint blocks with the expectation that this won't get hit.
          // Improves compile-times.
          // Just need to undo additions that this block decoding has caused.
          TotalInstructions -= BlockIt->NumInstructions;
          DecodedSize = BlockStartOffset;
          InstStream -= PCOffset;
          if (DecodedMaxAddress == OpEndAddress) {
            DecodedMaxAddress -= PCOffset;
          }
          EraseBlock = true;
          if (InlineEnabled && BlockIt->NumInstructions == 1 &&
              (BlockIt->BlockStatus == DecodedBlockStatus::INVALID_INST || BlockIt->BlockStatus == DecodedBlockStatus::UNIMPLEMENTED_INST)) {
            InvalidBlocks.insert(BlockIt->Entry);
          }
        } else {
          LogMan::Msg::EFmt("{} instruction in entry block: {:X}",
                            BlockIt->BlockStatus == DecodedBlockStatus::BREAKPOINT_0       ? "Breakpoint" :
                            BlockIt->BlockStatus == DecodedBlockStatus::BREAKPOINT_1       ? "Breakpoint" :
                            BlockIt->BlockStatus == DecodedBlockStatus::BREAKPOINT_2       ? "Breakpoint" :
                            BlockIt->BlockStatus == DecodedBlockStatus::BREAKPOINT_3       ? "Breakpoint" :
                            BlockIt->BlockStatus == DecodedBlockStatus::INVALID_INST       ? "Invalid" :
                            BlockIt->BlockStatus == DecodedBlockStatus::NOEXEC_INST        ? "NoExec" :
                            BlockIt->BlockStatus == DecodedBlockStatus::BAD_RELOCATION     ? "BadRelocation" :
                            BlockIt->BlockStatus == DecodedBlockStatus::UNIMPLEMENTED_INST ? "Unimplemented" :
                                                                                             "PartialDecode",
                            OpAddress);
        }
        break;
      }

      if (GuestSizePause) {
        if (GuestSizePause > DecodeInst->InstSize) {
          GuestSizePause -= DecodeInst->InstSize;
        } else {
          GuestSizePause = 0;
          Pausing = true;
        }
      }

      // Check if we need to end the entire multiblock
      FinalInstruction = DecodedSize >= MaxInst || DecodedSize >= DefaultDecodedBufferSize || TotalInstructions >= MaxInst;
      if (FinalInstruction) {
        break;
      }

      const bool IsNativeLeafCall = TrackNativeLeafCall();
      if (!InstCanContinue()) {
        if (!IsNativeLeafCall && (DecodeInst->TableInfo->Flags & FEXCore::X86Tables::InstFlags::FLAGS_SETS_RIP)) {
          // If we have multiblock enabled
          // If the branch target is within our multiblock range then we can keep going on
          // We don't want to short circuit this since we want to calculate our ranges still
          // NOTE: This will invalidate BlockIt, this is fine as we immediately break from the loop and EraseBlock cannot be true
          if (CTX->AreMonoHacksActive() && IsBranchMonoTailcall(BlockIt->NumInstructions)) {
            BlockIt->ForceFullSMCDetection = true;
          }
          BranchTargetInMultiblockRange();
        }

        break;
      }

      PCOffset += DecodeInst->InstSize;
      InstStream += DecodeInst->InstSize;

      if (Pausing) {
        Pausing = false;
        Paused = true;
        BlockResume = BlockIt - BlockInfo.Blocks.begin();
        break;
      }
    }

    if (Paused) {
      break;
    }

    // NOTE: BlockIt is only valid here in the EraseBlock case
    if (EraseBlock) {
      BlockInfo.Blocks.erase(BlockIt);
    } else {
      BlocksToDecode.merge(CurrentBlockTargets);
    }

    CurrentBlockTargets.clear();
    EntryBlock = false;

    if (Pausing && !BlocksToDecode.empty() && !FinalInstruction) {
      Paused = true;
      BlockResume = -1;
      break;
    }
  }

  if (Paused) {
    return;
  }

  const bool HasInlinedCalls = InlineEnabled && !BlockInfo.InlinedCalls.empty();
  if (HasInlinedCalls || HasMultiblockLoopOp) {
    if (HasInlinedCalls) {
      CheckInlinedCallees();
      for (auto& Block : BlockInfo.Blocks) {
        Block.InlineOrigin = BlockOriginOf(Block.Entry);
      }
    }
    if (!InlineRetry && !SmallInlineRetry) {
      FindLoopsNeedingSuspendCheck();
    }
    if (InlineRetry || SmallInlineRetry) {
      // Decode again without the callees that don't qualify. Small rejections have their own retry budget and never
      // count against MaxInlineRetries or disable listed FEX_INLINECALLSITES.
      constexpr uint32_t MaxInlineRetries = 8;
      constexpr uint32_t MaxSmallInlineRetries = 8;
      auto Rejected = std::move(InlineRejected);
      auto SmallRejected = std::move(SmallInlineRejected);
      const uint32_t NextInlineRetries = InlineRetries + (InlineRetry ? 1 : 0);
      const uint32_t NextSmallRetries = SmallInlineRetries + (SmallInlineRetry ? 1 : 0);
      const bool KeepInline = InlineEnabled && NextInlineRetries < MaxInlineRetries;
      const bool KeepSmall = SmallInlineEnabled && NextSmallRetries < MaxSmallInlineRetries;
      SetupDecodeInstructionsAtEntry(Thread, EntryPoint, MaxInst, KeepsCode);
      InlineRejected = std::move(Rejected);
      SmallInlineRejected = std::move(SmallRejected);
      InlineRetries = NextInlineRetries;
      SmallInlineRetries = NextSmallRetries;
      InlineEnabled = KeepInline;
      SmallInlineEnabled = KeepSmall;
      DecodeLoop(_InstStream, GuestSizePause);
      return;
    }
  }

  BlockInfo.TotalInstructionCount = TotalInstructions;

  for (auto& Block : BlockInfo.Blocks) {
    Block.IsEntryPoint = BlockInfo.EntryPoints.contains(Block.Entry);
  }

  // now that multiblock has settled down, remove any branch masks we put down that didn't end the block
  if (WantsDataMasks) {
    PruneInlinedBranchDataMasks();
  }

  CloneCallees();
}

bool Decoder::WritableCodeUnchanged() const {
  // Fault-safe for the reason FetchInstBytes is. Bytes that can't be read now count as changed.
  return std::ranges::all_of(FetchedInsts, [](const FetchedInst& Inst) {
    std::array<uint8_t, MAX_INST_SIZE> Bytes;
    return !Inst.Writable ||
           (FEXCore::ArchHelpers::Arm64::FaultSafeCopy(Bytes.data(), reinterpret_cast<const void*>(Inst.Address), Inst.Size) == Inst.Size &&
            std::memcmp(Bytes.data(), Inst.Bytes.data(), Inst.Size) == 0);
  });
}

bool Decoder::CodeMatchesDecoded(uint64_t Address, std::span<const uint8_t> Code) const {
  // Each instruction of the decoded blocks lies in Code, which spans them. One that lies outside of it was decoded and
  // then left out, see DecodeLoop.
  return std::ranges::all_of(FetchedInsts, [&](const FetchedInst& Inst) {
    return Inst.Address < Address || Inst.Address - Address + Inst.Size > Code.size() ||
           std::memcmp(Code.data() + (Inst.Address - Address), Inst.Bytes.data(), Inst.Size) == 0;
  });
}

bool Decoder::InstMatchesDecoded(uint64_t Address, std::span<const uint8_t> Code) {
  // The IR of a large block checks many instructions, so they are looked up by address
  if (!FetchedInstsSorted) {
    std::ranges::sort(FetchedInsts, {}, &FetchedInst::Address);
    FetchedInstsSorted = true;
  }
  // A decode that read the address more than once has an entry for each read, and the block was made from one of them
  return std::ranges::all_of(std::ranges::equal_range(FetchedInsts, Address, {}, &FetchedInst::Address), [&](const FetchedInst& Inst) {
    return Inst.Size <= Code.size() && std::memcmp(Code.data(), Inst.Bytes.data(), Inst.Size) == 0;
  });
}

std::optional<Decoder::DecodedCode> Decoder::GetDecodedCode() {
  if (BlockInfo.InValidatedRange || BlockInfo.FollowsTargets ||
      std::ranges::any_of(BlockInfo.Blocks, [](const auto& Block) { return Block.BlockStatus != DecodedBlockStatus::SUCCESS; })) {
    return std::nullopt;
  }

  if (!FetchedInstsSorted) {
    std::ranges::sort(FetchedInsts, {}, &FetchedInst::Address);
    FetchedInstsSorted = true;
  }

  DecodedCode Code;
  for (const auto& Inst : FetchedInsts) {
    if (Code.Ranges.empty() || Inst.Address > Code.Ranges.back().first + Code.Ranges.back().second) {
      Code.Ranges.emplace_back(Inst.Address, 0);
    }
    // Blocks can overlap, as with a jump into an instruction
    auto& [Start, Size] = Code.Ranges.back();
    const uint64_t Known = std::min<uint64_t>(Inst.Size, Start + Size - Inst.Address);
    if (std::memcmp(Code.Bytes.data() + Code.Bytes.size() - (Start + Size - Inst.Address), Inst.Bytes.data(), Known) != 0) {
      return std::nullopt;
    }
    Code.Bytes.insert(Code.Bytes.end(), Inst.Bytes.begin() + Known, Inst.Bytes.begin() + Inst.Size);
    Size += Inst.Size - Known;
  }
  return Code;
}

bool Decoder::UsesCodeCache() const {
  return CTX->DiskCache.IsReadingDiskCache() || CTX->DiskCache.IsWritingDiskCache() || CTX->GetCodeCache().IsGeneratingCache ||
         EnableCodeCaching() || EnableCodeCacheValidation();
}

bool Decoder::CanFollowTargets() const {
  const auto& State = Thread->CurrentFrame->State;
  // A step or a breakpoint has to stop on the target, full checks validate only the unit's own instructions, and a
  // cache's key doesn't cover the target
  return BlockInfo.Is64BitMode && MaxInst != 1 && !State.flags[X86State::RFLAG_TF_RAW_LOC] && !State.Dr7 &&
         CTX->Config.SMCChecks != FEXCore::Config::CONFIG_SMC_FULL && !UsesCodeCache();
}

bool Decoder::TrackNativeLeafCall() {
  // With FEAT_AFP the JIT's FPCR isn't the one native code runs with. The checks of an inlined callee take a call for the
  // end of a block. The lock bodies need LSE.
  if (!CTX->Config.NativeLeafCalls() || !CTX->Config.TrustReadOnlyData() || CurrentOrigin ||
      !(DecodeInst->TableInfo->Flags & FEXCore::X86Tables::InstFlags::FLAGS_CALL) || CTX->HostFeatures.SupportsAFP ||
      !CTX->HostFeatures.SupportsAtomics || !CTX->ABIFlagsDead(DecodeInst->PC, FEXCore::Config::CONFIG_ABIFLAGS_CALL) ||
      !CanFollowTargets()) {
    return false;
  }

  // What the unit relies on, which it only watches if the call gets a leaf
  fextl::set<uint64_t> Pages;
  const auto ReadSlot = [&](uint64_t Slot, uint64_t* Value) {
    // Before the read, as a value from before the page is tracked could be out of date
    if (Slot % sizeof(*Value) != 0 || !CTX->SyscallHandler->TrackReadOnlyData(Thread, Slot) ||
        FEXCore::ArchHelpers::Arm64::FaultSafeCopy(Value, reinterpret_cast<const void*>(Slot), sizeof(*Value)) != sizeof(*Value)) {
      return false;
    }
    Pages.insert(Slot & FEXCore::Utils::FEX_PAGE_MASK);
    return true;
  };

  const uint64_t NextRIP = DecodeInst->PC + DecodeInst->InstSize;
  uint64_t Target;
  // Without prefixes, and not the far call of FF /3
  if (Instruction[0] == 0xE8 && DecodeInst->InstSize == 5) {
    Target = NextRIP + DecodeInst->Src[0].Literal();
  } else if (Instruction[0] != 0xFF || Instruction[1] != 0x15 || DecodeInst->InstSize != 6 ||
             !ReadSlot(NextRIP + static_cast<int32_t>(DecodeInst->Src[0].Data.RIPLiteral.Value), &Target)) {
    return false;
  }

  // The caller's import stub, and that of a DLL which passes the call on to another one
  constexpr size_t MaxStubs = 2;
  for (size_t i = 0;; ++i) {
    if (const auto Leaf = CTX->SyscallHandler->FindNativeLeaf(Thread, Target, Pages)) {
      BlockInfo.CodePages.insert(Pages.begin(), Pages.end());
      BlockInfo.FollowsTargets = true;
      BlockInfo.NativeLeafCalls.insert_or_assign(DecodeInst->PC, *Leaf);
      return true;
    }

    // jmp [rip + disp32], with or without a REX.W. As for the CFG thunk, the query comes before the read.
    std::array<uint8_t, 7> Stub;
    const auto Range = CTX->SyscallHandler->QueryGuestExecutableRange(Thread, Target);
    if (i == MaxStubs || Target < Range.Base || Target + Stub.size() > Range.Base + Range.Size || Range.Writable || Range.ValidateCode ||
        FEXCore::ArchHelpers::Arm64::FaultSafeCopy(Stub.data(), reinterpret_cast<const void*>(Target), Stub.size()) != Stub.size()) {
      return false;
    }
    const size_t Prefix = Stub[0] == 0x48;
    if (Stub[Prefix] != 0xFF || Stub[Prefix + 1] != 0x25) {
      return false;
    }
    Pages.insert(Target & FEXCore::Utils::FEX_PAGE_MASK);
    Pages.insert((Target + Prefix + 5) & FEXCore::Utils::FEX_PAGE_MASK);
    int32_t Offset;
    memcpy(&Offset, &Stub[Prefix + 2], sizeof(Offset));
    if (!ReadSlot(Target + Prefix + 6 + Offset, &Target)) {
      return false;
    }
  }
}

std::optional<Decoder::CFGDispatchThunk> Decoder::TrackCFGDispatchThunk(uint64_t SlotAddress) {
  if (!CanFollowTargets()) {
    return std::nullopt;
  }

  const auto Image = CTX->SyscallHandler->LookupExecutableFileSection(Thread, SlotAddress);
  if (!Image) {
    return std::nullopt;
  }
  const uint64_t Base = Image->FileStartVA;
  uint64_t Size = Image->EndVA - Base;

  // The headers and the slot are the guest's to change or unmap at any time, so each read is bounded and fault-safe
  const auto Read = [&]<typename T>(uint64_t Offset, T* Value) {
    return Offset < Size && Size - Offset >= sizeof(T) &&
           FEXCore::ArchHelpers::Arm64::FaultSafeCopy(Value, reinterpret_cast<const void*>(Base + Offset), sizeof(T)) == sizeof(T);
  };

  uint16_t DosMagic, Machine, OptionalMagic;
  uint32_t NtOffset, NtSignature, SizeOfImage, NumDirectories, LoadConfig, LoadConfigSize;
  // IMAGE_DOS_HEADER, then IMAGE_NT_HEADERS64, whose OptionalHeader is at 0x18
  if (!Read(0, &DosMagic) || DosMagic != 0x5A4D || !Read(0x3C, &NtOffset) || !Read(uint64_t {NtOffset}, &NtSignature) ||
      NtSignature != 0x4550 || !Read(uint64_t {NtOffset} + 0x04, &Machine) || Machine != 0x8664 ||
      !Read(uint64_t {NtOffset} + 0x18, &OptionalMagic) || OptionalMagic != 0x20B || !Read(uint64_t {NtOffset} + 0x50, &SizeOfImage)) {
    return std::nullopt;
  }
  Size = std::min<uint64_t>(Size, SizeOfImage);

  // IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG is DataDirectory[10], and the IMAGE_LOAD_CONFIG_DIRECTORY64 there starts with its size
  if (!Read(uint64_t {NtOffset} + 0x84, &NumDirectories) || NumDirectories <= 10 || !Read(uint64_t {NtOffset} + 0xD8, &LoadConfig) ||
      !LoadConfig || !Read(uint64_t {LoadConfig}, &LoadConfigSize)) {
    return std::nullopt;
  }
  uint64_t GuardCFDispatchFunctionPointer, CHPEMetadataPointer {}, Thunk;
  if (LoadConfigSize < 0x80 || !Read(uint64_t {LoadConfig} + 0x78, &GuardCFDispatchFunctionPointer) || GuardCFDispatchFunctionPointer != SlotAddress) {
    return std::nullopt;
  }
  // An ARM64EC image, whose thunk may be native code
  if (LoadConfigSize >= 0xD0 && (!Read(uint64_t {LoadConfig} + 0xC8, &CHPEMetadataPointer) || CHPEMetadataPointer)) {
    return std::nullopt;
  }
  // Also if the checks below fail, as they can pass at the next compile
  BlockInfo.FollowsTargets = true;

  // Before the read, as a value from before the page is tracked could be out of date. An unaligned slot can be on two pages.
  const bool SlotIsConstant =
    CTX->Config.TrustReadOnlyData() && SlotAddress % sizeof(Thunk) == 0 && CTX->SyscallHandler->TrackReadOnlyData(Thread, SlotAddress);

  std::array<uint8_t, 2> Code;
  if (!Read(SlotAddress - Base, &Thunk) || Thunk < Base || Thunk - Base >= Size) {
    return std::nullopt;
  }

  // Only where a write needs a change of protection first, which drops the units with the page among their CodePages.
  // The checks for a write during the compile only know the unit's own instructions. This comes before the read of the
  // thunk, which would take a guard off its page and could be out of date once the page is tracked.
  const auto Range = CTX->SyscallHandler->QueryGuestExecutableRange(Thread, Thunk);
  if (Thunk < Range.Base || Thunk + Code.size() > Range.Base + Range.Size || Range.Writable || Range.ValidateCode ||
      !Read(Thunk - Base, &Code) || Code != std::array<uint8_t, 2> {0xFF, 0xE0}) {
    return std::nullopt;
  }

  BlockInfo.CodePages.insert(Thunk & FEXCore::Utils::FEX_PAGE_MASK);
  BlockInfo.CodePages.insert((Thunk + Code.size() - 1) & FEXCore::Utils::FEX_PAGE_MASK);
  if (SlotIsConstant) {
    BlockInfo.CodePages.insert(SlotAddress & FEXCore::Utils::FEX_PAGE_MASK);
  }
  return CFGDispatchThunk {Thunk, SlotIsConstant};
}

void Decoder::SetupDecodeInstructionsAtEntry(FEXCore::Core::InternalThreadState* Thread, uint64_t PC, uint64_t MaxInst, bool KeepsCode) {
  FEXCORE_PROFILE_SCOPED("DecodeInstructions");
  this->KeepsCode = KeepsCode;
  BlockInfo.TotalInstructionCount = 0;
  BlockInfo.Blocks.clear();
  VisitedBlocks.clear();
  // Reset internal state management
  Paused = false;
  BlockResume = -1;
  DecodedSize = 0;
  if (MaxInst == 0) {
    MaxInst = CTX->Config.MaxInstPerBlock;
  }
  this->MaxInst = MaxInst;
  MaxCondBranchForward = 0;
  MaxCondBranchBackwards = ~0ULL;
  DecodedBuffer = PoolObject.ReownOrClaimBuffer();

  // Decode operating mode from thread's CS segment.
  const auto CSSegment = Core::CPUState::GetSegmentFromIndex(Thread->CurrentFrame->State, Thread->CurrentFrame->State.cs_idx);
  BlockInfo.Is64BitMode = CSSegment->L == 1;
  LOGMAN_THROW_A_FMT(BlockInfo.Is64BitMode == CTX->Config.Is64BitMode, "Expected operating mode to not change at runtime!");

  EntryPoint = PC;
  BlockInfo.EntryPoints = {PC};
  BlockInfo.InlinedCalls.clear();
  BlockInfo.InlinedCallSites.clear();
  BlockInfo.ClonedCallees.clear();
  BlockInfo.NativeLeafCalls.clear();
  BlockOrigin.clear();
  InvalidBlocks.clear();
  CurrentOrigin = 0;
  InlineRejected.clear();
  SmallInlineCandidates.clear();
  SmallCloneCandidates.clear();
  SmallInlineRejected.clear();
  InlineRetry = false;
  SmallInlineRetry = false;
  InlineRetries = 0;
  SmallInlineRetries = 0;
  HasMultiblockLoopOp = false;

  TotalInstructions = 0;

  SectionMinAddress = 0;
  SectionMaxAddress = ~0ULL;
  Relocations = nullptr;

  if (CTX->GetCodeCache().IsGeneratingCache || EnableCodeCacheValidation) {
    // If generating cache, attempt to load section bounds and relocations
    if (auto SectionInfo = CTX->SyscallHandler->LookupExecutableFileSection(Thread, EntryPoint)) {
      SectionMinAddress = SectionInfo->FileStartVA;
      SectionMaxAddress = SectionInfo->EndVA;
      Relocations = &SectionInfo->FileInfo.Relocations;
    }
  }

  DecodedMinAddress = EntryPoint;
  DecodedMaxAddress = EntryPoint;

  // Entry is a jump target
  BlocksToDecode = {PC};

  CurrentCodePage = PC & FEXCore::Utils::FEX_PAGE_MASK;

  BlockInfo.CodePages = {CurrentCodePage};
  BlockInfo.InWritableRange = false;
  BlockInfo.InValidatedRange = false;
  BlockInfo.FollowsTargets = false;
  FetchedInsts.clear();
  // A compile copies the guest's bytes again
  InstBytesStart = nullptr;

  EntryBlock = true;
  FinalInstruction = false;

  // GW2 on Mac (jdrly/gw2-on-mac#408, #528, #533): not with the disk cache or code caching, which would have to store
  // a unit that starts below its entry, and only where multiblock decoding can reach the callee.
  InlineEnabled = CTX->AnyInliningEnabled() && CTX->Config.Multiblock() && BlockInfo.Is64BitMode && this->MaxInst > 1 && !UsesCodeCache();
  SmallInlineEnabled = InlineEnabled && CTX->Config.InlineCallsSmall() != 0;
}

} // namespace FEXCore::Frontend
