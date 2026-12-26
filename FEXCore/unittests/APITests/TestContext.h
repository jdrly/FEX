// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#698: what the API tests that compile guest code give a FEXCore context.
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/HLE/SyscallHandler.h>

#include <cstdint>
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
