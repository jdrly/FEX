// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>

enum class FEXUnixLibFunctions : uint32_t {
  SetHardwareTSOControl,
  SetKernelUnalignedAtomicControl,
  Madvise,
  SetVMAName,
  GetSHMStatsVMA,
  DeleteSHMStatsFile,
  MapFile,
  GetPID,
  CheckSupportsTPIDRRO_CPU,
  JITWriteProtectSupported,
  JITWriteProtect,
  ProbeHardwareTSO,
  InstallSuspendHandler,
  RegisterSuspendThread,
  CheckAPFLGHost,
  OpenBlockMap,
  GetBlockMapTicks,
  CheckSupportsTPIDR_CPU,
  MAX,
};

// Structures for passing arguments to unix library handlers.
// This must match between wow64, arm64ec, and Linux.
struct FEXUnixLib_SetHardwareTSOControlArgs {
  bool Enable;
};
static_assert(sizeof(FEXUnixLib_SetHardwareTSOControlArgs) == 1);

// These match the prctl flag values for PR_ARM64_SET_UNALIGN_ATOMIC
static constexpr uint64_t FEX_UNALIGN_ATOMIC_EMULATE = 1ULL << 0;
static constexpr uint64_t FEX_UNALIGN_ATOMIC_BACKPATCH = 1ULL << 1;
static constexpr uint64_t FEX_UNALIGN_ATOMIC_STRICT_SPLIT_LOCKS = 1ULL << 2;

struct FEXUnixLib_SetKernelUnalignedAtomicControl {
  uint64_t Flags;
};
static_assert(sizeof(FEXUnixLib_SetKernelUnalignedAtomicControl) == 8);

struct FEXUnixLib_Madvise {
  const void* Addr;
  size_t Size;
  int32_t Advise;
  uint32_t pad;
};
static_assert(sizeof(FEXUnixLib_Madvise) == 24);

struct FEXUnixLib_SetVMAName {
  const void* Addr;
  size_t Size;
  const char* Name;
};
static_assert(sizeof(FEXUnixLib_SetVMAName) == 24);

struct FEXUnixLib_GetSHMStatsVMA {
  void* SHMBase;
  uint32_t MapSize;
  uint32_t MaxSize;
  // The reservation must start at or above this address
  uint64_t MinAddress;
};
static_assert(sizeof(FEXUnixLib_GetSHMStatsVMA) == 24);

struct FEXUnixLib_MapFile {
  int32_t FD;
  uint64_t MapSize;
  // The mapping must start at or above this address
  uint64_t MinAddress;
  void* Result;
};
static_assert(sizeof(FEXUnixLib_MapFile) == 32);

struct FEXUnixLib_GetPID {
  uint32_t Result;
};
static_assert(sizeof(FEXUnixLib_GetPID) == 4);

struct FEXUnixLib_CheckSupportsTPIDRRO_CPU {
  uint32_t Result;
};
static_assert(sizeof(FEXUnixLib_CheckSupportsTPIDRRO_CPU) == 4);

struct FEXUnixLib_JITWriteProtect {
  bool Protect;
};
static_assert(sizeof(FEXUnixLib_JITWriteProtect) == 1);

enum class FEXUnixLib_HardwareTSOProbeResult : uint32_t {
  // The trap works on this thread, Trap holds its number.
  Available,
  // FEX_HARDWARE_TSO is 0.
  Disabled,
  // FEX_HARDWARE_TSO has a value other than 0 or 1.
  InvalidValue,
  // The host has no thread_set_x86_64_compat, its stub has an unknown form, or the trap failed (usually because the
  // cross-architecture entitlement is missing).
  Unavailable,
};

struct FEXUnixLib_ProbeHardwareTSOArgs {
  // Out: the Mach trap number of thread_set_x86_64_compat, which PE code issues directly with svc #0x80 to switch
  // the calling thread.
  int64_t Trap;
  FEXUnixLib_HardwareTSOProbeResult Result;
  uint32_t pad;
};
static_assert(sizeof(FEXUnixLib_ProbeHardwareTSOArgs) == 16, "Must match between the PE and unix sides");

// FEX_SUSPENDWITHOUTPOLL (jdrly/gw2-on-mac#410): shared POD state between the ARM64EC PE module and FEXUnixLib's
// SIGUSR1 wrapper. Plain uint64_t fields accessed via __atomic_* so PE (llvm-mingw) and Unix (Apple clang) share
// identical layout.
struct FEXUnixLib_CodeRange {
  uint64_t Begin;
  uint64_t End;
};
static_assert(sizeof(FEXUnixLib_CodeRange) == 16);

struct FEXUnixLib_SuspendProcessConfig {
  static constexpr uint32_t MaxCodeRanges = 256;
  FEXUnixLib_CodeRange CodeRanges[MaxCodeRanges];
  uint64_t DispatcherJumpCheckBegin;
  uint64_t DispatcherJumpCheckEnd;
  uint64_t DispatcherRetCheckBegin;
  uint64_t DispatcherRetCheckEnd;
  uint64_t SuspendRedirectStub;
};
static_assert(sizeof(FEXUnixLib_SuspendProcessConfig) == 256 * 16 + 5 * 8);

struct FEXUnixLib_SuspendThreadState {
  // Pointer to this thread's CHPE_V2_CPU_AREA_INFO (InSimulation at +0x00, InSyscallCallback at +0x01,
  // SuspendDoorbell pointer at +0x20). Cleared on ThreadTerm before releasing the module reference.
  const uint8_t* CpuArea;
  // Written by SIGUSR1 when redirecting a JIT PC to SuspendRedirectStub, read by ResetToConsistentStateImpl.
  uint64_t InterruptedPC;
  // Per-thread scratch ContinueCheck window: if SIGUSR1 lands inside (Begin, End), rewind PC to Begin.
  uint64_t ScratchCheckBegin;
  uint64_t ScratchCheckEnd;
  // Atomic refcount shared between the PE module's FrontendThreadData and the Unix pthread_key destructor so
  // ThreadTerm(Self == false) never frees state out from under a target thread's SIGUSR1 handler.
  uint32_t RefCount;
  uint32_t Pad;
};
static_assert(sizeof(FEXUnixLib_SuspendThreadState) == 40);

struct FEXUnixLib_InstallSuspendHandlerArgs {
  FEXUnixLib_SuspendProcessConfig* Config;
};
static_assert(sizeof(FEXUnixLib_InstallSuspendHandlerArgs) == 8);

struct FEXUnixLib_RegisterSuspendThreadArgs {
  const uint8_t* CpuArea;
  FEXUnixLib_SuspendThreadState* State;
  uint32_t Unregister;
  uint32_t IsSelf;
};
static_assert(sizeof(FEXUnixLib_RegisterSuspendThreadArgs) == 24);

// Apple hardware APFLG (jdrly/gw2-on-mac#397): macOS Virtualization.framework does not preserve
// NZCV[27:26] across vCPU preemptions, while bare-metal Apple Silicon preserves them cleanly.
struct FEXUnixLib_CheckAPFLGHostArgs {
  // Out: non-zero when running inside a hypervisor VM (or if the sysctl probe failed).
  uint32_t InVM;
  // Out: non-zero when test-only env hook FEX_GW2_TEST_APFLG_IN_VM=1 overrides VM refusal.
  uint32_t AllowInVM;
};
static_assert(sizeof(FEXUnixLib_CheckAPFLGHostArgs) == 8);

// FEX_BLOCKMAP_DIR: creates and maps <Directory>/fex-blockmap-<pid>.bin, Capacity zeroed bytes. Its format is FEXCore's
// (FEXCore/Utils/BlockMap.h).
struct FEXUnixLib_OpenBlockMapArgs {
  const char* Directory;
  uint64_t Capacity;
  // The mapping must start at or above this address
  uint64_t MinAddress;
  void* Base;
  uint64_t StartTicks;
  uint32_t PID;
  uint32_t TimebaseNumer;
  uint32_t TimebaseDenom;
  uint32_t Pad;
};
static_assert(sizeof(FEXUnixLib_OpenBlockMapArgs) == 56);

struct FEXUnixLib_GetBlockMapTicksArgs {
  uint64_t Ticks;
};
static_assert(sizeof(FEXUnixLib_GetBlockMapTicksArgs) == 8);

// FEX_RDTSCP: whether macOS keeps the CPU index in TPIDR_EL0[11:0]
struct FEXUnixLib_CheckSupportsTPIDR_CPU {
  uint32_t Result;
};
static_assert(sizeof(FEXUnixLib_CheckSupportsTPIDR_CPU) == 4);
