// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#397: unit tests for Apple hardware PF/AF (APFLG) flag state,
// HostFeatures cache hashing, IR validation, and code generation with all fork switches.
#include <catch2/catch_test_macros.hpp>

#include "Interface/Context/Context.h"
#include "Interface/Core/ArchHelpers/Arm64Emitter.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Dispatcher/Dispatcher.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/OpcodeDispatcher.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/LogManager.h>

#include <aarch64/disasm-aarch64.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <string>
#include <vector>

namespace {
class DummySyscallHandler final : public FEXCore::HLE::SyscallHandler {
public:
  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return {0, UINT64_MAX, false};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }
};

class DummySignalDelegator final : public FEXCore::SignalDelegator {};

std::vector<std::string> DisassembleBlock(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread, uintptr_t HostEntry) {
  CTX->SyncCurrentBlock(Thread, HostEntry);
  const uintptr_t BlockBegin = Thread->CurrentFrame->State.InlineJITBlockHeader;
  REQUIRE(BlockBegin != 0);
  const auto* Header = reinterpret_cast<const FEXCore::CPU::CPUBackend::JITCodeHeader*>(BlockBegin);
  const uintptr_t TailAddr = BlockBegin + Header->OffsetToBlockTail;
  REQUIRE(TailAddr > HostEntry);
  std::vector<std::string> Lines;

  vixl::aarch64::Decoder Decoder;
  vixl::aarch64::Disassembler Disasm;
  Decoder.AppendVisitor(&Disasm);

  for (uintptr_t PC = HostEntry; PC < TailAddr; PC += 4) {
    const auto* Inst = reinterpret_cast<const vixl::aarch64::Instruction*>(PC);
    Disasm.MapCodeAddress(PC, Inst);
    Decoder.Decode(Inst);
    Lines.emplace_back(Disasm.GetOutput());
  }
  return Lines;
}

struct CompiledSnippet {
  std::vector<std::string> Disasm;
  size_t CodeWords {};
  std::vector<uint64_t> InlineSites;
  size_t SubblockWords {};
  std::vector<uint64_t> SafePointOffsets;
  std::vector<std::pair<uint64_t, bool>> BlockSuspendChecks;
};

CompiledSnippet CompileGuestBytes(FEXCore::HostFeatures Features, const uint8_t* Code, size_t Size, bool EnableDevSwitches,
                                  bool EnableSuspendWithoutPoll = false, const char* Fallthrough = nullptr, const char* TightCAS = nullptr,
                                  const char* Small = nullptr, const char* Sites = nullptr) {
  FEXCore::Config::Initialize();
  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, "0");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MAXINST, "500");

  if (Small) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLS_SMALL, Small);
  }
  if (Sites) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLSITES, Sites);
  }
  if (TightCAS) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_TIGHT_CAS, TightCAS);
  }
  if (Fallthrough) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLS_FALLTHROUGH, Fallthrough);
  }
  if (EnableDevSwitches) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_ENTRYHEADERLOOKUP, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_RETURNLOOKUPOUTOFLINE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_GUESTADDRESSLITERALS, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_FOLDBRANCHPASTMARKERS, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_ABIFLAGS, "both");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MEMCPYTAIL, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_BITTESTFOLD, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_COPYPROP, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INDIRECTCALLCACHE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLS, "64");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINERETELIDE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SUSPENDWITHOUTPOLL, EnableSuspendWithoutPoll ? "1" : "0");
  }

  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;

  auto CTX = FEXCore::Context::Context::CreateNewContext(Features);
  auto* Impl = static_cast<FEXCore::Context::ContextImpl*>(CTX.get());
  CTX->SetSyscallHandler(&Syscall);
  CTX->SetSignalDelegator(&Signal);
  if (EnableSuspendWithoutPoll) {
    CTX->SetSuspendWithoutPollActive(true);
  }
  REQUIRE(CTX->InitCore());
  if (EnableDevSwitches) {
    const uint64_t Base = reinterpret_cast<uint64_t>(Code);
    CTX->SetABIFlagsRange(Base, Base + Size);
    if (Sites) {
      CTX->LoadInlineCallSites(Base, Size);
    }
  }

  auto* Thread = CTX->CreateThread(nullptr);
  REQUIRE(Thread != nullptr);

  FEXCore::Core::CPUState::gdt_segment Gdt[32] {};
  auto* Frame = Thread->CurrentFrame;
  Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = &Gdt[0];
  Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = &Gdt[0];
  Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
  auto* GDT = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame->State, Frame->State.cs_idx);
  FEXCore::Core::CPUState::SetGDTBase(GDT, 0);
  FEXCore::Core::CPUState::SetGDTLimit(GDT, 0xF'FFFFU);
  GDT->L = 1;
  GDT->D = 0;

  const uint64_t GuestRIP = reinterpret_cast<uint64_t>(Code);
  const uintptr_t HostEntry = Impl->CompileBlock(Frame, GuestRIP, 0);
  REQUIRE(HostEntry != 0);

  CompiledSnippet Result;
  Result.Disasm = DisassembleBlock(CTX.get(), Thread, HostEntry);
  Result.CodeWords = Result.Disasm.size();
  if (EnableSuspendWithoutPoll) {
    FEXCore::Context::Context::SuspendBlockInfo Info;
    REQUIRE(CTX->LookupSuspendBlockInfo(Thread, HostEntry, Info));
    REQUIRE(Info.SubblocksEnd > HostEntry);
    Result.SubblockWords = (Info.SubblocksEnd - HostEntry) / 4;
    REQUIRE(Result.SubblockWords <= Result.CodeWords);
    for (auto PC : Info.SafePoints) {
      Result.SafePointOffsets.push_back(CTX->RestoreRIPFromHostPC(Thread, PC) - GuestRIP);
    }
  }
  if (const auto* Decoded = Thread->FrontendDecoder->GetDecodedBlockInfo()) {
    for (const auto& Site : Decoded->InlinedCallSites) {
      Result.InlineSites.push_back(Site.first - GuestRIP);
    }
    for (const auto& Block : Decoded->Blocks) {
      Result.BlockSuspendChecks.emplace_back(Block.Entry - GuestRIP, Block.SuspendCheck);
    }
  }

  CTX->DestroyThread(Thread);
  CTX.reset();
  FEXCore::Config::Shutdown();
  return Result;
}

FEXCore::HostFeatures MakeBaseFeatures(bool SupportsAPFLG,
                                       FEXCore::HostFeatures::HostTypeEnum HostType = FEXCore::HostFeatures::HostTypeEnum::Linux) {
  FEXCore::HostFeatures Features {};
  Features.DCacheLineLog2 = 4;
  Features.SupportsAtomics = true;
  Features.SupportsFlagM = true;
  Features.SupportsFlagM2 = true;
  Features.SupportsRCPC = true;
  Features.SupportsTSOImm9 = true;
  Features.SupportsAPFLG = SupportsAPFLG;
  Features.ProcessFeatures.HostType = HostType;
  Features.ProcessFeatures.Is64BitMode = true;
  return Features;
}

bool ContainsMnemonic(const std::vector<std::string>& Lines, const std::string& Needle) {
  for (const auto& Line : Lines) {
    if (Line.find(Needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}
} // namespace

TEST_CASE("APFLG - HostFeatures hash and CPUState layout invariants") {
  const auto Off = MakeBaseFeatures(false);
  const auto On = MakeBaseFeatures(true);
  CHECK(Off.HashForCaching().HostFeaturesHash != On.HashForCaching().HostFeaturesHash);

  static_assert(sizeof(FEXCore::Core::CPUState) == 0x500, "CmpsLoopOperands must fit inside CPUState's existing 16-byte tail padding");
  static_assert(offsetof(FEXCore::Core::CPUState, CmpsLoopOperands[1]) <= 4095);
  CHECK(offsetof(FEXCore::Core::CPUState, CmpsLoopOperands[0]) == offsetof(FEXCore::Core::CPUState, Dr7) + 8);
}

TEST_CASE("APFLG - EFLAGS reconstruction and restoration via NZCV bits 26 and 27") {
  constexpr uint32_t PFMask = 1U << FEXCore::X86State::RFLAG_PF_RAW_LOC;
  constexpr uint32_t AFMask = 1U << FEXCore::X86State::RFLAG_AF_RAW_LOC;
  constexpr uint32_t CFMask = 1U << FEXCore::X86State::RFLAG_CF_RAW_LOC;
  constexpr uint32_t ZFMask = 1U << FEXCore::X86State::RFLAG_ZF_RAW_LOC;
  constexpr uint32_t SFMask = 1U << FEXCore::X86State::RFLAG_SF_RAW_LOC;
  constexpr uint32_t OFMask = 1U << FEXCore::X86State::RFLAG_OF_RAW_LOC;
  constexpr uint32_t ArithMask = CFMask | PFMask | AFMask | ZFMask | SFMask | OFMask;

  FEXCore::Config::Initialize();
  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;

  auto CTX = FEXCore::Context::Context::CreateNewContext(MakeBaseFeatures(true));
  CTX->SetSyscallHandler(&Syscall);
  CTX->SetSignalDelegator(&Signal);
  REQUIRE(CTX->InitCore());
  auto* Thread = CTX->CreateThread(nullptr);
  REQUIRE(Thread != nullptr);

  // Test all 4 (PF, AF) combinations with SetFlagsFromCompactedEFLAGS + ReconstructCompactedEFLAGS(WasInJIT=false).
  for (uint32_t PF = 0; PF <= 1; ++PF) {
    for (uint32_t AF = 0; AF <= 1; ++AF) {
      const uint32_t InEFlags = (PF ? PFMask : 0U) | (AF ? AFMask : 0U) | CFMask | ZFMask;
      CTX->SetFlagsFromCompactedEFLAGS(Thread, InEFlags);

      uint32_t PackedNZCV {};
      std::memcpy(&PackedNZCV, &Thread->CurrentFrame->State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], sizeof(PackedNZCV));
      CHECK(((PackedNZCV >> FEXCore::IR::OpDispatchBuilder::APFLG_PF_BIT) & 1U) == PF);
      CHECK(((PackedNZCV >> FEXCore::IR::OpDispatchBuilder::APFLG_AF_BIT) & 1U) == AF);

      // Corrupt pf_raw/af_raw to prove APFLG ignores them completely.
      Thread->CurrentFrame->State.pf_raw = 0xDEAD0001U;
      Thread->CurrentFrame->State.af_raw = 0xBEEF0010U;

      const uint32_t OutNotJIT = CTX->ReconstructCompactedEFLAGS(Thread, false, nullptr, 0);
      CHECK((OutNotJIT & ArithMask) == InEFlags);

      // Now test WasInJIT=true with HostGPRs holding sentinel values at REG_PF / REG_AF.
      // APFLG must read PF/AF from PSTATE bits 26/27 and leave pf_raw/af_raw untouched.
      uint64_t HostGPRs[32] {};
      HostGPRs[FEXCore::CPU::REG_PF.Idx()] = 0x11111111ULL;
      HostGPRs[FEXCore::CPU::REG_AF.Idx()] = 0x22222222ULL;
      const uint64_t PSTATE =
        (PF ? (1ULL << FEXCore::IR::OpDispatchBuilder::APFLG_PF_BIT) : 0ULL) |
        (AF ? (1ULL << FEXCore::IR::OpDispatchBuilder::APFLG_AF_BIT) : 0ULL) |
        (1ULL << 30) | // ZF=1
        (1ULL << 31) | // SF=1
        (1ULL << 28);  // OF=1, CF=1 (since C=0 -> inverted CF=1)

      const uint32_t OutJIT = CTX->ReconstructCompactedEFLAGS(Thread, true, HostGPRs, PSTATE);
      CHECK((OutJIT & PFMask) == (PF ? PFMask : 0U));
      CHECK((OutJIT & AFMask) == (AF ? AFMask : 0U));
      CHECK((OutJIT & CFMask) == CFMask);
      CHECK((OutJIT & ZFMask) == ZFMask);
      CHECK((OutJIT & SFMask) == SFMask);
      CHECK((OutJIT & OFMask) == OFMask);
      CHECK(Thread->CurrentFrame->State.pf_raw == 0xDEAD0001U);
      CHECK(Thread->CurrentFrame->State.af_raw == 0xBEEF0010U);
    }
  }

  CTX->DestroyThread(Thread);
  CTX.reset();
  FEXCore::Config::Shutdown();
}

TEST_CASE("APFLG - IR validation and codegen across flag idioms") {
  // 1) 32-bit add + setp: APFLG eliminates software parity (cnt) and raw PF/AF updates.
  //    add eax, edx (01 d0); setp al (0f 9a c0); ret (c3)
  alignas(16) static constexpr uint8_t GuestAddSetP[] = {
    0x01, 0xD0, 0x0F, 0x9A, 0xC0, 0xC3,
  };
  const auto OffAddSetP = CompileGuestBytes(MakeBaseFeatures(false), GuestAddSetP, sizeof(GuestAddSetP), false);
  const auto OnAddSetP = CompileGuestBytes(MakeBaseFeatures(true), GuestAddSetP, sizeof(GuestAddSetP), false);
  CHECK(ContainsMnemonic(OffAddSetP.Disasm, "lsr #4"));
  CHECK(!ContainsMnemonic(OnAddSetP.Disasm, "lsr #4"));
  CHECK(ContainsMnemonic(OnAddSetP.Disasm, "#26, #1"));
  CHECK(OnAddSetP.CodeWords < OffAddSetP.CodeWords);

  // 2) Negative immediate add/sub: must keep subs/adds (not rewrite to opposite op that breaks AF).
  //    add eax, -31 (83 c0 e1); lahf (9f); sub edx, -31 (83 ea e1); lahf (9f); ret (c3)
  alignas(16) static constexpr uint8_t GuestNegImm[] = {
    0x83, 0xC0, 0xE1, 0x9F, 0x83, 0xEA, 0xE1, 0x9F, 0xC3,
  };
  const auto OnNegImm = CompileGuestBytes(MakeBaseFeatures(true), GuestNegImm, sizeof(GuestNegImm), false);
  CHECK(!ContainsMnemonic(OnNegImm.Disasm, "lsr #4"));
  CHECK(ContainsMnemonic(OnNegImm.Disasm, "#26, #1"));
  CHECK(ContainsMnemonic(OnNegImm.Disasm, "#27, #1"));

  // 3) 8/16-bit add/sub/cmp/test/and/inc/dec + shifts + ucomiss + jp + adcx/adox loop + repe cmpsb/w/d/q.
  //    Exercises APFLGFixNarrowCompare, APFLGTestNarrow, StoreAPFLG, SolveFromNothingLive, LoadNZCVOnly, CmpsLoopOperands.
  alignas(16) static constexpr uint8_t GuestNarrowAndString[] = {
    0x00, 0xD0,                   // add al, dl
    0x28, 0xC8,                   // sub al, cl
    0x66, 0x39, 0xD0,             // cmp ax, dx
    0xA8, 0x44,                   // test al, 0x44
    0x20, 0xD0,                   // and al, dl
    0xFE, 0xC0,                   // inc al
    0xFE, 0xC8,                   // dec al
    0x66, 0xFF, 0xC0,             // inc ax
    0x66, 0xFF, 0xC8,             // dec ax
    0xD2, 0xE0,                   // shl al, cl
    0xD3, 0xE8,                   // shr eax, cl
    0x0F, 0x2E, 0xC1,             // ucomiss xmm0, xmm1
    0x0F, 0x9A, 0xC0,             // setp al
    0xF3, 0xA6,                   // repe cmpsb
    0x66, 0xF3, 0xA7,             // repe cmpsw
    0xF3, 0xA7,                   // repe cmpsd
    0xF3, 0x48, 0xA7,             // repe cmpsq
    0x9C, 0x58, 0x50, 0x9D,       // pushfq; pop rax; push rax; popfq
    0xC3,                         // ret
  };
  const auto OnNarrow = CompileGuestBytes(MakeBaseFeatures(true), GuestNarrowAndString, sizeof(GuestNarrowAndString), false);
  CHECK(OnNarrow.CodeWords > 0);
  CHECK(ContainsMnemonic(OnNarrow.Disasm, "rmif "));

  // 4) ADCX/ADOX loop passthrough with JRCXZ (exercises Frontend LOOP/JRCXZ + SolveFromNothingLive + LoadNZCVOnly).
  alignas(16) static constexpr uint8_t GuestAdxLoop[] = {
    0x3C, 0x01,                         // cmp al, 1
    0x66, 0x0F, 0x38, 0xF6, 0xD0,       // adcx edx, eax
    0xF3, 0x0F, 0x38, 0xF6, 0xD0,       // adox edx, eax
    0x48, 0x8D, 0x49, 0xFF,             // lea rcx, [rcx - 1]
    0xE3, 0x02,                         // jrcxz +2
    0xEB, 0xEE,                         // jmp back to adcx
    0x9C, 0x58,                         // pushfq; pop rax
    0xC3,                               // ret
  };
  const auto OnAdxLoop = CompileGuestBytes(MakeBaseFeatures(true), GuestAdxLoop, sizeof(GuestAdxLoop), false);
  CHECK(OnAdxLoop.CodeWords > 0);

  // 5) APFLG LOOP back edge must mark its loop header with SuspendCheck so polling (when
  // FEX_SUSPENDWITHOUTPOLL=0) and flag liveness for GetThreadContext (when on) are preserved.
  alignas(16) static constexpr uint8_t GuestLoopBackEdge[] = {
    0x01, 0xD0, // [0..1] add eax, edx
    0x90,       // [2]    loop_header: nop
    0xE2, 0xFD, // [3..4] loop -3 -> loop_header (offset 2)
    0x31, 0xC0, // [5..6] xor eax, eax (kills all flags after loop)
    0xC3,       // [7]    ret
  };
  const auto OnLoopBack = CompileGuestBytes(MakeBaseFeatures(true), GuestLoopBackEdge, sizeof(GuestLoopBackEdge), false);
  CHECK(OnLoopBack.CodeWords > 0);
  bool HeaderHasSuspendCheck = false;
  for (const auto& [Offset, HasCheck] : OnLoopBack.BlockSuspendChecks) {
    if (Offset == 2) {
      HeaderHasSuspendCheck = HasCheck;
    }
  }
  CHECK(HeaderHasSuspendCheck);
  CHECK(ContainsMnemonic(OnLoopBack.Disasm, "adds "));

  // Forward-only JRCXZ without a cycle must not add a spurious SuspendCheck when poll-free suspend is off,
  // but with FEX_SUSPENDWITHOUTPOLL=1 both successors are suspend safe points and must keep prior flags live
  // even when both successors immediately overwrite all flags.
  alignas(16) static constexpr uint8_t GuestForwardJrcxz[] = {
    0x01, 0xD0, // [0..1] add eax, edx
    0xE3, 0x03, // [2..3] jrcxz +3 -> offset 7
    0x29, 0xD0, // [4..5] sub eax, edx (overwrites all flags)
    0xC3,       // [6]    ret
    0x29, 0xC8, // [7..8] sub eax, ecx (overwrites all flags)
    0xC3,       // [9]    ret
  };
  const auto OnForwardJrcxz = CompileGuestBytes(MakeBaseFeatures(true), GuestForwardJrcxz, sizeof(GuestForwardJrcxz), false, false);
  CHECK(OnForwardJrcxz.CodeWords > 0);
  for (const auto& [Offset, HasCheck] : OnForwardJrcxz.BlockSuspendChecks) {
    (void)Offset;
    CHECK_FALSE(HasCheck);
  }
  CHECK_FALSE(ContainsMnemonic(OnForwardJrcxz.Disasm, "adds "));

  const auto OnForwardJrcxzSuspFree = CompileGuestBytes(MakeBaseFeatures(true, FEXCore::HostFeatures::HostTypeEnum::Arm64ec),
                                                        GuestForwardJrcxz, sizeof(GuestForwardJrcxz), true, true);
  CHECK(OnForwardJrcxzSuspFree.CodeWords > 0);
  bool FallthroughHasSuspendCheck = false;
  bool TakenHasSuspendCheck = false;
  for (const auto& [Offset, HasCheck] : OnForwardJrcxzSuspFree.BlockSuspendChecks) {
    if (Offset == 4) {
      FallthroughHasSuspendCheck = HasCheck;
    } else if (Offset == 7) {
      TakenHasSuspendCheck = HasCheck;
    }
  }
  CHECK(FallthroughHasSuspendCheck);
  CHECK(TakenHasSuspendCheck);
  CHECK(ContainsMnemonic(OnForwardJrcxzSuspFree.Disasm, "adds "));
}

TEST_CASE("APFLG - Interaction with all dev.6 switches and SuspendWithoutPoll") {
  // Complex block exercising: BitTestFold (test + jz, bt + jc), CopyProp (mov + use),
  // FoldBranchPastMarkers (cmp + jz, ucomiss + jb), ABIFlags (call/ret),
  // InlineCalls + InlineRetElide (direct call to read-only leaf), IndirectCallCache (call [rcx]),
  // MemCpyTail (rep movsb), and APFLG.
  alignas(16) static constexpr uint8_t GuestCombined[] = {
    0x89, 0xC2,                         // [0..1]   mov edx, eax
    0xF6, 0xC2, 0x08,                   // [2..4]   test dl, 8
    0x74, 0x06,                         // [5..6]   jz +6 -> offset 13 (ucomiss)
    0x0F, 0xBA, 0xE2, 0x03,             // [7..10]  bt edx, 3
    0x72, 0x05,                         // [11..12] jc +5 -> offset 18 (add)
    0x0F, 0x2E, 0xC1,                   // [13..15] ucomiss xmm0, xmm1
    0x72, 0x02,                         // [16..17] jb +2 -> offset 20 (call leaf)
    0x01, 0xD0,                         // [18..19] add eax, edx
    0xE8, 0x05, 0x00, 0x00, 0x00,       // [20..24] call leaf (+5 -> offset 30)
    0xFF, 0x11,                         // [25..26] call qword ptr [rcx]
    0xF3, 0xA4,                         // [27..28] rep movsb
    0xC3,                               // [29]     ret
    // leaf (offset 30):
    0x8B, 0x01,                         // [30..31] mov eax, [rcx]
    0x01, 0xD0,                         // [32..33] add eax, edx
    0xC3,                               // [34]     ret
  };

  const auto LinuxDev = CompileGuestBytes(MakeBaseFeatures(true, FEXCore::HostFeatures::HostTypeEnum::Linux),
                                          GuestCombined, sizeof(GuestCombined), true, false);
  CHECK(LinuxDev.CodeWords > 0);

  const auto ECDevSusp = CompileGuestBytes(MakeBaseFeatures(true, FEXCore::HostFeatures::HostTypeEnum::Arm64ec),
                                           GuestCombined, sizeof(GuestCombined), true, true);
  CHECK(ECDevSusp.CodeWords > 0);
}

TEST_CASE("ARM64EC - a single-site inlined leaf falls through in both directions") {
  alignas(16) static constexpr uint8_t Single[] = {0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};
  alignas(16) static constexpr uint8_t Shared[] = {0xE8, 6, 0, 0, 0, 0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};

  for (bool APFLG : {false, true}) {
    const auto Features = MakeBaseFeatures(APFLG, FEXCore::HostFeatures::HostTypeEnum::Arm64ec);
    auto Compile = [&](const auto& Code, const char* Fallthrough) {
      auto Result = CompileGuestBytes(Features, Code, sizeof(Code), true, true, Fallthrough);
      Result.Disasm.resize(Result.SubblockWords);
      return Result;
    };
    auto Branches = [](const CompiledSnippet& Code) {
      return std::count_if(Code.Disasm.begin(), Code.Disasm.end(), [](const auto& Line) { return Line.starts_with("b "); });
    };

    const auto Off = Compile(Single, "0");
    const auto On = Compile(Single, "1");
    REQUIRE(Off.InlineSites.size() == 1);
    REQUIRE(On.InlineSites.size() == 1);
    const auto Default = Compile(Single, nullptr);
    CHECK(Default.SafePointOffsets == Off.SafePointOffsets);
    CHECK(Branches(Default) == Branches(Off));
    REQUIRE(On.SafePointOffsets.size() >= 3);
    CHECK(On.SafePointOffsets[On.SafePointOffsets.size() - 2] == 6);
    CHECK(On.SafePointOffsets.back() == 5);
    CHECK(Branches(Off) == Branches(On) + 2);
    CHECK(Off.SubblockWords == On.SubblockWords + 2);

    const auto SharedOff = Compile(Shared, "0");
    const auto SharedOn = Compile(Shared, "1");
    REQUIRE(SharedOff.InlineSites.size() == 2);
    REQUIRE(SharedOn.InlineSites.size() == 2);
    CHECK(SharedOn.SafePointOffsets == SharedOff.SafePointOffsets);
    CHECK(Branches(SharedOn) == Branches(SharedOff));
    CHECK(SharedOn.SubblockWords == SharedOff.SubblockWords);
  }
}

TEST_CASE("ARM64EC - only tiny acyclic leaves inline outside the site list") {
  const auto Features = MakeBaseFeatures(true, FEXCore::HostFeatures::HostTypeEnum::Arm64ec);
  auto Compile = [&](const auto& Code, const char* Small, const char* Fallthrough = "1") {
    char Path[] = "/tmp/fex-inline-sites-XXXXXX";
    const int FD = mkstemp(Path);
    REQUIRE(FD >= 0);
    REQUIRE(write(FD, "a", 1) == 1);
    REQUIRE(close(FD) == 0);
    auto Result = CompileGuestBytes(Features, Code, sizeof(Code), true, true, Fallthrough, nullptr, Small, Path);
    REQUIRE(unlink(Path) == 0);
    return Result;
  };

  alignas(16) static constexpr uint8_t Single[16] = {0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};
  const auto Default = Compile(Single, nullptr);
  const auto Off = Compile(Single, "0");
  CHECK(Default.InlineSites.empty());
  CHECK(Off.InlineSites.empty());
  CHECK(Default.SubblockWords == Off.SubblockWords);
  CHECK(Compile(Single, "1").InlineSites.empty());
  const auto On = Compile(Single, "2");
  CHECK(On.InlineSites == std::vector<uint64_t> {5});
  CHECK(On.SubblockWords + 2 == Compile(Single, "2", "0").SubblockWords);
  REQUIRE(On.SafePointOffsets.size() >= 3);
  CHECK(On.SafePointOffsets[On.SafePointOffsets.size() - 2] == 6);
  CHECK(On.SafePointOffsets.back() == 5);

  alignas(16) static constexpr uint8_t Shared[] = {0xE8, 6, 0, 0, 0, 0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};
  CHECK(Compile(Shared, "1").InlineSites == std::vector<uint64_t> {10});
  CHECK(Compile(Shared, "2").InlineSites.size() == 2);

  alignas(32) static constexpr uint8_t MissingContinuation[] = {
    0x90, 0x90, 0x90, 0x90, 0x90, 0xE8, 7, 0, 0, 0, 0xE8, 2, 0, 0, 0, 0, 0, 0xC3,
  };
  CHECK(Compile(MissingContinuation, "2").InlineSites == std::vector<uint64_t> {10});

  alignas(16) static constexpr uint8_t CallerLoop[16] = {0xE8, 3, 0, 0, 0, 0x75, 0xF9, 0xC3, 0x8B, 0x01, 0xC3};
  CHECK(Compile(CallerLoop, "2").InlineSites == std::vector<uint64_t> {5});
  alignas(16) static constexpr uint8_t OutsideImage[] = {0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};
  CHECK(Compile(OutsideImage, "2").InlineSites.empty());

  auto Inlines = [&](std::initializer_list<uint8_t> Body) {
    alignas(16) uint8_t Code[32] = {0xE8, 1, 0, 0, 0, 0xC3};
    std::copy(Body.begin(), Body.end(), Code + 6);
    return !Compile(Code, "8").InlineSites.empty();
  };
  CHECK(Inlines({0x74, 2, 0xEB, 1, 0x90, 0xC3}));
  CHECK(Inlines({0xEB, 1, 0xC3, 0xEB, 0xFD}));
  CHECK_FALSE(Inlines({0x75, 0xFE, 0xC3}));
  CHECK_FALSE(Inlines({0xEB, 1, 0xC3, 0x75, 0xFB, 0xC3}));
  CHECK_FALSE(Inlines({0xE8, 1, 0, 0, 0, 0xC3, 0xC3}));
  CHECK_FALSE(Inlines({0xE8, 0, 0, 0, 0, 0x58, 0xC3}));
  CHECK_FALSE(Inlines({0xFF, 0xD0, 0xC3}));
  CHECK_FALSE(Inlines({0xFF, 0xE0}));
  CHECK_FALSE(Inlines({0xCC}));
  CHECK_FALSE(Inlines({0xCD, 0x29}));
  CHECK_FALSE(Inlines({0x0F, 0x05, 0xC3}));
  CHECK_FALSE(Inlines({0x0F, 0x34, 0xC3}));
  CHECK_FALSE(Inlines({0x9D, 0xC3}));
}

TEST_CASE("APFLG - LSE lock cmpxchg instruction counts") {
  for (bool APFLG : {false, true}) {
    const auto Features = MakeBaseFeatures(APFLG);
    auto Count = [&](std::vector<uint8_t> Code, const char* TightCAS) {
      Code.push_back(0xC3);
      const auto Block = CompileGuestBytes(Features, Code.data(), Code.size(), false, true, nullptr, TightCAS);
      if (Code.size() > 1) {
        REQUIRE(ContainsMnemonic(Block.Disasm, "casal"));
      }
      return Block.SubblockWords;
    };
    const auto ReturnOnly = Count({}, nullptr);
    auto Check = [&](const std::vector<uint8_t>& CAS, size_t Saved, size_t Expected = 0) {
      const auto Off = Count(CAS, nullptr);
      const auto On = Count(CAS, "1");
      CHECK(Off == On + Saved);
      if (Expected) {
        CHECK(On == ReturnOnly + Expected);
      }
    };
    Check({0xF0, 0x0F, 0xB0, 0x19}, 3);
    Check({0xF0, 0x66, 0x0F, 0xB1, 0x19}, 3);
    Check({0xF0, 0x0F, 0xB1, 0x19}, 3, APFLG ? 4 : 5);
    Check({0xF0, 0x48, 0x0F, 0xB1, 0x19}, 0);
  }
}
