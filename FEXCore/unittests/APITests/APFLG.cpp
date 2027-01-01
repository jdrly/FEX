// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#397: unit tests for Apple hardware PF/AF (APFLG) flag state,
// HostFeatures cache hashing, IR validation, and code generation with all fork switches.
#include <catch2/catch_test_macros.hpp>

#include "TestContext.h"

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
#include <FEXCore/Utils/BlockMap.h>
#include <FEXCore/Utils/LogManager.h>

#include <aarch64/disasm-aarch64.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <string>
#include <vector>

namespace {
// The offsets the JIT records for each block. A block's own tail has them only with FEX_SUSPENDWITHOUTPOLL.
class BlockRecords {
public:
  BlockRecords() {
    FEXCore::BlockMap::Enable({.Base = Words.get(),
                               .Capacity = CAPACITY,
                               .PID = 1,
                               .TimebaseNumer = 1,
                               .TimebaseDenom = 1,
                               .StartTicks = 1,
                               .Ticks = [] { return uint64_t {1}; },
                               .BuildID = "test"});
  }
  ~BlockRecords() {
    FEXCore::BlockMap::Seal();
  }
  BlockRecords(const BlockRecords&) = delete;
  BlockRecords& operator=(const BlockRecords&) = delete;

  // The end of the block's instructions: its jump thunks, which hold addresses, and its literals follow.
  uintptr_t CodeEnd(uintptr_t BlockBegin) const {
    const auto* File = reinterpret_cast<const uint8_t*>(Words.get());
    const auto* Header = reinterpret_cast<const FEXCore::BlockMap::FexBmapFileHeader*>(File);
    REQUIRE(Header->dropped.load() == 0);
    uintptr_t End = 0;
    for (uint64_t Offset = Header->header_size; Offset < Header->cursor;) {
      const auto* Rec = reinterpret_cast<const FEXCore::BlockMap::FexBmapRecordHeader*>(File + Offset);
      REQUIRE(Rec->commit == Offset + Rec->rec_len);
      if (Rec->kind == FEXCore::BlockMap::FEX_BMAP_KIND_JIT_BLOCK && Rec->addr0 == BlockBegin) {
        End = BlockBegin + Rec->aux1;
      }
      Offset += Rec->rec_len;
    }
    REQUIRE(End != 0);
    return End;
  }

private:
  static constexpr uint64_t CAPACITY = 1024 * 1024;
  std::unique_ptr<uint64_t[]> Words {new uint64_t[CAPACITY / sizeof(uint64_t)] {}};
};

std::vector<std::string> DisassembleBlock(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread,
                                          const BlockRecords& Records, uintptr_t HostEntry) {
  CTX->SyncCurrentBlock(Thread, HostEntry);
  const uintptr_t BlockBegin = Thread->CurrentFrame->State.InlineJITBlockHeader;
  REQUIRE(BlockBegin != 0);
  const uintptr_t CodeEnd = Records.CodeEnd(BlockBegin);
  REQUIRE(CodeEnd > HostEntry);
  std::vector<std::string> Lines;

  vixl::aarch64::Decoder Decoder;
  vixl::aarch64::Disassembler Disasm;
  Decoder.AppendVisitor(&Disasm);

  for (uintptr_t PC = HostEntry; PC < CodeEnd; PC += 4) {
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
  std::vector<uint64_t> RetElidedCallees;
  std::vector<uint64_t> FallthroughCallees;
  uint32_t InlineRetries {};
  uint32_t SmallInlineRetries {};
  size_t SubblockWords {};
  std::vector<uint64_t> SafePointOffsets;
  std::vector<std::pair<uint64_t, bool>> BlockSuspendChecks;
};

CompiledSnippet CompileGuestBytes(FEXCore::HostFeatures Features, const uint8_t* Code, size_t Size, bool EnableDevSwitches,
                                  bool EnableSuspendWithoutPoll = false, const char* Fallthrough = nullptr, const char* TightCAS = nullptr,
                                  const char* Small = nullptr, const char* Sites = nullptr, const char* InlineCallsOverride = nullptr,
                                  const char* InlineRetElideOverride = nullptr, bool Polls = false) {
  FEXCore::Config::Initialize();
  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, "0");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MAXINST, "500");
  if (Polls) {
    // Its fault check, a store of xzr to the frame, is where the doorbell poll is on Windows.
    FEXCore::Config::Set(FEXCore::Config::CONFIG_GDBSERVER, "1");
  }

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
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLS, InlineCallsOverride ? InlineCallsOverride : "64");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINERETELIDE, InlineRetElideOverride ? InlineRetElideOverride : "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SUSPENDWITHOUTPOLL, EnableSuspendWithoutPoll ? "1" : "0");
  } else {
    if (InlineCallsOverride) {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLS, InlineCallsOverride);
    }
    if (InlineRetElideOverride) {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINERETELIDE, InlineRetElideOverride);
    }
  }

  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;

  // Before the first code buffer, and until the last is gone
  BlockRecords Records;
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
  Init64BitGDT(Frame->State, Gdt);

  const uint64_t GuestRIP = reinterpret_cast<uint64_t>(Code);
  const uintptr_t HostEntry = Impl->CompileBlock(Frame, GuestRIP, 0);
  REQUIRE(HostEntry != 0);

  CompiledSnippet Result;
  Result.Disasm = DisassembleBlock(CTX.get(), Thread, Records, HostEntry);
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
  Result.InlineRetries = Thread->FrontendDecoder->GetInlineRetries();
  Result.SmallInlineRetries = Thread->FrontendDecoder->GetSmallInlineRetries();
  if (const auto* Decoded = Thread->FrontendDecoder->GetDecodedBlockInfo()) {
    for (const auto& Site : Decoded->InlinedCallSites) {
      Result.InlineSites.push_back(Site.first - GuestRIP);
    }
    for (const auto& [Callee, CallSites] : Decoded->InlinedCalls) {
      (void)CallSites;
      if (Thread->OpDispatcher->IsInlineRetElided(Callee)) {
        Result.RetElidedCallees.push_back(Callee - GuestRIP);
      }
      if (Thread->OpDispatcher->IsInlineFallthrough(Callee)) {
        Result.FallthroughCallees.push_back(Callee - GuestRIP);
      }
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
  CompileGuestBytes(MakeBaseFeatures(true), GuestAdxLoop, sizeof(GuestAdxLoop), false);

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
  auto CompileWithSites = [&](const auto& Code, const char* Small, const char* SiteText, const char* Fallthrough = "1",
                              const char* InlineCalls = "64") {
    char Path[] = "/tmp/fex-inline-sites-XXXXXX";
    const int FD = mkstemp(Path);
    REQUIRE(FD >= 0);
    if (SiteText && *SiteText) {
      const size_t Len = std::strlen(SiteText);
      REQUIRE(write(FD, SiteText, Len) == static_cast<ssize_t>(Len));
    }
    REQUIRE(close(FD) == 0);
    auto Result = CompileGuestBytes(Features, Code, sizeof(Code), true, true, Fallthrough, nullptr, Small, Path, InlineCalls);
    REQUIRE(unlink(Path) == 0);
    return Result;
  };
  auto Compile = [&](const auto& Code, const char* Small, const char* Fallthrough = "1") {
    return CompileWithSites(Code, Small, "a", Fallthrough);
  };

  alignas(16) static constexpr uint8_t Single[16] = {0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};
  const auto Default = Compile(Single, nullptr);
  const auto Off = Compile(Single, "0");
  CHECK(Default.InlineSites.empty());
  CHECK(Off.InlineSites.empty());
  CHECK(Default.SubblockWords == Off.SubblockWords);
  const auto TooSmall = Compile(Single, "1");
  CHECK(TooSmall.InlineSites.empty());
  CHECK(TooSmall.InlineRetries == 0);
  CHECK(TooSmall.SmallInlineRetries == 0);

  const auto On = Compile(Single, "2");
  CHECK(On.InlineSites == std::vector<uint64_t> {5});
  CHECK(On.InlineRetries == 0);
  CHECK(On.SmallInlineRetries == 0);
  CHECK(On.SubblockWords + 2 == Compile(Single, "2", "0").SubblockWords);
  REQUIRE(On.SafePointOffsets.size() >= 3);
  CHECK(On.SafePointOffsets[On.SafePointOffsets.size() - 2] == 6);
  CHECK(On.SafePointOffsets.back() == 5);

  // Small is decoupled from HasInlineCallSites() and from FEX_INLINECALLS: works standalone without a site list.
  const auto Standalone = CompileGuestBytes(Features, Single, sizeof(Single), true, true, "1", nullptr, "2", nullptr, "0");
  CHECK(Standalone.InlineSites == std::vector<uint64_t> {5});
  CHECK(Standalone.InlineRetries == 0);
  CHECK(Standalone.SmallInlineRetries == 0);

  alignas(16) static constexpr uint8_t OutsideImage[] = {0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};
  CHECK(Compile(OutsideImage, "0").InlineSites.empty());
  CHECK(Compile(OutsideImage, "2").InlineSites == std::vector<uint64_t> {5});

  // Multi-site target shared between an unlisted Small site (offset 5) and a listed site (offset 10):
  // Small skips the shared target so the listed site keeps single-site RetElide + Fallthrough and zero InlineRetries.
  alignas(16) static constexpr uint8_t Shared[] = {0xE8, 6, 0, 0, 0, 0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};
  CHECK(Compile(Shared, "1").InlineSites == std::vector<uint64_t> {10});
  const auto SharedSmall = Compile(Shared, "2");
  CHECK(SharedSmall.InlineSites == std::vector<uint64_t> {10});
  CHECK(SharedSmall.RetElidedCallees == std::vector<uint64_t> {11});
  CHECK(SharedSmall.InlineRetries == 0);

  // Two unlisted Small calls to the same tiny leaf: at most one site inlines (never Sites.size() > 1 / ReloadRIP).
  const auto TwoUnlisted = CompileGuestBytes(Features, Shared, sizeof(Shared), true, true, "1", nullptr, "2", nullptr, "0");
  CHECK(TwoUnlisted.InlineSites == std::vector<uint64_t> {5});
  CHECK(TwoUnlisted.InlineRetries == 0);
  CHECK(TwoUnlisted.SmallInlineRetries == 0);

  alignas(32) static constexpr uint8_t MissingContinuation[] = {
    0x90, 0x90, 0x90, 0x90, 0x90, 0xE8, 7, 0, 0, 0, 0xE8, 2, 0, 0, 0, 0, 0, 0xC3,
  };
  const auto MissingContRes = Compile(MissingContinuation, "2");
  CHECK(MissingContRes.InlineSites == std::vector<uint64_t> {10});
  CHECK(MissingContRes.InlineRetries == 0);
  CHECK(MissingContRes.SmallInlineRetries == 0);

  alignas(16) static constexpr uint8_t CallerLoop[16] = {0xE8, 3, 0, 0, 0, 0x75, 0xF9, 0xC3, 0x8B, 0x01, 0xC3};
  CHECK(Compile(CallerLoop, "2").InlineSites == std::vector<uint64_t> {5});

  // Pre-scan rejects large unlisted callees before queueing with zero caller retries, and 12 rejected unlisted calls
  // never exhaust MaxInlineRetries or disable a listed hot site in the same unit.
  alignas(16) uint8_t ManyLarge[512] {};
  size_t Pos = 0;
  constexpr size_t NumLarge = 12;
  const size_t ListedCallOff = NumLarge * 5;
  const size_t ListedRetOff = ListedCallOff + 5;
  const size_t TinyLeafOff = ListedRetOff + 1;
  const size_t FirstLargeOff = TinyLeafOff + 3;
  constexpr size_t LargeStride = 20; // 19 nops + ret = 20 instructions > Small=8
  for (size_t i = 0; i < NumLarge; ++i) {
    const size_t CallEnd = (i + 1) * 5;
    const size_t TargetOff = FirstLargeOff + i * LargeStride;
    const int32_t Disp = static_cast<int32_t>(TargetOff - CallEnd);
    ManyLarge[Pos++] = 0xE8;
    std::memcpy(&ManyLarge[Pos], &Disp, sizeof(Disp));
    Pos += 4;
  }
  {
    const int32_t Disp = static_cast<int32_t>(TinyLeafOff - ListedRetOff);
    ManyLarge[Pos++] = 0xE8;
    std::memcpy(&ManyLarge[Pos], &Disp, sizeof(Disp));
    Pos += 4;
  }
  ManyLarge[Pos++] = 0xC3;
  // Tiny listed leaf: mov eax, [rcx]; ret
  ManyLarge[Pos++] = 0x8B;
  ManyLarge[Pos++] = 0x01;
  ManyLarge[Pos++] = 0xC3;
  for (size_t i = 0; i < NumLarge; ++i) {
    for (size_t j = 0; j + 1 < LargeStride; ++j) {
      ManyLarge[Pos++] = 0x90;
    }
    ManyLarge[Pos++] = 0xC3;
  }
  char ListedHex[16];
  std::snprintf(ListedHex, sizeof(ListedHex), "%zx", ListedRetOff);
  const auto ManyRes = CompileWithSites(ManyLarge, "8", ListedHex);
  CHECK(ManyRes.InlineSites == std::vector<uint64_t> {ListedRetOff});
  CHECK(ManyRes.InlineRetries == 0);
  CHECK(ManyRes.SmallInlineRetries == 0);

  auto Inlines = [&](std::initializer_list<uint8_t> Body) {
    alignas(16) uint8_t Code[32] = {0xE8, 1, 0, 0, 0, 0xC3};
    std::copy(Body.begin(), Body.end(), Code + 6);
    const auto Res = Compile(Code, "8");
    CHECK(Res.InlineRetries == 0);
    CHECK(Res.SmallInlineRetries == 0);
    return !Res.InlineSites.empty();
  };
  CHECK(Inlines({0x74, 2, 0xEB, 1, 0x90, 0xC3}));
  CHECK(Inlines({0xEB, 1, 0xC3, 0xEB, 0xFD}));
  CHECK_FALSE(Inlines({0x75, 0xFE, 0xC3}));
  CHECK_FALSE(Inlines({0xEB, 1, 0xC3, 0x75, 0xFB, 0xC3}));
  // Entry-block calls remain rejected, while cold non-entry-block calls inline without recursively inlining the nested call.
  CHECK_FALSE(Inlines({0xE8, 1, 0, 0, 0, 0xC3, 0xC3}));
  CHECK_FALSE(Inlines({0xE8, 0, 0, 0, 0, 0x58, 0xC3}));
  CHECK_FALSE(Inlines({0xFF, 0xD0, 0xC3}));
  CHECK(Inlines({0x85, 0xC9, 0x74, 0x03, 0x8B, 0x01, 0xC3, 0xE8, 0x01, 0x00, 0x00, 0x00, 0xC3, 0xC3}));
  CHECK(Inlines({0x85, 0xC9, 0x74, 0x03, 0x8B, 0x01, 0xC3, 0xFF, 0xD0, 0xC3}));
  {
    alignas(16) uint8_t ColdCallCode[32] = {0xE8, 1, 0, 0, 0, 0xC3};
    static constexpr uint8_t Body[] = {0x85, 0xC9, 0x74, 0x03, 0x8B, 0x01, 0xC3, 0xE8, 0x01, 0x00, 0x00, 0x00, 0xC3, 0xC3};
    std::copy(std::begin(Body), std::end(Body), ColdCallCode + 6);
    const auto Res = Compile(ColdCallCode, "8");
    CHECK(Res.InlineSites == std::vector<uint64_t> {5});
    CHECK(Res.InlineRetries == 0);
    CHECK(Res.SmallInlineRetries == 0);
  }
  CHECK_FALSE(Inlines({0xFF, 0xE0}));
  // int3 (0xCC) and __fastfail (int 0x29) are allowed, matching InlineCalls and InlineRetElide.
  CHECK(Inlines({0xCC}));
  CHECK(Inlines({0xCD, 0x29}));
  CHECK(Inlines({0x85, 0xC9, 0x74, 0x03, 0x8B, 0x01, 0xC3, 0xCD, 0x29}));
  CHECK_FALSE(Inlines({0xCD, 0x80, 0xC3}));
  CHECK_FALSE(Inlines({0x0F, 0x05, 0xC3}));
  CHECK_FALSE(Inlines({0x0F, 0x34, 0xC3}));
  CHECK_FALSE(Inlines({0x9D, 0xC3}));

  // Negative cache is invalidated when code is invalidated so a patched callee becomes inlineable.
  {
    alignas(16) uint8_t Patchable[32] = {
      0xE8, 1, 0, 0, 0, 0xC3, // call +1 (offset 6); ret
      0x90, 0x90, 0x90, 0xC3, // 4 insts > Small=2 -> rejected and negatively cached
    };
    FEXCore::Config::Initialize();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, "0");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MAXINST, "500");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLS_SMALL, "2");
    DummySyscallHandler Syscall;
    DummySignalDelegator Signal;
    auto CTX = FEXCore::Context::Context::CreateNewContext(Features);
    auto* Impl = static_cast<FEXCore::Context::ContextImpl*>(CTX.get());
    CTX->SetSyscallHandler(&Syscall);
    CTX->SetSignalDelegator(&Signal);
    REQUIRE(CTX->InitCore());
    auto* Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    FEXCore::Core::CPUState::gdt_segment Gdt[32] {};
    auto* Frame = Thread->CurrentFrame;
    Init64BitGDT(Frame->State, Gdt);
    const uint64_t GuestRIP = reinterpret_cast<uint64_t>(Patchable);
    REQUIRE(Impl->CompileBlock(Frame, GuestRIP, 0) != 0);
    CHECK(Thread->FrontendDecoder->GetDecodedBlockInfo()->InlinedCallSites.empty());
    CHECK(Thread->FrontendDecoder->GetSmallInlineRetries() == 0);

    // Patch callee at offset 6 to 2 instructions (mov eax, [rcx]; ret) and invalidate.
    Patchable[6] = 0x8B;
    Patchable[7] = 0x01;
    Patchable[8] = 0xC3;
    {
      std::scoped_lock Lock(CTX->GetCodeInvalidationMutex());
      CTX->InvalidateCodeBuffersCodeRange(GuestRIP, sizeof(Patchable));
      CTX->InvalidateThreadCachedCodeRange(Thread, GuestRIP, sizeof(Patchable));
    }
    REQUIRE(Impl->CompileBlock(Frame, GuestRIP, 0) != 0);
    CHECK(Thread->FrontendDecoder->GetDecodedBlockInfo()->InlinedCallSites.size() == 1);
    CHECK(Thread->FrontendDecoder->GetSmallInlineRetries() == 0);

    CTX->DestroyThread(Thread);
    CTX.reset();
    FEXCore::Config::Shutdown();
  }
}

TEST_CASE("ARM64EC - multi-block and memory-writing fallthrough and RetElide whitelist") {
  auto Features = MakeBaseFeatures(true, FEXCore::HostFeatures::HostTypeEnum::Arm64ec);
  Features.SupportsAVXInst = true;
  Features.SupportsPMULL_128Bit = true;

  auto Branches = [](const CompiledSnippet& Code) {
    return std::count_if(Code.Disasm.begin(), Code.Disasm.begin() + Code.SubblockWords,
                         [](const auto& Line) { return Line.starts_with("b "); });
  };

  // 1) Multi-block read-only leaf: all blocks relocate in order before Continuation.
  //    call leaf; ret; leaf: test rcx, rcx; jz zero; mov eax, [rcx]; ret; zero: xor eax, eax; ret
  alignas(16) static constexpr uint8_t MultiBlockRO[] = {
    0xE8, 0x01, 0x00, 0x00, 0x00, 0xC3, 0x48, 0x85, 0xC9, 0x74, 0x03, 0x8B, 0x01, 0xC3, 0x31, 0xC0, 0xC3,
  };
  const auto MultiOff = CompileGuestBytes(Features, MultiBlockRO, sizeof(MultiBlockRO), true, true, "0");
  const auto MultiOn = CompileGuestBytes(Features, MultiBlockRO, sizeof(MultiBlockRO), true, true, "1");
  CHECK(MultiOn.RetElidedCallees == std::vector<uint64_t> {6});
  CHECK(MultiOn.FallthroughCallees == std::vector<uint64_t> {6});
  CHECK(Branches(MultiOn) + 2 == Branches(MultiOff));
  CHECK(MultiOn.SubblockWords + 2 == MultiOff.SubblockWords);
  REQUIRE(MultiOn.SafePointOffsets.size() >= 4);
  CHECK(MultiOn.SafePointOffsets.back() == 5);
  CHECK(MultiOn.SafePointOffsets[MultiOn.SafePointOffsets.size() - 4] == 6);

  // 2) Single-site memory-writing leaf: decoupled from InlineRetElide, uses Fallthrough + inverted InlinedRet (cbnz).
  //    call leaf; ret; leaf: mov [rcx], edx; ret
  alignas(16) static constexpr uint8_t MemWriteLeaf[] = {0xE8, 0x01, 0x00, 0x00, 0x00, 0xC3, 0x89, 0x11, 0xC3};
  const auto MemOff = CompileGuestBytes(Features, MemWriteLeaf, sizeof(MemWriteLeaf), true, true, "0");
  const auto MemOn = CompileGuestBytes(Features, MemWriteLeaf, sizeof(MemWriteLeaf), true, true, "1");
  const auto MemNoRetElide = CompileGuestBytes(Features, MemWriteLeaf, sizeof(MemWriteLeaf), true, true, "1", nullptr, nullptr, nullptr, "64", "0");
  CHECK(MemOn.RetElidedCallees.empty());
  CHECK(MemOn.FallthroughCallees == std::vector<uint64_t> {6});
  CHECK(MemNoRetElide.FallthroughCallees == std::vector<uint64_t> {6});
  auto CountMnemonic = [](const CompiledSnippet& Code, const std::string& Needle) {
    return std::count_if(Code.Disasm.begin(), Code.Disasm.end(),
                         [&](const auto& Line) { return Line.find(Needle) != std::string::npos; });
  };
  CHECK(CountMnemonic(MemOn, "cbnz ") == CountMnemonic(MemOff, "cbnz ") + 1);
  CHECK(CountMnemonic(MemOn, "cbz ") + 1 == CountMnemonic(MemOff, "cbz "));
  CHECK(Branches(MemOn) + 1 == Branches(MemOff));
  REQUIRE(MemOn.SafePointOffsets.size() >= 3);
  CHECK(MemOn.SafePointOffsets[MemOn.SafePointOffsets.size() - 2] == 6);
  CHECK(MemOn.SafePointOffsets.back() == 5);

  // 3) Newly whitelisted read-only instructions (reg-reg XCHG, PEXTRQ/PINSRQ, HSUBP/VFADDP/ADDSUBP/VURAVG,
  //    PHADD/PHSUB/PHADDS/PHSUBS/PMULHRSW, MPSADBW, PCLMULQDQ, BMI1/BMI2) elide; RSP/memory XCHG and MULX->RSP reject.
  auto IsRetElided = [&](std::initializer_list<uint8_t> Body, bool SuspendWithoutPoll = true) {
    alignas(16) uint8_t Code[96] = {0xE8, 0x01, 0x00, 0x00, 0x00, 0xC3};
    std::copy(Body.begin(), Body.end(), Code + 6);
    const auto Res = CompileGuestBytes(Features, Code, sizeof(Code), true, SuspendWithoutPoll, "1");
    return Res.RetElidedCallees == std::vector<uint64_t> {6};
  };
  CHECK(IsRetElided({0x87, 0xD1, 0xC3}));             // xchg ecx, edx
  CHECK_FALSE(IsRetElided({0x48, 0x87, 0xE1, 0xC3})); // xchg rcx, rsp
  CHECK_FALSE(IsRetElided({0x48, 0x87, 0xCC, 0xC3})); // xchg rsp, rcx
  CHECK_FALSE(IsRetElided({0x87, 0x01, 0xC3}));       // xchg [rcx], eax
  CHECK(IsRetElided({0x66, 0x48, 0x0F, 0x3A, 0x16, 0xC0, 0x01, 0x66, 0x48, 0x0F, 0x3A, 0x22, 0xC0, 0x01, 0xC3})); // pextrq/pinsrq
  CHECK(IsRetElided({0xF2, 0x0F, 0x7D, 0xC1, 0xF2, 0x0F, 0x7C, 0xC1, 0xF2, 0x0F, 0xD0, 0xC1, 0x66, 0x0F, 0xE0, 0xC1, 0xC3}));
  CHECK(IsRetElided({0x66, 0x0F, 0x38, 0x01, 0xC1, 0x66, 0x0F, 0x38, 0x05, 0xC1, 0x66, 0x0F, 0x38, 0x03, 0xC1,
                     0x66, 0x0F, 0x38, 0x07, 0xC1, 0x66, 0x0F, 0x38, 0x0B, 0xC1, 0xC3}));
  CHECK(IsRetElided({0x66, 0x0F, 0x3A, 0x42, 0xC1, 0x00, 0xC3})); // mpsadbw
  CHECK(IsRetElided({0x66, 0x0F, 0x3A, 0x44, 0xC1, 0x00, 0xC3})); // pclmulqdq
  CHECK(IsRetElided({0xC4, 0xE2, 0x70, 0xF2, 0xC2, 0xC4, 0xE2, 0x68, 0xF7, 0xC1, 0xC4, 0xE2, 0x78, 0xF3, 0xD9,
                     0xC4, 0xE2, 0x78, 0xF3, 0xD1, 0xC4, 0xE2, 0x78, 0xF3, 0xC9, 0xC4, 0xE2, 0x68, 0xF5, 0xC1,
                     0xC4, 0xE2, 0x69, 0xF7, 0xC1, 0xC4, 0xE2, 0x73, 0xF5, 0xC2, 0xC4, 0xE2, 0x72, 0xF5, 0xC2,
                     0xC4, 0xE3, 0x7B, 0xF0, 0xC1, 0x03, 0xC4, 0x42, 0x33, 0xF6, 0xC2, 0xC3})); // BMI1 + BMI2
  CHECK_FALSE(IsRetElided({0xC4, 0x42, 0xDB, 0xF6, 0xC2, 0xC3})); // mulx r8, rsp, r10

  // 4) A backward jcc may poll the suspend doorbell, unless threads suspend without a poll.
  CHECK(IsRetElided({0xFF, 0xC9, 0x75, 0xFC, 0xC3})); // dec ecx; jnz -4; ret
  CHECK_FALSE(IsRetElided({0xFF, 0xC9, 0x75, 0xFC, 0xC3}, false));
  CHECK(IsRetElided({0xFF, 0xC9, 0x75, 0x02, 0xFF, 0xC9, 0xC3}, false)); // forward
}

TEST_CASE("APFLG - LSE lock cmpxchg, lock xadd, and cmpxchg16b instruction counts") {
  for (bool APFLG : {false, true}) {
    const auto Features = MakeBaseFeatures(APFLG);
    auto Count = [&](std::vector<uint8_t> Code, const char* TightCAS, const char* ExpectedMnemonic = "casal") {
      Code.push_back(0xC3);
      const auto Block = CompileGuestBytes(Features, Code.data(), Code.size(), false, true, nullptr, TightCAS);
      if (Code.size() > 1 && ExpectedMnemonic) {
        REQUIRE(ContainsMnemonic(Block.Disasm, ExpectedMnemonic));
      }
      return Block;
    };
    const auto ReturnOnly = Count({}, nullptr).SubblockWords;
    auto Check = [&](const std::vector<uint8_t>& OpBytes, size_t Saved, size_t Expected = 0, const char* Mnemonic = "casal") {
      const auto Off = Count(OpBytes, nullptr, Mnemonic);
      const auto On = Count(OpBytes, "1", Mnemonic);
      CHECK(Off.SubblockWords == On.SubblockWords + Saved);
      if (Expected) {
        CHECK(On.SubblockWords == ReturnOnly + Expected);
      }
    };
    // lock cmpxchg [rcx], bl/bx/ebx/rbx
    Check({0xF0, 0x0F, 0xB0, 0x19}, 3);
    Check({0xF0, 0x66, 0x0F, 0xB1, 0x19}, 3);
    Check({0xF0, 0x0F, 0xB1, 0x19}, 3, APFLG ? 4 : 5);
    Check({0xF0, 0x48, 0x0F, 0xB1, 0x19}, 0);

    // lock xadd [rcx], bl/bx/ebx/rbx (32-bit saves 1 word when flags are dead; live flags swap mov w -> mov x)
    Check({0xF0, 0x0F, 0xC0, 0x19}, 1, 0, "ldaddal");
    Check({0x66, 0xF0, 0x0F, 0xC1, 0x19}, 1, 0, "ldaddal");
    Check({0xF0, 0x0F, 0xC1, 0x19}, 0, 0, "ldaddal");
    Check({0xF0, 0x0F, 0xC1, 0x19, 0x31, 0xC9}, 1, 0, "ldaddal");
    Check({0xF0, 0x48, 0x0F, 0xC1, 0x19}, 0, 0, "ldaddal");

    // 64-bit lock cmpxchg16b [rcx]: omits both redundant csel ops; when ZF is dead, DFE drops CmpPairZ too.
    const auto PairLiveOff = Count({0xF0, 0x48, 0x0F, 0xC7, 0x09}, nullptr, "caspal");
    const auto PairLiveOn = Count({0xF0, 0x48, 0x0F, 0xC7, 0x09}, "1", "caspal");
    CHECK(ContainsMnemonic(PairLiveOff.Disasm, "csel "));
    CHECK_FALSE(ContainsMnemonic(PairLiveOn.Disasm, "csel "));

    const auto PairDeadOff = Count({0xF0, 0x48, 0x0F, 0xC7, 0x09, 0x31, 0xC9}, nullptr, "caspal");
    const auto PairDeadOn = Count({0xF0, 0x48, 0x0F, 0xC7, 0x09, 0x31, 0xC9}, "1", "caspal");
    CHECK(ContainsMnemonic(PairDeadOff.Disasm, "csel "));
    CHECK_FALSE(ContainsMnemonic(PairDeadOn.Disasm, "csel "));
    CHECK(PairDeadOn.SubblockWords < PairDeadOff.SubblockWords);

    // 32-bit lock cmpxchg8b [rcx]: keeps csel to preserve upper 32 bits of RAX/RDX on match.
    const auto Pair32On = Count({0xF0, 0x0F, 0xC7, 0x09}, "1", "caspal");
    CHECK(ContainsMnemonic(Pair32On.Disasm, "csel "));
  }
}

TEST_CASE("ARM64EC - a conditional back-edge polls only where its instruction can run again") {
  // top: add ecx, edx; <test>; jnz top; add ecx, edx; ret
  alignas(16) static constexpr uint8_t Compare[] = {0x01, 0xD1, 0x85, 0xC0, 0x75, 0xFA, 0x01, 0xD1, 0xC3};
  alignas(16) static constexpr uint8_t Bit[] = {0x01, 0xD1, 0xA9, 8, 0, 0, 0, 0x75, 0xF7, 0x01, 0xD1, 0xC3};
  // the same with bt eax, 3; jc top
  alignas(16) static constexpr uint8_t Carry[] = {0x01, 0xD1, 0x0F, 0xBA, 0xE0, 3, 0x72, 0xF8, 0x01, 0xD1, 0xC3};
  // add ecx, edx; test eax, eax; jnz forward; add ecx, edx; forward: add ecx, edx; ret
  alignas(16) static constexpr uint8_t Forward[] = {0x01, 0xD1, 0x85, 0xC0, 0x75, 0x02, 0x01, 0xD1, 0x01, 0xD1, 0xC3};
  // call leaf; ret; leaf: mov eax, [rcx]; ret
  alignas(16) static constexpr uint8_t Call[] = {0xE8, 1, 0, 0, 0, 0xC3, 0x8B, 0x01, 0xC3};

  for (bool APFLG : {false, true}) {
    auto Compile = [&](const auto& Code, bool Polls) {
      return CompileGuestBytes(MakeBaseFeatures(APFLG, FEXCore::HostFeatures::HostTypeEnum::Arm64ec), Code, sizeof(Code), true, false, "0",
                               nullptr, nullptr, nullptr, nullptr, "0", Polls)
        .Disasm;
    };
    auto Folds = [](const auto& Lines) { // eax is w4
      return ContainsMnemonic(Lines, "cbnz w4") || ContainsMnemonic(Lines, "cbz w4") || ContainsMnemonic(Lines, "tbnz w4") ||
             ContainsMnemonic(Lines, "tbz w4") || ContainsMnemonic(Lines, "tbnz x4") || ContainsMnemonic(Lines, "tbz x4");
    };

    // The suspend resumes at the jnz, which needs the flags of the test.
    CHECK(Folds(Compile(Compare, false)));
    CHECK(Folds(Compile(Bit, false)));
    CHECK(Folds(Compile(Carry, false)));
    CHECK_FALSE(Folds(Compile(Compare, true)));
    CHECK_FALSE(Folds(Compile(Bit, true)));
    CHECK_FALSE(Folds(Compile(Carry, true)));
    CHECK(Folds(Compile(Forward, true)));

    // Only the unit's entry polls: the leaf's ret has popped its return address when it jumps back to the call's site.
    const auto Inlined = Compile(Call, true);
    CHECK(ContainsMnemonic(Inlined, "cbz x20, #-"));
    CHECK(std::ranges::count_if(Inlined, [](const auto& Line) { return Line.starts_with("str xzr, [x28"); }) == 1);
  }
}
