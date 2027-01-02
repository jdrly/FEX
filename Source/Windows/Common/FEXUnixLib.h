// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/EnumUtils.h>
#include "../UnixLib/FEXUnixLib.h"
#include "wine/unixlib.h"

namespace FEX::Windows::UnixLib {
extern decltype(__wine_unix_call_dispatcher) UnixCallDispatcher;
extern unixlib_handle_t UnixLibHandle;

inline NTSTATUS Call(FEXUnixLibFunctions code, void* args) {
  if (!UnixCallDispatcher) {
    return STATUS_NOT_SUPPORTED;
  }

  return UnixCallDispatcher(UnixLibHandle, FEXCore::ToUnderlying(code), args);
}

bool Init(HMODULE NtDll);
bool Available();

/**
 * @brief Tries to enable hardware TSO if supported.
 *
 * @return true if hardware TSO is supported and enabled.
 */
bool TryEnableHardwareTSO();

/**
 * @brief Checks whether the host can switch single threads to hardware TSO (macOS).
 *
 * @return true if the host implements the probe, the result is then in Args.
 */
bool ProbeHardwareTSO(FEXUnixLib_ProbeHardwareTSOArgs& Args);

/**
 * @brief Tries to enable kernel unaligned atomic handling if supported.
 *
 * @param Flags Which unaligned types to enable
 *
 * @return true if the flags were enabled
 */
bool SetKernelUnalignedAtomicControl(uint64_t Flags);

void VirtualTHPControl(const void* Ptr, size_t Size, FEXCore::Allocator::THPControl Control);

/**
 * @brief Whether Wine backs JIT code buffers with MAP_JIT memory (macOS).
 * The memory is per-thread W^X where the host supports that, otherwise writable and executable at once.
 * Only the modules enable it, through Allocator::EnableJITWriteProtect, so that tools linking this
 * file don't pull in the JIT allocator.
 */
bool JITWriteProtectSupported();

/**
 * @brief Switches the calling thread's access to JIT code memory between writable and executable.
 * Installed as FEXCore's JIT write-protect hook when Wine backs JIT code with MAP_JIT memory (macOS).
 * Does nothing on a host without per-thread W^X.
 */
void JITWriteProtect(bool Protect);
void VirtualName(const char* Name, const void* Ptr, size_t Size);

struct SHMSlotResult {
  void* SHMBase;
  uint32_t MappedSize;
};
SHMSlotResult AllocateSHMSlots(void* SHMBase, uint32_t MapSize, uint32_t MaxSize);
void DeleteSHMStatsFile();

void* MapFile(HANDLE FileHandle, uint64_t MapSize);

// Returns the process pid when unixlib is available.
// Or returns the process ID otherwise.
uint32_t GetPID();

// Returns true if the system supports CPU Index in TPIDRRO
bool SupportsTPIDRRO_CPU();

// Returns true if the system supports CPU Index in TPIDR, which is where macOS has it
bool SupportsTPIDR_CPU();

// FEX_SUSPENDWITHOUTPOLL (jdrly/gw2-on-mac#410): install the SIGUSR1 wrapper and register/unregister per-thread state.
bool InstallSuspendHandler(FEXUnixLib_SuspendProcessConfig* Config);
FEXUnixLib_SuspendThreadState* RegisterSuspendThread(const uint8_t* CpuArea);
void UnregisterSuspendThread(FEXUnixLib_SuspendThreadState* State, bool IsSelf);

// Apple hardware APFLG (jdrly/gw2-on-mac#397): checks whether the host is a macOS VM (kern.hv_vmm_present).
bool CheckAPFLGHost(FEXUnixLib_CheckAPFLGHostArgs& Args);

// FEX_BLOCKMAP_DIR: starts the block map (FEXCore/Utils/BlockMap.h) in a new file in Directory. Leaves it off, and no
// file behind, when that fails.
bool OpenBlockMap(const char* Directory);

} // namespace FEX::Windows::UnixLib
