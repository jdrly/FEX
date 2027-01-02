// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#698: what the API tests that compile guest code give a FEXCore context.
#pragma once

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/HLE/SyscallHandler.h>

#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <functional>
#include <optional>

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

// Lets the JIT call C++ when VIXL's simulator runs its code. Without the simulator those indirect calls
// are emitted as nothing, so native arm64 has to keep the option's default.
inline void EnableSimulatorRuntimeCalls() {
#ifdef VIXL_SIMULATOR
  FEXCore::Config::Set(FEXCore::Config::CONFIG_DISABLE_VIXL_INDIRECT_RUNTIME_CALLS, "0");
#endif
}

// Points the thread's GDT and LDT at Gdt, whose user CS becomes a flat 64-bit code segment.
inline void Init64BitGDT(FEXCore::Core::CPUState& State, FEXCore::Core::CPUState::gdt_segment (&Gdt)[32]) {
  State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = &Gdt[0];
  State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = &Gdt[0];
  State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
  auto* GDT = FEXCore::Core::CPUState::GetSegmentFromIndex(State, State.cs_idx);
  FEXCore::Core::CPUState::SetGDTBase(GDT, 0);
  FEXCore::Core::CPUState::SetGDTLimit(GDT, 0xF'FFFFU);
  GDT->L = 1;
  GDT->D = 0;
}

// Runs Work and gives the address of the memory fault that ended it, if one did
inline std::optional<uint64_t> CatchFault(const std::function<void()>& Work) {
  static sigjmp_buf FaultJump;
  static void* volatile FaultAddress;

  struct sigaction Action {}, Old {};
  Action.sa_sigaction = [](int, siginfo_t* Info, void*) {
    FaultAddress = Info->si_addr;
    siglongjmp(FaultJump, 1);
  };
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &Old);
  std::optional<uint64_t> Result;
  if (sigsetjmp(FaultJump, 1) == 0) {
    Work();
  } else {
    Result = reinterpret_cast<uint64_t>(FaultAddress);
  }
  sigaction(SIGSEGV, &Old, nullptr);
  return Result;
}
