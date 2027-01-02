// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#410: unit tests for FEX_SUSPENDWITHOUTPOLL's ARM64 out-of-line relocator
// (Source/Windows/Common/SuspendRelocator.h) and JIT safe-point tail metadata (LookupSuspendBlockInfo).
#include <catch2/catch_test_macros.hpp>

#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Dispatcher/Dispatcher.h"
#include "Interface/Core/LookupCache.h"
#include "Utils/variable_length_integer.h"
#include "../../../Source/Windows/Common/SuspendRelocator.h"

#include <CodeEmitter/Emitter.h>
#include <CodeEmitter/Registers.h>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LogManager.h>

#include <aarch64/disasm-aarch64.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <vector>

namespace {
using namespace FEX::Windows::SuspendRelocator;

int64_t DecodeImm19(uint32_t Insn) {
  return detail::SignExtend((Insn >> 5) & 0x7FFFFULL, 19);
}

int64_t DecodeImm26(uint32_t Insn) {
  return detail::SignExtend(Insn & 0x03FFFFFFULL, 26);
}

int64_t DecodeImm14(uint32_t Insn) {
  return detail::SignExtend((Insn >> 5) & 0x3FFFULL, 14);
}

std::string DisasmOne(uint64_t Addr, uint32_t Word) {
  vixl::aarch64::Decoder Decoder;
  vixl::aarch64::Disassembler Disasm;
  Decoder.AppendVisitor(&Disasm);
  Disasm.MapCodeAddress(Addr, reinterpret_cast<const vixl::aarch64::Instruction*>(&Word));
  Decoder.Decode(reinterpret_cast<const vixl::aarch64::Instruction*>(&Word));
  return Disasm.GetOutput();
}

size_t g_AllocCallbacks = 0;
void TestOnCodeBufferAlloc(uint64_t Begin, uint64_t End) {
  if (End > Begin) {
    ++g_AllocCallbacks;
  }
}
void TestOnCodeBufferFree(uint64_t, uint64_t) {}
} // namespace

TEST_CASE("SuspendRelocator - PC-relative data instructions (ADR, ADRP, LDR literal, PRFM)") {
  alignas(4096) uint8_t CodeBuf[4096] {};
  alignas(64) uint8_t ScratchBuf[kScratchBufferSize] {};

  ARMEmitter::Emitter Emit(CodeBuf, sizeof(CodeBuf));
  const uint64_t Base = reinterpret_cast<uint64_t>(CodeBuf);

  ARMEmitter::ForwardLabel l_AdrTarget;
  ARMEmitter::ForwardLabel l_LitW;
  ARMEmitter::ForwardLabel l_LitX;
  ARMEmitter::ForwardLabel l_LitSW;
  ARMEmitter::ForwardLabel l_LitS;
  ARMEmitter::ForwardLabel l_LitD;
  ARMEmitter::ForwardLabel l_LitQ;

  const uint64_t InsnAdrPC = Emit.GetCursorAddress<uint64_t>();
  (void)Emit.adr(ARMEmitter::XReg::x2, &l_AdrTarget);

  const uint64_t InsnAdrXzrPC = Emit.GetCursorAddress<uint64_t>();
  (void)Emit.adr(ARMEmitter::XReg::zr, &l_AdrTarget);

  // ADRP x3, +0x2000 (imm = 2 pages -> immlo=2, immhi=0)
  const uint64_t InsnAdrpPC = Emit.GetCursorAddress<uint64_t>();
  const uint32_t AdrpWord = 0x90000003U | (2U << 29);
  Emit.dc32(AdrpWord);

  Emit.ldr(ARMEmitter::WReg::w4, &l_LitW);
  Emit.ldr(ARMEmitter::XReg::x5, &l_LitX);
  // LDRSW x6, &l_LitSW: emit after knowing offset, placeholder first
  const uint64_t InsnLdrSWOff = Emit.GetCursorOffset();
  Emit.dc32(kNopInsn);
  Emit.ldr(ARMEmitter::SReg::s7, &l_LitS);
  Emit.ldr(ARMEmitter::DReg::d8, &l_LitD);
  Emit.ldr(ARMEmitter::QReg::q9, &l_LitQ);
  // PRFM PLDL1KEEP, #+16 (opc=11, V=0 -> 0xD8000080)
  Emit.dc32(0xD8000080U);

  const uint64_t CodeEnd = Emit.GetCursorAddress<uint64_t>();

  Emit.Align(16);
  (void)Emit.Bind(&l_AdrTarget);
  const uint64_t ExpectedAdrTarget = Emit.GetCursorAddress<uint64_t>();
  Emit.dc64(0x1111222233334444ULL);

  (void)Emit.Bind(&l_LitW);
  const uint32_t ValW = 0xDEADBEEFU;
  Emit.dc32(ValW);

  (void)Emit.Bind(&l_LitSW);
  const int64_t LdrSWDisp = static_cast<int64_t>(Emit.GetCursorOffset() - InsnLdrSWOff) >> 2;
  const uint32_t ValSW = 0x80001234U;
  Emit.dc32(ValSW);
  // Patch LDRSW x6, #disp (opc=10, 011, V=0, 00, imm19, Rt=6)
  *reinterpret_cast<uint32_t*>(CodeBuf + InsnLdrSWOff) = 0x98000006U | ((static_cast<uint32_t>(LdrSWDisp) & 0x7FFFFU) << 5);

  Emit.Align(8);
  (void)Emit.Bind(&l_LitX);
  const uint64_t ValX = 0xCAFEBABE12345678ULL;
  Emit.dc64(ValX);

  (void)Emit.Bind(&l_LitS);
  const uint32_t ValS = 0x3F800000U;
  Emit.dc32(ValS);

  Emit.Align(8);
  (void)Emit.Bind(&l_LitD);
  const uint64_t ValD = 0x400921FB54442D18ULL;
  Emit.dc64(ValD);

  Emit.Align(16);
  (void)Emit.Bind(&l_LitQ);
  const uint64_t ValQLo = 0x0123456789ABCDEFULL;
  const uint64_t ValQHi = 0xFEDCBA9876543210ULL;
  Emit.dc64(ValQLo);
  Emit.dc64(ValQHi);

  RelocateResult Res;
  REQUIRE(RelocateWindow(Base, Base, CodeEnd, {}, ScratchBuf, sizeof(ScratchBuf), Mode::Suspend, 0x530, Res));
  REQUIRE(Res.ScratchEntryPC == reinterpret_cast<uint64_t>(ScratchBuf));

  const auto* Words = reinterpret_cast<const uint32_t*>(ScratchBuf);
  const auto ReadLitAt = [&](size_t Slot) -> const uint8_t* {
    const int64_t Disp = DecodeImm19(Words[Slot]);
    return ScratchBuf + static_cast<int64_t>(Slot) * 4 + Disp * 4;
  };

  // Slot 0: ADR x2 -> LDR x2, [pc, #lit] holding ExpectedAdrTarget
  CHECK((Words[0] & 0xFF00001FU) == 0x58000002U);
  uint64_t GotAdr {};
  std::memcpy(&GotAdr, ReadLitAt(0), 8);
  CHECK(GotAdr == ExpectedAdrTarget);
  CHECK(Res.LookupOrigPC(Res.CodeBegin + 0) == InsnAdrPC);

  // Slot 1: ADR xzr -> NOP
  CHECK(Words[1] == kNopInsn);
  CHECK(Res.LookupOrigPC(Res.CodeBegin + 4) == InsnAdrXzrPC);

  // Slot 2: ADRP x3, +0x2000 -> LDR x3, [pc, #lit] holding (InsnAdrpPC & ~0xFFF) + 0x2000
  CHECK((Words[2] & 0xFF00001FU) == 0x58000003U);
  uint64_t GotAdrp {};
  std::memcpy(&GotAdrp, ReadLitAt(2), 8);
  CHECK(GotAdrp == ((InsnAdrpPC & ~0xFFFULL) + 0x2000ULL));

  // Slot 3: LDR w4
  CHECK((Words[3] & 0xFF00001FU) == 0x18000004U);
  uint32_t GotW {};
  std::memcpy(&GotW, ReadLitAt(3), 4);
  CHECK(GotW == ValW);

  // Slot 4: LDR x5
  CHECK((Words[4] & 0xFF00001FU) == 0x58000005U);
  uint64_t GotX {};
  std::memcpy(&GotX, ReadLitAt(4), 8);
  CHECK(GotX == ValX);

  // Slot 5: LDRSW x6
  CHECK((Words[5] & 0xFF00001FU) == 0x98000006U);
  uint32_t GotSW {};
  std::memcpy(&GotSW, ReadLitAt(5), 4);
  CHECK(GotSW == ValSW);

  // Slot 6: LDR s7
  CHECK((Words[6] & 0xFF00001FU) == 0x1C000007U);
  uint32_t GotS {};
  std::memcpy(&GotS, ReadLitAt(6), 4);
  CHECK(GotS == ValS);

  // Slot 7: LDR d8
  CHECK((Words[7] & 0xFF00001FU) == 0x5C000008U);
  uint64_t GotD {};
  std::memcpy(&GotD, ReadLitAt(7), 8);
  CHECK(GotD == ValD);

  // Slot 8: LDR q9 (16-byte aligned literal)
  CHECK((Words[8] & 0xFF00001FU) == 0x9C000009U);
  const uint8_t* QPtr = ReadLitAt(8);
  CHECK((reinterpret_cast<uintptr_t>(QPtr) & 15ULL) == 0);
  uint64_t GotQLo {}, GotQHi {};
  std::memcpy(&GotQLo, QPtr, 8);
  std::memcpy(&GotQHi, QPtr + 8, 8);
  CHECK(GotQLo == ValQLo);
  CHECK(GotQHi == ValQHi);

  // Slot 9: PRFM -> NOP
  CHECK(Words[9] == kNopInsn);
}

TEST_CASE("SuspendRelocator - Branches, safe points, indirect jumps, ContinueCheck window, and TBZ expansion") {
  alignas(64) uint8_t CodeBuf[4096] {};
  alignas(64) uint8_t ScratchBuf[kScratchBufferSize] {};
  const uint64_t Base = reinterpret_cast<uint64_t>(CodeBuf);

  ARMEmitter::Emitter Emit(CodeBuf, sizeof(CodeBuf));
  ARMEmitter::ForwardLabel l_Internal;

  const uint64_t SafePoint0 = Base;
  Emit.nop(); // +0 (SafePoint0)
  const uint64_t PC_BCondSafe = Emit.GetCursorAddress<uint64_t>();
  Emit.b(ARMEmitter::Condition::CC_EQ, -1); // +4: b.eq SafePoint0 (safe point -> must NOT stay internal!)
  (void)Emit.cbz(ARMEmitter::Size::i64Bit, ARMEmitter::XReg::x0, &l_Internal); // +8: internal
  const uint64_t PC_TbzExt = Emit.GetCursorAddress<uint64_t>();
  Emit.tbz(ARMEmitter::XReg::x1, 3, -3); // +12: tbz SafePoint0 (safe point -> stub)
  const uint64_t PC_BL = Emit.GetCursorAddress<uint64_t>();
  Emit.bl(100); // +16: external DirectCall
  const uint64_t PC_BLR = Emit.GetCursorAddress<uint64_t>();
  Emit.blr(ARMEmitter::XReg::x10); // +20: IndirectCall
  const uint64_t PC_RET = Emit.GetCursorAddress<uint64_t>();
  Emit.ret(ARMEmitter::XReg::x11); // +24: IndirectRet
  (void)Emit.Bind(&l_Internal);
  const uint64_t PC_Internal = Emit.GetCursorAddress<uint64_t>();
  Emit.add(ARMEmitter::Size::i64Bit, ARMEmitter::XReg::x0, ARMEmitter::XReg::x0, 1); // +28
  const uint64_t CodeEnd = Emit.GetCursorAddress<uint64_t>();

  const std::array<uint64_t, 2> SafePoints {SafePoint0, CodeEnd};

  // Mode::Suspend: every safe-point/external/indirect exit traps with brk #0xCAF1.
  {
    RelocateResult Res;
    REQUIRE(RelocateWindow(PC_BCondSafe, Base, CodeEnd, SafePoints, ScratchBuf, sizeof(ScratchBuf), Mode::Suspend, 0x530, Res));
    CHECK(Res.CheckWindowBegin == 0);
    CHECK(Res.CheckWindowEnd == 0);

    const auto* Words = reinterpret_cast<const uint32_t*>(ScratchBuf);

    // b.eq SafePoint0 (slot 1) must jump to a trap stub targeting SafePoint0, NOT slot 0!
    const uint64_t BCondTarget = Res.CodeBegin + 4 + static_cast<uint64_t>(DecodeImm19(Words[1]) * 4);
    const auto* BCondTrap = Res.FindTrap(BCondTarget);
    REQUIRE(BCondTrap != nullptr);
    CHECK(BCondTrap->Kind == TrapKind::DirectBranch);
    CHECK(BCondTrap->TargetHostPC == SafePoint0);
    CHECK(*reinterpret_cast<const uint32_t*>(BCondTrap->StubPC) == kXOLTrapInsn);

    // cbz internal (slot 2) must stay internal and land on relocated PC_Internal.
    const uint64_t CbzTarget = Res.CodeBegin + 8 + static_cast<uint64_t>(DecodeImm19(Words[2]) * 4);
    CHECK(CbzTarget >= Res.CodeBegin);
    CHECK(CbzTarget < Res.CodeEnd);
    CHECK(Res.LookupOrigPC(CbzTarget) == PC_Internal);

    // tbz (slots 3 and 4) maps both slots back to PC_TbzExt and branches to SafePoint0 stub.
    CHECK(Res.LookupOrigPC(Res.CodeBegin + 12) == PC_TbzExt);
    CHECK(Res.LookupOrigPC(Res.CodeBegin + 16) == PC_TbzExt);
    const uint64_t TbzTarget = Res.CodeBegin + 12 + static_cast<uint64_t>(DecodeImm14(Words[3]) * 4);
    const auto* TbzTrap = Res.FindTrap(TbzTarget);
    REQUIRE(TbzTrap != nullptr);
    CHECK(TbzTrap->TargetHostPC == SafePoint0);

    // bl (slot 5) -> DirectCall with exact TargetHostPC and OrigPC.
    const uint64_t BlTarget = Res.CodeBegin + 20 + static_cast<uint64_t>(DecodeImm26(Words[5]) * 4);
    const auto* BlTrap = Res.FindTrap(BlTarget);
    REQUIRE(BlTrap != nullptr);
    CHECK(BlTrap->Kind == TrapKind::DirectCall);
    CHECK(BlTrap->TargetHostPC == PC_BL + 400);
    CHECK(BlTrap->OrigPC == PC_BL);

    // blr x10 (slot 6) -> IndirectCall with Reg=10 and ScratchNextPC = slot 7.
    const uint64_t BlrTarget = Res.CodeBegin + 24 + static_cast<uint64_t>(DecodeImm26(Words[6]) * 4);
    const auto* BlrTrap = Res.FindTrap(BlrTarget);
    REQUIRE(BlrTrap != nullptr);
    CHECK(BlrTrap->Kind == TrapKind::IndirectCall);
    CHECK(BlrTrap->Reg == 10);
    CHECK(BlrTrap->OrigPC == PC_BLR);
    CHECK(BlrTrap->ScratchNextPC == Res.CodeBegin + 28);

    // ret x11 (slot 7) -> IndirectRet with Reg=11.
    const uint64_t RetTarget = Res.CodeBegin + 28 + static_cast<uint64_t>(DecodeImm26(Words[7]) * 4);
    const auto* RetTrap = Res.FindTrap(RetTarget);
    REQUIRE(RetTrap != nullptr);
    CHECK(RetTrap->Kind == TrapKind::IndirectRet);
    CHECK(RetTrap->Reg == 11);
    CHECK(RetTrap->OrigPC == PC_RET);
  }

  // Mode::ContinueCheck: safe-point direct branches go through the shared 3-instruction check window.
  {
    RelocateResult Res;
    REQUIRE(RelocateWindow(PC_BCondSafe, Base, CodeEnd, SafePoints, ScratchBuf, sizeof(ScratchBuf), Mode::ContinueCheck, 0x530, Res));
    REQUIRE(Res.CheckWindowBegin != 0);
    REQUIRE(Res.CheckWindowEnd == Res.CheckWindowBegin + 12);
    REQUIRE(Res.SharedContinueTrapPC == Res.CheckWindowEnd);

    const auto* CW = reinterpret_cast<const uint32_t*>(Res.CheckWindowBegin);
    CHECK(CW[0] == detail::EncodeLDR32UnsignedOffset(11, 28, 0x530));
    CHECK(CW[1] == 0x3500004BU); // cbnz w11, #+8
    CHECK(CW[2] == detail::EncodeBR(10));
    CHECK(CW[3] == kXOLTrapInsn);

    CHECK(DisasmOne(Res.CheckWindowBegin + 0, CW[0]).find("ldr w11, [x28, #1328]") != std::string::npos);
    CHECK(DisasmOne(Res.CheckWindowBegin + 4, CW[1]).find("cbnz w11") != std::string::npos);
    CHECK(DisasmOne(Res.CheckWindowBegin + 8, CW[2]).find("br x10") != std::string::npos);
    CHECK(DisasmOne(Res.CheckWindowBegin + 12, CW[3]).find("brk #0xcaf1") != std::string::npos);
    CHECK(DisasmOne(Res.CheckWindowBegin + 16, kHelperRetTrapInsn).find("brk #0xcaf3") != std::string::npos);

    const auto* Trap = Res.FindTrap(Res.SharedContinueTrapPC);
    REQUIRE(Trap != nullptr);
    CHECK(Trap->Kind == TrapKind::ContinueTarget);
    CHECK(Trap->Reg == 10);
  }
}

TEST_CASE("SuspendRelocator - ComputeWindow protects LL/SC exclusive pairs and respects SafePoints") {
  alignas(64) uint32_t Code[kMaxWindowInsts + 64] {};
  for (auto& W : Code) {
    W = kNopInsn;
  }

  // Place an ldaxr / add / stlxr / cbnz sequence straddling the default kMaxWindowInsts boundary.
  const size_t IdxLdaxr = kMaxWindowInsts - 2;
  Code[IdxLdaxr + 0] = 0xC85FFC22U; // ldaxr x2, [x1]
  Code[IdxLdaxr + 1] = 0x91000442U; // add x2, x2, #1
  Code[IdxLdaxr + 2] = 0xC803FC22U; // stlxr w3, x2, [x1]
  Code[IdxLdaxr + 3] = 0x35FFFFA3U; // cbnz w3, #-12

  const uint64_t RegionBegin = reinterpret_cast<uint64_t>(Code);
  const uint64_t RegionEnd = RegionBegin + sizeof(Code);

  uint64_t WinBegin {}, WinEnd {};
  REQUIRE(ComputeWindow(RegionBegin, RegionBegin, RegionEnd, {}, WinBegin, WinEnd));
  CHECK(WinBegin == RegionBegin);
  // Must extend past stlxr AND its trailing cbnz retry branch.
  CHECK(WinEnd == RegionBegin + (IdxLdaxr + 4) * 4ULL);

  // SafePoint clamping: when OrigPC == SafePoints[1], WinBegin must not backtrack before OrigPC.
  const std::array<uint64_t, 3> SafePoints {RegionBegin, RegionBegin + 64, RegionBegin + 128};
  REQUIRE(ComputeWindow(SafePoints[1], RegionBegin, RegionEnd, SafePoints, WinBegin, WinEnd));
  CHECK(WinBegin == SafePoints[1]);
  CHECK(WinEnd == SafePoints[2]);

  // When OrigPC is inside (SafePoints[1], SafePoints[2]), WinBegin clamps to SafePoints[1] + 4.
  REQUIRE(ComputeWindow(SafePoints[1] + 20, RegionBegin, RegionEnd, SafePoints, WinBegin, WinEnd));
  CHECK(WinBegin == SafePoints[1] + 4);
  CHECK(WinEnd == SafePoints[2]);
}

TEST_CASE("LookupSuspendBlockInfo - SafePoints round-trip on compiled blocks (EntryHeaderLookup on and off)") {
  // Conditional tight loop (guest block 0 = entry + loop header, guest block 1 = ret), plus rep movsb
  // (synthetic internal loop blocks that must NOT be safe points).
  //   0x00: inc rax          (48 ff c0)
  //   0x03: test rcx, rcx    (48 85 c9)
  //   0x06: jnz -8 (0x00)    (75 f8)
  //   0x08: rep movsb        (f3 a4)
  //   0x0a: ret              (c3)
  alignas(16) static constexpr uint8_t GuestLoop[] = {
    0x48, 0xFF, 0xC0,
    0x48, 0x85, 0xC9,
    0x75, 0xF8,
    0xF3, 0xA4,
    0xC3,
  };

  // x87 block that exercises X87StackMap encoding right before SuspendSafePoints in the tail.
  //   0x00: fld qword ptr [rcx]  (dd 01)
  //   0x02: fadd qword ptr [rdx] (dc 02)
  //   0x04: fstp qword ptr [rcx] (dd 19)
  //   0x06: ret                  (c3)
  alignas(16) static constexpr uint8_t GuestX87[] = {
    0xDD, 0x01,
    0xDC, 0x02,
    0xDD, 0x19,
    0xC3,
  };

  for (int EntryHeaderLookup : {0, 1}) {
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_ENTRYHEADERLOOKUP, EntryHeaderLookup ? "1" : "0");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SUSPENDWITHOUTPOLL, "1");

    FEXCore::HostFeatures Features {};
    Features.DCacheLineLog2 = 6;
    auto CTX = FEXCore::Context::Context::CreateNewContext(Features);
    auto* const Impl = static_cast<FEXCore::Context::ContextImpl*>(CTX.get());
    DummySyscallHandler Syscall;
    DummySignalDelegator Signal;
    CTX->SetSyscallHandler(&Syscall);
    CTX->SetSignalDelegator(&Signal);
    CTX->SetSuspendWithoutPollActive(true);

    g_AllocCallbacks = 0;
    CTX->SetCodeBufferRangeCallback(&TestOnCodeBufferAlloc, &TestOnCodeBufferFree);

    REQUIRE(CTX->InitCore());
    auto* Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    CHECK(g_AllocCallbacks >= 1);

    FEXCore::Core::CPUState::gdt_segment Gdt[32] {};
    auto* Frame = Thread->CurrentFrame;
    Init64BitGDT(Frame->State, Gdt);

    const std::array<std::pair<const uint8_t*, const char*>, 2> Cases {{
      {GuestLoop, "loop+repmovsb"},
      {GuestX87, "x87"},
    }};
    for (const auto& [CodePtr, CodeName] : Cases) {
      INFO("EntryHeaderLookup=" << EntryHeaderLookup << " case=" << CodeName);
      const uint64_t GuestRIP = reinterpret_cast<uint64_t>(CodePtr);
      const uintptr_t HostEntry = Impl->CompileBlock(Thread->CurrentFrame, GuestRIP, 0);
      REQUIRE(HostEntry != 0);

      FEXCore::Context::Context::SuspendBlockInfo Info;
      REQUIRE(CTX->LookupSuspendBlockInfo(Thread, HostEntry, Info));
      CHECK(Info.IsAtSafePoint);
#ifdef FEX_RETURN_TARGETS
      // A thread can also stand at the instruction a return leads to
      CHECK(Info.CodeBegin == HostEntry - 4);
#else
      CHECK(Info.CodeBegin == HostEntry);
#endif
      CHECK(Info.SubblocksEnd > Info.CodeBegin);
      CHECK(Info.JumpThunksBegin >= Info.SubblocksEnd);
      CHECK(Info.CodeOnlyEnd >= Info.JumpThunksBegin);
      REQUIRE(!Info.SafePoints.empty());
      CHECK(Info.SafePoints.front() == Info.CodeBegin);

      // Every recorded SafePoint must be sorted, 4-byte aligned, inside [CodeBegin, SubblocksEnd),
      // and RestoreRIPFromHostPC must return a valid RIP inside the guest snippet.
      for (size_t i = 0; i < Info.SafePoints.size(); ++i) {
        const uint64_t SP = Info.SafePoints[i];
        CHECK((SP & 3ULL) == 0);
        CHECK(SP >= Info.CodeBegin);
        CHECK(SP < Info.SubblocksEnd);
        if (i > 0) {
          CHECK(SP > Info.SafePoints[i - 1]);
        }
        const uint64_t ReconstructedRIP = CTX->RestoreRIPFromHostPC(Thread, SP);
        CHECK(ReconstructedRIP >= GuestRIP);
        CHECK(ReconstructedRIP < GuestRIP + 16);
      }

      // The instruction after the entry must not be a safe point. Only a spill's sub from the stack pointer could
      // sit between the two safe points of an entry, and neither snippet spills.
      if (Info.SubblocksEnd > HostEntry + 8) {
        FEXCore::Context::Context::SuspendBlockInfo MidInfo;
        REQUIRE(CTX->LookupSuspendBlockInfo(Thread, HostEntry + 4, MidInfo));
        CHECK(!MidInfo.IsAtSafePoint);
      }

      // The copy a disk cache hit makes of the block has to be found as well
      using Backend = FEXCore::CPU::CPUBackend;
      const auto* const Begin = reinterpret_cast<const uint8_t*>(Info.BlockBegin);
      Backend::JITCodeHeader Header;
      memcpy(&Header, Begin, sizeof(Header));
      Backend::JITCodeTail Tail;
      memcpy(&Tail, Begin + Header.OffsetToBlockTail, sizeof(Tail));
      const auto Loaded = Thread->CPUBackend->LoadCachedCode({Begin, Tail.Size});
      const uint64_t LoadedBegin = reinterpret_cast<uint64_t>(Loaded.BlockBegin);
      REQUIRE(LoadedBegin != Info.BlockBegin);
      FEXCore::Context::Context::SuspendBlockInfo LoadedInfo;
      REQUIRE(CTX->LookupSuspendBlockInfo(Thread, LoadedBegin + (HostEntry - Info.BlockBegin), LoadedInfo));
      CHECK(LoadedInfo.BlockBegin == LoadedBegin);
      CHECK(LoadedInfo.IsAtSafePoint);
      CHECK(LoadedInfo.SafePointRIP == GuestRIP);
    }

    // Verify a predicted call-return branch shim (x87 reduced-precision copy ending in a direct call) is NOT
    // marked as a safe point while its branch target (the real return block) IS a safe point with the return RIP.
    //   0x00: fld dword ptr [rcx]   (d9 01)
    //   0x02: fadd dword ptr [rdx]  (d8 02)
    //   0x04: fstp dword ptr [rcx]  (d9 19)
    //   0x06: call +16 (0x1b)       (e8 10 00 00 00)  -- returns to 0x0b
    //   0x0b: ret                   (c3)
    alignas(16) static constexpr uint8_t GuestX87Call[] = {
      0xD9, 0x01, 0xD8, 0x02, 0xD9, 0x19, 0xE8, 0x10, 0x00, 0x00, 0x00, 0xC3,
    };
    {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_X87REDUCEDPRECISION, "1");
      auto X87CTX = FEXCore::Context::Context::CreateNewContext(Features);
      auto* const X87Impl = static_cast<FEXCore::Context::ContextImpl*>(X87CTX.get());
      X87CTX->SetSyscallHandler(&Syscall);
      X87CTX->SetSignalDelegator(&Signal);
      X87CTX->SetSuspendWithoutPollActive(true);
      REQUIRE(X87CTX->InitCore());
      auto* X87Thread = X87CTX->CreateThread(nullptr);
      REQUIRE(X87Thread != nullptr);
      auto* X87Frame = X87Thread->CurrentFrame;
      Init64BitGDT(X87Frame->State, Gdt);

      const uint64_t GuestRIP = reinterpret_cast<uint64_t>(GuestX87Call);
      const uint64_t ExpectedReturnRIP = GuestRIP + 0x0b;
      const uintptr_t HostEntry = X87Impl->CompileBlock(X87Frame, GuestRIP, 0);
      REQUIRE(HostEntry != 0);
      FEXCore::Context::Context::SuspendBlockInfo Info;
      REQUIRE(X87CTX->LookupSuspendBlockInfo(X87Thread, HostEntry, Info));
      bool FoundReturnSafePoint = false;
      for (uint64_t SP : Info.SafePoints) {
        if (X87CTX->RestoreRIPFromHostPC(X87Thread, SP) == ExpectedReturnRIP) {
          FoundReturnSafePoint = true;
        }
      }
      CHECK(FoundReturnSafePoint);
      // With X87ReducedPrecision=1, the Precision53 copy emits a 1-instruction `b PendingCallReturnTargetLabel`
      // shim before the Precision24 copy whose RIP map still points at the `call` instruction. Verify the shim is
      // actually emitted and is NOT recorded as a safe point (so SuspendAtOrAdvanceToSafePoint follows it).
      bool FoundShim = false;
      for (uint64_t PC = Info.CodeBegin; PC < Info.SubblocksEnd; PC += 4) {
        const uint32_t Word = *reinterpret_cast<const uint32_t*>(PC);
        if (detail::IsB(Word)) {
          const uint64_t Target = PC + static_cast<uint64_t>(DecodeImm26(Word) << 2);
          if (detail::ContainsSorted(Info.SafePoints, Target) &&
              X87CTX->RestoreRIPFromHostPC(X87Thread, Target) == ExpectedReturnRIP &&
              X87CTX->RestoreRIPFromHostPC(X87Thread, PC) != ExpectedReturnRIP) {
            FoundShim = true;
            CHECK(!detail::ContainsSorted(Info.SafePoints, PC));
          }
        }
      }
      CHECK(FoundShim);

      X87CTX->DestroyThread(X87Thread);
      X87CTX.reset();
    }

    // Verify FEX_INDIRECTCALLCACHE=1 interaction: PendingIndirectSites sit in [JumpThunksBegin, CodeOnlyEnd),
    // Dispatcher exports ExitFunctionArmer and ExitFunctionLinkerIndirect, and stub scanning stops before
    // interleaved IndirectArmData / ExitFunctionLinkData literal words.
    //   0x00: call qword ptr [rcx]  (ff 11)
    //   0x02: ret                   (c3)
    alignas(16) static constexpr uint8_t GuestIndirectCall[] = {
      0xFF, 0x11, 0xC3,
    };
    {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_X87REDUCEDPRECISION, "0");
      FEXCore::Config::Set(FEXCore::Config::CONFIG_INDIRECTCALLCACHE, "1");
      auto ICCTX = FEXCore::Context::Context::CreateNewContext(Features);
      auto* const ICImpl = static_cast<FEXCore::Context::ContextImpl*>(ICCTX.get());
      ICCTX->SetSyscallHandler(&Syscall);
      ICCTX->SetSignalDelegator(&Signal);
      ICCTX->SetSuspendWithoutPollActive(true);
      REQUIRE(ICCTX->InitCore());
      const auto& SigCfg = Signal.GetConfig();
      CHECK(SigCfg.ExitFunctionArmer != 0);
      CHECK(SigCfg.ExitFunctionLinkerIndirect != 0);

      auto* ICThread = ICCTX->CreateThread(nullptr);
      REQUIRE(ICThread != nullptr);
      auto* ICFrame = ICThread->CurrentFrame;
      Init64BitGDT(ICFrame->State, Gdt);

      const uint64_t GuestRIP = reinterpret_cast<uint64_t>(GuestIndirectCall);
      const uintptr_t HostEntry = ICImpl->CompileBlock(ICFrame, GuestRIP, 0);
      REQUIRE(HostEntry != 0);
      FEXCore::Context::Context::SuspendBlockInfo Info;
      REQUIRE(ICCTX->LookupSuspendBlockInfo(ICThread, HostEntry, Info));
      // Indirect cache stubs must be placed in [JumpThunksBegin, CodeOnlyEnd), not [SubblocksEnd, JumpThunksBegin).
      CHECK(Info.CodeOnlyEnd > Info.JumpThunksBegin);
      // Relocate from LookupLabel (first instruction at JumpThunksBegin, `b ArmLabel`): scanning must stop at +4
      // and trap to ArmLabel without reading trailing metadata.
      alignas(64) uint8_t ScratchBuf[kScratchBufferSize] {};
      const uint64_t LookupPC = Info.JumpThunksBegin;
      REQUIRE(detail::IsB(*reinterpret_cast<const uint32_t*>(LookupPC)));
      RelocateResult LookupRes;
      REQUIRE(RelocateWindow(LookupPC, LookupPC, LookupPC + 4, Info.SafePoints, ScratchBuf, sizeof(ScratchBuf), Mode::Suspend, 0x530, LookupRes));
      REQUIRE(LookupRes.Traps.size() >= 1);
      const uint64_t ArmPC = LookupRes.Traps[0].TargetHostPC;
      CHECK(ArmPC > LookupPC);
      CHECK(ArmPC < Info.CodeOnlyEnd);

      // Scan ArmLabel forward to its `blr TMP1` and relocate it: must trap with IndirectCall on Reg 10.
      uint64_t ArmEnd = ArmPC;
      const uint64_t ArmLimit = std::min<uint64_t>(ArmPC + 80ULL, Info.CodeOnlyEnd);
      while (ArmEnd < ArmLimit) {
        const uint32_t Insn = *reinterpret_cast<const uint32_t*>(ArmEnd);
        ArmEnd += 4;
        if (detail::IsBLR(Insn)) {
          break;
        }
      }
      CHECK(ArmEnd - ArmPC <= 24);
      RelocateResult ArmRes;
      REQUIRE(RelocateWindow(ArmPC, ArmPC, ArmEnd, Info.SafePoints, ScratchBuf, sizeof(ScratchBuf), Mode::Suspend, 0x530, ArmRes));
#ifdef ARCHITECTURE_arm64ec
      constexpr uint8_t ExpectedTmp1Reg = 10;
#else
      constexpr uint8_t ExpectedTmp1Reg = 0;
#endif
      bool FoundArmBLR = false;
      for (const auto& T : ArmRes.Traps) {
        if (T.Kind == TrapKind::IndirectCall && T.Reg == ExpectedTmp1Reg) {
          FoundArmBLR = true;
        }
      }
      CHECK(FoundArmBLR);

      ICCTX->DestroyThread(ICThread);
      ICCTX.reset();
    }

    CTX->DestroyThread(Thread);
    CTX.reset();
    FEXCore::Config::Shutdown();
  }
}

TEST_CASE("LookupSuspendBlockInfo - a safe point resumes at its block's start where a compare is fused into its branch") {
  using namespace FEXCore;
  // Each function returns 2 in eax if rdx is 0 and 1 if it isn't. The add makes the flags dead after the branch.
  struct Snippet {
    const char* Name;
    std::vector<uint8_t> Code;
    // Offsets into Code
    uint64_t Entry;
    uint64_t Block;
    uint64_t Branch;
    std::vector<uint64_t> BlockStarts;
  };
  const Snippet Snippets[] = {
    {"test at the entry",
     {0x48, 0x85, 0xD2,             // 00: test rdx, rdx
      0x74, 0x09,                   // 03: je 0e
      0xB8, 0x01, 0x00, 0x00, 0x00, // 05: mov eax, 1
      0x83, 0xC1, 0x01, 0xC3,       // 0a: add ecx, 1; ret
      0xB8, 0x02, 0x00, 0x00, 0x00, // 0e: mov eax, 2
      0x83, 0xC1, 0x01, 0xC3},      // 13: add ecx, 1; ret
     0x00, 0x00, 0x03, {0x00, 0x05, 0x0E}},
    {"cmp at the entry",
     {0x48, 0x83, 0xFA, 0x00,       // 00: cmp rdx, 0
      0x74, 0x09,                   // 04: je 0f
      0xB8, 0x01, 0x00, 0x00, 0x00, // 06: mov eax, 1
      0x83, 0xC1, 0x01, 0xC3,       // 0b: add ecx, 1; ret
      0xB8, 0x02, 0x00, 0x00, 0x00, // 0f: mov eax, 2
      0x83, 0xC1, 0x01, 0xC3},      // 14: add ecx, 1; ret
     0x00, 0x00, 0x04, {0x00, 0x06, 0x0F}},
    {"test in a block inside the unit",
     {0x85, 0xC9,                   // 00: test ecx, ecx
      0x74, 0x03,                   // 02: je 07
      0x83, 0xC1, 0x01,             // 04: add ecx, 1
      0x48, 0x85, 0xD2,             // 07: test rdx, rdx
      0x74, 0x09,                   // 0a: je 15
      0xB8, 0x01, 0x00, 0x00, 0x00, // 0c: mov eax, 1
      0x83, 0xC1, 0x01, 0xC3,       // 11: add ecx, 1; ret
      0xB8, 0x02, 0x00, 0x00, 0x00, // 15: mov eax, 2
      0x83, 0xC1, 0x01, 0xC3},      // 1a: add ecx, 1; ret
     0x00, 0x07, 0x0A, {0x00, 0x04, 0x07, 0x0C, 0x15}},
    // Its guest offsets are negative
    {"test in an inlined callee below its caller",
     {0x48, 0x85, 0xD2,             // 00: test rdx, rdx
      0x74, 0x09,                   // 03: je 0e
      0xB8, 0x01, 0x00, 0x00, 0x00, // 05: mov eax, 1
      0x83, 0xC1, 0x01, 0xC3,       // 0a: add ecx, 1; ret
      0xB8, 0x02, 0x00, 0x00, 0x00, // 0e: mov eax, 2
      0x83, 0xC1, 0x01, 0xC3,       // 13: add ecx, 1; ret
      0xE8, 0xE4, 0xFF, 0xFF, 0xFF, // 17: call 00
      0xC3},                        // 1c: ret
     0x17, 0x00, 0x03, {0x00, 0x05, 0x0E, 0x17, 0x1C}},
  };

  for (const auto& Snippet : Snippets) {
    CAPTURE(Snippet.Name);
    Config::Initialize();
    Config::Set(Config::CONFIG_IS64BIT_MODE, "1");
    Config::Set(Config::CONFIG_MULTIBLOCK, "1");
    Config::Set(Config::CONFIG_MAXINST, "500");
    EnableSimulatorRuntimeCalls();
    Config::Set(Config::CONFIG_SUSPENDWITHOUTPOLL, "1");
    Config::Set(Config::CONFIG_FOLDBRANCHPASTMARKERS, "1");
    Config::Set(Config::CONFIG_INLINECALLS, "64");

    HostFeatures Features {};
    Features.DCacheLineLog2 = 6;
    Features.SupportsAtomics = true;
    auto CTX = Context::Context::CreateNewContext(Features);
    DummySyscallHandler Syscall;
    DummySignalDelegator Signal;
    CTX->SetSyscallHandler(&Syscall);
    CTX->SetSignalDelegator(&Signal);
    CTX->SetSuspendWithoutPollActive(true);
    REQUIRE(CTX->InitCore());
    auto* const Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    auto& State = Thread->CurrentFrame->State;
    Core::CPUState::gdt_segment Gdt[32] {};
    Init64BitGDT(State, Gdt);
    constexpr auto CallRetSize = Core::InternalThreadState::CALLRET_STACK_SIZE;
    void* const CallRetStack = mmap(nullptr, CallRetSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(CallRetStack != MAP_FAILED);
    Thread->CallRetStackBase = CallRetStack;
    alignas(16) static constexpr uint8_t CallbackReturn[] = {0x0F, 0x3E};
    Thread->CurrentFrame->Pointers.ThunkCallbackRet = reinterpret_cast<uint64_t>(CallbackReturn);

    const uint64_t Base = reinterpret_cast<uint64_t>(Snippet.Code.data());
    const uintptr_t HostEntry =
      static_cast<Context::ContextImpl*>(CTX.get())->CompileBlock(Thread->CurrentFrame, Base + Snippet.Entry, 0);
    REQUIRE(HostEntry != 0);
    Context::Context::SuspendBlockInfo Unit;
    REQUIRE(CTX->LookupSuspendBlockInfo(Thread, HostEntry, Unit));

    uint64_t Resume {};
    for (const uint64_t SafePoint : Unit.SafePoints) {
      Context::Context::SuspendBlockInfo Info;
      REQUIRE(CTX->LookupSuspendBlockInfo(Thread, SafePoint, Info));
      CHECK(Info.IsAtSafePoint);
      CAPTURE(Info.SafePointRIP - Base);
      CHECK(std::ranges::find(Snippet.BlockStarts, Info.SafePointRIP - Base) != Snippet.BlockStarts.end());
      if (Info.SafePointRIP == Base + Snippet.Block) {
        Resume = Info.SafePointRIP;
        // A fault there is still the branch's, as the compare has no code. A dropped block faults at the instruction before
        // the entry point, and its caller's return has to run the compare.
        const bool IsReturnTarget = *reinterpret_cast<const uint32_t*>(SafePoint) == ArchHelpers::Arm64::RETURN_TARGET_INST;
        CHECK(CTX->RestoreRIPFromHostPC(Thread, SafePoint) == Base + (IsReturnTarget ? Snippet.Block : Snippet.Branch));
      }
    }
    REQUIRE(Resume != 0);

    // The compare has to run again, whatever ZF the suspended thread had
    alignas(16) std::array<uint64_t, 512> Stack {};
    for (const uint64_t RDX : {0, 5}) {
      for (const uint32_t ZF : {0, 1}) {
        CAPTURE(RDX, ZF);
        State.gregs[X86State::REG_RAX] = 0;
        State.gregs[X86State::REG_RDX] = RDX;
        State.gregs[X86State::REG_RSP] = reinterpret_cast<uint64_t>(&Stack[256]);
        State.callret_sp = reinterpret_cast<uint64_t>(CallRetStack) + CallRetSize / 4;
        CTX->SetFlagsFromCompactedEFLAGS(Thread, ZF << X86State::RFLAG_ZF_RAW_LOC);
        CTX->HandleCallback(Thread, Resume);
        CHECK(State.gregs[X86State::REG_RAX] == (RDX ? 1 : 2));
      }
    }

    CTX->DestroyThread(Thread);
    CTX.reset();
    Config::Shutdown();
    munmap(CallRetStack, CallRetSize);
  }
}

TEST_CASE("LookupSuspendBlockInfo - a safe point count that can't fit in the tail reserves nothing") {
  using namespace FEXCore;
  using Backend = CPU::CPUBackend;
  Config::Initialize();
  Config::Set(Config::CONFIG_IS64BIT_MODE, "1");
  Config::Set(Config::CONFIG_SUSPENDWITHOUTPOLL, "1");

  HostFeatures Features {};
  Features.DCacheLineLog2 = 6;
  auto CTX = Context::Context::CreateNewContext(Features);
  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;
  CTX->SetSyscallHandler(&Syscall);
  CTX->SetSignalDelegator(&Signal);
  CTX->SetSuspendWithoutPollActive(true);
  REQUIRE(CTX->InitCore());
  auto* const Thread = CTX->CreateThread(nullptr);
  REQUIRE(Thread != nullptr);

  // A block of 16 instructions whose tail says Count safe points and has the bytes of 1024, one for each offset
  constexpr uint64_t CodeSize = 64;
  constexpr size_t Fitting = 1024;
  const auto Lookup = [&](size_t Count, Context::Context::SuspendBlockInfo& Info) {
    std::vector<uint8_t> Block(CodeSize + sizeof(Backend::JITCodeTail));
    const auto Append = [&](int64_t Value) {
      uint8_t Bytes[9];
      const size_t Size = Utils::vl64::Encode(Bytes, Value);
      Block.insert(Block.end(), Bytes, Bytes + Size);
    };
    for (int i = 0; i < 3; ++i) {
      Append(CodeSize / 4);
    }
    Append(Count);
    for (size_t i = 0; i < 2 * Fitting; ++i) {
      Append(0);
    }
    Block.resize((Block.size() + 15) & ~size_t {15});

    const Backend::JITCodeHeader Header {.OffsetToBlockTail = CodeSize};
    memcpy(Block.data(), &Header, sizeof(Header));
    Backend::JITCodeTail Tail {};
    Tail.Size = Block.size();
    Tail.RIP = 0x1000;
    Tail.OffsetToRIPEntries = sizeof(Tail);
    Tail.HasSuspendSafePoints = true;
    memcpy(Block.data() + CodeSize, &Tail, sizeof(Tail));

    const auto Loaded = Thread->CPUBackend->LoadCachedCode(Block);
    return CTX->LookupSuspendBlockInfo(Thread, reinterpret_cast<uint64_t>(Loaded.BlockBegin), Info);
  };

  Context::Context::SuspendBlockInfo Fits;
  CHECK(Lookup(Fitting, Fits));
  CHECK(Fits.SafePoints.size() == Fitting);
  CHECK(Fits.SafePointRIP == 0x1000);

  // 16 more than fit, as the bound counts the count's own bytes and the padding
  Context::Context::SuspendBlockInfo TooMany;
  CHECK_FALSE(Lookup(Fitting + 16, TooMany));
  CHECK(TooMany.SafePoints.capacity() == 0);

  CTX->DestroyThread(Thread);
  CTX.reset();
  Config::Shutdown();
}
