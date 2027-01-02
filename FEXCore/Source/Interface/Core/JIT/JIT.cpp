// SPDX-License-Identifier: MIT
/*
$info$
glossary: Splatter ~ a code generator backend that concatenates configurable macros instead of doing isel
glossary: IR ~ Intermediate Representation, our high-level opcode representation, loosely modeling arm64
glossary: SSA ~ Single Static Assignment, a form of representing IR in memory
glossary: Basic Block ~ A block of instructions with no control flow, terminated by control flow
glossary: Fragment ~ A Collection of basic blocks, possibly an entire guest function or a subset of it
tags: backend|arm64
desc: Main glue logic of the arm64 splatter backend
$end_info$
*/

#include "Interface/Context/Context.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/Dispatcher/Dispatcher.h"
#include "Interface/Core/Interpreter/InterpreterOps.h"
#include "Interface/Core/JIT/DebugData.h"
#include "Interface/Core/JIT/JITClass.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"

#include "Utils/MemberFunctionToPointer.h"
#include "Utils/variable_length_integer.h"

#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/BlockMap.h>
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/EnumUtils.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/LongJump.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/Utils/SHMStats.h>
#include <FEXCore/Utils/Telemetry.h>
#include <FEXCore/Utils/TypeDefines.h>
#include <FEXCore/HLE/SyscallHandler.h>

#include <cstdio>
#include <cstring>
#include <optional>
#include <type_traits>
#include <unistd.h>
#ifdef _WIN32
#include <atomic>
#else
#include <FEXHeaderUtils/Syscalls.h>
#endif

namespace {
#ifndef _WIN32

static std::optional<uint64_t> RDRANDFallback(uint64_t Reseed) {
  uint64_t Value {};
  FHU::Syscalls::getrandom(&Value, sizeof(Value), 0);
  return Value;
}

#else

// Windows does not have an equivalent to getrandom() without dynamically linking
// bcrypt et al. Since this fallback is just for compat it does not need to be
// cryptographic, so instead we vendor SplitMix64 as a naive fallback.

// Reference implementation by Sebastiano Vigna, public domain (CC0)
// https://prng.di.unimi.it/splitmix64.c
static std::atomic<uint64_t> RNGState {static_cast<uint64_t>(__builtin_readcyclecounter())};

static std::optional<uint64_t> RDRANDFallback(uint64_t Reseed) {
  const uint64_t State = RNGState.load(std::memory_order_relaxed) + 0x9E3779B97F4A7C15ULL;
  RNGState.store(State, std::memory_order_relaxed);
  uint64_t Value = (State ^ (State >> 30)) * 0xBF58476D1CE4E5B9ULL;
  Value = (Value ^ (Value >> 27)) * 0x94D049BB133111EBULL;
  return Value ^ (Value >> 31);
}
#endif

static void PrintValue(uint64_t Value) {
  LogMan::Msg::DFmt("Value: 0x{:x}", Value);
}

static void PrintMsg(const char* Value) {
  LogMan::Msg::DFmt("{}", Value);
}

static void PrintVectorValue(uint64_t Value, uint64_t ValueUpper) {
  LogMan::Msg::DFmt("Value: 0x{:016x}'{:016x}", ValueUpper, Value);
}
} // namespace

namespace FEXCore::CPU {

void Arm64JITCore::Op_Unhandled(const IR::IROp_Header* IROp, IR::Ref Node) {
  FallbackInfo Info;
  if (!InterpreterOps::GetFallbackHandler(IROp, &Info)) {
#if defined(ASSERTIONS_ENABLED) && ASSERTIONS_ENABLED
    LOGMAN_MSG_A_FMT("Unhandled IR Op: {}", FEXCore::IR::GetName(IROp->Op));
#endif
  } else {
    auto FillF80x2Result = [&](auto DstLo, auto DstHi) {
      mov(DstLo.Q(), VTMP1.Q());
      mov(DstHi.Q(), VTMP2.Q());
    };

    auto FillF64x2Result = [&](auto DstLo, auto DstHi) {
      fmov(DstLo.D(), VTMP1.D());
      fmov(DstHi.D(), VTMP2.D());
    };

    auto FillF80Result = [&]() {
      const auto Dst = GetVReg(Node);
      mov(Dst.Q(), VTMP1.Q());
    };

    auto FillF64Result = [&]() {
      const auto Dst = GetVReg(Node);
      fmov(Dst.D(), VTMP1.D());
    };

    auto FillF32Result = [&]() {
      const auto Dst = GetVReg(Node);
      fmov(Dst.S(), VTMP1.S());
    };

    auto FillI64Result = [&]() {
      const auto Dst = GetReg(Node);
      mov(Dst.X(), TMP1);
    };

    auto FillI32Result = [&]() {
      const auto Dst = GetReg(Node);
      mov(Dst.W(), TMP1.W());
    };

    auto FillI16Result = [&]() {
      const auto Dst = GetReg(Node);
      mov(Dst.W(), TMP1.W());
    };

    switch (Info.ABI) {
    case FABI_F80_I16_F32_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      fmov(VTMP1.S(), Src1.S());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF80Result();
    } break;

    case FABI_F80_I16_F64_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      fmov(VTMP1.D(), Src1.D());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF80Result();
    } break;

    case FABI_F80_I16_I16_PTR:
    case FABI_F80_I16_I32_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // tmp2 (x1/x11): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetReg(IROp->Args[0]);

      // Need to sign or zero extend this for the dispatcher handler.
      if (Info.ABI == FABI_F80_I16_I16_PTR) {
        sxth(ARMEmitter::Size::i32Bit, TMP2, Src1);
      } else {
        mov(ARMEmitter::Size::i32Bit, TMP2, Src1);
      }

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF80Result();
    } break;

    case FABI_F32_I16_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      mov(VTMP1.Q(), Src1.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF32Result();
    } break;

    case FABI_F64_I16_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      mov(VTMP1.Q(), Src1.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF64Result();
    } break;

    case FABI_F64_F64_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      fmov(VTMP1.D(), Src1.D());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF64Result();
    } break;
    case FABI_F64x2_F64_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source
      // vtmp2 (v1/v16): vector source
#ifdef VIXL_SIMULATOR
      LOGMAN_THROW_A_FMT(CTX->Config.DisableVixlIndirectCalls, "Vector register pairs unsupported by simulator currently");
#endif
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      const auto DstLo = GetVReg(IROp->Args[1]);
      const auto DstHi = GetVReg(IROp->Args[2]);

      fmov(VTMP1.D(), Src1.D());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF64x2Result(DstLo, DstHi);
    } break;

    case FABI_F64_F64_F64_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source 1
      // vtmp2 (v1/v17): vector source 2
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      const auto Src2 = GetVReg(IROp->Args[1]);

      fmov(VTMP1.D(), Src1.D());
      fmov(VTMP2.D(), Src2.D());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF64Result();
    } break;

    case FABI_I16_I16_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      mov(VTMP1.Q(), Src1.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillI16Result();
    } break;

    case FABI_I32_I16_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      mov(VTMP1.Q(), Src1.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillI32Result();
    } break;

    case FABI_I64_I16_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): source
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      mov(VTMP1.Q(), Src1.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillI64Result();
    } break;

    case FABI_I64_I16_F80_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source 1
      // vtmp2 (v1/v17): vector source 2
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      const auto Src2 = GetVReg(IROp->Args[1]);
      mov(VTMP1.Q(), Src1.Q());
      mov(VTMP2.Q(), Src2.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillI64Result();
    } break;

    case FABI_F80_I16_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source 1
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      mov(VTMP1.Q(), Src1.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF80Result();
    } break;

    case FABI_F80x2_I16_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source 1
      // vtmp2 (v1/v16): vector source 2
#ifdef VIXL_SIMULATOR
      LOGMAN_THROW_A_FMT(CTX->Config.DisableVixlIndirectCalls, "Vector register pairs unsupported by simulator currently");
#endif
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      const auto DstLo = GetVReg(IROp->Args[1]);
      const auto DstHi = GetVReg(IROp->Args[2]);

      mov(VTMP1.Q(), Src1.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF80x2Result(DstLo, DstHi);
    } break;

    case FABI_F80_I16_F80_F80_PTR: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source 1
      // vtmp2 (v1/v17): vector source 2
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(IROp->Args[0]);
      const auto Src2 = GetVReg(IROp->Args[1]);

      mov(VTMP1.Q(), Src1.Q());
      mov(VTMP2.Q(), Src2.Q());

      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP1);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillF80Result();
    } break;

    case FABI_I32_I64_I64_V128_V128_I16: {
      // Linux Reg/Win32 Reg:
      // stack: FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source 1
      // vtmp2 (v1/v17): vector source 2
      // tmp1 (x0/x10): source 1
      // tmp2 (x1/x11): source 2
      // tmp3 (x2/x12): source 3
      const auto Op = IROp->C<IR::IROp_VPCMPESTRX>();
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP1, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));

      stp<ARMEmitter::IndexType::PRE>(TMP1, ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto SrcRAX = GetReg(Op->RAX);
      const auto SrcRDX = GetReg(Op->RDX);
      const auto Control = Op->Control;

      mov(TMP1, SrcRAX.X());
      mov(TMP2, SrcRDX.X());
      movz(ARMEmitter::Size::i32Bit, TMP3, Control);

      const auto Src1 = GetVReg(Op->LHS);
      const auto Src2 = GetVReg(Op->RHS);

      mov(VTMP1.Q(), Src1.Q());
      mov(VTMP2.Q(), Src2.Q());

      blr(TMP4);

      ldp<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::zr, ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillI32Result();
    } break;
    case FABI_I32_V128_V128_I16: {
      // Linux Reg/Win32 Reg:
      // tmp4 (x4/x13): FallbackHandler
      // x30: return
      // vtmp1 (v0/v16): vector source 1
      // vtmp2 (v1/v17): vector source 2
      // tmp1 (x0/x10): source 1
      const auto Op = IROp->C<IR::IROp_VPCMPISTRX>();
      str<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, -16);

      const auto Src1 = GetVReg(Op->LHS);
      const auto Src2 = GetVReg(Op->RHS);
      const auto Control = Op->Control;

      mov(VTMP1.Q(), Src1.Q());
      mov(VTMP2.Q(), Src2.Q());
      movz(ARMEmitter::Size::i32Bit, TMP1, Control);

      ldr(TMP2, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, ABIHandler));
      ldr(TMP4, FALLBACK_HANDLER_OFFSET(Info.HandlerIndex, Func));
      blr(TMP2);

      ldr<ARMEmitter::IndexType::POST>(ARMEmitter::XReg::lr, ARMEmitter::Reg::rsp, 16);
      FillI32Result();
    } break;
    case FABI_UNKNOWN:
    default:
#if defined(ASSERTIONS_ENABLED) && ASSERTIONS_ENABLED
      LOGMAN_MSG_A_FMT("Unhandled IR Fallback ABI: {} {}", FEXCore::IR::GetName(IROp->Op), ToUnderlying(Info.ABI));
#endif
      break;
    }

    EmitHelperReturnSuspendCheck();
  }
}

// Block delinkers only run from GuestToHostMap::InvalidateRange, inside its JIT write window.
static void DirectBlockDelinker(FEXCore::Context::ExitFunctionLinkData* Record, bool Call) {
  uintptr_t JumpThunkStartAddress = reinterpret_cast<uintptr_t>(Record) - 0x10;
  uintptr_t CallerAddress = JumpThunkStartAddress + Record->CallerOffset;
  auto BranchOffset = JumpThunkStartAddress / 4 - CallerAddress / 4;

  // Replace the patched callsite with a branch to the jump thunk.
  uint32_t BranchInst = 0;
  ARMEmitter::Emitter BranchEmit(reinterpret_cast<uint8_t*>(&BranchInst), 4);
  if (Call) {
    BranchEmit.bl(BranchOffset);
  } else {
    BranchEmit.b(BranchOffset);
  }

  std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(CallerAddress)).store(BranchInst, std::memory_order::relaxed);
  ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(CallerAddress), 4);
}

static void IndirectBlockDelinker(FEXCore::Context::ExitFunctionLinkData* Record) {
  uintptr_t JumpThunkStartAddress = reinterpret_cast<uintptr_t>(Record) - 0x10;
  uint32_t BranchInst = 0;
  ARMEmitter::Emitter BranchEmit(reinterpret_cast<uint8_t*>(&BranchInst), 4);
  // Restore branch +2 instructions to jump to the linker block
  BranchEmit.b(0x2);

  std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(JumpThunkStartAddress)).store(BranchInst, std::memory_order::relaxed);
  ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(JumpThunkStartAddress), 4);

  // No need to reset HostCode here as the exit linker pointer is stored separately, and if the block is relinked it will be updated.
}

void SetReturnTargetDropped([[maybe_unused]] uint64_t HostCode, [[maybe_unused]] bool Dropped) {
#ifdef FEX_RETURN_TARGETS
  using namespace FEXCore::ArchHelpers::Arm64;
  auto* Inst = reinterpret_cast<uint32_t*>(HostCode) - 1;
  LOGMAN_THROW_A_FMT(*Inst == RETURN_TARGET_INST || *Inst == DROPPED_RETURN_TARGET_INST, "Not an entry point: {:x}", HostCode);
  std::atomic_ref<uint32_t>(*Inst).store(Dropped ? DROPPED_RETURN_TARGET_INST : RETURN_TARGET_INST, std::memory_order::relaxed);
#endif
}

void FlushReturnTargets([[maybe_unused]] std::span<const uint64_t> HostCodes) {
#ifdef _WIN32
  if (HostCodes.empty()) {
    return;
  }

  for (const uint64_t HostCode : HostCodes) {
    __asm volatile("dc cvau, %0" ::"r"(HostCode - 4) : "memory");
  }
  __asm volatile("dsb ish" ::: "memory");
  for (const uint64_t HostCode : HostCodes) {
    __asm volatile("ic ivau, %0" ::"r"(HostCode - 4) : "memory");
  }
  __asm volatile("dsb ish; isb" ::: "memory");
#endif
}

uint64_t Arm64JITCore::ExitFunctionLink(FEXCore::Core::CpuStateFrame* Frame, FEXCore::Context::ExitFunctionLinkData* Record) {
  auto Thread = Frame->Thread;
  bool TFSet = Thread->CurrentFrame->State.flags[X86State::RFLAG_TF_RAW_LOC];
  uintptr_t HostCode {};
  auto GuestRip = Record->GuestRIP;

  bool IsECTarget = false;
#ifdef ARCHITECTURE_arm64ec
  // The target can have become EC code since the block was compiled
  IsECTarget = GuestRip < EC_CODE_BITMAP_MAX_ADDRESS && RtlIsEcCode(GuestRip);
#endif

  if (TFSet || IsECTarget) {
    // If TF is set, the cache must be skipped as different code needs to be generated. The dispatcher leaves the JIT for
    // EC code.
    Frame->State.rip = GuestRip;
    return Frame->Pointers.DispatcherLoopTop;
  } else {
    {
      // Guard the LookupCache lock with the code invalidation mutex, to avoid issues with forking
      auto lk_inval =
        GuardSignalDeferringSection<std::shared_lock>(static_cast<Context::ContextImpl*>(Thread->CTX)->CodeInvalidationMutex, Thread);
      HostCode = Thread->LookupCache->FindBlock(Thread, GuestRip);
    }
    if (!HostCode) {
      // Hold a reference to the code buffer, to avoid linking unmapped code if compilation triggers a recreation.
      auto CodeBuffer = static_cast<Arm64JITCore*>(Thread->CPUBackend.get())->CurrentCodeBuffer;
      HostCode = static_cast<Context::ContextImpl*>(Thread->CTX)->CompileBlock(Frame, GuestRip, 0);
      if (Thread->LookupCache->Shared != CodeBuffer->LookupCache.get()) {
        return HostCode;
      }
    }
  }

  // Guard the LookupCache lock with the code invalidation mutex, to avoid issues with forking
  auto lk_inval = GuardSignalDeferringSection<std::shared_lock>(static_cast<Context::ContextImpl*>(Thread->CTX)->CodeInvalidationMutex, Thread);

  // Lock here is necessary to prevent simultaneous linking and delinking
  auto lk = Thread->LookupCache->AcquireWriteLock();

  // The mutex was free since the block was looked up or compiled, so a write may have dropped it. That severed the links
  // it had, and one made now would lead to the old code until the next write. So link to what the address has now, if
  // anything. This thread can still enter the code it found, as if it had got there before the write.
  const auto* Entry = Thread->LookupCache->Shared->FindBlock(GuestRip, lk);
  if (!Entry) {
    return HostCode;
  }
  HostCode = Entry->HostCode;

  // See ExitFunction in BranchOps.cpp for an assembly level view of the handled cases.
  uintptr_t JumpThunkStartAddress = reinterpret_cast<uintptr_t>(Record) - 0x10;
  uintptr_t CallerAddress = JumpThunkStartAddress + Record->CallerOffset;
  auto BranchOffset = HostCode / 4 - CallerAddress / 4;

  uint32_t ExpectedKnownCallMarkerInst = 0;
  ARMEmitter::Emitter ExpectedKnownCallMarkerEmit(reinterpret_cast<uint8_t*>(&ExpectedKnownCallMarkerInst), 4);
  ExpectedKnownCallMarkerEmit.adr(TMP1, 0xC);

  // The callsite and link record are in the CodeBuffer
  FEXCore::Allocator::ScopedJITWrite JITWrite;

  // For non-calls, this would extend into the block's code, however that's fine as an out-of-range adr would never
  // be generated avoiding any false positives.
  uintptr_t KnownCallMarkerAddr = CallerAddress - 0x8;
  uint32_t KnownCallMarkerInst = *reinterpret_cast<uint32_t*>(KnownCallMarkerAddr);
  if (ARMEmitter::Emitter::IsInt26(BranchOffset)) {
    // Directly patch the callsite with the appropriate branch instruction.
    uint32_t BranchInst = 0;
    ARMEmitter::Emitter BranchEmit(reinterpret_cast<uint8_t*>(&BranchInst), 4);

    if (KnownCallMarkerInst == ExpectedKnownCallMarkerInst) {
      BranchEmit.bl(BranchOffset);
      Thread->LookupCache->AddBlockLink(
        GuestRip, Record, [](FEXCore::Context::ExitFunctionLinkData* Record) { DirectBlockDelinker(Record, true); }, lk);
    } else {
      BranchEmit.b(BranchOffset);
      Thread->LookupCache->AddBlockLink(
        GuestRip, Record, [](FEXCore::Context::ExitFunctionLinkData* Record) { DirectBlockDelinker(Record, false); }, lk);
    }

    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(CallerAddress)).store(BranchInst, std::memory_order::relaxed);
    ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(CallerAddress), 4);
  } else {
    // This case is common between calls and jumps as the thunk callsite can be left untouched.
    std::atomic_ref<uint64_t>(Record->HostCode).store(HostCode, std::memory_order::seq_cst);
#ifdef ARCHITECTURE_arm64
    // Make memory write visible to other threads reading the same location
    asm volatile("dc cvau, %0; dsb ish" : : "r"(Record->HostCode) :);
#endif

    uint32_t LdrInst = 0;
    ARMEmitter::Emitter LdrEmit(reinterpret_cast<uint8_t*>(&LdrInst), 4);
    LdrEmit.ldr(TMP1, reinterpret_cast<uint64_t>(&Record->HostCode) - JumpThunkStartAddress);
    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(JumpThunkStartAddress)).store(LdrInst, std::memory_order::relaxed);
    ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(JumpThunkStartAddress), 4);

    Thread->LookupCache->AddBlockLink(GuestRip, Record, IndirectBlockDelinker, lk);
  }

  return HostCode;
}

static constexpr size_t IndirectThunkSize = 0x14;
static constexpr uint64_t IndirectUnarmedGuestRIP = ~0ULL;

static void DirectBlockDelinkerIndirect(FEXCore::Context::ExitFunctionLinkData* Record, bool Call) {
  uintptr_t JumpThunkStartAddress = reinterpret_cast<uintptr_t>(Record) - IndirectThunkSize;
  uintptr_t CallerAddress = JumpThunkStartAddress + Record->CallerOffset;
  auto BranchOffset = static_cast<int64_t>(JumpThunkStartAddress / 4) - static_cast<int64_t>(CallerAddress / 4);

  // Replace the patched callsite with a branch back to the indirect jump thunk (BL <-> BL or B <-> B, CMODX-safe).
  uint32_t BranchInst = 0;
  ARMEmitter::Emitter BranchEmit(reinterpret_cast<uint8_t*>(&BranchInst), 4);
  if (Call) {
    BranchEmit.bl(BranchOffset);
  } else {
    BranchEmit.b(BranchOffset);
  }

  std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(CallerAddress)).store(BranchInst, std::memory_order::release);
  ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(CallerAddress), 4);
}

static void IndirectSiteFarDelinker(FEXCore::Context::ExitFunctionLinkData* Record) {
  uintptr_t JumpThunkStartAddress = reinterpret_cast<uintptr_t>(Record) - IndirectThunkSize;
  uint32_t BranchInst = 0;
  ARMEmitter::Emitter BranchEmit(reinterpret_cast<uint8_t*>(&BranchInst), 4);
  // Restore branch +3 instructions (skipping ldr + br) to jump to the linker block (NOP -> B, CMODX-safe).
  BranchEmit.b(0x3);

  std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(JumpThunkStartAddress)).store(BranchInst, std::memory_order::release);
  ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(JumpThunkStartAddress), 4);
}

uint64_t Arm64JITCore::ExitFunctionLinkIndirect(FEXCore::Core::CpuStateFrame* Frame, FEXCore::Context::ExitFunctionLinkData* Record) {
  auto Thread = Frame->Thread;
  const bool TFSet = Thread->CurrentFrame->State.flags[X86State::RFLAG_TF_RAW_LOC];
  const uint64_t GuestRip = std::atomic_ref<uint64_t>(Record->GuestRIP).load(std::memory_order::acquire);
  uintptr_t HostCode {};

  if (TFSet || GuestRip == 0 || GuestRip == IndirectUnarmedGuestRIP) {
    Frame->State.rip = GuestRip;
    return Frame->Pointers.DispatcherLoopTop;
  }
#ifdef ARCHITECTURE_arm64ec
  if (GuestRip < EC_CODE_BITMAP_MAX_ADDRESS && RtlIsEcCode(GuestRip)) {
    Frame->State.rip = GuestRip;
    return Frame->Pointers.DispatcherLoopTop;
  }
#endif

  {
    auto lk_inval =
      GuardSignalDeferringSection<std::shared_lock>(static_cast<Context::ContextImpl*>(Thread->CTX)->CodeInvalidationMutex, Thread);
    HostCode = Thread->LookupCache->FindBlock(Thread, GuestRip);
  }
  if (!HostCode) {
    auto CodeBuffer = static_cast<Arm64JITCore*>(Thread->CPUBackend.get())->CurrentCodeBuffer;
    HostCode = static_cast<Context::ContextImpl*>(Thread->CTX)->CompileBlock(Frame, GuestRip, 0);
    if (Thread->LookupCache->Shared != CodeBuffer->LookupCache.get()) {
      return HostCode;
    }
  }

  const uintptr_t JumpThunkStartAddress = reinterpret_cast<uintptr_t>(Record) - IndirectThunkSize;
  const uintptr_t CallerAddress = JumpThunkStartAddress + Record->CallerOffset;
  const int64_t BranchOffset = static_cast<int64_t>(HostCode / 4) - static_cast<int64_t>(CallerAddress / 4);

  uint32_t ExpectedKnownCallMarkerInst = 0;
  ARMEmitter::Emitter ExpectedKnownCallMarkerEmit(reinterpret_cast<uint8_t*>(&ExpectedKnownCallMarkerInst), 4);
  ExpectedKnownCallMarkerEmit.adr(TMP1, 0xC);

  auto lk_inval = GuardSignalDeferringSection<std::shared_lock>(static_cast<Context::ContextImpl*>(Thread->CTX)->CodeInvalidationMutex, Thread);
  auto lk = Thread->LookupCache->AcquireWriteLock();

  // Verify the target block wasn't invalidated between lookup/compile and acquiring the write lock.
  const auto BlockIt = Thread->LookupCache->Shared->BlockList.find(GuestRip);
  if (BlockIt == Thread->LookupCache->Shared->BlockList.end() || BlockIt->second.HostCode != HostCode) {
    Frame->State.rip = GuestRip;
    return Frame->Pointers.DispatcherLoopTop;
  }

  // Only patch and register links for sites inside this thread's active code buffer so a retired
  // signal-handler buffer can never register a dangling delinker in the current LookupCache.
  const auto& CurrentBuf = static_cast<Arm64JITCore*>(Thread->CPUBackend.get())->CurrentCodeBuffer;
  const uintptr_t BufBase = reinterpret_cast<uintptr_t>(CurrentBuf->GetBufferBase());
  const uintptr_t BufEnd = BufBase + CurrentBuf->UsableSize();
  if (CallerAddress < BufBase + 0x8 || CallerAddress + 4 > BufEnd || JumpThunkStartAddress < BufBase ||
      reinterpret_cast<uintptr_t>(Record) + sizeof(FEXCore::Context::ExitFunctionLinkData) > BufEnd) {
    return HostCode;
  }

  FEXCore::Allocator::ScopedJITWrite JITWrite;

  const uintptr_t KnownCallMarkerAddr = CallerAddress - 0x8;
  const uint32_t KnownCallMarkerInst = *reinterpret_cast<uint32_t*>(KnownCallMarkerAddr);
  if (ARMEmitter::Emitter::IsInt26(BranchOffset)) {
    uint32_t BranchInst = 0;
    ARMEmitter::Emitter BranchEmit(reinterpret_cast<uint8_t*>(&BranchInst), 4);

    if (KnownCallMarkerInst == ExpectedKnownCallMarkerInst) {
      BranchEmit.bl(BranchOffset);
      Thread->LookupCache->AddBlockLink(
        GuestRip, Record, [](FEXCore::Context::ExitFunctionLinkData* Rec) { DirectBlockDelinkerIndirect(Rec, true); }, lk);
    } else {
      BranchEmit.b(BranchOffset);
      Thread->LookupCache->AddBlockLink(
        GuestRip, Record, [](FEXCore::Context::ExitFunctionLinkData* Rec) { DirectBlockDelinkerIndirect(Rec, false); }, lk);
    }

    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(CallerAddress)).store(BranchInst, std::memory_order::release);
    ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(CallerAddress), 4);
  } else {
    // Far target: publish Record->HostCode and patch the thunk's leading `b +12` to `nop` (B -> NOP, CMODX-safe).
    std::atomic_ref<uint64_t>(Record->HostCode).store(HostCode, std::memory_order::seq_cst);
#ifdef ARCHITECTURE_arm64
    asm volatile("dsb ish" ::: "memory");
#endif

    uint32_t NopInst = 0;
    ARMEmitter::Emitter NopEmit(reinterpret_cast<uint8_t*>(&NopInst), 4);
    NopEmit.nop();
    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(JumpThunkStartAddress)).store(NopInst, std::memory_order::release);
    ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(JumpThunkStartAddress), 4);

    Thread->LookupCache->AddBlockLink(GuestRip, Record, IndirectSiteFarDelinker, lk);
  }

  return HostCode;
}

uint64_t ExitFunctionLinkIndirect(FEXCore::Core::CpuStateFrame* Frame, FEXCore::Context::ExitFunctionLinkData* Record) {
  return Arm64JITCore::ExitFunctionLinkIndirect(Frame, Record);
}

uint64_t Arm64JITCore::ExitFunctionArm(FEXCore::Core::CpuStateFrame* Frame, FEXCore::Context::IndirectArmData* ArmData) {
  auto Thread = Frame->Thread;
  const uint64_t TargetRIP = Frame->State.rip;
  const bool TFSet = Thread->CurrentFrame->State.flags[X86State::RFLAG_TF_RAW_LOC];

  // Never arm while single-stepping or for a null/sentinel target; let the dispatcher handle it.
  if (TFSet || TargetRIP == 0 || TargetRIP == IndirectUnarmedGuestRIP) {
    return Frame->Pointers.DispatcherLoopTop;
  }

  const uintptr_t ArmDataAddr = reinterpret_cast<uintptr_t>(ArmData);
  const uintptr_t LookupAddress = ArmDataAddr + static_cast<intptr_t>(ArmData->LookupOffset);
  auto* Record = reinterpret_cast<FEXCore::Context::ExitFunctionLinkData*>(ArmDataAddr + sizeof(FEXCore::Context::IndirectArmData) + IndirectThunkSize);

  bool IsECCode = false;
#ifdef ARCHITECTURE_arm64ec
  if (TargetRIP < EC_CODE_BITMAP_MAX_ADDRESS && RtlIsEcCode(TargetRIP)) {
    IsECCode = true;
  }
#endif

  // Guard the LookupCache lock with the code invalidation mutex, same lock order as ExitFunctionLink.
  auto lk_inval = GuardSignalDeferringSection<std::shared_lock>(static_cast<Context::ContextImpl*>(Thread->CTX)->CodeInvalidationMutex, Thread);
  auto lk = Thread->LookupCache->AcquireWriteLock();

  // Only patch sites in this thread's active code buffer so Thread->LookupCache's write lock
  // is guaranteed to match the buffer's GuestToHostMap (not a retired signal-handler buffer).
  const auto& CurrentBuf = static_cast<Arm64JITCore*>(Thread->CPUBackend.get())->CurrentCodeBuffer;
  const uintptr_t BufBase = reinterpret_cast<uintptr_t>(CurrentBuf->GetBufferBase());
  const uintptr_t BufEnd = BufBase + CurrentBuf->UsableSize();
  if (LookupAddress < BufBase || LookupAddress + 4 > BufEnd || ArmDataAddr < BufBase ||
      reinterpret_cast<uintptr_t>(Record) + sizeof(FEXCore::Context::ExitFunctionLinkData) > BufEnd) {
    return Frame->Pointers.DispatcherLoopTop;
  }

  uint32_t NopInst = 0;
  {
    ARMEmitter::Emitter NopEmit(reinterpret_cast<uint8_t*>(&NopInst), 4);
    NopEmit.nop();
  }

  const uint32_t CurrentInst = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(LookupAddress)).load(std::memory_order::acquire);
  if (CurrentInst != NopInst) {
    FEXCore::Allocator::ScopedJITWrite JITWrite;

    if (!IsECCode) {
      // Publish Record->GuestRIP before exposing the fallthrough `nop` to other threads.
      std::atomic_ref<uint64_t>(Record->GuestRIP).store(TargetRIP, std::memory_order::seq_cst);
#ifdef ARCHITECTURE_arm64
      asm volatile("dsb ish" ::: "memory");
#endif
    }
    // Patch LookupLabel from `b ArmLabel` to `nop` (ARMv8 CMODX-safe B -> NOP).
    // For ARM64EC targets Record->GuestRIP stays at IndirectUnarmedGuestRIP (~0ULL), so the guard
    // always misses cleanly into the L1 lookup without ever calling C++ again.
    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(LookupAddress)).store(NopInst, std::memory_order::release);
    ARMEmitter::Emitter::ClearICache(reinterpret_cast<void*>(LookupAddress), 4);
  }

  return Frame->Pointers.DispatcherLoopTop;
}

uint64_t ExitFunctionArm(FEXCore::Core::CpuStateFrame* Frame, FEXCore::Context::IndirectArmData* ArmData) {
  return Arm64JITCore::ExitFunctionArm(Frame, ArmData);
}

void Arm64JITCore::Op_NoOp(const IR::IROp_Header* IROp, IR::Ref Node) {}

Arm64JITCore::Arm64JITCore(FEXCore::Context::ContextImpl* ctx, FEXCore::Core::InternalThreadState* Thread)
  : CPUBackend(*ctx, Thread)
  , Arm64Emitter(ctx)
  , HostSupportsSVE128 {ctx->HostFeatures.SupportsSVE128()}
  , HostSupportsSVE256 {ctx->HostFeatures.SupportsSVE256()}
  , HostSupportsAVX256 {ctx->HostFeatures.SupportsAVX() && ctx->HostFeatures.SupportsSVE256()}
  , HostSupportsRPRES {ctx->HostFeatures.SupportsRPRES != 0}
  , HostSupportsAFP {ctx->HostFeatures.SupportsAFP != 0}
  , HostSupportsAPFLG {ctx->HostFeatures.SupportsAPFLG != 0}
  , CTX {ctx}
  , TempCodeBufferAllocator(ctx->CPUBackendAllocator, 0) {

  RAPass = Thread->PassManager->GetPass<IR::RegisterAllocationPass>("RA");

  RAPass->AddRegisters(IR::RegClass::GPR, GeneralRegisters.size());
  RAPass->AddRegisters(IR::RegClass::GPRFixed, StaticRegisters.size());
  RAPass->AddRegisters(IR::RegClass::FPR, GeneralFPRegisters.size());
  RAPass->AddRegisters(IR::RegClass::FPRFixed, StaticFPRegisters.size());
  RAPass->SetNumPairRegs(PairRegisters);

  {
    // Set up pointers that the JIT needs to load

    // Common
    auto& Ptrs = ThreadState->CurrentFrame->Pointers;

    Ptrs.PrintValue = reinterpret_cast<uint64_t>(PrintValue);
    Ptrs.PrintVectorValue = reinterpret_cast<uint64_t>(PrintVectorValue);
    Ptrs.PrintMsgValue = reinterpret_cast<uint64_t>(PrintMsg);

    Ptrs.ThreadRemoveCodeEntryFromJIT = reinterpret_cast<uintptr_t>(&Context::ContextImpl::ThreadRemoveCodeEntryFromJit);
    Ptrs.MonoBackpatcherWrite = reinterpret_cast<uint64_t>(&Context::ContextImpl::MonoBackpatcherWrite);
    Ptrs.CPUIDObj = reinterpret_cast<uint64_t>(&CTX->CPUID);

    {
      FEXCore::Utils::MemberFunctionToPointerCast PMF(&FEXCore::CPUIDEmu::RunFunction);
      Ptrs.CPUIDFunction = PMF.GetConvertedPointer();
    }

    {
      FEXCore::Utils::MemberFunctionToPointerCast PMF(&FEXCore::CPUIDEmu::RunXCRFunction);
      Ptrs.XCRFunction = PMF.GetConvertedPointer();
    }

    {
      FEXCore::Utils::MemberFunctionToPointerCast PMF(&FEXCore::HLE::SyscallHandler::HandleSyscall);
      Ptrs.SyscallHandlerObj = reinterpret_cast<uint64_t>(CTX->SyscallHandler);
      Ptrs.SyscallHandlerFunc = PMF.GetVTableEntry(CTX->SyscallHandler);
    }
    Ptrs.ExitFunctionLink = reinterpret_cast<uintptr_t>(&Arm64JITCore::ExitFunctionLink);
    Ptrs.RDRANDFallback = reinterpret_cast<uint64_t>(RDRANDFallback);
  }

  CurrentCodeBuffer = SharedCodeBuffers.GetLatest();
  ThreadState->LookupCache->Shared = CurrentCodeBuffer->LookupCache.get();
}

void Arm64JITCore::ClearCache() {
  // NOTE: Holding on to the reference here is required to ensure validity of the WriteLock mutex
  auto PrevCodeBuffer = CurrentCodeBuffer;
  auto lk = PrevCodeBuffer->LookupCache->AcquireWriteLock();

  auto CodeBuffer = AcquireNewSharedCodeBuffer();
  ThreadState->LookupCache->ChangeGuestToHostMapping(*PrevCodeBuffer, *CodeBuffer->LookupCache, lk);
  FEXCORE_PROFILE_INSTANT_INCREMENT(ThreadState, AccumulatedCodeBufferMoveCount, 1);
}

Arm64JITCore::~Arm64JITCore() {}

bool Arm64JITCore::IsInlineConstant(const IR::OrderedNodeWrapper& WNode, uint64_t* Value) const {
  if (WNode.IsImmediate()) {
    return false;
  }

  auto OpHeader = IR->GetOp<IR::IROp_Header>(WNode);

  if (OpHeader->Op == IR::IROps::OP_INLINECONSTANT) {
    auto Op = OpHeader->C<IR::IROp_InlineConstant>();
    if (Value) {
      *Value = Op->Constant;
    }
    return true;
  } else {
    return false;
  }
}

bool Arm64JITCore::IsInlineEntrypointOffset(const IR::OrderedNodeWrapper& WNode, uint64_t* Value) const {
  if (WNode.IsImmediate()) {
    return false;
  }

  auto OpHeader = IR->GetOp<IR::IROp_Header>(WNode);

  if (OpHeader->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
    auto Op = OpHeader->C<IR::IROp_InlineEntrypointOffset>();
    if (Value) {
      uint64_t Mask = ~0ULL;
      const auto Size = OpHeader->Size;
      if (Size == IR::OpSize::i32Bit) {
        Mask = 0xFFFF'FFFFULL;
      }
      *Value = (Entry + Op->Offset) & Mask;
    }
    return true;
  } else {
    return false;
  }
}

void Arm64JITCore::EmitTFCheck() {
  ARMEmitter::ForwardLabel l_TFUnset;
  ARMEmitter::ForwardLabel l_TFBlocked;

  // Note that this needs to be before the below suspend checks, as X86 checks this flag immediately after executing an instruction.
  ldrb(TMP1, STATE_PTR(CpuStateFrame, State.flags[X86State::RFLAG_TF_RAW_LOC]));

  (void)cbz(ARMEmitter::Size::i32Bit, TMP1, &l_TFUnset);

  // X86 semantically checks TF after executing each instruction, so e.g. setting a context with TF set will execute a single instruction
  // and then raise an exception. However on the FEX side this is simpler to implement by checking at the start of each instruction, handle this by having bit 1 being unset in the flag state indicate that TF is blocked for a single instruction.
  (void)tbz(TMP1, 1, &l_TFBlocked);

  // Block TF for a single instruction when the frontend jumps to a new context by unsetting bit 1.
  ldrb(TMP1, STATE_PTR(CpuStateFrame, State.flags[X86State::RFLAG_TF_RAW_LOC]));
  and_(ARMEmitter::Size::i32Bit, TMP1, TMP1, ~(1 << 1));
  strb(TMP1, STATE_PTR(CpuStateFrame, State.flags[X86State::RFLAG_TF_RAW_LOC]));

  // A single step sets BS in DR6. B0 to B3 report the hardware breakpoints that hit, see BreakpointOp, and none did.
  ldr(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, State.Dr6));
  and_(ARMEmitter::Size::i64Bit, TMP1, TMP1, ~0xFULL);
  orr(ARMEmitter::Size::i64Bit, TMP1, TMP1, 1ULL << 14);
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, State.Dr6));

  Core::CpuStateFrame::SynchronousFaultDataStruct State = {
    .FaultToTopAndGeneratedException = 1,
    .Signal = Core::FAULT_SIGTRAP,
    .TrapNo = X86State::X86_TRAPNO_DB,
    .si_code = 2,
    .err_code = 0,
    .FaultAddress = 0,
  };

  uint64_t Constant {};
  memcpy(&Constant, &State, sizeof(uint64_t));

  LoadConstant(ARMEmitter::Size::i64Bit, TMP1, static_cast<uint64_t>(Constant));
  // Can't use stp, offset is too large.
  str(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData));
  str(ARMEmitter::XReg::zr, STATE, offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) + 8);

  ldr(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.GuestSignal_SynchronousFault));
  br(TMP1);

  (void)Bind(&l_TFBlocked);
  // If TF was blocked for this instruction, unblock it for the next.
  LoadConstant(ARMEmitter::Size::i32Bit, TMP1, 0b11);
  strb(TMP1, STATE_PTR(CpuStateFrame, State.flags[X86State::RFLAG_TF_RAW_LOC]));
  (void)Bind(&l_TFUnset);
}

void Arm64JITCore::EmitPendingInterruptFaultCheck() {
  if (CTX->Config.NeedsPendingInterruptFaultCheck) {
    // Trigger a fault if there are any pending interrupts
    // Used only for gdbserver at the moment
    constexpr size_t InterruptPageOffset =
      offsetof(FEXCore::Core::InternalThreadState, InterruptFaultPage) - offsetof(FEXCore::Core::InternalThreadState, BaseFrameState);
    if constexpr (InterruptPageOffset <= 32760) {
      str(ARMEmitter::XReg::zr, STATE, InterruptPageOffset);
    } else {
      // Need to use vector 128-bit store for this range.
      // Doesn't matter which register we use to store.
      str(ARMEmitter::QReg::q0, STATE, InterruptPageOffset);
    }
  }
}

void Arm64JITCore::EmitSuspendInterruptCheck(bool PollDoorbell) {
  EmitPendingInterruptFaultCheck();

  if (!PollDoorbell) {
    return;
  }

#ifdef _WIN32
  if (CTX->IsSuspendWithoutPollActive()) {
    return;
  }

  // Every entry runs this, so it takes no branch unless there is a suspend.
  auto& Pending = PendingSuspendInterrupts.emplace_back();
  (void)Bind(&Pending.Check);
  ldr(TMP2.W(), STATE_PTR(CpuStateFrame, SuspendDoorbell));
  cbnz_OrRestart(ARMEmitter::Size::i32Bit, TMP2, &Pending.Interrupt);
#endif
}

void Arm64JITCore::EmitSuspendInterrupts() {
#ifdef _WIN32
  for (auto& Pending : PendingSuspendInterrupts) {
    BindOrRestart(&Pending.Interrupt);
    dc32(FEXCore::ArchHelpers::Arm64::ENTRY_SUSPEND_INST);
    // Never runs. It tells HandleSuspendInterrupt which entry point this is.
    b_OrRestart(&Pending.Check);
  }
  PendingSuspendInterrupts.clear();
#endif
}

bool Arm64JITCore::HasSuspendInterruptCheck() const {
  return CTX->HasSuspendInterruptCheck();
}

void Arm64JITCore::EmitBackEdge(ARMEmitter::BiDirectionalLabel* Target) {
  EmitPendingInterruptFaultCheck();

#ifdef _WIN32
  if (CTX->IsSuspendWithoutPollActive()) {
    b_OrRestart(Target);
    return;
  }

  // The suspend handlers never return past the brk, so the check branches to
  // Target itself instead of over the brk to a separate branch.
  ldr(TMP2.W(), STATE_PTR(CpuStateFrame, SuspendDoorbell));
  cbz_OrRestart(ARMEmitter::Size::i32Bit, TMP2, Target);
  dc32(FEXCore::ArchHelpers::Arm64::SUSPEND_INST);
#else
  b_OrRestart(Target);
#endif
}

void Arm64JITCore::EmitHelperReturnSuspendCheck() {
#ifdef _WIN32
  if (!CTX->IsSuspendWithoutPollActive()) {
    return;
  }

  // FEX_SUSPENDWITHOUTPOLL (jdrly/gw2-on-mac#410): if SIGUSR1 rang SuspendDoorbell while executing a
  // returning C++ host helper or dispatcher ABI thunk outside the JIT CodeBuffer, trap immediately on
  // return so ResetToConsistentStateImpl advances to the next safe guest boundary instead of stranding
  // the suspend request in a poll-free loop.
  static constexpr uint16_t HelperRetSuspendMagic {0xCAF3};
  ldr(TMP2.W(), STATE_PTR(CpuStateFrame, SuspendDoorbell));
  ARMEmitter::ForwardLabel l_NoSuspend;
  (void)cbz(ARMEmitter::Size::i32Bit, TMP2, &l_NoSuspend);
  brk(HelperRetSuspendMagic);
  (void)Bind(&l_NoSuspend);
#endif
}

void Arm64JITCore::PushUnknownCallReturn() {
  // With inlining, a return that misses puts the entry it popped back, so nothing would ever pop this one
  if (!CTX->AnyInliningEnabled()) {
    stp<ARMEmitter::IndexType::PRE>(ARMEmitter::XReg::zr, ARMEmitter::XReg::zr, REG_CALLRET_SP, -0x10);
  }
}

void Arm64JITCore::RecordSuspendSafePoint(int32_t GuestEntryOffset, bool PushGuestOpcode) {
  if (!CTX->IsSuspendWithoutPollActive()) {
    return;
  }
  const ptrdiff_t HostByteOffset = GetCursorAddress<uint8_t*>() - CodeData.BlockBegin;
  const uint32_t InstOffset = static_cast<uint32_t>(static_cast<uint64_t>(HostByteOffset) >> 2);
  if (SuspendSafePoints.empty() || SuspendSafePoints.back() != InstOffset) {
    SuspendSafePoints.push_back(InstOffset);
    SuspendSafePointGuestOffsets.push_back(GuestEntryOffset);
  } else {
    SuspendSafePointGuestOffsets.back() = GuestEntryOffset;
  }
  if (PushGuestOpcode && CurrentDebugData) {
    auto& Opcodes = CurrentDebugData->GuestOpcodes;
    if (Opcodes.empty() || Opcodes.back().HostEntryOffset != HostByteOffset || Opcodes.back().GuestEntryOffset != GuestEntryOffset) {
      Opcodes.push_back({GuestEntryOffset, HostByteOffset});
    }
  }
}

void Arm64JITCore::EmitEntryPoint(ARMEmitter::BackwardLabel& HeaderLabel, bool CheckTF, bool PollDoorbell) {
  // With EntryHeaderLookup the paths that read InlineJITBlockHeader find the block from the host PC instead
  // (CPUBackend::FindBlockHeader, ContextImpl::SyncCurrentBlock), so an entry stores nothing.
  if (!EntryHeaderLookup) {
    // Get the address of the JITCodeHeader and store in to the core state.
    // Two instruction cost, each 1 cycle.
    adr_OrRestart(TMP1, &HeaderLabel);
    str(TMP1, STATE, offsetof(FEXCore::Core::CPUState, InlineJITBlockHeader));
  }

  if (CheckTF) {
    EmitTFCheck();
  }

  if (SpillSlots) {
    const auto TotalSpillSlotsSize = SpillSlots * MaxSpillSlotSize;

    if (ARMEmitter::IsImmAddSub(TotalSpillSlotsSize)) {
      sub(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::rsp, ARMEmitter::Reg::rsp, TotalSpillSlotsSize);
    } else {
      LoadConstant(ARMEmitter::Size::i64Bit, TMP1, TotalSpillSlotsSize);
      sub(ARMEmitter::Size::i64Bit, ARMEmitter::XReg::rsp, ARMEmitter::XReg::rsp, TMP1, ARMEmitter::ExtendedType::LSL_64, 0);
    }
  }

  EmitSuspendInterruptCheck(PollDoorbell);
}


void Arm64JITCore::UpdateCodeBuffer() {
  LOGMAN_THROW_A_FMT(CurrentCodeBuffer->LookupCache.get() == ThreadState->LookupCache->Shared, "INVARIANT VIOLATED: SharedLookupCache "
                                                                                               "doesn't match up!\n");
  // Bring CodeBuffer up to date
  if (auto Prev = CheckCodeBufferUpdate()) {
    Allocator::VirtualDontNeed(ThreadState->CallRetStackBase, FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE);
    auto lk = ThreadState->LookupCache->AcquireWriteLock();
    ThreadState->LookupCache->ChangeGuestToHostMapping(*Prev, *CurrentCodeBuffer->LookupCache, lk);
    FEXCORE_PROFILE_INSTANT_INCREMENT(ThreadState, AccumulatedCodeBufferMoveCount, 1);
  }
}

CodeBuffer::CodeBufferAllocation Arm64JITCore::AllocateCodeBufferInSharedCache(size_t Size) {
  CodeBuffer::CodeBufferAllocation AllocatedInfo {};
  UpdateCodeBuffer();

  // Attempt to allocate a buffer from the SharedCodeBuffers.
  while (AllocatedInfo.BufferAllocationOffset == nullptr) {
    AllocatedInfo = CurrentCodeBuffer->AtomicAllocateBuffer(Size);

    if (AllocatedInfo.BufferAllocationOffset == nullptr) {
      // If it didn't fit then clear the buffer and try again.
      // This has the possibility of migrating the SharedCodeBuffer. See above in `Arm64JITCore::ClearCache()`
      CTX->ClearCodeCache(ThreadState);
      continue;
    }
  }

  return AllocatedInfo;
}

HotColdSlab::Allocation Arm64JITCore::AllocateInSlab(uint32_t HotSize, uint32_t ColdSize, uint32_t MetadataSize) {
  UpdateCodeBuffer();
  while (true) {
    if (const auto Allocated = CurrentCodeBuffer->Slab->Allocate(HotSize, ColdSize, MetadataSize)) {
      return *Allocated;
    }
    CTX->ClearCodeCache(ThreadState);
  }
}

// Moves the cold code Distance bytes away from the hot code it follows in the temporary buffer.
void Arm64JITCore::MoveCrossReferences(int64_t Distance) {
  uint8_t* const Begin = CodeData.BlockBegin;
  const auto IsCold = [&](uint32_t Offset) {
    return Begin + Offset >= ColdCode;
  };

  for (const auto Offset : CrossReferences) {
    uint32_t Inst;
    memcpy(&Inst, Begin + Offset, sizeof(Inst));

    uint32_t Bits, Shift;
    if ((Inst & 0x7C00'0000) == 0x1400'0000) {
      // b, bl
      Bits = 26;
      Shift = 0;
    } else if ((Inst & 0x9F00'0000) == 0x1000'0000 || (Inst & 0x7E00'0000) == 0x3400'0000 || (Inst & 0x3B00'0000) == 0x1800'0000) {
      // adr, whose lowest two bits are in another place, cbz and cbnz, ldr of a literal
      Bits = 19;
      Shift = 5;
    } else {
      ERROR_AND_DIE_FMT("Instruction {:08x} can't refer from hot to cold code", Inst);
    }

    const uint32_t Mask = ((1U << Bits) - 1) << Shift;
    const int64_t Imm = (static_cast<int64_t>(static_cast<uint64_t>((Inst & Mask) >> Shift) << (64 - Bits)) >> (64 - Bits)) +
                        (IsCold(Offset) ? -Distance : Distance) / 4;
    LOGMAN_THROW_A_FMT(Imm >= -(1LL << (Bits - 1)) && Imm < (1LL << (Bits - 1)), "Hot and cold code are too far apart");
    Inst = (Inst & ~Mask) | ((static_cast<uint32_t>(Imm) << Shift) & Mask);
    memcpy(Begin + Offset, &Inst, sizeof(Inst));
  }

  for (const auto Offset : CrossCallerOffsets) {
    uint64_t CallerOffset;
    memcpy(&CallerOffset, Begin + Offset, sizeof(CallerOffset));
    CallerOffset -= Distance;
    memcpy(Begin + Offset, &CallerOffset, sizeof(CallerOffset));
  }
}

// FEX_BLOCKMAP_DIR's records of a unit in a HotColdSlab: one for its hot and one for its cold code, as a record is about
// a single piece. The cold one starts with the guest instruction that the hot code ends with.
static void AppendSplitBlock(const BlockMap::JITBlock& Block, std::span<const FEXCore::Core::DebugDataGuestOpcode> Opcodes,
                             uint64_t HotSize, const uint8_t* ColdBegin) {
  fextl::vector<uint8_t> Entries;
  uint32_t Count {};
  int64_t HostOffset {};
  int64_t GuestOffset {};
  const auto Add = [&](int64_t Host, int64_t Guest) {
    const size_t Size = Entries.size();
    Entries.resize(Size + FEXCore::Utils::vl64pair::EncodedSize(Host - HostOffset, Guest - GuestOffset));
    FEXCore::Utils::vl64pair::Encode(&Entries[Size], Host - HostOffset, Guest - GuestOffset);
    HostOffset = Host;
    GuestOffset = Guest;
    ++Count;
  };

  auto It = Opcodes.begin();
  for (; It != Opcodes.end() && static_cast<uint64_t>(It->HostEntryOffset) < HotSize; ++It) {
    Add(It->HostEntryOffset, It->GuestEntryOffset);
  }
  auto Hot = Block;
  Hot.JumpThunksBegin = Block.SubblocksEnd;
  Hot.ExecCodeEnd = Block.SubblocksEnd;
  Hot.NumberOfRIPEntries = Count;
  Hot.RIPEntries = Entries;
  BlockMap::AppendBlock(Hot);

  const int64_t LastGuestOffset = std::exchange(GuestOffset, 0);
  HostOffset = HotSize;
  Entries.clear();
  Count = 0;
  Add(HotSize, LastGuestOffset);
  for (; It != Opcodes.end(); ++It) {
    Add(It->HostEntryOffset, It->GuestEntryOffset);
  }
  auto Cold = Block;
  Cold.BlockBegin = ColdBegin;
  Cold.SubblocksEnd = 0;
  Cold.JumpThunksBegin -= HotSize;
  Cold.ExecCodeEnd -= HotSize;
  Cold.NumberOfRIPEntries = Count;
  Cold.RIPEntries = Entries;
  BlockMap::AppendBlock(Cold);
}

CPUBackend::CompiledCode Arm64JITCore::EmitJITCode(uint64_t Entry, uint64_t Size, bool SingleInst, const FEXCore::IR::IRListView* IR,
                                                   FEXCore::Core::DebugData* DebugData, bool CheckTF) {
  FEXCORE_PROFILE_SCOPED("Arm64::EmitJITCode");

  const auto PrevNumAllocations = Relocations.size();

  this->Entry = Entry;
  this->DebugData = DebugData;
  this->IR = IR;
  RequiresFarARM64Jumps = false;
  EmitCheckTF = CheckTF;
  SSANodeMultiplier = 24;

  // Prepare restart via long jump in case branch encoding fails.
  // This uses UncheckedLongJump since we don't implement std::longjmp in WoA setups
  switch (static_cast<RestartOptions::Control>(FEXCore::UncheckedLongJump::SetJump(ThreadState->RestartJump))) {
  case RestartOptions::Control::Incoming:
    // Nothing
    break;
  case RestartOptions::Control::EnableFarARM64Jumps: RequiresFarARM64Jumps = true; break;
  case RestartOptions::Control::NeedsLargerJITSpace:
    // Get rid of the claimed buffer immediately, we can't fit in it at all.
    TempCodeBufferAllocator.UnclaimBuffer();
    SSANodeMultiplier *= 2;
    break;
  default: LOGMAN_MSG_A_FMT("Unhandled Arm64 restart condition!");
  }

  uint32_t SSACount = IR->GetSSACount();
  if (IR->GetHeader()->HasX87) {
    // Blocks with X87PC ops are emitted up to three times.
    SSACount *= 3;
  }
  JumpTargets.clear();
  CallReturnTargets.clear();
  PendingJumpThunks.clear();
#ifdef _WIN32
  PendingSuspendInterrupts.clear();
#endif
  PendingReturnLookups.clear();
  PendingIndirectSites.clear();
  PendingExitLinkLabel = {};
  PendingExitArmLabel = {};
  PendingExitLinkIndirectLabel = {};
  PendingGuestRIPLiterals.clear();
  X87PCWideBinops.clear();
  ColdCode = nullptr;
  CrossReferences.clear();
  CrossCallerOffsets.clear();
  JumpTargets.resize(IR->GetHeader()->BlockCount, {});
  Relocations.resize(PrevNumAllocations, FEXCore::CPU::Relocation::Default()); // Discard any relocations generated from a previous attempt

  CodeData.EntryPoints.clear();
  CodeData.HasECExit = false;
  // A restart can move the host code, so the offsets of a previous attempt are stale.
  DebugData->Subblocks.clear();
  DebugData->GuestOpcodes.clear();
  X87StackMapData.clear();
  X87StackMapCount = 0;
  X87StackMapOffset = 0;
  X87StackMapLast = {};
  X87StackMapLastUnknown = false;
  X87StackMapReduced = false;
  PendingVectorSize = 0;
  PendingVectorOffset = 0;
  SuspendSafePoints.clear();
  SuspendSafePointGuestOffsets.clear();
  CurrentDebugData = DebugData;
  CurrentBlockIsGuestBlock = false;
  CurrentBlockGuestEntryOffset = 0;
  // A restart inside a block with X87PC ops skips the reset at the end of that block.
  X87PCCopyStart = nullptr;

  // Fairly excessive buffer range to make sure we don't overflow
  // One page baseline, plus SSANodeMultipler bytes, plus another page for guard page.
  const uint32_t DesiredBufferRange = AlignUp(FEXCore::Utils::FEX_PAGE_SIZE * 2 + SSACount * SSANodeMultiplier, FEXCore::Utils::FEX_PAGE_SIZE);

  // JIT output is first written to a temporary buffer and later relocated to the CodeBuffer.
  // This minimizes lock contention of CodeBufferWriteMutex.
  auto TempCodeBufferInfo = TempCodeBufferAllocator.ReownOrClaimBufferWithSize(DesiredBufferRange);
  auto TempCodeBuffer = TempCodeBufferInfo.Ptr;
  const uint32_t UsableBufferRange = TempCodeBufferInfo.Size - FEXCore::Utils::FEX_PAGE_SIZE;

  SetBuffer(TempCodeBuffer, UsableBufferRange);

  ThreadState->JITGuardPage = reinterpret_cast<uintptr_t>(TempCodeBuffer) + UsableBufferRange;
  ThreadState->JITGuardOverflowArgument = FEXCore::ToUnderlying(RestartOptions::Control::NeedsLargerJITSpace);

  CodeData.BlockBegin = GetCursorAddress<uint8_t*>();
  LOGMAN_THROW_A_FMT(GetCursorOffset() == 0, "Needs to be zero");

  // Put the code header at the start of the data block.
  ARMEmitter::BackwardLabel JITCodeHeaderLabel {};
  (void)Bind(&JITCodeHeaderLabel);
  JITCodeHeader* CodeHeader = GetCursorAddress<JITCodeHeader*>();
  CursorIncrement(sizeof(JITCodeHeader));
  if (EntryHeaderLookup && NumPaddingWords == 0) {
    // ExitFunctionLink reads the instruction 8 bytes before a branch site to tell a call from a jump. Without the
    // entry's adr and str, a block whose code starts with its exit branch would have that read land before the
    // block, outside the code buffer for its first block. A zero word keeps it inside the block.
    dc32(0);
  }

  auto CodeBegin = GetCursorAddress<uint8_t*>();
  for (size_t i = 0; i < NumPaddingWords; ++i) {
    brk(0);
  }

  // AAPCS64
  // r30      = LR
  // r29      = FP
  // r19..r28 = Callee saved
  // r18      = Platform Register (Matters if we target Windows or iOS)
  // r16..r17 = Inter-procedure scratch
  //  r9..r15 = Temp
  //  r8      = Indirect Result
  //  r0...r7 = Parameter/Results
  //
  //  FPRS:
  //  v8..v15 = (lower 64bits) Callee saved

  // Our allocation:
  // X0 = ThreadState
  // X1 = MemBase
  //
  // X1-X3 = Temp
  // X4-r18 = RA

  SpillSlots = IR->SpillSlots();

  PendingTargetLabel = nullptr;
  PendingCallReturnTargetLabel = nullptr;

  for (auto [BlockNode, BlockHeader] : IR->GetBlocks()) {
    auto BlockIROp = BlockHeader->CW<FEXCore::IR::IROp_CodeBlock>();
#if defined(ASSERTIONS_ENABLED) && ASSERTIONS_ENABLED
    LOGMAN_THROW_A_FMT(BlockIROp->Header.Op == IR::OP_CODEBLOCK, "IR type failed to be a code block");
#endif

    auto BlockStartHostCode = GetCursorAddress<uint8_t*>();
    {
      const auto Node = IR->GetID(BlockNode);
      const auto Target = &JumpTargets[BlockIROp->ID];

      // if there's a pending branch, and it is not fall-through
      if (PendingTargetLabel && PendingTargetLabel != Target) {
        if (PendingTargetLabel->Backward.Location && !PendingTargetInlinedCall) {
          EmitBackEdge(PendingTargetLabel);
        } else {
          b_OrRestart(PendingTargetLabel);
        }
        PendingTargetLabel = nullptr;
      }

      if (BlockIROp->EntryPoint) {
        uint64_t BlockStartRIP = Entry + BlockIROp->GuestEntryOffset;

        // GW2 on Mac (jdrly/gw2-on-mac#389), as Squark's FEX 0035 and MetalSharp's 0011: a call emitted earlier in this
        // unit returns here, and the callee's entry, or ExitFunctionEC for native code, polled the doorbell after it.
        // An entry no call named yet keeps its poll.
        const bool ReturnSite = CTX->Config.SkipReturnSiteSuspendCheck() && CallReturnTargets.contains(Node);
        const auto IsReturnTarget = CallReturnTargets.try_emplace(Node).first;
        if (PendingTargetLabel) {
          // If there is a fallthrough branch to this block, skip over the entrypoint code.
          b_OrRestart(Target);
        } else if (PendingCallReturnTargetLabel && PendingCallReturnTargetLabel != &IsReturnTarget->second) {
          // If we just emitted a call, but the block we're now emitting is not the return block so don't fallthrough.
          b_OrRestart(PendingCallReturnTargetLabel);
        }
        PendingCallReturnTargetLabel = nullptr;

        BindOrRestart(&IsReturnTarget->second);
        // For the entry point and the instruction before it, see HandleDroppedReturnTarget
        DebugData->GuestOpcodes.push_back({BlockIROp->GuestEntryOffset, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});
        RecordSuspendSafePoint(BlockIROp->GuestEntryOffset, false);
#ifdef FEX_RETURN_TARGETS
        // Links and lookups skip this one, see SetReturnTargetDropped
        dc32(FEXCore::ArchHelpers::Arm64::RETURN_TARGET_INST);
        RecordSuspendSafePoint(BlockIROp->GuestEntryOffset, false);
#endif
        CodeData.EntryPoints.emplace(BlockStartRIP, GetCursorAddress<uint8_t*>());

        EmitEntryPoint(JITCodeHeaderLabel, CheckTF, !ReturnSite);
      }

      if (PendingCallReturnTargetLabel) {
        // If there is still a pending call return target, then the block we're emitting is not the return block so don't fallthrough.
        b_OrRestart(PendingCallReturnTargetLabel);
        PendingCallReturnTargetLabel = nullptr;
      }
      PendingTargetLabel = nullptr;

      BindOrRestart(Target);
      CurrentBlockIsGuestBlock = BlockIROp->GuestBlock;
      CurrentBlockGuestEntryOffset = BlockIROp->GuestEntryOffset;
      if (BlockIROp->GuestBlock) {
        RecordSuspendSafePoint(BlockIROp->GuestEntryOffset, true);
      }

      // GW2 on Mac (jdrly/gw2-on-mac#408): the header of a loop that contains an inlined call, whose callee's entry no
      // longer polls. It polls wherever the block is entered from, with a RIP entry of its own for the suspend's
      // context, even where the entry point above polled already.
      if (BlockIROp->SuspendCheck && !CTX->IsSuspendWithoutPollActive()) {
        DebugData->GuestOpcodes.push_back({BlockIROp->GuestEntryOffset, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});
        EmitSuspendInterruptCheck();
      }
    }

    // Reduced precision x87, see X87PCCopy.
    bool HasPrecisionControl = false;
    // The Precision24Wide copy is only needed for X87PCCheckLiveIns, which
    // is the first X87PC op if the block has it.
    bool HasLiveInCheck = false;
    if (IR->GetHeader()->HasX87) {
      for (auto [CodeNode, IROp] : IR->GetCode(BlockNode)) {
        switch (IROp->Op) {
        case IR::OP_X87PCCHECKLIVEINS: HasLiveInCheck = true; [[fallthrough]];
        case IR::OP_X87PCLOADLIVEIN:
        case IR::OP_X87PCSTORELIVEOUT:
        case IR::OP_X87PCFROMSINGLE:
        case IR::OP_X87PCTODOUBLE:
        case IR::OP_X87PCTOSINGLE:
        case IR::OP_X87PCBINOP:
        case IR::OP_X87PCSINGLECANDIDATE:
        case IR::OP_X87PCSINGLEEXACT:
        case IR::OP_X87PCSINGLESAME:
        case IR::OP_X87PCBINOPSPEC:
        case IR::OP_X87PCUNOP:
        case IR::OP_X87PCCMP: HasPrecisionControl = true; break;
        default: break;
        }
        if (HasPrecisionControl) {
          break;
        }
      }
    }

    // The check is tested with cbz, as NZCV holds guest flags. The 53-bit copy
    // follows without a taken branch and pays three instructions.
    ARMEmitter::ForwardLabel Precision24Code;
    ARMEmitter::ForwardLabel Precision24WideCode;
    ARMEmitter::ForwardLabel RepairCode;
    ARMEmitter::BackwardLabel RepairDone;
    X87PCWideLabel = &Precision24WideCode;
    X87PCRepairLabel = &RepairCode;
    X87PCRepairDoneLabel = &RepairDone;
    X87PCRepairMask = 0;
    // The start of each copy, and past X87PCCheckLiveIns in Precision24.
    ARMEmitter::BiDirectionalLabel CopyStart[4];
    X87PCAfterCheckLabel = &CopyStart[3];
    if (HasPrecisionControl) {
      ldrh(TMP1, STATE, offsetof(FEXCore::Core::CpuStateFrame, State.FCW));
      and_(ARMEmitter::Size::i32Bit, TMP1, TMP1, 0x300);
      cbz_OrRestart(ARMEmitter::Size::i32Bit, TMP1, &Precision24Code);
      X87PCBlockID = BlockIROp->ID;
    }

    // The guest instruction the block starts in, which is not the last one of
    // the copy before for the code of a copy up to its first GuestOpcode. A
    // block starts in the middle of an instruction after the ValidateCode of
    // full SMC checks, for one.
    const bool HasStartOpcode = !DebugData->GuestOpcodes.empty();
    const auto StartOpcode = HasStartOpcode ? DebugData->GuestOpcodes.back().GuestEntryOffset : 0;
    EmitX87PCCopy = X87PCCopy::Precision53;
    while (true) {
      if (HasPrecisionControl) {
        // The Precision24Wide copy jumps back to itself too. A live-in that
        // sent it there is often a loop invariant that stays double, like a
        // matrix element kept on the stack, and would fail the check again.
        auto Start = &CopyStart[static_cast<int>(EmitX87PCCopy)];
        BindOrRestart(Start);
        X87PCCopyStart = Start;
        if (EmitX87PCCopy != X87PCCopy::Precision53 && HasStartOpcode) {
          DebugData->GuestOpcodes.push_back({StartOpcode, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});
        }
        if (BlockIROp->GuestBlock) {
          RecordSuspendSafePoint(BlockIROp->GuestEntryOffset, true);
        }
      }

      for (auto [CodeNode, IROp] : IR->GetCode(BlockNode)) {
        switch (IROp->Op) {
#define REGISTER_OP(op, x) \
  case FEXCore::IR::IROps::OP_##op: Op_##x(IROp, CodeNode); break

#define IROP_DISPATCH_DISPATCH
#include <FEXCore/IR/IRDefines_Dispatch.inc>
#undef REGISTER_OP

        default: Op_Unhandled(IROp, CodeNode); break;
        }
      }

      if (!HasPrecisionControl || EmitX87PCCopy == X87PCCopy::Precision24Wide || (EmitX87PCCopy == X87PCCopy::Precision24 && !HasLiveInCheck)) {
        break;
      }

      // Another copy follows, so the branches that this one left pending
      // can't fall through.
      if (PendingTargetLabel) {
        if (PendingTargetLabel->Backward.Location && !PendingTargetInlinedCall) {
          EmitBackEdge(PendingTargetLabel);
        } else {
          b_OrRestart(PendingTargetLabel);
        }
        PendingTargetLabel = nullptr;
      }
      if (PendingCallReturnTargetLabel) {
        b_OrRestart(PendingCallReturnTargetLabel);
        PendingCallReturnTargetLabel = nullptr;
      }

      if (EmitX87PCCopy == X87PCCopy::Precision53) {
        BindOrRestart(&Precision24Code);
        EmitX87PCCopy = X87PCCopy::Precision24;
      } else {
        if (X87PCRepairMask) {
          EmitX87PCRepair();
        }
        // Entered from X87PCCheckLiveIns in the Precision24 copy.
        BindOrRestart(&Precision24WideCode);
        EmitX87PCCopy = X87PCCopy::Precision24Wide;
      }
    }
    EmitX87PCCopy = X87PCCopy::Precision53;
    if (HasPrecisionControl) {
      // The labels are local to this block. A pending jump to one of them
      // can't fall through to the next block anyway.
      if (PendingTargetLabel >= &CopyStart[0] && PendingTargetLabel <= &CopyStart[3]) {
        EmitBackEdge(PendingTargetLabel);
        PendingTargetLabel = nullptr;
      }
      X87PCCopyStart = nullptr;
    }

    DebugData->Subblocks.push_back({static_cast<uint32_t>(BlockStartHostCode - CodeData.BlockBegin),
                                    static_cast<uint32_t>(GetCursorAddress<uint8_t*>() - BlockStartHostCode)});
  }

  // Make sure last branch is generated. It certainly can't be eliminated here.
  if (PendingTargetLabel) {
    if (PendingTargetLabel->Backward.Location && !PendingTargetInlinedCall) {
      EmitBackEdge(PendingTargetLabel);
    } else {
      b_OrRestart(PendingTargetLabel);
    }
  }
  PendingTargetLabel = nullptr;

  const uint64_t SubblocksEndOffset = static_cast<uint64_t>(GetCursorAddress<uint8_t*>() - CodeData.BlockBegin);

  if (CurrentCodeBuffer->Slab) {
    Align(16);
    ColdCode = GetCursorAddress<uint8_t*>();
  }

  // Out of the way of the blocks, as they are rarely taken.
  EmitX87PCWideBinops();
  EmitSuspendInterrupts();

  // GW2 on Mac (jdrly/gw2-on-mac#343): the L1 lookups of the unit's returns, for when the call-ret stack prediction
  // misses (BranchOps.cpp, ExitFunction): the instructions that otherwise follow the compare, ending in the same ret.
  // Each gets a RIP entry with its return's guest offset, so a host PC in it maps to that return as it did inline, and
  // the code after the last one goes back to the unit's last guest offset, as it was without them.
  const int64_t UnitLastGuestOffset = DebugData->GuestOpcodes.empty() ? 0 : DebugData->GuestOpcodes.back().GuestEntryOffset;
  for (auto& Lookup : PendingReturnLookups) {
    ARMEmitter::ForwardLabel l_Found;
    BindOrRestart(&Lookup.Label);
    DebugData->GuestOpcodes.push_back({Lookup.GuestEntryOffset, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});
    if (CTX->AnyInliningEnabled()) {
      // GW2 on Mac (jdrly/gw2-on-mac#408): the popped entry isn't the one this return goes to, so it goes back on the
      // call-return stack. An inlined call pushes none, and a thread that left its unit inside the callee, for an
      // exception or a suspend, returns from the callee's own unit and would otherwise pop its caller's entry, and
      // every return after it would miss too.
      sub(ARMEmitter::Size::i64Bit, REG_CALLRET_SP.R(), REG_CALLRET_SP.R(), 0x10);
    }
    LoadL1SetAddress(TMP1, TMP2, Lookup.RipReg.X());
    ldp<ARMEmitter::IndexType::OFFSET>(TMP2, TMP1, TMP1, 0);
    sub(TMP1, TMP1, Lookup.RipReg.X());
    (void)cbz(ARMEmitter::Size::i64Bit, TMP1, &l_Found);
    ldr(TMP2, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTop));
    str(Lookup.RipReg.X(), STATE, offsetof(FEXCore::Core::CpuStateFrame, State.rip));
    (void)Bind(&l_Found);
    ret(TMP2);
  }
  if (!PendingReturnLookups.empty()) {
    DebugData->GuestOpcodes.push_back({UnitLastGuestOffset, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});
  }

  // Start of stub regions that interleave executable instructions with literal metadata (PendingIndirectSites
  // and PendingJumpThunks); StartSuspendXOL scans forward to each stub's terminating branch so it never crosses
  // into IndirectArmData or ExitFunctionLinkData.
  const uint64_t JumpThunksBeginOffset = static_cast<uint64_t>(GetCursorAddress<uint8_t*>() - CodeData.BlockBegin);

  // GW2 on Mac (jdrly/gw2-on-mac#394): out-of-line L1 lookups, arm stubs, metadata and jump thunks for
  // FEX_INDIRECTCALLCACHE. Placed before PendingJumpThunks so the site's ldr and cbnz stay within +/-1 MB.
  for (auto& Site : PendingIndirectSites) {
    ARMEmitter::ForwardLabel l_Found;
    const uint64_t LookupAddress = GetCursorAddress<uint64_t>();
    BindOrRestart(&Site.LookupLabel);
    DebugData->GuestOpcodes.push_back({Site.GuestEntryOffset, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});

    // Starts as `b ArmLabel`; ExitFunctionArm patches this single instruction to `nop` (B -> NOP, CMODX-safe).
    b_OrRestart(&Site.ArmLabel);

    LoadL1SetAddress(TMP1, TMP2, Site.RipReg.X());
    ldp<ARMEmitter::IndexType::OFFSET>(TMP2, TMP1, TMP1, 0);
    sub(TMP1, TMP1, Site.RipReg.X());
    (void)cbz(ARMEmitter::Size::i64Bit, TMP1, &l_Found);
    ldr(TMP2, STATE, offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTop));
    str(Site.RipReg.X(), STATE, offsetof(FEXCore::Core::CpuStateFrame, State.rip));
    (void)Bind(&l_Found);
    if (Site.IsCall) {
      if (Site.CallReturnTarget) {
        ARMEmitter::ForwardLabel l_MissReturn;
        (void)adr(TMP1, &l_MissReturn);
        stp<ARMEmitter::IndexType::PRE>(Site.CallReturnAddressReg, TMP1, REG_CALLRET_SP, -0x10);
        blr(TMP2);
        (void)Bind(&l_MissReturn);
        b_OrRestart(Site.CallReturnTarget);
      } else {
        PushUnknownCallReturn();
        br(TMP2);
      }
    } else {
      br(TMP2);
    }

    // Arm stub: store target RIP, push call-return stack entry if call, then call ExitFunctionArmer.
    // Pad before ArmLabel if needed so IndirectArmData (4 bytes) sits at 0 mod 8, IndirectJmpThunk (20 bytes)
    // starts at 4 mod 8, and ExitFunctionLinkData starts at 0 mod 8.
    const size_t ArmStubSize = !Site.IsCall ? 12 : Site.CallReturnTarget ? 20 : CTX->AnyInliningEnabled() ? 12 : 16;
    if (((GetCursorOffset() + ArmStubSize) & 7) != 0) {
      nop();
    }
    BindOrRestart(&Site.ArmLabel);
    str(Site.RipReg.X(), STATE, offsetof(FEXCore::Core::CpuStateFrame, State.rip));
    if (Site.IsCall) {
      if (Site.CallReturnTarget) {
        LOGMAN_THROW_A_FMT(Site.CallReturnTarget->Backward.Location != nullptr, "Indirect call return target wasn't bound");
        adr_OrRestart(TMP1, Site.CallReturnTarget);
        stp<ARMEmitter::IndexType::PRE>(Site.CallReturnAddressReg, TMP1, REG_CALLRET_SP, -0x10);
      } else {
        PushUnknownCallReturn();
      }
    }
    ldr(TMP1, &PendingExitArmLabel);
    blr(TMP1);

    LOGMAN_THROW_A_FMT((GetCursorOffset() & 7) == 0, "IndirectArmData must be 8-byte aligned");
    const uint64_t ArmDataAddress = GetCursorAddress<uint64_t>();
    dc32(static_cast<uint32_t>(static_cast<int32_t>(LookupAddress - ArmDataAddress)));

    ARMEmitter::ForwardLabel l_DoLink;
    ARMEmitter::ForwardLabel l_HostCode;
    const uint64_t ThunkAddress = GetCursorAddress<uint64_t>();
    BindOrRestart(&Site.ThunkLabel);
    // 20-byte CMODX-safe thunk: far linking patches `b l_DoLink` (+0x00) to `nop`, delinking restores `b +12`.
    b_OrRestart(&l_DoLink);
    ldr(TMP1, &l_HostCode);
    br(TMP1);
    BindOrRestart(&l_DoLink);
    ldr(TMP1, &PendingExitLinkIndirectLabel);
    blr(TMP1);

    LOGMAN_THROW_A_FMT((GetCursorOffset() & 7) == 0, "Indirect ExitFunctionLinkData must be 8-byte aligned");
    // ExitFunctionLinkData struct (GuestRIP starts at IndirectUnarmedGuestRIP until armed; no guest RIP relocation).
    BindOrRestart(&l_HostCode);
    dc64(0); // HostCode
    BindOrRestart(&Site.GuestRIPLabel);
    dc64(IndirectUnarmedGuestRIP);                      // GuestRIP
    EmitCallerOffset(Site.CallerAddress, ThunkAddress); // CallerOffset
  }
  if (!PendingIndirectSites.empty()) {
    DebugData->GuestOpcodes.push_back({UnitLastGuestOffset, GetCursorAddress<uint8_t*>() - CodeData.BlockBegin});
  }

  for (auto& PendingJumpThunk : PendingJumpThunks) {
    // Align as 64-bit atomics are used on the HostCode field.
    Align(8);

    ARMEmitter::ForwardLabel l_DoLink;
    uint64_t ThunkAddress = GetCursorAddress<uint64_t>();
    BindOrRestart(&PendingJumpThunk.Label);
    b_OrRestart(&l_DoLink);
    br(TMP1);
    BindOrRestart(&l_DoLink);
    ldr(TMP1, &PendingExitLinkLabel);
    blr(TMP1);

    // This is a ExitFunctionLinkData struct
    dc64(0); // HostCode
    if (PendingJumpThunk.PatchSiteAddress) {
      // GuestRIP with an extra step
      PlaceNamedSymbolLiteral(
        InsertGuestPatchableRIPLiteral(PendingJumpThunk.GuestRIP, PendingJumpThunk.PatchSiteAddress, PendingJumpThunk.PatchSiteSize));
    } else {
      PlaceNamedSymbolLiteral(InsertGuestRIPLiteral(PendingJumpThunk.GuestRIP)); // GuestRIP
    }
    EmitCallerOffset(PendingJumpThunk.CallerAddress, ThunkAddress); // CallerOffset
  }

  const uint64_t ExecCodeEndOffset = static_cast<uint64_t>(GetCursorAddress<uint8_t*>() - CodeData.BlockBegin);

  BindOrRestart(&PendingExitLinkLabel);
  PlaceNamedSymbolLiteral(InsertNamedSymbolLiteral(RelocNamedSymbolLiteral::NamedSymbol::SYMBOL_LITERAL_EXITFUNCTION_LINKER));

  if (!PendingIndirectSites.empty()) {
    Align(8);
    BindOrRestart(&PendingExitArmLabel);
    PlaceNamedSymbolLiteral(InsertNamedSymbolLiteral(RelocNamedSymbolLiteral::NamedSymbol::SYMBOL_LITERAL_EXITFUNCTION_ARMER));
    BindOrRestart(&PendingExitLinkIndirectLabel);
    PlaceNamedSymbolLiteral(InsertNamedSymbolLiteral(RelocNamedSymbolLiteral::NamedSymbol::SYMBOL_LITERAL_EXITFUNCTION_LINKER_INDIRECT));
  }

  // GW2 on Mac (jdrly/gw2-on-mac#391): the guest addresses InsertGuestRIPMove loads with ldr, each with the relocation
  // its move would have had. One out of ldr's 1 MB reach restarts the unit with far jumps, which keeps the moves. The
  // labels stay in PendingGuestRIPLiterals, which the restart clears, since the long jump skips local destructors.
  if (!PendingGuestRIPLiterals.empty()) {
    Align(8);
    for (auto& [GuestRIP, Label] : PendingGuestRIPLiterals) {
      BindOrRestart(&Label);
      auto Lit = InsertGuestRIPLiteral(GuestRIP);
      Lit.MoveABI.Header.Offset = GetCursorOffset();
      dc64(GuestRIP);
      Relocations.emplace_back(Lit.MoveABI);
    }
  }

  // CodeSize not including the header or tail data.
  const uint64_t CodeOnlySize = GetCursorAddress<uint8_t*>() - CodeBegin;

  // With a HotColdSlab the offsets in the tail go on from the hot code to the cold code as they do here, and the tail
  // goes to the slab's metadata, behind this.
  HotColdSlab::Unit SlabUnit {};
  if (ColdCode) {
    Align(16);
    SlabUnit.HotSize = ColdCode - CodeData.BlockBegin;
    SlabUnit.ColdSize = GetCursorAddress<uint8_t*>() - ColdCode;
    CursorIncrement(sizeof(SlabUnit));
  }

  // Add the JitCodeTail (written later)
  Align(alignof(JITCodeTail));
  const auto JITBlockTailLocation = GetCursorAddress<uint8_t*>();
  CodeHeader->OffsetToBlockTail = JITBlockTailLocation - CodeData.BlockBegin;

  JITCodeTail JITBlockTail {
    .RIP = Entry,
    .GuestSize = Size,
    .SpinLockFutex = 0,
    .SingleInst = SingleInst,
  };

  // Entries that live after the JITCodeTail.
  // These entries correlate JIT code regions with guest RIP regions.
  // Using these entries FEX is able to reconstruct the guest RIP accurately when an instruction cause a signal fault.
  // Packed using two variable length integer entries to ensure the size isn't too large.
  // These smaller sizes means that each entry is relative to each other instead of absolute offset from the start of the JIT block.
  // When reconstructing the RIP, each entry must be walked linearly and accumulated with the previous entries.
  // This is a trade-off between compression inside the JIT code space and execution time when reconstruction the RIP.
  // RIP reconstruction when faulting is less likely so we are requiring the accumulation.
  //
  // struct {
  //   // The Host PC offset from the previous entry.
  //   FEXCore::Utils::vl64 HostPCOffset;
  //   // How much to offset the RIP from the previous entry.
  //   FEXCore::Utils::vl64 GuestRIPOffset;
  // };

  const auto JITRIPEntriesBegin = JITBlockTailLocation + sizeof(JITBlockTail);
  auto JITRIPEntriesLocation = JITRIPEntriesBegin;

  {
    // Store the RIP entries.
    JITBlockTail.NumberOfRIPEntries = DebugData->GuestOpcodes.size();
    JITBlockTail.OffsetToRIPEntries = JITRIPEntriesBegin - JITBlockTailLocation;
    int64_t CurrentRIPOffset = 0;
    uint64_t CurrentPCOffset = 0;

    for (size_t i = 0; i < DebugData->GuestOpcodes.size(); i++) {
      const auto& GuestOpcode = DebugData->GuestOpcodes[i];
      int64_t HostPCOffset = GuestOpcode.HostEntryOffset - CurrentPCOffset;
      int64_t GuestRIPOffset = GuestOpcode.GuestEntryOffset - CurrentRIPOffset;

      JITRIPEntriesLocation += FEXCore::Utils::vl64pair::Encode(JITRIPEntriesLocation, HostPCOffset, GuestRIPOffset);

      CurrentPCOffset = GuestOpcode.HostEntryOffset;
      CurrentRIPOffset = GuestOpcode.GuestEntryOffset;
    }
  }

  const size_t RIPEntriesSize = JITRIPEntriesLocation - JITRIPEntriesBegin;

  if (PendingVectorSize) {
    JITBlockTail.HasPendingVectors = true;
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, SpillSlots);
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, PendingVectorSize);
    memcpy(JITRIPEntriesLocation, PendingVectorData.data(), PendingVectorSize);
    JITRIPEntriesLocation += PendingVectorSize;
  }

  if (X87StackMapCount) {
    JITBlockTail.HasX87StackMap = true;
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, X87StackMapCount);
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, SpillSlots);
    *JITRIPEntriesLocation++ = X87StackMapReduced;
    memcpy(JITRIPEntriesLocation, X87StackMapData.data(), X87StackMapData.size());
    JITRIPEntriesLocation += X87StackMapData.size();
  }

  if (CTX->IsSuspendWithoutPollActive()) {
    JITBlockTail.HasSuspendSafePoints = true;
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, ExecCodeEndOffset >> 2);
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, SubblocksEndOffset >> 2);
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, JumpThunksBeginOffset >> 2);
    JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, SuspendSafePoints.size());
    uint32_t PrevOffset = 0;
    for (uint32_t InstOffset : SuspendSafePoints) {
      JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, InstOffset - PrevOffset);
      PrevOffset = InstOffset;
    }
    int64_t PrevGuestOffset = 0;
    for (int64_t GuestOffset : SuspendSafePointGuestOffsets) {
      JITRIPEntriesLocation += FEXCore::Utils::vl64::Encode(JITRIPEntriesLocation, GuestOffset - PrevGuestOffset);
      PrevGuestOffset = GuestOffset;
    }
  }

  SetCursorOffset(JITRIPEntriesLocation - CodeData.BlockBegin);
  // Make sure code is 16B aligned on the tail.
  // Can't use Align16B here as vl64pair can cause non-4byte alignment.
  Align(16);

  // Beginning of emission is guaranteed to be offset zero. So the code data size is just the current cursor offset.
  CodeData.Size = GetCursorOffset();

  // Finalize and write block tail data
  JITBlockTail.Size = CodeData.Size;
  {
    memcpy(JITBlockTailLocation, &JITBlockTail, sizeof(JITBlockTail));
    SetCursorOffset(JITBlockTailLocation - CodeData.BlockBegin + offsetof(JITCodeTail, RIP));
    PlaceNamedSymbolLiteral(InsertGuestRIPLiteral(JITBlockTail.RIP));

    // Emitter buffer is no longer used, guard against misuse by setting to nullptr.
    SetBuffer(nullptr, 0);
  }

  // Migrate the compile output from temporary storage to the actual CodeBuffer.
  uint8_t* ColdBegin {};
  {
    LOGMAN_THROW_A_FMT(CodeData.Size % 16 == 0, "Needs to be 16B aligned!");

    uint8_t* Destination {};
    if (ColdCode) {
      const uint32_t CodeSize = SlabUnit.HotSize + SlabUnit.ColdSize;
      SlabUnit.MetadataSize = CodeData.Size - CodeSize;
      const auto Allocated = AllocateInSlab(SlabUnit.HotSize, SlabUnit.ColdSize, SlabUnit.MetadataSize);
      Destination = Allocated.Hot;
      ColdBegin = Allocated.Cold;
      MoveCrossReferences(ColdBegin - (Destination + SlabUnit.HotSize));

      SlabUnit.ColdBegin = ColdBegin - CurrentCodeBuffer->GetBufferBase();
      memcpy(TempCodeBuffer + CodeSize, &SlabUnit, sizeof(SlabUnit));
      memcpy(Allocated.Metadata, TempCodeBuffer + CodeSize, SlabUnit.MetadataSize);
      CodeHeader->OffsetToBlockTail = Allocated.Metadata + sizeof(SlabUnit) - CurrentCodeBuffer->Slab->GetMetadataBase();
      // What is at BlockBegin
      CodeData.Size = SlabUnit.HotSize;
    } else {
      Destination = AllocateCodeBufferInSharedCache(CodeData.Size).BufferAllocationOffset;
    }
    // NOTE: 16-byte alignment of the new cursor offset must be preserved for block linking records
    LOGMAN_THROW_A_FMT((reinterpret_cast<uintptr_t>(Destination) % 16) == 0, "Allocated buffer wasn't 16B aligned?");

    // Adjust host addresses
    const auto Delta = Destination - CodeData.BlockBegin;
    CodeData.BlockBegin += Delta;
    for (auto& EntryPoint : CodeData.EntryPoints) {
      EntryPoint.second += Delta;
    }
    CodeBegin += Delta;
    CodeData.HostCodeOffset = CodeData.BlockBegin - CurrentCodeBuffer->GetBufferBase();

    // Copy over CodeBuffer contents
    FEXCore::Allocator::ScopedJITWrite JITWrite;
    memcpy(Destination, TempCodeBuffer, CodeData.Size);
    if (ColdCode) {
      memcpy(ColdBegin, ColdCode, SlabUnit.ColdSize);
    }
  }

  if (TrackBlockStarts) {
    // Before the block can be reached: a fault or suspend in it looks it up by host PC
    CurrentCodeBuffer->RegisterBlock(CodeData.BlockBegin);
  }

  if (BlockMap::Enabled()) {
    // The RIP entries are read from the temporary buffer, so before it is given up
    const BlockMap::JITBlock Block {
      .LifetimeID = CurrentCodeBuffer->GetBlockMapLifetime(),
      .BlockBegin = CodeData.BlockBegin,
      .GuestRIP = Entry,
      .SubblocksEnd = SubblocksEndOffset,
      .JumpThunksBegin = JumpThunksBeginOffset,
      .ExecCodeEnd = ExecCodeEndOffset,
      .Copied = false,
      .NumberOfRIPEntries = JITBlockTail.NumberOfRIPEntries,
      .RIPEntries = {JITRIPEntriesBegin, RIPEntriesSize},
    };
    if (ColdCode) {
      AppendSplitBlock(Block, DebugData->GuestOpcodes, SlabUnit.HotSize, ColdBegin);
    } else {
      BlockMap::AppendBlock(Block);
    }
  }

  TempCodeBufferAllocator.DelayedDisownBuffer();

  const size_t ColdCodeSize = SlabUnit.ColdSize;
  const size_t MainCodeSize = ColdCode ? CodeData.BlockBegin + CodeData.Size - CodeBegin : CodeOnlySize;
  ClearICache(CodeBegin, MainCodeSize);
  if (ColdCode) {
    ClearICache(ColdBegin, ColdCodeSize);
  }
  CurrentDebugData = nullptr;

#ifdef VIXL_DISASSEMBLER
  if (Disassemble() & FEXCore::Config::Disassemble::STATS) {
    auto HeaderOp = IR->GetHeader();
    LOGMAN_THROW_A_FMT(HeaderOp->Header.Op == IR::OP_IRHEADER, "First op wasn't IRHeader");

    LogMan::Msg::IFmt("RIP: 0x{:x}", Entry);
    LogMan::Msg::IFmt("Guest Code instructions: {}", HeaderOp->NumHostInstructions);
    LogMan::Msg::IFmt("Host Code instructions: {}", CodeOnlySize >> 2);
    LogMan::Msg::IFmt("Blow-up Amt: {}x", double(CodeOnlySize >> 2) / double(HeaderOp->NumHostInstructions));
    LogMan::Msg::IFmt("Tail: {} bytes, RIP entries: {}, X87StackMap entries: {} in {} bytes",
                      JITBlockTail.Size - CodeOnlySize - sizeof(JITCodeHeader), DebugData->GuestOpcodes.size(), X87StackMapCount,
                      X87StackMapData.size());
  }

  if (Disassemble() & FEXCore::Config::Disassemble::BLOCKS) {
    const auto DisassembleRange = [this](const uint8_t* Begin, size_t Size) {
      const auto DisasmBegin = reinterpret_cast<const vixl::aarch64::Instruction*>(Begin);
      const auto DisasmEnd = reinterpret_cast<const vixl::aarch64::Instruction*>(Begin + Size);
      for (auto PCToDecode = DisasmBegin; PCToDecode < DisasmEnd; PCToDecode += 4) {
        DisasmDecoder->Decode(PCToDecode);
        auto Output = Disasm->GetOutput();
        LogMan::Msg::IFmt("{}", Output);
      }
    };
    LogMan::Msg::IFmt("Disassemble Begin");
    DisassembleRange(CodeBegin, MainCodeSize);
    DisassembleRange(ColdBegin, ColdCodeSize);
    LogMan::Msg::IFmt("Disassemble End");
  }
#endif

  DebugData->HostCodeSize = CodeData.Size;
  DebugData->Relocations = &Relocations;

  this->IR = nullptr;

  return std::move(CodeData);
}

// The size of the Count RIP entries at the start of Data, or nullopt when one of them ends outside of Data or lies
// outside of the CodeSize bytes from the block's header.
static std::optional<size_t> ValidateRIPEntries(std::span<const uint8_t> Data, uint32_t Count, uint64_t CodeSize) {
  size_t Size {};
  uint64_t HostOffset {};
  for (uint32_t i = 0; i < Count; ++i) {
    // Decodes from a copy, as a vl64pair can read past its first byte before its size is known
    uint8_t Bytes[17] {};
    memcpy(Bytes, Data.data() + Size, std::min(sizeof(Bytes), Data.size() - Size));
    const auto Entry = FEXCore::Utils::vl64pair::Decode(Bytes);
    if (Entry.Size > Data.size() - Size || Entry.IntegerARMPC > CodeSize - HostOffset) {
      return std::nullopt;
    }
    Size += Entry.Size;
    HostOffset += Entry.IntegerARMPC;
  }
  return Size;
}

static void AppendCopiedBlock(uint32_t LifetimeID, const uint8_t* BlockBegin, size_t Size) {
  CPUBackend::JITCodeHeader Header;
  CPUBackend::JITCodeTail Tail;
  if (Size < sizeof(Header)) {
    return;
  }
  memcpy(&Header, BlockBegin, sizeof(Header));
  const uint64_t TailOffset = Header.OffsetToBlockTail;
  if (TailOffset + sizeof(Tail) > Size) {
    return;
  }
  memcpy(&Tail, BlockBegin + TailOffset, sizeof(Tail));

  // The cache doesn't store where the block's parts end, so all three offsets are the end of its code and literals
  BlockMap::JITBlock Block {
    .LifetimeID = LifetimeID,
    .BlockBegin = BlockBegin,
    .GuestRIP = Tail.RIP,
    .SubblocksEnd = TailOffset,
    .JumpThunksBegin = TailOffset,
    .ExecCodeEnd = TailOffset,
    .Copied = true,
    .NumberOfRIPEntries = 0,
    .RIPEntries = {},
  };
  const uint64_t EntriesOffset = TailOffset + Tail.OffsetToRIPEntries;
  if (Tail.OffsetToRIPEntries >= sizeof(Tail) && EntriesOffset <= Size) {
    const std::span<const uint8_t> Entries {BlockBegin + EntriesOffset, Size - EntriesOffset};
    if (const auto EntriesSize = ValidateRIPEntries(Entries, Tail.NumberOfRIPEntries, TailOffset)) {
      Block.NumberOfRIPEntries = Tail.NumberOfRIPEntries;
      Block.RIPEntries = Entries.first(*EntriesSize);
    }
  }
  BlockMap::AppendBlock(Block);
}

CPUBackend::CompiledCode Arm64JITCore::LoadCachedCode(std::span<const uint8_t> HostBytes) {
  // we stored it aligned, better still be?
  LOGMAN_THROW_A_FMT(HostBytes.size() % 16 == 0, "Needs to be 16B aligned!");
  auto AllocatedInfo = AllocateCodeBufferInSharedCache(HostBytes.size());
  LOGMAN_THROW_A_FMT(!CurrentCodeBuffer->Slab, "Cached code is in one piece, see ContextImpl::InitCore");

  uint8_t* Dest = AllocatedInfo.BufferAllocationOffset;
  {
    FEXCore::Allocator::ScopedJITWrite JITWrite;
    memcpy(Dest, HostBytes.data(), HostBytes.size());
  }
  ClearICache(Dest, HostBytes.size());
  if (TrackBlockStarts) {
    CurrentCodeBuffer->RegisterBlock(Dest);
  }
  if (BlockMap::Enabled()) {
    AppendCopiedBlock(CurrentCodeBuffer->GetBlockMapLifetime(), Dest, HostBytes.size());
  }

  CPUBackend::CompiledCode Result;
  Result.BlockBegin = Dest;
  Result.Size = HostBytes.size();
  Result.HostCodeOffset = Dest - CurrentCodeBuffer->GetBufferBase();
  return Result;
}

void Arm64JITCore::ResetStack() {
  if (SpillSlots == 0) {
    return;
  }

  const auto TotalSpillSlotsSize = SpillSlots * MaxSpillSlotSize;

  if (ARMEmitter::IsImmAddSub(TotalSpillSlotsSize)) {
    add(ARMEmitter::Size::i64Bit, ARMEmitter::Reg::rsp, ARMEmitter::Reg::rsp, TotalSpillSlotsSize);
  } else {
    // Too big to fit in a 12bit immediate
    LoadConstant(ARMEmitter::Size::i64Bit, TMP1, TotalSpillSlotsSize);
    add(ARMEmitter::Size::i64Bit, ARMEmitter::XReg::rsp, ARMEmitter::XReg::rsp, TMP1, ARMEmitter::ExtendedType::LSL_64, 0);
  }
}

fextl::unique_ptr<CPUBackend> CreateArm64JITCore(FEXCore::Context::ContextImpl* ctx, FEXCore::Core::InternalThreadState* Thread) {
  return fextl::make_unique<Arm64JITCore>(ctx, Thread);
}

} // namespace FEXCore::CPU
