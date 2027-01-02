// SPDX-License-Identifier: MIT
/*
$info$
tags: Bin|ARM64EC
desc: Implements the ARM64EC BT module API using FEXCore
$end_info$
*/

#include <FEXCore/fextl/fmt.h>
#include <FEXCore/fextl/vector.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/DiskCacheFileMapper.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/BlockMap.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/Threads.h>
#include <FEXCore/Utils/Profiler.h>
#include <FEXCore/Utils/SHMStats.h>
#include <FEXCore/Utils/EnumOperators.h>
#include <FEXCore/Utils/EnumUtils.h>
#include <FEXCore/Utils/FPState.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/TypeDefines.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include "Windows/Common/Allocator.h"
#include "Windows/Common/EnvironmentVariablesHandling.h"
#include "Windows/Common/FEXUnixLib.h"
#include "Windows/Common/HardwareTSO.h"
#include "Windows/Common/SuspendRelocator.h"
#include "Windows/Common/X87Context.h"
#include "Common/CallRetStack.h"
#include "Common/JITGuardPage.h"
#include "Common/Config.h"
#include "Common/Exception.h"
#include "Common/ImageTracker.h"
#include "Common/InvalidationTracker.h"
#include "Common/Threads.h"
#include "Common/OvercommitTracker.h"
#include "Common/Reservations.h"
#include "Common/TSOHandlerConfig.h"
#include "Common/UnalignedAccess.h"
#include "Common/CPUFeatures.h"
#include "Common/Logging.h"
#include "Common/Module.h"
#include "Common/CRT/CRT.h"
#include "Common/PortabilityInfo.h"
#include "Common/Handle.h"
#include "DummyHandlers.h"
#include "BTInterface.h"
#include "NativeLeaves.h"
#include "Windows/Common/SHMStats.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <type_traits>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <ntstatus.h>
#include <windef.h>
#include <winternl.h>
#include <winnt.h>
#include <wine/debug.h>

namespace Exception {
class ECSyscallHandler;
}

extern "C" {
extern IMAGE_DOS_HEADER __ImageBase; // Provided by the linker

extern void* ExitFunctionEC;
extern void* ExitFunctionECCounted;
extern void* ExitFunctionECSkipFPCR;
extern void* ExitFunctionECCountedSkipFPCR;
extern void* ExitFunctionECFrameDoorbell;
extern void* ExitFunctionECCountedFrameDoorbell;
extern void* ExitFunctionECSkipFPCRFrameDoorbell;
extern void* ExitFunctionECCountedSkipFPCRFrameDoorbell;
extern void* CheckCall;
extern void* ExitFunctionSuspendPoint;
extern void* ExitFunctionSuspendResumePoint;
extern void* SuspendRedirectStub;
extern void* DispatchJump;
extern void* RetToEntryThunk;
extern void* check_target_ec;
extern void* enter_jit_process_work;
extern void* ExitToX64;
extern void* enter_jit_tso_on;
extern void* BeginSimulation;
extern void* ModuleCodeEnd;
extern uint64_t SyscallTable[];
extern uint64_t SyscallTableEnd[];

void* X64ReturnInstr; // See Module.S
uintptr_t NtDllBase;

// Exports on ARM64EC point to x64 fast forward sequences to allow for redirecting to the JIT if functions are hotpatched. This LUT is from their addresses to the relative addresses of the native code exports.
uint32_t* NtDllRedirectionLUT;
uint32_t NtDllRedirectionLUTSize;

// Wine doesn't support issuing direct system calls with SVC, and like Windows it also doesn't have 'stable' syscall numbers
void* WineSyscallDispatcher;
uint64_t WineNtContinueSyscallId;
uint64_t WineNtAllocateVirtualMemoryExSyscallId;
uint64_t WineNtProtectVirtualMemorySyscallId;
uint64_t WineNtQueryVirtualMemorySyscallId;
uint64_t WineNtRaiseExceptionSyscallId;

NTSTATUS NtContinueNative(ARM64_NT_CONTEXT* NativeContext, BOOLEAN Alert);
NTSTATUS NtAllocateVirtualMemoryExNative(HANDLE, PVOID*, SIZE_T*, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
NTSTATUS NtProtectVirtualMemoryNative(HANDLE, PVOID*, SIZE_T*, ULONG, ULONG*);
NTSTATUS NtRaiseExceptionNative(EXCEPTION_RECORD*, ARM64_NT_CONTEXT*, BOOL);
static fextl::string AppConfigName {};

// Hardware TSO hooks, see Module.S
extern void* TSOSyscallDispatcher;
extern void* TSOUnixCallDispatcher;
void* TSOOrigSyscallDispatcher;
void* TSOOrigUnixCallDispatcher;

// The first word of the list Wine queues the cross-process work on, 0 when it is empty, see Module.S
static UINT NoCrossProcessWork {};
UINT* CrossProcessWorkFirst {&NoCrossProcessWork};
// Set while a thread processes the cross-process work, with ThreadCreationMutex held. Wine takes all items off the list before
// it passes the first one on, so an empty list alone doesn't tell that the code they are about is gone.
UINT CrossProcessWorkRunning {};

[[noreturn]]
void JumpSetStack(uintptr_t PC, uintptr_t SP);
}

struct ThreadCPUArea {
  static constexpr size_t TEBCPUAreaOffset = 0x1788;
  CHPE_V2_CPU_AREA_INFO* Area;

  explicit ThreadCPUArea(_TEB* TEB)
    : Area(*reinterpret_cast<CHPE_V2_CPU_AREA_INFO**>(reinterpret_cast<uintptr_t>(TEB) + TEBCPUAreaOffset)) {}

  uint64_t& EmulatorStackLimit() const {
    return Area->EmulatorStackLimit;
  }

  uint64_t& EmulatorStackBase() const {
    return Area->EmulatorStackBase;
  }

  ARM64EC_NT_CONTEXT& ContextAmd64() const {
    return *Area->ContextAmd64;
  }

  FEXCore::Core::CpuStateFrame*& StateFrame() const {
    return reinterpret_cast<FEXCore::Core::CpuStateFrame*&>(Area->EmulatorData[0]);
  }

  FEXCore::Core::InternalThreadState*& ThreadState() const {
    return reinterpret_cast<FEXCore::Core::InternalThreadState*&>(Area->EmulatorData[1]);
  }

  uint64_t& DispatcherLoopTopEnterEC() const {
    return reinterpret_cast<uint64_t&>(Area->EmulatorData[2]);
  }

  uint64_t& DispatcherLoopTopEnterECFillSRA() const {
    return reinterpret_cast<uint64_t&>(Area->EmulatorData[3]);
  }
};

struct FrontendThreadData {
  // Set while the thread processes the cross-process work, see ProcessCrossProcessWork
  bool InCrossProcessWork {};
  // Set from the first to the second notification around a syscall that takes code away, see NotifyAroundSyscall
  bool HoldsCodeLock {};
  FEX::Windows::InvalidationTracker::FaultRetry LastFetchRetry {};
  FEX::Windows::InvalidationTracker::FaultRetry LastWriteRetry {};
  FEX::Windows::UnalignedAccess UnalignedAccess {};
  // For the thread that terminates this one
  void* Heap {FEX::Windows::GetThreadHeap()};
  FEX::Windows::X87Context::Copy X87Registers {};
  // The untracked write of an NtReadFile or NtWriteVirtualMemory in progress, see BTCpu64NotifyReadFile and
  // __wine_notify_memory_write
  bool InUntrackedRead {};
  uint64_t UntrackedReadAddress {};
  uint64_t UntrackedReadSize {};
  // The range of the thread's last write Wine notified, whose flush kernelbase's WriteProcessMemory makes next, see
  // BTCpu64FlushInstructionCache
  uint64_t LastNotifiedWriteAddress {};
  uint64_t LastNotifiedWriteSize {};
  // FEX_SUSPENDWITHOUTPOLL (jdrly/gw2-on-mac#410): per-thread SIGUSR1 handoff state (refcounted in FEXUnixLib)
  // and private XOL scratch buffer.
  FEXUnixLib_SuspendThreadState* SuspendState {};
  uint8_t* SuspendScratchBuf {};
  FEX::Windows::SuspendRelocator::RelocateResult SuspendScratch {};
  uint32_t SuspendXOLSteps {};
};

namespace {
fextl::unique_ptr<FEXCore::Context::Context> CTX;
fextl::unique_ptr<FEX::DummyHandlers::DummySignalDelegator> SignalDelegator;
fextl::unique_ptr<Exception::ECSyscallHandler> SyscallHandler;
fextl::unique_ptr<FEX::Windows::StatAlloc> StatAllocHandler;
std::optional<FEX::Windows::InvalidationTracker> InvalidationTracker;
std::optional<FEX::Windows::CPUFeatures> CPUFeatures;
std::optional<FEX::Windows::OvercommitTracker> OvercommitTracker;
std::optional<FEX::Windows::ImageTracker> ImageTracker;
std::optional<FEX::Windows::NativeLeaves> NativeLeaves; // With NativeLeafCalls
bool X87ReducedPrecision {};
// Set before ProcessInit by a Wine that calls __wine_fix_memory_info after each query of the guest
bool WineFixesMemoryInfo {};

std::recursive_mutex ThreadCreationMutex;
// Map of TIDs to their FEX thread state, `ThreadCreationMutex` must be locked when accessing
std::unordered_map<DWORD, FEXCore::Core::InternalThreadState*> Threads;

// The thread terminating the process, see ProcessTerm. Claimed with acquire-release, and cleared with release once
// TerminationSuspendedThreads is empty again.
std::atomic<DWORD> TerminatingThread {};
// Threads that ProcessTerm suspended, resumed again if the termination fails. Only the terminating thread uses it.
fextl::vector<HANDLE> TerminationSuspendedThreads;

// FEX_SUSPENDWITHOUTPOLL (jdrly/gw2-on-mac#410): process-wide JIT code buffer ranges and dispatcher check windows read
// lock-free by FEXUnixLib's SIGUSR1 handler.
FEXUnixLib_SuspendProcessConfig SuspendProcessConfig {};
std::mutex SuspendCodeRangeMutex;

void OnSuspendCodeBufferAlloc(uint64_t Begin, uint64_t End) {
  std::scoped_lock Lock(SuspendCodeRangeMutex);
  for (uint32_t i = 0; i < FEXUnixLib_SuspendProcessConfig::MaxCodeRanges; ++i) {
    if (__atomic_load_n(&SuspendProcessConfig.CodeRanges[i].Begin, __ATOMIC_RELAXED) == 0) {
      __atomic_store_n(&SuspendProcessConfig.CodeRanges[i].End, End, __ATOMIC_RELEASE);
      __atomic_store_n(&SuspendProcessConfig.CodeRanges[i].Begin, Begin, __ATOMIC_RELEASE);
      return;
    }
  }
  ERROR_AND_DIE_FMT("FEX: SuspendWithoutPoll code buffer range table full ({:x}-{:x})", Begin, End);
}

void OnSuspendCodeBufferFree(uint64_t Begin, uint64_t End) {
  std::scoped_lock Lock(SuspendCodeRangeMutex);
  for (uint32_t i = 0; i < FEXUnixLib_SuspendProcessConfig::MaxCodeRanges; ++i) {
    if (__atomic_load_n(&SuspendProcessConfig.CodeRanges[i].Begin, __ATOMIC_RELAXED) == Begin &&
        __atomic_load_n(&SuspendProcessConfig.CodeRanges[i].End, __ATOMIC_RELAXED) == End) {
      __atomic_store_n(&SuspendProcessConfig.CodeRanges[i].Begin, uint64_t {0}, __ATOMIC_RELEASE);
      __atomic_store_n(&SuspendProcessConfig.CodeRanges[i].End, uint64_t {0}, __ATOMIC_RELEASE);
      return;
    }
  }
}

std::pair<NTSTATUS, ThreadCPUArea> GetThreadCPUArea(HANDLE Thread) {
  THREAD_BASIC_INFORMATION Info;
  const NTSTATUS Err = NtQueryInformationThread(Thread, ThreadBasicInformation, &Info, sizeof(Info), nullptr);
  return {Err, ThreadCPUArea(reinterpret_cast<_TEB*>(Info.TebBaseAddress))};
}

ThreadCPUArea GetCPUArea() {
  return ThreadCPUArea(NtCurrentTeb());
}

class ScopedCallbackDisable {
private:
  bool Prev;

public:
  ScopedCallbackDisable() {
    const auto CPUArea = GetCPUArea();
    Prev = CPUArea.Area->InSyscallCallback;
    CPUArea.Area->InSyscallCallback = true;
  }

  ~ScopedCallbackDisable() {
    GetCPUArea().Area->InSyscallCallback = Prev;
  }
};

// Wine defers a suspend of a thread in a syscall callback until it leaves the callback. Leaves that state, takes a
// suspend that was deferred already the way Wine's leave_syscall_callback does, and returns the state to restore.
auto LeaveSyscallCallback() {
  auto* Area = GetCPUArea().Area;
  const auto Prev = Area->InSyscallCallback;
  Area->InSyscallCallback = 0;
  if (Area->SuspendDoorbell && *Area->SuspendDoorbell) {
    CONTEXT Context;
    RtlCaptureContext(&Context);
    if (*Area->SuspendDoorbell) {
      NtContinue(&Context, FALSE);
    }
  }
  return Prev;
}

// Waits until the thread is killed by the thread terminating the process, or until that termination fails. The thread
// waits outside of the syscall callback state, so that the terminating thread can suspend it at once.
void WaitForTermination() {
  const auto Prev = LeaveSyscallCallback();
  LARGE_INTEGER Timeout {.QuadPart = -100'000}; // 10ms
  while (TerminatingThread.load(std::memory_order_acquire)) {
    NtDelayExecution(FALSE, &Timeout);
  }
  GetCPUArea().Area->InSyscallCallback = Prev;
}

FrontendThreadData* GetFrontendThreadData(FEXCore::Core::InternalThreadState* Thread) {
  return static_cast<FrontendThreadData*>(Thread->FrontendPtr);
}

// Wine queues the memory notifications and instruction cache flushes that other processes make for this one, and a
// thread of this one processes them when FEX calls ProcessPendingCrossProcessEmulatorWork. The two notifications around
// a syscall become two items there, which different threads can process, and when the queue is full Wine drops the work
// and has FEX flush all code instead, see FlushInstructionCacheHeavy. Holding ThreadCreationMutex from the first to the
// second, as around a syscall of this process, could keep it held for long or for good, and orders nothing, as the
// other process makes its syscall without waiting for this one. So for queued items the first notification does
// nothing, and the mutex is only held while this thread processes what is on the list, which waits for nobody.
// The work runs in the syscall callback state, as Wine runs the hooks for this process's own syscalls. There Wine's
// wrappers don't call the hooks for the memory syscalls that FEX makes itself, such as rpmalloc committing memory while
// InvalidationTracker holds its lock, which would otherwise wait for that lock again in the same thread. Every caller
// runs with InSimulation set, so suspends stay as cooperative as they were.
void ProcessCrossProcessWork() {
  // As at enter_jit in Module.S
  if (!std::atomic_ref(*CrossProcessWorkFirst).load(std::memory_order_acquire) &&
      !std::atomic_ref(CrossProcessWorkRunning).load(std::memory_order_acquire)) {
    return;
  }

  auto* Area = GetCPUArea().Area;
  auto* Data = GetFrontendThreadData(GetCPUArea().ThreadState());
  const bool PrevWork = Data->InCrossProcessWork;
  const auto PrevCallback = Area->InSyscallCallback;
  Data->InCrossProcessWork = true;
  Area->InSyscallCallback = 1;
  // Set before Wine empties the list, so whoever finds the list empty because of that finds this set, or the work done.
  // It then comes here too and waits for the mutex. A value left behind only costs the next one that way.
  {
    std::scoped_lock Lock(ThreadCreationMutex);
    std::atomic_ref(CrossProcessWorkRunning).store(1);
    ProcessPendingCrossProcessEmulatorWork();
    std::atomic_ref(CrossProcessWorkRunning).store(0, std::memory_order_release);
  }
  Area->InSyscallCallback = PrevCallback;
  Data->InCrossProcessWork = PrevWork;
}

// Handles a notification of a pair around a syscall, with Work done in the second one (After), see ProcessCrossProcessWork.
// Work's second argument says whether the notification is a queued one of another process.
// If TakesCodeAway returns true, which it does with ThreadCreationMutex held, the code invalidation mutex is held from the
// first notification to the end of Work, which gets true for that, see InvalidationTracker::ProtectTakesCodeAway. Wine
// doesn't call these hooks for FEX's own syscalls, as a compile runs in the syscall callback state, so no compile is
// waited for by the thread running it, and a suspend or termination of the thread waits for the end of the second one.
// That is not done for queued items: the other process doesn't wait for this one, so it can't be held off by a lock here.
// Returns whether the first notification took the code invalidation mutex.
template<typename TakesCodeAwayFunc, typename WorkFunc>
bool NotifyAroundSyscall(BOOL After, TakesCodeAwayFunc&& TakesCodeAway, WorkFunc&& Work) {
  auto* Thread = GetCPUArea().ThreadState();
  auto* Data = Thread->FrontendPtr ? GetFrontendThreadData(Thread) : nullptr;
  if (Data && Data->InCrossProcessWork) {
    if (After) {
      Work(false, true);
    }
    return false;
  }

  if (!After) {
    ThreadCreationMutex.lock();
    if (Data && TakesCodeAway()) {
      CTX->GetCodeInvalidationMutex().lock();
      Data->HoldsCodeLock = true;
      return true;
    }
  } else {
    const bool CodeLockHeld = Data && std::exchange(Data->HoldsCodeLock, false);
    Work(CodeLockHeld, false);
    if (CodeLockHeld) {
      CTX->GetCodeInvalidationMutex().unlock();
    }
    ThreadCreationMutex.unlock();
  }
  return false;
}

bool IsEmulatorStackAddress(const ThreadCPUArea CPUArea, uint64_t Address) {
  return Address <= CPUArea.EmulatorStackBase() && Address >= CPUArea.EmulatorStackLimit();
}

bool IsDispatcherAddress(uint64_t Address) {
  const auto& Config = SignalDelegator->GetConfig();
  return Address >= Config.DispatcherBegin && Address < Config.DispatcherEnd;
}


void FillNtDllLUTs(HMODULE NtDll) {
  ULONG Size;
  const auto* LoadConfig =
    reinterpret_cast<_IMAGE_LOAD_CONFIG_DIRECTORY64*>(RtlImageDirectoryEntryToData(NtDll, true, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG, &Size));
  const auto* CHPEMetadata = reinterpret_cast<IMAGE_ARM64EC_METADATA*>(LoadConfig->CHPEMetadataPointer);
  const auto* RedirectionTableBegin = reinterpret_cast<IMAGE_ARM64EC_REDIRECTION_ENTRY*>(NtDllBase + CHPEMetadata->RedirectionMetadata);
  const auto* RedirectionTableEnd = RedirectionTableBegin + CHPEMetadata->RedirectionMetadataCount;

  NtDllRedirectionLUTSize = std::prev(RedirectionTableEnd)->Source + 1;

  SIZE_T AllocSize = NtDllRedirectionLUTSize * sizeof(uint32_t);
  // Allocated before FEX's VirtualAlloc can be used, apply its limits by hand (see LowestFEXAddress, HighestFEXAddress)
  MEM_ADDRESS_REQUIREMENTS AddrReq {};
  AddrReq.LowestStartingAddress = reinterpret_cast<void*>(FEX::Windows::Allocator::LowestFEXAddress);
  AddrReq.HighestEndingAddress = reinterpret_cast<void*>(FEX::Windows::Allocator::HighestFEXAddress);
  MEM_EXTENDED_PARAMETER ExtParam {};
  ExtParam.Type = MemExtendedParameterAddressRequirements;
  ExtParam.Pointer = &AddrReq;
  NtAllocateVirtualMemoryExNative(NtCurrentProcess(), reinterpret_cast<void**>(&NtDllRedirectionLUT), &AllocSize,
                                  MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE, &ExtParam, 1);
  FEX::Windows::Reservations::Add(NtDllRedirectionLUT, AllocSize);
  for (auto It = RedirectionTableBegin; It != RedirectionTableEnd; It++) {
    NtDllRedirectionLUT[It->Source] = It->Destination;
  }
}

template<typename T>
void WriteModuleRVA(HMODULE Module, LONG RVA, T Data) {
  if (!RVA) {
    return;
  }

  void* Address = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(Module) + RVA);
  void* ProtAddress = Address;
  SIZE_T ProtSize = sizeof(T);
  ULONG Prot;
  NtProtectVirtualMemoryNative(NtCurrentProcess(), &ProtAddress, &ProtSize, PAGE_READWRITE, &Prot);
  *reinterpret_cast<T*>(Address) = Data;
  NtProtectVirtualMemoryNative(NtCurrentProcess(), &ProtAddress, &ProtSize, Prot, nullptr);
}

void PatchCallChecker() {
  // See the comment for CheckCall in Module.S for why this is necessary
  const auto Module = reinterpret_cast<HMODULE>(&__ImageBase);
  ULONG Size;
  const auto* LoadConfig =
    reinterpret_cast<_IMAGE_LOAD_CONFIG_DIRECTORY64*>(RtlImageDirectoryEntryToData(Module, true, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG, &Size));
  const auto* CHPEMetadata = reinterpret_cast<IMAGE_ARM64EC_METADATA*>(LoadConfig->CHPEMetadataPointer);
  WriteModuleRVA(Module, CHPEMetadata->__os_arm64x_dispatch_call, &CheckCall);
  WriteModuleRVA(Module, CHPEMetadata->__os_arm64x_dispatch_icall, &CheckCall);
  WriteModuleRVA(Module, CHPEMetadata->__os_arm64x_dispatch_icall_cfg, &CheckCall);
}

// Fills in the syscall numbers necessary to call *Native variants of syscalls from FEX under wine.
void ParseWineSyscallNumbers(HMODULE NtDll) {
  ULONG Size;
  const auto* Exports = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(RtlImageDirectoryEntryToData(NtDll, true, IMAGE_DIRECTORY_ENTRY_EXPORT, &Size));
  const auto* NameTable = reinterpret_cast<uint32_t*>(NtDllBase + Exports->AddressOfNames);
  const auto* FunctionTable = reinterpret_cast<uint32_t*>(NtDllBase + Exports->AddressOfFunctions);
  const auto* OrdinalTable = reinterpret_cast<uint16_t*>(NtDllBase + Exports->AddressOfNameOrdinals);
  struct SyscallEntry {
    const char* Name;
    uint32_t RVA;

    bool operator<(const SyscallEntry& Other) const {
      return RVA < Other.RVA;
    }
  };

  // Cannot use any syscalls at this stage, so rely on a stack-allocated array
  std::array<SyscallEntry, 0x200> SyscallTable;
  auto SyscallTableEnd = SyscallTable.begin();

  // Windows/Wine orders syscalls in memory by their ID, take advantage of that to find the syscall indices for those
  // which we need to manually issue. Note that all functions starting with Nt besides NtGetTickCount are syscalls.
  for (uint32_t Idx = 0; Idx < Exports->NumberOfNames; Idx++) {
    const char* Name = reinterpret_cast<const char*>(NtDllBase + NameTable[Idx]);
    if (Name[0] == 'N' && Name[1] == 't' && strcmp(Name, "NtGetTickCount") != 0) {
      *SyscallTableEnd++ = {Name, FunctionTable[OrdinalTable[Idx]]};
    }
  }

  // Sort such that index 0 is now syscall 0, etc
  std::sort(SyscallTable.begin(), SyscallTableEnd);

  for (auto it = SyscallTable.begin(); it != SyscallTableEnd; it++) {
    uint32_t CurSyscallId = static_cast<uint32_t>(std::distance(SyscallTable.begin(), it));
    if (strcmp(it->Name, "NtContinue") == 0) {
      WineNtContinueSyscallId = CurSyscallId;
    } else if (strcmp(it->Name, "NtAllocateVirtualMemoryEx") == 0) {
      WineNtAllocateVirtualMemoryExSyscallId = CurSyscallId;
    } else if (strcmp(it->Name, "NtProtectVirtualMemory") == 0) {
      WineNtProtectVirtualMemorySyscallId = CurSyscallId;
    } else if (strcmp(it->Name, "NtQueryVirtualMemory") == 0) {
      WineNtQueryVirtualMemorySyscallId = CurSyscallId;
    } else if (strcmp(it->Name, "NtRaiseException") == 0) {
      WineNtRaiseExceptionSyscallId = CurSyscallId;
    }
  }
}

uint64_t GetNTSyscallNo(HMODULE NtDll, const char* ExportName) {
  ULONG LoadConfigSize;
  const _IMAGE_LOAD_CONFIG_DIRECTORY64* NtDllLoadConfig = reinterpret_cast<_IMAGE_LOAD_CONFIG_DIRECTORY64*>(
    RtlImageDirectoryEntryToData(NtDll, true, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG, &LoadConfigSize));

  const IMAGE_ARM64EC_METADATA* NtDllARM64ECMetadata = reinterpret_cast<IMAGE_ARM64EC_METADATA*>(NtDllLoadConfig->CHPEMetadataPointer);

  // This redirection table stores a mapping from x64 entry points for fast forward sequences,
  // to the real ARM64EC implementation of the function.
  const IMAGE_ARM64EC_REDIRECTION_ENTRY* RedirectionTableBegin =
    reinterpret_cast<IMAGE_ARM64EC_REDIRECTION_ENTRY*>(NtDllBase + NtDllARM64ECMetadata->RedirectionMetadata);
  const IMAGE_ARM64EC_REDIRECTION_ENTRY* RedirectionTableEnd = RedirectionTableBegin + NtDllARM64ECMetadata->RedirectionMetadataCount;

  // Walk through the table until we find an entry matching the x64 FFS.
  const uintptr_t x64FFS = reinterpret_cast<uintptr_t>(GetProcAddress(NtDll, ExportName)) - NtDllBase;
  uintptr_t ARM64ECImplementation = 0;
  for (const IMAGE_ARM64EC_REDIRECTION_ENTRY* RedirectionEntry = RedirectionTableBegin; RedirectionEntry != RedirectionTableEnd;
       RedirectionEntry++) {
    if (RedirectionEntry->Source == x64FFS) {
      ARM64ECImplementation = NtDllBase + RedirectionEntry->Destination;
      break;
    }
  }

  // Now walk through the syscall FFS table and find which entry points to the ARM64EC implementation
  // we found in the previous table. The index of this entry in that table will be the syscall number.
  const uintptr_t* SyscallImplementationTable = reinterpret_cast<uintptr_t*>(GetProcAddress(NtDll, "__arm64ec_syscall_ffs"));
  const uint32_t* SyscallImplementationCount = reinterpret_cast<uint32_t*>(GetProcAddress(NtDll, "__arm64ec_syscall_ffs_size"));
  if (!ARM64ECImplementation || !SyscallImplementationTable || !SyscallImplementationCount) {
    return -1;
  }

  for (uint64_t SyscallNo = 0; SyscallNo < *SyscallImplementationCount; SyscallNo++) {
    if (SyscallImplementationTable[SyscallNo] == ARM64ECImplementation) {
      return SyscallNo;
    }
  }
  return -1;
}

// Syscall thunks may have been patched before FEX has loaded, the default call checker installed by ntdll into FEX will
// try to invoke the JIT when calling such patched syscalls but this obviously doesn't work before FEX is initalised.
// This function parses ntdll and sets up a custom call checker to prevent this, as such it must avoid using any syscall
// thunks itself.
bool InitSyscalls() {
  // The ntdll exports called by GetModuleHandle/GetProcAddress aren't known to be patched before JIT init by any current
  // software so are safe to call, but if that changes the loader structures in the PEB could be parsed manually.
  const auto NtDll = GetModuleHandleW(L"ntdll.dll");
  NtDllBase = reinterpret_cast<uintptr_t>(NtDll);

  const auto WineSyscallDispatcherPtr = reinterpret_cast<void**>(GetProcAddress(NtDll, "__wine_syscall_dispatcher"));
  if (WineSyscallDispatcherPtr) {
    WineSyscallDispatcher = *WineSyscallDispatcherPtr;
    ParseWineSyscallNumbers(NtDll);
  } else {
    // NT syscall numbers may change between versions, so we need to find the numbers
    // for the syscalls we need ahead of time.
    WineNtContinueSyscallId = GetNTSyscallNo(NtDll, "NtContinue");
    WineNtAllocateVirtualMemoryExSyscallId = GetNTSyscallNo(NtDll, "NtAllocateVirtualMemoryEx");
    WineNtProtectVirtualMemorySyscallId = GetNTSyscallNo(NtDll, "NtProtectVirtualMemory");
    WineNtQueryVirtualMemorySyscallId = GetNTSyscallNo(NtDll, "NtQueryVirtualMemory");
    WineNtRaiseExceptionSyscallId = GetNTSyscallNo(NtDll, "NtRaiseException");

    // Fail if the syscall number we found is beyond the bounds
    // of our static table. This is almost certainly not going
    // to happen, but failing here will make debugging easier later on.
    const uint64_t SyscallTableSize = SyscallTableEnd - SyscallTable;
    if (std::max({WineNtContinueSyscallId, WineNtAllocateVirtualMemoryExSyscallId, WineNtProtectVirtualMemorySyscallId,
                  WineNtQueryVirtualMemorySyscallId, WineNtRaiseExceptionSyscallId}) >= SyscallTableSize) {
      return false;
    }
  }

  FillNtDllLUTs(NtDll);
  PatchCallChecker();
  return true;
}

// Switches threads off hardware TSO where native code does real work, see HardwareTSO.h. The JIT entry points switch
// them on again. Only the *Native syscalls (WineSyscallDispatcher) and FEX's unix calls (UnixLib::Init) bypass these
// hooks. FEX's other syscalls go through them and leave the thread on only because InSimulation is set while FEX runs
// inside JIT execution: code that makes an ntdll call and then resumes JIT code without an entry point must keep
// InSimulation set (see TSOSyscallDispatcher in Module.S). With HardwareTSOSyscalls=keep only the unix call hook is
// installed, and syscalls leave the thread as it is.
void InstallHardwareTSOHooks(HMODULE NtDll) {
  if (!FEX::Windows::HardwareTSO::PerThread()) {
    return;
  }

  // Both are writable ntdll data that the ARM64EC syscall and unix call thunks load on every call. Modules that copy
  // them before this point bypass the hooks, which only keeps their threads on longer.
  FEX_CONFIG_OPT(HardwareTSOSyscalls, HARDWARETSOSYSCALLS);
  if (HardwareTSOSyscalls() == FEXCore::Config::CONFIG_HARDWARETSOSYSCALLS_KEEP) {
    LogMan::Msg::IFmt("FEX: Keeping hardware TSO across syscalls");
  } else if (const auto Ptr = reinterpret_cast<void**>(GetProcAddress(NtDll, "__wine_syscall_dispatcher"))) {
    TSOOrigSyscallDispatcher = *Ptr;
    *Ptr = &TSOSyscallDispatcher;
  }

  if (const auto Ptr = reinterpret_cast<void**>(GetProcAddress(NtDll, "__wine_unix_call_dispatcher_arm64ec"))) {
    TSOOrigUnixCallDispatcher = *Ptr;
    *Ptr = &TSOUnixCallDispatcher;
  }
}

bool IsSuspendScratchAddress(FEXCore::Core::InternalThreadState* Thread, uint64_t Address) {
  if (!Thread || !Thread->FrontendPtr) {
    return false;
  }
  const auto* Data = GetFrontendThreadData(Thread);
  if (!Data->SuspendScratchBuf) {
    return false;
  }
  const auto Base = reinterpret_cast<uint64_t>(Data->SuspendScratchBuf);
  return Address >= Base && Address < Base + FEX::Windows::SuspendRelocator::kScratchBufferSize;
}

// Called before resuming a context with NtContinueNative, which bypasses the JIT entry points.
void EnsureHardwareTSOForContinue(const ThreadCPUArea CPUArea, uint64_t Pc) {
  auto* Thread = CPUArea.ThreadState();
  if (Thread && (IsDispatcherAddress(Pc) || CTX->IsAddressInCodeBuffer(Thread, Pc) || IsSuspendScratchAddress(Thread, Pc) ||
                 FEX::Windows::NativeLeaves::Contains(Pc))) {
    FEX::Windows::HardwareTSO::EnsureOn(Thread->CurrentFrame);
  }
}

void HandleImageMap(uint64_t Address, bool MainImage = false) {
  fextl::string ModulePath = FEX::Windows::GetSectionFilePath(Address);
  fextl::string ModuleName = fextl::string {FEX::Windows::BaseName(ModulePath)};
  InvalidationTracker->HandleImageMap(ModuleName, Address);
  if (NativeLeaves) {
    NativeLeaves->HandleImageMap(ModuleName, Address);
  }
  ImageTracker->HandleImageMap(ModulePath, Address, MainImage);
}

void HandleImageUnmap(uint64_t Address, uint64_t Size) {
  if (NativeLeaves) {
    NativeLeaves->HandleImageUnmap(Address, Size);
  }
  ImageTracker->HandleImageUnmap(Address, Size);
}
} // namespace

namespace Exception {
static std::optional<FEX::Windows::TSOHandlerConfig> HandlerConfig;
static uintptr_t KiUserExceptionDispatcher;

struct alignas(16) KiUserExceptionDispatcherStackLayout {
  ARM64_NT_CONTEXT Context;
  uint64_t Pad[4]; // Only present on newer Windows versions, likely for SVE.
  EXCEPTION_RECORD Rec;
  uint64_t Align;
  uint64_t Redzone[2];
};

// If the access faults, Exception becomes the exception to raise for it, see UnalignedAccess::Handle
static bool HandleUnalignedAccess(const ThreadCPUArea CPUArea, ARM64_NT_CONTEXT& Context, EXCEPTION_RECORD& Exception, bool IsJIT) {
  auto Thread = CPUArea.ThreadState();
  FEXCORE_PROFILE_INSTANT_INCREMENT(Thread, AccumulatedSIGBUSCount, 1);
  const auto Result = GetFrontendThreadData(Thread)->UnalignedAccess.Handle(*CTX, Thread, HandlerConfig->GetUnalignedHandlerType(),
                                                                            Context.Pc, &Context.X0, IsJIT, Exception);
  Context.Pc += Result.value_or(0);
  return Result.has_value();
}

static uint16_t GetX87StatusWord(const FEXCore::Core::CPUState& State) {
  return (State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] << 11) | (State.flags[FEXCore::X86State::X87FLAG_C0_LOC] << 8) |
         (State.flags[FEXCore::X86State::X87FLAG_C1_LOC] << 9) | (State.flags[FEXCore::X86State::X87FLAG_C2_LOC] << 10) |
         (State.flags[FEXCore::X86State::X87FLAG_C3_LOC] << 14) | State.flags[FEXCore::X86State::X87FLAG_IE_LOC];
}

// An ARM64EC context holds the 80 bits of each x87 register (see StoreStateToPackedECContext), and has no place for the
// x87 control, status and tag words. An x64 context that ntdll converts from one, as for every reentry into the JIT
// through BeginSimulation, carries zeroes for the words. FromECContext is true for those: the thread's own words are
// kept then, since only emulated code changes them.
static void LoadStateFromECContext(FEXCore::Core::InternalThreadState* Thread, CONTEXT& Context, bool FromECContext) {
  auto& State = Thread->CurrentFrame->State;

  if ((Context.ContextFlags & CONTEXT_INTEGER) == CONTEXT_INTEGER) {
    // General register state
    State.gregs[FEXCore::X86State::REG_RAX] = Context.Rax;
    State.gregs[FEXCore::X86State::REG_RCX] = Context.Rcx;
    State.gregs[FEXCore::X86State::REG_RDX] = Context.Rdx;
    State.gregs[FEXCore::X86State::REG_RBX] = Context.Rbx;

    State.gregs[FEXCore::X86State::REG_RSI] = Context.Rsi;
    State.gregs[FEXCore::X86State::REG_RDI] = Context.Rdi;
    State.gregs[FEXCore::X86State::REG_R8] = Context.R8;
    State.gregs[FEXCore::X86State::REG_R9] = Context.R9;
    State.gregs[FEXCore::X86State::REG_R10] = Context.R10;
    State.gregs[FEXCore::X86State::REG_R11] = Context.R11;
    State.gregs[FEXCore::X86State::REG_R12] = Context.R12;
    State.gregs[FEXCore::X86State::REG_R13] = Context.R13;
    State.gregs[FEXCore::X86State::REG_R14] = Context.R14;
    State.gregs[FEXCore::X86State::REG_R15] = Context.R15;
  }

  if ((Context.ContextFlags & CONTEXT_CONTROL) == CONTEXT_CONTROL) {
    State.rip = Context.Rip;
    State.gregs[FEXCore::X86State::REG_RSP] = Context.Rsp;
    State.gregs[FEXCore::X86State::REG_RBP] = Context.Rbp;
    CTX->SetFlagsFromCompactedEFLAGS(Thread, Context.EFlags);
  }

  if ((Context.ContextFlags & CONTEXT_SEGMENTS) == CONTEXT_SEGMENTS) {
    State.es_idx = Context.SegEs & 0xffff;
    State.cs_idx = Context.SegCs & 0xffff;
    State.ss_idx = Context.SegSs & 0xffff;
    State.ds_idx = Context.SegDs & 0xffff;
    State.fs_idx = Context.SegFs & 0xffff;
    State.gs_idx = Context.SegGs & 0xffff;

    // The TEB is the only populated GDT entry by default
    const auto TEB = reinterpret_cast<uint64_t>(NtCurrentTeb());
    auto GDT = State.GetSegmentFromIndex(State, (Context.SegGs & 0xffff));
    State.SetGDTBase(GDT, TEB);
    State.SetGDTLimit(GDT, 0xF'FFFFU);
    State.gs_cached = TEB;
    State.fs_cached = 0;
    State.es_cached = 0;
    State.cs_cached = 0;
    State.ss_cached = 0;
    State.ds_cached = 0;
  }

  if ((Context.ContextFlags & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT) {
    // Floating-point register state
    if ((Context.ContextFlags & CONTEXT_XSTATE) == CONTEXT_XSTATE) {
      const auto* Ymm = RtlLocateExtendedFeature(reinterpret_cast<CONTEXT_EX*>(&Context + 1), XSTATE_AVX, nullptr);
      CTX->SetXMMRegistersFromState(Thread, reinterpret_cast<const __uint128_t*>(Context.FltSave.XmmRegisters),
                                    reinterpret_cast<const __uint128_t*>(Ymm));
    } else {
      CTX->SetXMMRegistersFromState(Thread, reinterpret_cast<const __uint128_t*>(Context.FltSave.XmmRegisters), nullptr);
    }
    if (FromECContext) {
      GetFrontendThreadData(Thread)->X87Registers.Load(
        State.mm, reinterpret_cast<const FEX::Windows::X87Context::RegisterFile&>(Context.FltSave.FloatRegisters),
        State.flags[FEXCore::X86State::X87FLAG_TOP_LOC], State.AbridgedFTW, State.FCW, X87ReducedPrecision);
    } else {
      // The first context of a thread, whose registers are zero in both formats
      memcpy(State.mm, Context.FltSave.FloatRegisters, sizeof(State.mm));
    }
  }

  if (!FromECContext && (Context.ContextFlags & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT) {
    State.FCW = Context.FltSave.ControlWord;
    State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = Context.FltSave.StatusWord & 1;
    State.flags[FEXCore::X86State::X87FLAG_C0_LOC] = (Context.FltSave.StatusWord >> 8) & 1;
    State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = (Context.FltSave.StatusWord >> 9) & 1;
    State.flags[FEXCore::X86State::X87FLAG_C2_LOC] = (Context.FltSave.StatusWord >> 10) & 1;
    State.flags[FEXCore::X86State::X87FLAG_C3_LOC] = (Context.FltSave.StatusWord >> 14) & 1;
    State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = (Context.FltSave.StatusWord >> 11) & 0b111;
    State.AbridgedFTW = Context.FltSave.TagWord;
  }

  // TODO: These are super incorrect for debug registers.
  if constexpr (false) {
    if ((Context.ContextFlags & CONTEXT_DEBUG_REGISTERS) == CONTEXT_DEBUG_REGISTERS) {
      // If any of the debug register state changed then we need to invalidate.
      const bool Dr0Changed = (Context.Dr0 != State.Dr[0]) || ((Context.Dr7 ^ State.Dr7) & ((0b1111 << 16) | (0b11 << 0)));
      const bool Dr1Changed = (Context.Dr1 != State.Dr[1]) || ((Context.Dr7 ^ State.Dr7) & ((0b1111 << 20) | (0b11 << 2)));
      const bool Dr2Changed = (Context.Dr2 != State.Dr[2]) || ((Context.Dr7 ^ State.Dr7) & ((0b1111 << 24) | (0b11 << 4)));
      const bool Dr3Changed = (Context.Dr3 != State.Dr[3]) || ((Context.Dr7 ^ State.Dr7) & ((0b1111 << 28) | (0b11 << 6)));

      if (Dr0Changed || Dr1Changed || Dr2Changed || Dr3Changed) {
        std::scoped_lock Lock(ThreadCreationMutex);
        // Need to clear both context and state addresses if changed.
        // Only if the BP type was instruction class.
        if (Dr0Changed) {
          if (Context.Dr0 && ((Context.Dr7 >> 16) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(Context.Dr0, 8, false);
          }

          if (State.Dr[0] && ((State.Dr7 >> 16) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[0], 8, false);
          }
        }
        if (Dr1Changed) {
          if (Context.Dr1 && ((Context.Dr7 >> 20) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(Context.Dr1, 8, false);
          }

          if (State.Dr[1] && ((State.Dr7 >> 20) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[1], 8, false);
          }
        }
        if (Dr2Changed) {
          if (Context.Dr2 && ((Context.Dr7 >> 24) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(Context.Dr2, 8, false);
          }

          if (State.Dr[2] && ((State.Dr7 >> 24) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[2], 8, false);
          }
        }
        if (Dr3Changed) {
          if (Context.Dr3 && ((Context.Dr7 >> 28) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(Context.Dr3, 8, false);
          }

          if (State.Dr[3] && ((State.Dr7 >> 28) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[3], 8, false);
          }
        }
      }

      // Update context now that we have invalidated.
      State.Dr[0] = Context.Dr0;
      State.Dr[1] = Context.Dr1;
      State.Dr[2] = Context.Dr2;
      State.Dr[3] = Context.Dr3;
      State.Dr6 = Context.Dr6;
      State.Dr7 = Context.Dr7;
    }
  }
}

static void ReconstructThreadState(FEXCore::Core::InternalThreadState* Thread, ARM64_NT_CONTEXT& Context) {
  const auto& Config = SignalDelegator->GetConfig();
  auto& State = Thread->CurrentFrame->State;

  State.rip = CTX->RestoreRIPFromHostPC(Thread, Context.Pc);
  CTX->ReconstructX87State(Thread, Context.Pc, reinterpret_cast<const __uint128_t*>(Context.V), Context.Sp);
  CTX->ReconstructPendingVectors(Thread, Context.Pc, reinterpret_cast<const __uint128_t*>(Context.V), Context.Sp);

  // Spill all SRA GPRs
  for (size_t i = 0; i < Config.SRAGPRCount; i++) {
    State.gregs[i] = Context.X[Config.SRAGPRMapping[i]];
  }

  // Spill all SRA FPRs
  for (size_t i = 0; i < Config.SRAFPRCount; i++) {
    memcpy(State.xmm.sse.data[i], &Context.V[Config.SRAFPRMapping[i]], sizeof(__uint128_t));
  }

  // Spill EFlags
  uint32_t EFlags = CTX->ReconstructCompactedEFLAGS(Thread, true, Context.X, Context.Cpsr);
  CTX->SetFlagsFromCompactedEFLAGS(Thread, EFlags);

  // TODO: These are super incorrect for debug registers.
  if constexpr (false) {
    State.Dr[0] = Context.Bvr[0];
    State.Dr[1] = Context.Bvr[1];
    State.Dr[2] = Context.Bvr[2];
    State.Dr[3] = Context.Bvr[3];
    State.Dr6 = Context.Bcr[0];
    State.Dr7 = Context.Bcr[1];
  }
}

// Reconstructs an x64 context from the input thread's state, packed into a regular ARM64 context following the ARM64EC register mapping
static ARM64_NT_CONTEXT StoreStateToPackedECContext(FEXCore::Core::InternalThreadState* Thread, uint32_t FPCR, uint32_t FPSR) {
  ARM64_NT_CONTEXT ECContext {};

  ECContext.ContextFlags = CONTEXT_ARM64_FULL;

  auto& State = Thread->CurrentFrame->State;

  ECContext.X8 = State.gregs[FEXCore::X86State::REG_RAX];
  ECContext.X0 = State.gregs[FEXCore::X86State::REG_RCX];
  ECContext.X1 = State.gregs[FEXCore::X86State::REG_RDX];
  ECContext.X27 = State.gregs[FEXCore::X86State::REG_RBX];
  ECContext.Sp = State.gregs[FEXCore::X86State::REG_RSP];
  ECContext.Fp = State.gregs[FEXCore::X86State::REG_RBP];
  ECContext.X25 = State.gregs[FEXCore::X86State::REG_RSI];
  ECContext.X26 = State.gregs[FEXCore::X86State::REG_RDI];
  ECContext.X2 = State.gregs[FEXCore::X86State::REG_R8];
  ECContext.X3 = State.gregs[FEXCore::X86State::REG_R9];
  ECContext.X4 = State.gregs[FEXCore::X86State::REG_R10];
  ECContext.X5 = State.gregs[FEXCore::X86State::REG_R11];
  ECContext.X19 = State.gregs[FEXCore::X86State::REG_R12];
  ECContext.X20 = State.gregs[FEXCore::X86State::REG_R13];
  ECContext.X21 = State.gregs[FEXCore::X86State::REG_R14];
  ECContext.X22 = State.gregs[FEXCore::X86State::REG_R15];

  ECContext.Pc = State.rip;

  CTX->ReconstructXMMRegisters(Thread, reinterpret_cast<__uint128_t*>(&ECContext.V[0]), reinterpret_cast<__uint128_t*>(&ECContext.V[16]));

  const auto& ST = GetFrontendThreadData(Thread)->X87Registers.Store(State.mm, State.flags[FEXCore::X86State::X87FLAG_TOP_LOC], State.FCW,
                                                                     X87ReducedPrecision);
  ECContext.Lr = ST[0][0];
  ECContext.X6 = ST[1][0];
  ECContext.X7 = ST[2][0];
  ECContext.X9 = ST[3][0];
  ECContext.X16 = ST[3][1] << 48 | ST[2][1] << 32 | ST[1][1] << 16 | ST[0][1];
  ECContext.X10 = ST[4][0];
  ECContext.X11 = ST[5][0];
  ECContext.X12 = ST[6][0];
  ECContext.X15 = ST[7][0];
  ECContext.X17 = ST[7][1] << 48 | ST[6][1] << 32 | ST[5][1] << 16 | ST[4][1];

  // Zero all disallowed registers
  ECContext.X13 = 0;
  ECContext.X14 = 0;
  ECContext.X18 = 0;
  ECContext.X23 = 0;
  ECContext.X24 = 0;
  ECContext.X28 = 0;

  // ntdll converts NZCV+SS into EFlags. Our Wine also converts the Cpsr bits below, which are RES0 in AArch64 and kept
  // by its kernel side, into PF, AF and DF (eflags_to_cpsr in dlls/ntdll/unwind.h). The rest are lost during exception
  // handling, see SyncThreadContext.
  uint32_t EFlags = CTX->ReconstructCompactedEFLAGS(Thread, false, nullptr, 0);
  ECContext.Cpsr = 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_TF_RAW_LOC)) ? (1U << 21) : 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_OF_RAW_LOC)) ? (1U << 28) : 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_CF_RAW_LOC)) ? (1U << 29) : 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_ZF_RAW_LOC)) ? (1U << 30) : 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_SF_RAW_LOC)) ? (1U << 31) : 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_PF_RAW_LOC)) ? (1U << 14) : 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_AF_RAW_LOC)) ? (1U << 15) : 0;
  ECContext.Cpsr |= (EFlags & (1U << FEXCore::X86State::RFLAG_DF_RAW_LOC)) ? (1U << 5) : 0;

  ECContext.Fpcr = FPCR;
  ECContext.Fpsr = FPSR;

  // TODO: These are super incorrect for debug registers.
  if constexpr (false) {
    // Debug registers
    ECContext.Bvr[0] = State.Dr[0];
    ECContext.Bvr[1] = State.Dr[1];
    ECContext.Bvr[2] = State.Dr[2];
    ECContext.Bvr[3] = State.Dr[3];
    ECContext.Bcr[0] = State.Dr6;
    ECContext.Bcr[1] = State.Dr7;
  }

  return ECContext;
}

static void RaiseException(FEXCore::Core::InternalThreadState* Thread, const EXCEPTION_RECORD& Rec, ARM64_NT_CONTEXT& GuestContext) {
  auto& Fault = Thread->CurrentFrame->SynchronousFaultData;

  // X64 Windows runs the exception dispatcher and the handlers with TF, DF and AC clear, and restores the EFlags of the
  // context when a handler continues it. GuestContext carries TF and DF (see StoreStateToPackedECContext), and the
  // handlers run on the JIT state, so clear the two there. AC stays: the context cannot carry it back, and FEX does not
  // check alignment.
  static constexpr uint32_t DispatchClearedEFlags {(1U << FEXCore::X86State::RFLAG_TF_RAW_LOC) |
                                                   (1U << FEXCore::X86State::RFLAG_DF_RAW_LOC)};
  const uint32_t EFlags = CTX->ReconstructCompactedEFLAGS(Thread, false, nullptr, 0);
  CTX->SetFlagsFromCompactedEFLAGS(Thread, EFlags & ~DispatchClearedEFlags);

  BOOL FirstChance = TRUE;
  EXCEPTION_RECORD GuestRec =
    FEX::Windows::HandleGuestException(ThreadCreationMutex, Fault, Rec, GuestContext.Pc, GuestContext.X8, GuestContext.X0, FirstChance);
  const bool Retry = FEX::Windows::ApplyFetchFault(GuestRec, [Thread](uint64_t Address) {
    // SynchronousExceptionHandler gets here outside of the syscall callback state, where memory syscalls that FEX makes
    // while InvalidationTracker holds its lock would call the hooks, which wait for that lock.
    ScopedCallbackDisable guard;
    std::scoped_lock Lock(ThreadCreationMutex);
    return InvalidationTracker->HandleFetchFault(Address, GetFrontendThreadData(Thread)->LastFetchRetry);
  });
  if (Retry) {
    // The thread state is in the frame, so this only has to get back into the dispatcher, as for inline SMC
    CTX->SetFlagsFromCompactedEFLAGS(Thread, EFlags);
    const auto CPUArea = GetCPUArea();
    ARM64_NT_CONTEXT ResumeContext {};
    ResumeContext.ContextFlags = CONTEXT_ARM64_FULL;
    ResumeContext.Pc = CPUArea.DispatcherLoopTopEnterECFillSRA();
    ResumeContext.Sp = CPUArea.EmulatorStackBase();
    ResumeContext.X11 = 0;                                        // Clear ENTRY_FILL_SRA_SINGLE_INST_REG
    ResumeContext.X17 = reinterpret_cast<uint64_t>(CPUArea.Area); // Set EC_ENTRY_CPUAREA_REG
    ResumeContext.X18 = reinterpret_cast<uint64_t>(NtCurrentTeb());
    ResumeContext.Fpcr = GuestContext.Fpcr;
    ResumeContext.Fpsr = GuestContext.Fpsr;
    EnsureHardwareTSOForContinue(CPUArea, ResumeContext.Pc);
    NtContinueNative(&ResumeContext, false);
  }

  if (GuestRec.ExceptionCode == EXCEPTION_SINGLE_STEP) {
    GuestContext.Cpsr &= ~(1 << 21); // PSTATE.SS
  } else if (GuestRec.ExceptionCode == EXCEPTION_BREAKPOINT) {
    // INT3 will set RIP to the instruction following it, and the handlers expect it on the INT3 (any edge cases with
    // multibyte instructions that trigger breakpoints are bugs present in Windows also). A debugger expects it after
    // the INT3, as on x64, so when the kernel reports the exception to one, leave it there: the kernel moves it back
    // once the debugger passes the exception on to the handlers. The kernel only reports it with BeingDebugged set
    // and a debug object attached, so test the same, the PEB flag first, which spares the query without a debugger.
    const bool BeingDebugged = reinterpret_cast<__TEB*>(NtCurrentTeb())->Peb->BeingDebugged;
    ULONG_PTR DebugPort {};
    if (!BeingDebugged || NtQueryInformationProcess(NtCurrentProcess(), ProcessDebugPort, &DebugPort, sizeof(DebugPort), nullptr) || !DebugPort) {
      GuestContext.Pc -= 1;
    }
  }

  NtRaiseExceptionNative(&GuestRec, &GuestContext, FirstChance);
}

static void RethrowGuestException(FEXCore::Core::InternalThreadState* Thread, const EXCEPTION_RECORD& Rec, ARM64_NT_CONTEXT& HostContext) {
  LogMan::Msg::DFmt("Reconstructing context");
  if (!IsDispatcherAddress(HostContext.Pc)) {
    ReconstructThreadState(Thread, HostContext);
  }
  auto GuestContext = StoreStateToPackedECContext(Thread, HostContext.Fpcr, HostContext.Fpsr);
  LogMan::Msg::DFmt("pc: {:X} rip: {:X}", HostContext.Pc, GuestContext.Pc);

  EXCEPTION_RECORD GuestRec = Rec;
  FEX::Windows::ApplyCodeValidationFault(*CTX, Thread, GuestRec, HostContext.Pc, GuestContext.Pc);
  RaiseException(Thread, GuestRec, GuestContext);
}

[[noreturn]]
static void SynchronousExceptionHandler(FEXCore::Context::Context* CTX, FEXCore::Core::CpuStateFrame* Frame) {
  // Coming in to this function, the guest state is synchronized and the host thread is in a safe location.
  auto Thread = Frame->Thread;

  uint64_t FPCR, FPSR;
  __asm volatile("mrs %[fpcr], fpcr" : [fpcr] "=r"(FPCR));
  __asm volatile("mrs %[fpsr], fpsr" : [fpsr] "=r"(FPSR));

  auto Context = StoreStateToPackedECContext(Thread, static_cast<uint32_t>(FPCR), static_cast<uint32_t>(FPSR));
  EXCEPTION_RECORD Record = FEX::Windows::ReconstructExceptionRecordFromSynchronousFault(Thread->CurrentFrame->SynchronousFaultData);

  RaiseException(Thread, Record, Context);
  ERROR_AND_DIE_FMT("This should always noreturn");
}

class ECSyscallHandler : public FEXCore::HLE::SyscallHandler, public FEXCore::Allocator::FEXAllocOperators {
public:
  ECSyscallHandler() = default;

  void HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) override {
    ProcessCrossProcessWork();

    // Manually raise an exeption with the current JIT state packed into a native context, ntdll handles this and
    // reenters the JIT (see dlls/ntdll/signal_arm64ec.c in wine).
    uint64_t FPCR, FPSR;
    __asm volatile("mrs %[fpcr], fpcr" : [fpcr] "=r"(FPCR));
    __asm volatile("mrs %[fpsr], fpsr" : [fpsr] "=r"(FPSR));

    auto* Thread = GetCPUArea().ThreadState();
    KiUserExceptionDispatcherStackLayout DispatchArgs {
      .Context = StoreStateToPackedECContext(Thread, static_cast<uint32_t>(FPCR), static_cast<uint32_t>(FPSR)),
      .Rec = {.ExceptionCode = STATUS_EMULATION_SYSCALL}};
    // PC is expected to hold the return address after the thunk, so skip over the INT 2E/SYSCALL instruction.
    DispatchArgs.Context.Pc += 2;
    JumpSetStack(KiUserExceptionDispatcher, reinterpret_cast<uintptr_t>(&DispatchArgs));
  }

  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t Address) override {
    return ImageTracker->LookupExecutableFileSection(Address);
  }

  void MarkGuestExecutableRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) override {
    InvalidationTracker->ReprotectRWXIntervals(Start, Length);
  }

  void InvalidateGuestCodeRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) override {
    // JIT code gets here for code that a full SMC check found changed, outside of the syscall callback state. Invalidating
    // clears the call-ret stack with FEX's own memory syscalls, whose hooks would wait for the mutexes held for it.
    ScopedCallbackDisable guard;
    std::scoped_lock Lock(ThreadCreationMutex);
    InvalidationTracker->InvalidateAlignedInterval(Start, Length, false);
  }

  void MarkOvercommitRange(uint64_t Start, uint64_t Length) override {
    OvercommitTracker->MarkRange(Start, Length);
  }

  void UnmarkOvercommitRange(uint64_t Start, uint64_t Length) override {
    OvercommitTracker->UnmarkRange(Start, Length);
  }

  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Address) override {
    return InvalidationTracker->QueryExecutableRange(Address);
  }

  bool TrackReadOnlyData(FEXCore::Core::InternalThreadState* Thread, uint64_t Address) override {
    return InvalidationTracker->TrackReadOnlyData(Address);
  }

  std::optional<FEXCore::HLE::NativeLeaf>
  FindNativeLeaf(FEXCore::Core::InternalThreadState* Thread, uint64_t Address, fextl::set<uint64_t>& CodePages) override {
    return NativeLeaves ? NativeLeaves->Find(*this, Thread, Address, CodePages) : std::nullopt;
  }

  void PreCompile() override {
    ProcessCrossProcessWork();
  }

  uint32_t GetThreadID() override {
    return GetCurrentThreadId();
  }

  bool TakeFromEndedThread(uint32_t* Word, uint32_t Holder, uint32_t Owner) override {
    return FEX::Windows::TakeFromEndedThread(Word, Holder, Owner);
  }
};
} // namespace Exception

// Called by Module.S on the way into the JIT when work is queued
extern "C" void ProcessQueuedWork() {
  ProcessCrossProcessWork();
}

extern "C" void SyncThreadContext(CONTEXT* Context) {
  ProcessCrossProcessWork();
  auto* Thread = GetCPUArea().ThreadState();
  // All other EFlags bits than these (see StoreStateToPackedECContext) are lost when converting to/from an ARM64EC context,
  // so merge them in from the current JIT state. This is advisable over dropping their values as thread suspend/resume
  // uses this function, and that can happen at any point in guest code.
  static constexpr uint32_t ECValidEFlagsMask {(1U << FEXCore::X86State::RFLAG_OF_RAW_LOC) | (1U << FEXCore::X86State::RFLAG_CF_RAW_LOC) |
                                               (1U << FEXCore::X86State::RFLAG_ZF_RAW_LOC) | (1U << FEXCore::X86State::RFLAG_SF_RAW_LOC) |
                                               (1U << FEXCore::X86State::RFLAG_TF_RAW_LOC) | (1U << FEXCore::X86State::RFLAG_PF_RAW_LOC) |
                                               (1U << FEXCore::X86State::RFLAG_AF_RAW_LOC) | (1U << FEXCore::X86State::RFLAG_DF_RAW_LOC)};

  uint32_t StateEFlags = CTX->ReconstructCompactedEFLAGS(Thread, false, nullptr, 0);
  Context->EFlags = (Context->EFlags & ECValidEFlagsMask) | (StateEFlags & ~ECValidEFlagsMask);
  Exception::LoadStateFromECContext(Thread, *Context, true);

  // BeginSimulation enters the dispatcher next.
  FEX::Windows::HardwareTSO::EnsureOn(Thread->CurrentFrame);
}

// The exits ThreadInit gives a thread without and with a stats slot. ExitFPCRCheck=afp without AFP takes the ones that
// skip the FPCR read: without AFP the JIT never sets AH or NEP, so there is nothing to clear on the way out.
// ExitDoorbellFromFrame takes the ones that read the suspend doorbell from the frame in x28.
static void* ExitFunction = &ExitFunctionEC;
static void* ExitFunctionCounted = &ExitFunctionECCounted;
static_assert(offsetof(FEXCore::Core::CpuStateFrame, SuspendDoorbell) == 0x530,
              "Module.S: ExitFunctionECSkipFPCRFrameDoorbell finds the doorbell at x28 + 0x530");

FEX_DEFINE_WINE_APFLG_CPSR_PROBE(ProbeWineAPFLGCPSR, "\"#NtContinueNative\"")

// Adds Module.S to the block map, one range from each of these labels to the next. They are in the file's order.
static void AppendModuleRanges() {
  static constexpr uint32_t FirstID = 0x100; // After the dispatcher's
  const std::pair<const void*, std::string_view> Labels[] = {
    {&DispatchJump, "ec_dispatch_jump"},
    {&RetToEntryThunk, "ec_dispatch_ret"},
    {&check_target_ec, "ec_check_target"},
    {&enter_jit_process_work, "ec_process_work"},
    {&ExitToX64, "ec_entry"},
    {&enter_jit_tso_on, "ec_entry_tso_on"},
    {&BeginSimulation, "ec_begin_simulation"},
    {&ExitFunctionEC, "ec_exit"},
    {&ExitFunctionECSkipFPCR, "ec_exit_skip_fpcr"},
    {&ExitFunctionSuspendResumePoint, "ec_exit_thunk"},
    {&ExitFunctionSuspendPoint, "ec_exit_suspend"},
    {&TSOSyscallDispatcher, "tso_syscall_dispatcher"},
    {&TSOUnixCallDispatcher, "tso_unix_call_dispatcher"},
    {SyscallTable, "syscall_table"},
    {SyscallTableEnd, "direct_syscalls"},
    {&CheckCall, "check_call"},
    {&ExitFunctionECCounted, "ec_exit_counted"},
    {&ExitFunctionECCountedSkipFPCR, "ec_exit_counted_skip_fpcr"},
    {&ExitFunctionECFrameDoorbell, "ec_exit_frame_doorbell"},
    {&ExitFunctionECSkipFPCRFrameDoorbell, "ec_exit_skip_fpcr_frame_doorbell"},
    {&ExitFunctionECCountedFrameDoorbell, "ec_exit_counted_frame_doorbell"},
    {&ExitFunctionECCountedSkipFPCRFrameDoorbell, "ec_exit_counted_skip_fpcr_frame_doorbell"},
    {&SuspendRedirectStub, "suspend_redirect"},
    {&ModuleCodeEnd, {}},
  };
  for (size_t i = 0; i + 1 < std::size(Labels); ++i) {
    FEXCore::BlockMap::AppendRange(FirstID + i, reinterpret_cast<uint64_t>(Labels[i].first),
                                   reinterpret_cast<uint64_t>(Labels[i + 1].first), Labels[i].second);
  }
}

// Adds NativeLeaves.S to the block map, one range for each body
static void AppendNativeLeafRanges() {
  static constexpr uint32_t FirstID = 0x200; // After Module.S's
  const auto Bodies = FEX::Windows::NativeLeaves::Bodies();
  for (size_t i = 0; i < Bodies.size(); ++i) {
    const auto* End = i + 1 < Bodies.size() ? Bodies[i + 1].first : NativeLeavesEnd;
    FEXCore::BlockMap::AppendRange(FirstID + i, reinterpret_cast<uint64_t>(Bodies[i].first), reinterpret_cast<uint64_t>(End), Bodies[i].second);
  }
}

NTSTATUS ProcessInit() {
  if (!InitSyscalls()) {
    return STATUS_NOT_SUPPORTED;
  }

  FEX::Windows::InitCRTProcess();
  FEX::Windows::SetupThreadHandlers();
  const auto ExecutablePath = FEX::Windows::GetExecutableFilePath();
  AppConfigName = FEX::Windows::BaseName(ExecutablePath);
  FEX::Config::LoadConfig(AppConfigName, _environ, FEX::ReadPortabilityInformation());
  FEXCore::Config::ReloadMetaLayer();
  FEX::Windows::Logging::Init();
  FEXCore::Config::Set(FEXCore::Config::CONFIG_APP_FILENAME, ExecutablePath);
  FEXCore::Config::Set(FEXCore::Config::CONFIG_APP_CONFIG_NAME, AppConfigName);

  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");

  FEXCore::Profiler::Init("", "");

  SignalDelegator = fextl::make_unique<FEX::DummyHandlers::DummySignalDelegator>();
  SyscallHandler = fextl::make_unique<Exception::ECSyscallHandler>();

  const auto NtDll = GetModuleHandleW(L"ntdll.dll");
  const bool IsWine = !!GetProcAddress(NtDll, "wine_get_version");
  OvercommitTracker.emplace(IsWine);

  FEX::Windows::SetupEnvironmentVariableValues(NtDll);

  FEX::Windows::Allocator::SetupHooks(NtDll);
  FEX::Windows::UnixLib::Init(NtDll);
  if (FEX::Windows::UnixLib::Available()) {
    FEXCore::DiskCache::SetFileMapper(FEX::Windows::UnixLib::MapFile);
  }
  if (FEX::Windows::UnixLib::JITWriteProtectSupported()) {
    FEX::Windows::Allocator::EnableJITWriteProtect();
  }

  // Before the context, whose dispatcher and code buffers it records
  FEX_CONFIG_OPT(BlockMapDir, BLOCKMAP_DIR);
  if (!BlockMapDir().empty()) {
    if (FEX::Windows::UnixLib::OpenBlockMap(BlockMapDir().c_str())) {
      AppendModuleRanges();
      AppendNativeLeafRanges();
    } else {
      LogMan::Msg::EFmt("FEX: Couldn't make the block map file; running without it");
    }
  }

  {
    auto HostFeatures =
      FEX::Windows::CPUFeatures::FetchHostFeatures(IsWine, FEXCore::HostFeatures::HostTypeEnum::Arm64ec, FEX::Windows::UnixLib::GetPID());
    HostFeatures.SupportsHardwareTSO = FEX::Windows::HardwareTSO::Init();
    FEX::Windows::CPUFeatures::ProbeAPFLG(IsWine, HostFeatures, ProbeWineAPFLGCPSR);

    FEX_CONFIG_OPT(ExitFPCRCheck, EXITFPCRCHECK);
    if (ExitFPCRCheck() == FEXCore::Config::CONFIG_EXITFPCRCHECK_AFP && !HostFeatures.SupportsAFP) {
      ExitFunction = &ExitFunctionECSkipFPCR;
      ExitFunctionCounted = &ExitFunctionECCountedSkipFPCR;
      LogMan::Msg::IFmt("FEX: Exits to native code skip the FPCR check");
    }

    FEX_CONFIG_OPT(ExitDoorbellFromFrame, EXITDOORBELLFROMFRAME);
    if (ExitDoorbellFromFrame()) {
      const bool SkipFPCR = ExitFunction == &ExitFunctionECSkipFPCR;
      ExitFunction = SkipFPCR ? &ExitFunctionECSkipFPCRFrameDoorbell : &ExitFunctionECFrameDoorbell;
      ExitFunctionCounted = SkipFPCR ? &ExitFunctionECCountedSkipFPCRFrameDoorbell : &ExitFunctionECCountedFrameDoorbell;
      LogMan::Msg::IFmt("FEX: Exits to native code read the suspend doorbell from the frame");
    }

    CTX = FEXCore::Context::Context::CreateNewContext(HostFeatures);
    CTX->SetCPUIDHostFeatures(FEX::Windows::FetchCPUIDFeatureRegisters());
  }

  CTX->SetSignalDelegator(SignalDelegator.get());
  CTX->SetSyscallHandler(SyscallHandler.get());

  FEX_CONFIG_OPT(SuspendWithoutPoll, SUSPENDWITHOUTPOLL);
  if (SuspendWithoutPoll()) {
    if (FEX::Windows::UnixLib::InstallSuspendHandler(&SuspendProcessConfig)) {
      __atomic_store_n(&SuspendProcessConfig.SuspendRedirectStub, reinterpret_cast<uint64_t>(&SuspendRedirectStub), __ATOMIC_RELEASE);
      CTX->SetCodeBufferRangeCallback(&OnSuspendCodeBufferAlloc, &OnSuspendCodeBufferFree);
      CTX->SetSuspendWithoutPollActive(true);
    } else {
      LogMan::Msg::EFmt("FEX: SuspendWithoutPoll requested, but FEXUnixLib SIGUSR1 handler is unavailable; keeping doorbell polls");
    }
  }

  CTX->InitCore();
  if (CTX->IsSuspendWithoutPollActive()) {
    const auto& Config = SignalDelegator->GetConfig();
    __atomic_store_n(&SuspendProcessConfig.DispatcherJumpCheckBegin, Config.DispatcherJumpCheckBegin, __ATOMIC_RELEASE);
    __atomic_store_n(&SuspendProcessConfig.DispatcherJumpCheckEnd, Config.DispatcherJumpCheckEnd, __ATOMIC_RELEASE);
    __atomic_store_n(&SuspendProcessConfig.DispatcherRetCheckBegin, Config.DispatcherRetCheckBegin, __ATOMIC_RELEASE);
    __atomic_store_n(&SuspendProcessConfig.DispatcherRetCheckEnd, Config.DispatcherRetCheckEnd, __ATOMIC_RELEASE);
    LogMan::Msg::IFmt("FEX: Suspending without JIT doorbell polls");
  }
  Exception::HandlerConfig.emplace();
  InvalidationTracker.emplace(*CTX, Threads, WineFixesMemoryInfo);
  ImageTracker.emplace(*CTX, false);
  FEX_CONFIG_OPT(NativeLeafCalls, NATIVELEAFCALLS);
  FEX_CONFIG_OPT(TrustReadOnlyData, TRUSTREADONLYDATA);
  if (NativeLeafCalls() && TrustReadOnlyData()) {
    NativeLeaves.emplace();
  }

  auto MainModule = reinterpret_cast<__TEB*>(NtCurrentTeb())->Peb->ImageBaseAddress;
  HandleImageMap(reinterpret_cast<uint64_t>(MainModule), true);

  // FEX_ABIFLAGS acts on the main executable's .text and nowhere else (jdrly/gw2-on-mac#390)
  FEX_CONFIG_OPT(ABIFlags, ABIFLAGS);
  if (ABIFlags() != FEXCore::Config::CONFIG_ABIFLAGS_OFF) {
    auto* Nt = RtlImageNtHeader(MainModule);
    auto* Section = IMAGE_FIRST_SECTION(Nt);
    for (auto* SectionsEnd = Section + Nt->FileHeader.NumberOfSections; Section != SectionsEnd; Section++) {
      if (memcmp(Section->Name, ".text\0\0\0", IMAGE_SIZEOF_SHORT_NAME) == 0) {
        const uint64_t Begin = reinterpret_cast<uint64_t>(MainModule) + Section->VirtualAddress;
        const uint64_t End = Begin + Section->Misc.VirtualSize;
        CTX->SetABIFlagsRange(Begin, End);
        LogMan::Msg::IFmt("FEX: ABIFlags {} in the main executable's .text {:x}-{:x}", ABIFlags(), Begin, End);
        break;
      }
    }
  }

  // FEX_INLINECALLSITES names call sites in the main executable by their offset from its image base (jdrly/gw2-on-mac#408)
  CTX->LoadInlineCallSites(reinterpret_cast<uint64_t>(MainModule), RtlImageNtHeader(MainModule)->OptionalHeader.SizeOfImage);

  HandleImageMap(NtDllBase);

  CPUFeatures.emplace(*CTX);

  X64ReturnInstr = ::VirtualAlloc(nullptr, FEXCore::Utils::FEX_PAGE_SIZE, MEM_COMMIT | MEM_TOP_DOWN, PAGE_EXECUTE_READWRITE);
  // The program has this address on its stack as a return address, and the page stays
  FEX::Windows::Reservations::Remove(X64ReturnInstr);
  InvalidationTracker->HandleMemoryProtectionNotification(reinterpret_cast<uint64_t>(X64ReturnInstr), FEXCore::Utils::FEX_PAGE_SIZE,
                                                          PAGE_EXECUTE_READ);
  *reinterpret_cast<uint8_t*>(X64ReturnInstr) = 0xc3;

  const uintptr_t KiUserExceptionDispatcherFFS = reinterpret_cast<uintptr_t>(GetProcAddress(NtDll, "KiUserExceptionDispatcher"));
  Exception::KiUserExceptionDispatcher = NtDllRedirectionLUT[KiUserExceptionDispatcherFFS - NtDllBase] + NtDllBase;

  FEX_CONFIG_OPT(X87ReducedPrecisionConfig, X87REDUCEDPRECISION);
  X87ReducedPrecision = X87ReducedPrecisionConfig();
  FEX_CONFIG_OPT(ProfileStats, PROFILESTATS);
  FEX_CONFIG_OPT(StartupSleep, STARTUPSLEEP);
  FEX_CONFIG_OPT(StartupSleepProcName, STARTUPSLEEPPROCNAME);

  if (IsWine && ProfileStats()) {
    StatAllocHandler = fextl::make_unique<FEX::Windows::StatAlloc>(FEXCore::SHMStats::AppType::WIN_ARM64EC);
  }

  if (StartupSleep() && (StartupSleepProcName().empty() || AppConfigName == StartupSleepProcName())) {
    LogMan::Msg::IFmt("[{}][{}] Sleeping for {} seconds", GetCurrentProcessId(), AppConfigName, StartupSleep());
    std::this_thread::sleep_for(std::chrono::seconds(StartupSleep()));
  }

  InstallHardwareTSOHooks(NtDll);
  return STATUS_SUCCESS;
}

// Wine calls this around NtTerminateProcess(0), which kills every other thread wherever it is before the caller runs the
// DLL detach routines. A thread killed while it holds a JIT lock, such as the lookup cache lock taken to compile or look
// up a block, leaves it held for good, and the caller hangs once it needs that lock. So suspend the other threads first,
// as ThreadTerm does for one thread, and pause FEX's own background threads. FEX takes its locks only in the JIT or in
// syscall callbacks, where Wine suspends a thread cooperatively once it holds none, except for the pause below. A call
// for another process, or for the current one by handle, which ends it without running more code in it, needs nothing.
void ProcessTerm(HANDLE Handle, BOOL After, NTSTATUS Status) {
  if (Handle) {
    if (Handle == NtCurrentProcess() && !After) {
      // The last call of a normal exit, once the DLL detach routines ran
      FEXCore::BlockMap::Seal();
    }
    return;
  }

  if (After) {
    for (auto Thread : TerminationSuspendedThreads) {
      if (!NT_SUCCESS(Status)) {
        NtResumeThread(Thread, nullptr);
      }
      NtClose(Thread);
    }
    TerminationSuspendedThreads.clear();
    if (!NT_SUCCESS(Status)) {
      CTX->ResumeBackgroundThreads();
      TerminatingThread.store(0, std::memory_order_release);
    }
    return;
  }

  // Claimed before taking the mutex, so that a thread suspending this one in ThreadTerm from now on sees the claim,
  // and so that any other thread terminating the process at the same time waits here to be killed.
  const auto Self = GetCurrentThreadId();
  for (DWORD Expected = 0;
       !TerminatingThread.compare_exchange_strong(Expected, Self, std::memory_order_acq_rel, std::memory_order_acquire) && Expected != Self;
       Expected = 0) {
    WaitForTermination();
  }

  fextl::vector<HANDLE> Candidates;
  {
    std::scoped_lock Lock(ThreadCreationMutex);

    constexpr ACCESS_MASK Access = THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT;
    HANDLE Thread {};
    bool Keep {};
    HANDLE Next;
    while (!NtGetNextThread(NtCurrentProcess(), Thread, Access, 0, 0, &Next)) {
      if (Thread && !Keep) {
        NtClose(Thread);
      }
      Thread = Next;
      Keep = false;

      THREAD_BASIC_INFORMATION Info;
      if (NtQueryInformationThread(Thread, ThreadBasicInformation, &Info, sizeof(Info), nullptr)) {
        continue;
      }
      const auto ThreadTID = static_cast<DWORD>(reinterpret_cast<uintptr_t>(Info.ClientId.UniqueThread));
      if (ThreadTID == Self || !Threads.contains(ThreadTID)) {
        continue;
      }
      Candidates.push_back(Thread);
      Keep = true;
    }
    if (Thread && !Keep) {
      NtClose(Thread);
    }
  }

  // The suspends are requested and waited for without the mutex, which a thread may need before it can suspend, and
  // outside of the syscall callback state, after taking a suspend of this thread requested meanwhile: a thread in
  // ThreadTerm that suspended this one waits for that suspend before it sees the claim, and without msync the wait goes
  // to the server, which holds every wait of a thread it has marked suspended. See SuspendThreadsForTermination.
  const auto Prev = LeaveSyscallCallback();
  TerminationSuspendedThreads =
    FEX::Windows::SuspendThreadsForTermination(Candidates, [](HANDLE Thread) { return NtSuspendThread(Thread, nullptr); });
  for (auto Thread : Candidates) {
    if (std::ranges::find(TerminationSuspendedThreads, Thread) == TerminationSuspendedThreads.end()) {
      NtClose(Thread);
    }
  }

  // With the guest threads stopped, a store the disk cache writer has in progress can finish. With a disk cache, this
  // waits for the writer's mutex outside of the syscall callback state. Our arm64 builds don't enable the disk cache, so
  // there is no writer and this takes no lock.
  CTX->PauseBackgroundThreads();
  GetCPUArea().Area->InSyscallCallback = Prev;
}

// FEX_SUSPENDWITHOUTPOLL (jdrly/gw2-on-mac#410): finish suspending a thread once it has reached a safe guest
// basic-block boundary (or unit entry/exit). At a safe boundary all x87 state is already flushed to CPUState, so
// ReconstructX87State must not replay a stale map from an earlier block.
static bool CompleteSafePointSuspend(const ThreadCPUArea CPUArea, FEXCore::Core::InternalThreadState* Thread,
                                     ARM64_NT_CONTEXT& NativeContext, uint64_t TargetHostPC, bool UseExplicitGuestRIP,
                                     uint64_t ExplicitGuestRIP) {
  auto* Data = GetFrontendThreadData(Thread);
  if (Data->SuspendState) {
    __atomic_store_n(&Data->SuspendState->ScratchCheckBegin, uint64_t {0}, __ATOMIC_RELEASE);
    __atomic_store_n(&Data->SuspendState->ScratchCheckEnd, uint64_t {0}, __ATOMIC_RELEASE);
  }
  Data->SuspendScratch = {};
  Data->SuspendXOLSteps = 0;

  const auto& Config = SignalDelegator->GetConfig();
  auto& State = Thread->CurrentFrame->State;
  if (UseExplicitGuestRIP) {
    State.rip = ExplicitGuestRIP;
  } else {
    // The RIP entries map a host PC to the last guest instruction there, which can be past the start of the block
    FEXCore::Context::Context::SuspendBlockInfo Info;
    const bool AtSafePoint = CTX->LookupSuspendBlockInfo(Thread, TargetHostPC, Info) && Info.IsAtSafePoint;
    State.rip = AtSafePoint ? Info.SafePointRIP : CTX->RestoreRIPFromHostPC(Thread, TargetHostPC);
  }

  for (size_t i = 0; i < Config.SRAGPRCount; i++) {
    State.gregs[i] = NativeContext.X[Config.SRAGPRMapping[i]];
  }
  for (size_t i = 0; i < Config.SRAFPRCount; i++) {
    memcpy(State.xmm.sse.data[i], &NativeContext.V[Config.SRAFPRMapping[i]], sizeof(__uint128_t));
  }
  const uint32_t EFlags = CTX->ReconstructCompactedEFLAGS(Thread, true, NativeContext.X, NativeContext.Cpsr);
  CTX->SetFlagsFromCompactedEFLAGS(Thread, EFlags);

  NativeContext = Exception::StoreStateToPackedECContext(Thread, NativeContext.Fpcr, NativeContext.Fpsr);
  LogMan::Msg::DFmt("Suspending (no-poll): RIP: {:X} SP: {:X}", NativeContext.Pc, NativeContext.Sp);
  CPUArea.Area->InSimulation = 0;
  *CPUArea.Area->SuspendDoorbell = 0;
  return true;
}

// Relocates the enclosing non-safe-point chunk around TargetPC into this thread's private MAP_JIT scratch buffer and
// sets NativeContext.Pc to its entry. Returns true when NativeContext is ready to continue (either suspended or into
// the scratch buffer).
static bool StartSuspendXOL(const ThreadCPUArea CPUArea, FEXCore::Core::InternalThreadState* Thread, ARM64_NT_CONTEXT& NativeContext,
                            uint64_t TargetPC, FEX::Windows::SuspendRelocator::Mode RelocMode) {
  using namespace FEX::Windows::SuspendRelocator;
  auto* Data = GetFrontendThreadData(Thread);

  auto ClearScratchState = [&]() {
    if (Data->SuspendState) {
      __atomic_store_n(&Data->SuspendState->ScratchCheckBegin, uint64_t {0}, __ATOMIC_RELEASE);
      __atomic_store_n(&Data->SuspendState->ScratchCheckEnd, uint64_t {0}, __ATOMIC_RELEASE);
    }
    Data->SuspendScratch = {};
    Data->SuspendXOLSteps = 0;
  };
  auto FallbackToTarget = [&]() {
    ClearScratchState();
    NativeContext.Pc = TargetPC;
    if (RelocMode == Mode::Suspend) {
      Exception::ReconstructThreadState(Thread, NativeContext);
      NativeContext = Exception::StoreStateToPackedECContext(Thread, NativeContext.Fpcr, NativeContext.Fpsr);
      CPUArea.Area->InSimulation = 0;
      *CPUArea.Area->SuspendDoorbell = 0;
    }
    return true;
  };

  FEXCore::Context::Context::SuspendBlockInfo BlockInfo;
  if (!CTX->LookupSuspendBlockInfo(Thread, TargetPC, BlockInfo)) {
    return FallbackToTarget();
  }

  if (RelocMode == Mode::Suspend && BlockInfo.IsAtSafePoint) {
    return CompleteSafePointSuspend(CPUArea, Thread, NativeContext, TargetPC, false, 0);
  }

  // Determine the executable region enclosing TargetPC without crossing into literal data.
  uint64_t RegionBegin = BlockInfo.CodeBegin;
  uint64_t RegionEnd = BlockInfo.SubblocksEnd;
  if (TargetPC >= BlockInfo.JumpThunksBegin && TargetPC < BlockInfo.CodeOnlyEnd) {
    // Out-of-line stubs with interleaved literal data: PendingIndirectSites (LookupLabel, ArmLabel + dc32,
    // ThunkLabel + 24B ExitFunctionLinkData) and PendingJumpThunks (4 insns + 24B ExitFunctionLinkData).
    // Execution only moves forward inside a stub; stop at the stub's terminating branch so RelocateWindow never
    // reads trailing literal words.
    RegionBegin = TargetPC;
    RegionEnd = TargetPC;
    const uint64_t Limit = std::min<uint64_t>(TargetPC + 80ULL, BlockInfo.CodeOnlyEnd);
    while (RegionEnd < Limit) {
      const uint32_t Insn = *reinterpret_cast<const uint32_t*>(RegionEnd);
      RegionEnd += 4;
      if (detail::IsBLR(Insn)) {
        break;
      }
      if (detail::IsBR(Insn)) {
        const uint8_t Rn = static_cast<uint8_t>((Insn >> 5) & 0x1FU);
        // LookupLabel ends at `br TMP2` (x11); ThunkLabel / PendingJumpThunk only stop at `br TMP1` (x10) when
        // started directly on it (an earlier `b l_DoLink` branches past `br TMP1` to `l_DoLink..blr TMP1`).
        if (Rn != 10 || RegionEnd == TargetPC + 4) {
          break;
        }
      }
      if (RegionEnd == TargetPC + 4 && detail::IsB(Insn)) {
        break;
      }
    }
  } else if (TargetPC >= BlockInfo.SubblocksEnd && TargetPC < BlockInfo.JumpThunksBegin) {
    RegionBegin = BlockInfo.SubblocksEnd;
    RegionEnd = BlockInfo.JumpThunksBegin;
  }

  if (!Data->SuspendScratchBuf) {
    Data->SuspendScratchBuf = static_cast<uint8_t*>(FEXCore::Allocator::VirtualAllocJIT(kScratchBufferSize));
    if (!Data->SuspendScratchBuf) {
      LogMan::Msg::EFmt("FEX: Failed to allocate per-thread suspend scratch buffer");
      return FallbackToTarget();
    }
  }

  uint64_t WinBegin {};
  uint64_t WinEnd {};
  if (!ComputeWindow(TargetPC, RegionBegin, RegionEnd, BlockInfo.SafePoints, WinBegin, WinEnd)) {
    return FallbackToTarget();
  }

  bool Relocated = false;
  {
    FEXCore::Allocator::ScopedJITWrite JITWrite;
    Relocated = RelocateWindow(TargetPC, WinBegin, WinEnd, BlockInfo.SafePoints, Data->SuspendScratchBuf, kScratchBufferSize, RelocMode,
                               static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, SuspendDoorbell)), Data->SuspendScratch);
  }
  if (!Relocated) {
    return FallbackToTarget();
  }

  __builtin___clear_cache(reinterpret_cast<char*>(Data->SuspendScratchBuf),
                          reinterpret_cast<char*>(Data->SuspendScratchBuf + Data->SuspendScratch.TotalBytesWritten));
  if (Data->SuspendState) {
    __atomic_store_n(&Data->SuspendState->ScratchCheckEnd, Data->SuspendScratch.CheckWindowEnd, __ATOMIC_RELEASE);
    __atomic_store_n(&Data->SuspendState->ScratchCheckBegin, Data->SuspendScratch.CheckWindowBegin, __ATOMIC_RELEASE);
  }
  NativeContext.Pc = Data->SuspendScratch.ScratchEntryPC;
  return true;
}

// Suspends immediately if TargetPC is a recorded safe point, otherwise advances out-of-line to the next safe point.
// This also follows 1-instruction `l_CallReturn` branch shims (e.g. reduced-precision x87 call return targets) so a
// predicted return never packs guest state with the caller's call RIP.
static bool SuspendAtOrAdvanceToSafePoint(const ThreadCPUArea CPUArea, FEXCore::Core::InternalThreadState* Thread,
                                          ARM64_NT_CONTEXT& NativeContext, uint64_t TargetPC) {
  using namespace FEX::Windows::SuspendRelocator;
  auto* Data = GetFrontendThreadData(Thread);
  FEXCore::Context::Context::SuspendBlockInfo TargetInfo;
  if (CTX->LookupSuspendBlockInfo(Thread, TargetPC, TargetInfo) && !TargetInfo.IsAtSafePoint) {
    if (++Data->SuspendXOLSteps <= 64) {
      const bool Rung = CPUArea.Area->SuspendDoorbell && __atomic_load_n(CPUArea.Area->SuspendDoorbell, __ATOMIC_RELAXED) != 0;
      return StartSuspendXOL(CPUArea, Thread, NativeContext, TargetPC, Rung ? Mode::Suspend : Mode::ContinueCheck);
    }
    LogMan::Msg::EFmt("FEX: SuspendWithoutPoll XOL step limit reached at {:X}", TargetPC);
  }
  return CompleteSafePointSuspend(CPUArea, Thread, NativeContext, TargetPC, false, 0);
}

static bool HandleSuspendXOLTrap(const ThreadCPUArea CPUArea, FEXCore::Core::InternalThreadState* Thread, ARM64_NT_CONTEXT& NativeContext,
                                 const FEX::Windows::SuspendRelocator::TrapEntry& Trap) {
  using namespace FEX::Windows::SuspendRelocator;
  auto* Data = GetFrontendThreadData(Thread);
  const auto ClearScratchCheck = [&]() {
    if (Data->SuspendState) {
      __atomic_store_n(&Data->SuspendState->ScratchCheckBegin, uint64_t {0}, __ATOMIC_RELEASE);
      __atomic_store_n(&Data->SuspendState->ScratchCheckEnd, uint64_t {0}, __ATOMIC_RELEASE);
    }
  };

  switch (Trap.Kind) {
  case TrapKind::ContinueTarget:
    // SharedContinueTrap in ContinueCheckMode: X10 holds the TargetHostPC.
    ClearScratchCheck();
    return SuspendAtOrAdvanceToSafePoint(CPUArea, Thread, NativeContext, NativeContext.X10);

  case TrapKind::DirectBranch:
  case TrapKind::DirectCall:
    ClearScratchCheck();
    return SuspendAtOrAdvanceToSafePoint(CPUArea, Thread, NativeContext, Trap.TargetHostPC);

  case TrapKind::IndirectBranch:
  case TrapKind::IndirectCall:
  case TrapKind::IndirectRet: {
    const uint64_t TargetPC =
      (Trap.Reg < 29) ? NativeContext.X[Trap.Reg] : (Trap.Reg == 29 ? NativeContext.Fp : (Trap.Reg == 30 ? NativeContext.Lr : 0));

    if (CTX->IsAddressInCodeBuffer(Thread, TargetPC)) {
      // L1 hit or call-ret stack hit: verify TargetPC is a real safe point (following any l_CallReturn branch shim).
      ClearScratchCheck();
      return SuspendAtOrAdvanceToSafePoint(CPUArea, Thread, NativeContext, TargetPC);
    }
    if (TargetPC == Thread->CurrentFrame->Pointers.ExitFunctionEC) {
      // Native ARM64EC exit: ExitFunctionEC checks SuspendDoorbell and traps at ExitFunctionSuspendPoint.
      ClearScratchCheck();
      Data->SuspendScratch = {};
      Data->SuspendXOLSteps = 0;
      NativeContext.Pc = TargetPC;
      return true;
    }
    if (Trap.Kind == TrapKind::IndirectCall) {
      // Only non-returning dispatcher entries (DispatcherLoopTop for indirect calls / CheckTF, and
      // ExitFunctionLinker / ExitFunctionArmer / ExitFunctionLinkerIndirect which read trailing metadata at LR)
      // leave scratch with OrigPC + 4. Every other indirect call target (returning dispatcher ABI thunks such as
      // F64*/SoftFloat and C++ runtime helpers such as CPUID/XGetBV/RDRAND) returns via `ret`, so keep scratch
      // intact and return to Trap.ScratchNextPC.
      const auto& Ptrs = Thread->CurrentFrame->Pointers;
      const auto& SigConfig = SignalDelegator->GetConfig();
      if (TargetPC == Ptrs.DispatcherLoopTop || TargetPC == Ptrs.ExitFunctionLinker ||
          (SigConfig.ExitFunctionArmer && TargetPC == SigConfig.ExitFunctionArmer) ||
          (SigConfig.ExitFunctionLinkerIndirect && TargetPC == SigConfig.ExitFunctionLinkerIndirect)) {
        ClearScratchCheck();
        NativeContext.Lr = Trap.OrigPC + 4;
        Data->SuspendScratch = {};
        Data->SuspendXOLSteps = 0;
        NativeContext.Pc = TargetPC;
        return true;
      }
      NativeContext.Lr = Trap.ScratchNextPC;
      NativeContext.Pc = TargetPC;
      return true;
    }
    if (IsDispatcherAddress(TargetPC)) {
      // Non-returning dispatcher target via `br`/`ret` (DispatcherLoopTop, syscall dispatcher, synchronous fault).
      ClearScratchCheck();
      Data->SuspendScratch = {};
      Data->SuspendXOLSteps = 0;
      NativeContext.Pc = TargetPC;
      return true;
    }
    // e.g. CallbackReturn (`ret`)
    ClearScratchCheck();
    Data->SuspendScratch = {};
    Data->SuspendXOLSteps = 0;
    NativeContext.Pc = TargetPC;
    return true;
  }
  }
  return false;
}

// Before resuming JIT code via NtContinueNative after a transparent fault, close the signal race window inside
// NtContinueNative by either suspending immediately (if the doorbell is already rung) or running the rest of the
// current basic block in ContinueCheckMode.
static void PrepareContinueToJIT(const ThreadCPUArea CPUArea, ARM64_NT_CONTEXT& NativeContext) {
  auto* Thread = CPUArea.ThreadState();
  if (!CTX || !CTX->IsSuspendWithoutPollActive() || !Thread || !CPUArea.Area->InSimulation ||
      !CTX->IsAddressInCodeBuffer(Thread, NativeContext.Pc)) {
    return;
  }
  ScopedCallbackDisable guard;
  const bool Rung = CPUArea.Area->SuspendDoorbell && __atomic_load_n(CPUArea.Area->SuspendDoorbell, __ATOMIC_RELAXED) != 0;
  GetFrontendThreadData(Thread)->SuspendXOLSteps = 0;
  StartSuspendXOL(CPUArea, Thread, NativeContext, NativeContext.Pc,
                  Rung ? FEX::Windows::SuspendRelocator::Mode::Suspend : FEX::Windows::SuspendRelocator::Mode::ContinueCheck);
}

// The JIT's PC of the call to the native leaf a thread is in. The call may have run out of line, see StartSuspendXOL.
static uint64_t NativeLeafCallSite(FEXCore::Core::InternalThreadState* Thread, const ARM64_NT_CONTEXT& NativeContext) {
  const uint64_t Site = FEX::Windows::NativeLeaves::CallSite(NativeContext.Lr);
  return IsSuspendScratchAddress(Thread, Site) ? GetFrontendThreadData(Thread)->SuspendScratch.LookupOrigPC(Site) : Site;
}

// Goes back from the native leaf to its call. A leaf changes nothing the call needs before the last instruction that can
// fault, see NativeLeaves.S.
static void RewindNativeLeaf(FEXCore::Core::InternalThreadState* Thread, ARM64_NT_CONTEXT& NativeContext) {
  const uint64_t Site = NativeLeafCallSite(Thread, NativeContext);
  if (IsSuspendScratchAddress(Thread, NativeContext.Lr)) {
    auto* Data = GetFrontendThreadData(Thread);
    if (Data->SuspendState) {
      __atomic_store_n(&Data->SuspendState->ScratchCheckBegin, uint64_t {0}, __ATOMIC_RELEASE);
      __atomic_store_n(&Data->SuspendState->ScratchCheckEnd, uint64_t {0}, __ATOMIC_RELEASE);
    }
    Data->SuspendScratch = {};
  }
  NativeContext.Pc = Site;
}

// Returns true if exception dispatch should be halted and the execution context restored to NativeContext
bool ResetToConsistentStateImpl(const ThreadCPUArea CPUArea, EXCEPTION_RECORD* Exception, CONTEXT* GuestContext, ARM64_NT_CONTEXT* NativeContext) {
  auto Thread = CPUArea.ThreadState();
  FEXCORE_PROFILE_ACCUMULATION(Thread, AccumulatedSignalTime);
  LogMan::Msg::DFmt("Exception: Code: {:X} Address: {:X}", Exception->ExceptionCode, reinterpret_cast<uintptr_t>(Exception->ExceptionAddress));

  if (NativeContext->Pc == reinterpret_cast<uint64_t>(&ExitFunctionSuspendPoint)) {
    // A suspend interrupt can occur in ExitFunctionEC before InSimulation is unset and set SuspendDoorbell. If this
    // occurs then it is still our duty to cooperatively suspend with an appropriate context. To support this, after
    // unsetting InSimulation a brk #0xCAFE instruction will be raised that we can handle here.
    NativeContext->Pc = reinterpret_cast<uintptr_t>(&ExitFunctionSuspendResumePoint); // Jump to the suspend resume point.
    *CPUArea.Area->SuspendDoorbell = 0;
    return true;
  }

  if (CTX->IsSuspendWithoutPollActive()) {
    // 1. SIGUSR1 redirected an interrupted JIT PC to SuspendRedirectStub (`brk #0xCAF0`).
    if (Exception->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION &&
        NativeContext->Pc == reinterpret_cast<uint64_t>(&SuspendRedirectStub)) {
      auto* Data = GetFrontendThreadData(Thread);
      const uint64_t OrigPC = Data->SuspendState ? __atomic_exchange_n(&Data->SuspendState->InterruptedPC, uint64_t {0}, __ATOMIC_ACQ_REL) : 0;
      if (OrigPC) {
        NativeContext->Pc = OrigPC;
        Data->SuspendXOLSteps = 0;
        if (CPUArea.Area->SuspendDoorbell && __atomic_load_n(CPUArea.Area->SuspendDoorbell, __ATOMIC_RELAXED) != 0 &&
            CTX->IsAddressInCodeBuffer(Thread, OrigPC)) {
          return StartSuspendXOL(CPUArea, Thread, *NativeContext, OrigPC, FEX::Windows::SuspendRelocator::Mode::Suspend);
        }
        return true;
      }
    }

    // 2. Dispatcher jump-to-JIT doorbell check trapped (`brk #0xCAF2`): X10 holds target JIT PC (or
    // DispatcherLoopTop when ExitFunctionLink / ExitFunctionLinkIndirect fell back for an ARM64EC or unlinked target).
    const auto& SigConfig = SignalDelegator->GetConfig();
    if (Exception->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION && SigConfig.DispatcherJumpTrap &&
        NativeContext->Pc == SigConfig.DispatcherJumpTrap) {
      if (NativeContext->X10 == Thread->CurrentFrame->Pointers.DispatcherLoopTop) {
        NativeContext->Pc = NativeContext->X10;
        return true;
      }
      GetFrontendThreadData(Thread)->SuspendXOLSteps = 0;
      return SuspendAtOrAdvanceToSafePoint(CPUArea, Thread, *NativeContext, NativeContext->X10);
    }

    // 3. Exception or XOL trap inside this thread's private suspend scratch buffer.
    if (IsSuspendScratchAddress(Thread, NativeContext->Pc)) {
      auto* Data = GetFrontendThreadData(Thread);
      if (Exception->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION) {
        const uint32_t Word = *reinterpret_cast<uint32_t*>(NativeContext->Pc);
        if (Word == FEX::Windows::SuspendRelocator::kXOLTrapInsn) {
          if (const auto* Trap = Data->SuspendScratch.FindTrap(NativeContext->Pc)) {
            return HandleSuspendXOLTrap(CPUArea, Thread, *NativeContext, *Trap);
          }
        }
        if (Word == FEX::Windows::SuspendRelocator::kHelperRetTrapInsn) {
          // Already executing in scratch; skip the post-helper doorbell check and finish the block.
          NativeContext->Pc += 4;
          return true;
        }
      }

      // A genuine fault (SIGSEGV, SIGBUS, SMC, CallRetStack, guest brk/hlt) occurred while executing a relocated
      // instruction in scratch: translate PC back to its original JIT PC and fall through to normal fault handling.
      const uint64_t OrigPC = Data->SuspendScratch.LookupOrigPC(NativeContext->Pc);
      if (Data->SuspendState) {
        __atomic_store_n(&Data->SuspendState->ScratchCheckBegin, uint64_t {0}, __ATOMIC_RELEASE);
        __atomic_store_n(&Data->SuspendState->ScratchCheckEnd, uint64_t {0}, __ATOMIC_RELEASE);
      }
      Data->SuspendScratch = {};
      if (OrigPC) {
        NativeContext->Pc = OrigPC;
      }
    }

    // 4. Post-helper return doorbell check trapped (`brk #0xCAF3`) inside a JIT CodeBuffer: SIGUSR1 rang the
    // doorbell while inside a returning C++ helper or dispatcher ABI thunk. Advance past the brk and finish the block.
    if (Exception->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION && CTX->IsAddressInCodeBuffer(Thread, NativeContext->Pc) &&
        *reinterpret_cast<uint32_t*>(NativeContext->Pc) == FEX::Windows::SuspendRelocator::kHelperRetTrapInsn) {
      NativeContext->Pc += 4;
      GetFrontendThreadData(Thread)->SuspendXOLSteps = 0;
      return StartSuspendXOL(CPUArea, Thread, *NativeContext, NativeContext->Pc, FEX::Windows::SuspendRelocator::Mode::Suspend);
    }
  }

  // Resumes at the instruction the block was interrupted in, in the dispatcher
  const auto RestartBlock = [&](bool SingleStep) {
    Exception::ReconstructThreadState(Thread, *NativeContext);
    NativeContext->Pc = CPUArea.DispatcherLoopTopEnterECFillSRA();
    NativeContext->Sp = CPUArea.EmulatorStackBase();
    NativeContext->X11 = SingleStep;                               // ENTRY_FILL_SRA_SINGLE_INST_REG
    NativeContext->X17 = reinterpret_cast<uint64_t>(CPUArea.Area); // Set EC_ENTRY_CPUAREA_REG
  };

  if (FEX::Windows::IsDataAccessViolation(*Exception)) {
    const auto FaultAddress = static_cast<uint64_t>(Exception->ExceptionInformation[1]);

    if (FEX::Windows::CallRetStack::HandleAccessViolation(Thread, FaultAddress, NativeContext->X17)) {
      return true;
    }

    if (FEX::Windows::JITGuardPage::HandleJITGuardPage(Thread, reinterpret_cast<void*>(FaultAddress), NativeContext->X,
                                                       reinterpret_cast<__uint128_t*>(NativeContext->V), &NativeContext->Pc)) {
      return true;
    }

    std::scoped_lock Lock(ThreadCreationMutex);
    auto* FrontendData = GetFrontendThreadData(Thread);
    if (InvalidationTracker && InvalidationTracker->HandleRWXAccessViolation(Thread, NativeContext->Pc, FaultAddress,
                                                                             FEX::Windows::IsWriteAccessViolation(*Exception),
                                                                             FrontendData ? &FrontendData->LastWriteRetry : nullptr)) {
      FEXCORE_PROFILE_INSTANT_INCREMENT(Thread, AccumulatedSMCCount, 1);
      // The write of a split atomic comes from FEX's emulation of it, not from the JIT
      const bool InAtomic = FrontendData && FrontendData->UnalignedAccess.IsProbing();
      // A leaf goes back into the block that called it, so its write is one of that block's
      const bool InLeaf = FEX::Windows::NativeLeaves::Contains(NativeContext->Pc);
      const uint64_t BlockPC = InLeaf ? NativeLeafCallSite(Thread, *NativeContext) : NativeContext->Pc;
      CTX->SyncCurrentBlock(Thread, BlockPC);
      const bool InlineSMC = (InAtomic || CTX->IsAddressInCodeBuffer(Thread, BlockPC)) && !CTX->IsCurrentBlockSingleInst(Thread) &&
                             CTX->IsAddressInCurrentBlock(Thread, FaultAddress & FEXCore::Utils::FEX_PAGE_MASK, FEXCore::Utils::FEX_PAGE_SIZE);
      if (InlineSMC && InAtomic) {
        LogMan::Msg::DFmt("Handled inline self-modifying code of a split atomic: fault: {:X}", FaultAddress);
        FrontendData->UnalignedAccess.RestartBlock(NativeContext->Pc, NativeContext->Sp);
      } else if (InlineSMC) {
        // If we are not patching ourself (single inst block case) and potentially patching the current block, this is inline SMC. Reconstruct the current context (before the SMC write) then single step the write to reduce it to regular SMC.
        if (InLeaf) {
          RewindNativeLeaf(Thread, *NativeContext);
        }
        const uint64_t HostPc = NativeContext->Pc;
        RestartBlock(true);
        LogMan::Msg::DFmt("Handled inline self-modifying code: pc: {:X} rip: {:X} fault: {:X}", HostPc, Thread->CurrentFrame->State.rip,
                          FaultAddress);
      } else {
        LogMan::Msg::DFmt("Handled self-modifying code: pc: {:X} fault: {:X}", NativeContext->Pc, FaultAddress);
      }

      return true;
    }
  }

  if (GetFrontendThreadData(Thread)->UnalignedAccess.HandleFault(*Exception, NativeContext->Pc, NativeContext->Sp)) {
    return true;
  }

  bool IsJIT = CTX->IsAddressInCodeBuffer(Thread, NativeContext->Pc);
  if (Exception->ExceptionCode == EXCEPTION_DATATYPE_MISALIGNMENT) {
    if (Exception::HandleUnalignedAccess(CPUArea, *NativeContext, *Exception, IsJIT)) {
      LogMan::Msg::DFmt("Handled unaligned atomic: new pc: {:X}", NativeContext->Pc);
      return true;
    }
    if (GetFrontendThreadData(Thread)->UnalignedAccess.RestartsBlock()) {
      // Inline self-modifying code, as for a store of the JIT above
      RestartBlock(true);
      return true;
    }
  }

  if (NativeContext->Pc == reinterpret_cast<uint64_t>(&FEXCore::Assert::ForcedAssert)) {
    LogMan::Msg::DFmt("FEX: Forced assert");
    NtTerminateProcess(NtCurrentProcess(), 0x42);
  }

  if (FEX::Windows::NativeLeaves::Contains(NativeContext->Pc)) {
    RewindNativeLeaf(Thread, *NativeContext);
    IsJIT = CTX->IsAddressInCodeBuffer(Thread, NativeContext->Pc);
  }

  if (!IsJIT && !IsDispatcherAddress(NativeContext->Pc)) {
    LogMan::Msg::DFmt("Passing through exception");
    return false;
  }

  // The JIT (in EmitJITCode) emits code to check the suspend doorbell at the start of every block and at every backward branch, and raise
  // this exception if it is set. Nothing runs past it: the context is replaced below.
  if (Exception->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION && FEXCore::ArchHelpers::Arm64::HandleSuspendInterrupt(NativeContext->Pc)) {
    Exception::ReconstructThreadState(Thread, *NativeContext);
    *NativeContext = Exception::StoreStateToPackedECContext(Thread, NativeContext->Fpcr, NativeContext->Fpsr);
    LogMan::Msg::DFmt("Suspending: RIP: {:X} SP: {:X}", NativeContext->Pc, NativeContext->Sp);
    CPUArea.Area->InSimulation = 0;
    *CPUArea.Area->SuspendDoorbell = 0;
    return true;
  }

  if (IsJIT && Exception->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION &&
      FEXCore::ArchHelpers::Arm64::HandleDroppedReturnTarget(Thread, NativeContext->Pc)) {
    const uint64_t HostPc = NativeContext->Pc;
    RestartBlock(false);
    LogMan::Msg::DFmt("Returned to a dropped block: pc: {:X} rip: {:X}", HostPc, Thread->CurrentFrame->State.rip);
    // The callers of the block were often dropped with it, and each return to one would take an exception
    FEX::Windows::CallRetStack::Reset(Thread);
    return true;
  }

  if (IsEmulatorStackAddress(CPUArea, reinterpret_cast<uint64_t>(__builtin_frame_address(0)))) {
    Exception::RethrowGuestException(Thread, *Exception, *NativeContext);
    LogMan::Msg::DFmt("Rethrowing onto guest stack: {:X}", NativeContext->Sp);
    return true;
  } else {
    LogMan::Msg::EFmt("Unexpected exception in JIT code on guest stack");
    return false;
  }
}

NTSTATUS ResetToConsistentState(EXCEPTION_RECORD* Exception, CONTEXT* GuestContext, ARM64_NT_CONTEXT* NativeContext) {
  if (FEX::Windows::CPUFeatures::HandleAPFLGProbeException(
        Exception, NativeContext, [](ARM64_NT_CONTEXT* Context, BOOLEAN Alert) { return NtContinueNative(Context, Alert); })) {
    return STATUS_SUCCESS;
  }

  bool Cont {};
  {
    // The tracker can allocate with IntervalsLock held, see ResetToConsistentStateImpl
    ScopedCallbackDisable guard;
    Cont = FEX::Windows::HandleFaultSafeCopyFault(InvalidationTracker ? &*InvalidationTracker : nullptr, *Exception, NativeContext->Pc);
  }
  if (Cont) {
    NtContinueNative(NativeContext, false);
  }

  if (FEX::Windows::IsDataAccessViolation(*Exception)) {
    const auto FaultAddress = static_cast<uint64_t>(Exception->ExceptionInformation[1]);

    if (OvercommitTracker) {
      {
        ScopedCallbackDisable guard;
        Cont = OvercommitTracker->HandleAccessViolation(FaultAddress);
      }
      if (Cont) {
        const auto OvercommitCPUArea = GetCPUArea();
        PrepareContinueToJIT(OvercommitCPUArea, *NativeContext);
        EnsureHardwareTSOForContinue(OvercommitCPUArea, NativeContext->Pc);
        NtContinueNative(NativeContext, false);
      }
    }
  }

  const auto CPUArea = GetCPUArea();
  if (!CPUArea.ThreadState()) {
    return STATUS_SUCCESS;
  }

  {
    ScopedCallbackDisable guard;
    Cont = ResetToConsistentStateImpl(CPUArea, Exception, GuestContext, NativeContext);
  }

  if (Cont) {
    PrepareContinueToJIT(CPUArea, *NativeContext);
    EnsureHardwareTSOForContinue(CPUArea, NativeContext->Pc);
    NtContinueNative(NativeContext, false);
  }

  // TODO: These are super incorrect for debug registers.
  if constexpr (false) {
    auto Thread = CPUArea.ThreadState();
    auto& State = Thread->CurrentFrame->State;

    if ((GuestContext->ContextFlags & CONTEXT_DEBUG_REGISTERS) == CONTEXT_DEBUG_REGISTERS) {
      // If any of the debug register state changed then we need to invalidate.
      const bool Dr0Changed = (GuestContext->Dr0 != State.Dr[0]) || ((GuestContext->Dr7 ^ State.Dr7) & ((0b1111 << 16) | (0b11 << 0)));
      const bool Dr1Changed = (GuestContext->Dr1 != State.Dr[1]) || ((GuestContext->Dr7 ^ State.Dr7) & ((0b1111 << 20) | (0b11 << 2)));
      const bool Dr2Changed = (GuestContext->Dr2 != State.Dr[2]) || ((GuestContext->Dr7 ^ State.Dr7) & ((0b1111 << 24) | (0b11 << 4)));
      const bool Dr3Changed = (GuestContext->Dr3 != State.Dr[3]) || ((GuestContext->Dr7 ^ State.Dr7) & ((0b1111 << 28) | (0b11 << 6)));

      if (Dr0Changed || Dr1Changed || Dr2Changed || Dr3Changed) {
        std::scoped_lock Lock(ThreadCreationMutex);
        // Need to clear both context and state addresses if changed.
        // Only if the BP type was instruction class.
        if (Dr0Changed) {
          if (GuestContext->Dr0 && ((GuestContext->Dr7 >> 16) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(GuestContext->Dr0, 8, false);
          }

          if (State.Dr[0] && ((State.Dr7 >> 16) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[0], 8, false);
          }
        }
        if (Dr1Changed) {
          if (GuestContext->Dr1 && ((GuestContext->Dr7 >> 20) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(GuestContext->Dr1, 8, false);
          }

          if (State.Dr[1] && ((State.Dr7 >> 20) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[1], 8, false);
          }
        }
        if (Dr2Changed) {
          if (GuestContext->Dr2 && ((GuestContext->Dr7 >> 24) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(GuestContext->Dr2, 8, false);
          }

          if (State.Dr[2] && ((State.Dr7 >> 24) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[2], 8, false);
          }
        }
        if (Dr3Changed) {
          if (GuestContext->Dr3 && ((GuestContext->Dr7 >> 28) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(GuestContext->Dr3, 8, false);
          }

          if (State.Dr[3] && ((State.Dr7 >> 28) & 0b11) == 0) {
            InvalidationTracker->InvalidateAlignedInterval(State.Dr[3], 8, false);
          }
        }
      }

      // Update context now that we have invalidated.
      State.Dr[0] = GuestContext->Dr0;
      State.Dr[1] = GuestContext->Dr1;
      State.Dr[2] = GuestContext->Dr2;
      State.Dr[3] = GuestContext->Dr3;
      State.Dr6 = GuestContext->Dr6;
      State.Dr7 = GuestContext->Dr7;
    }
  }

  // The exception goes to the guest's handlers. ntdll converted their context from an ARM64EC one, which has no x87
  // control, status and tag words, so give them the thread's own.
  if ((GuestContext->ContextFlags & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT) {
    const auto& State = CPUArea.ThreadState()->CurrentFrame->State;
    GuestContext->FltSave.ControlWord = FEXCore::FPState::ReconstructFCW(State.FCW);
    GuestContext->FltSave.StatusWord = Exception::GetX87StatusWord(State);
    GuestContext->FltSave.TagWord = State.AbridgedFTW;
  }

  CPUArea.Area->InSimulation = false;
  CPUArea.Area->InSyscallCallback = false;
  return STATUS_SUCCESS;
}

void NotifyMemoryAlloc(void* Address, SIZE_T Size, ULONG Type, ULONG Prot, BOOL After, NTSTATUS Status) {
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return;
  }

  const bool CodeLockTaken = NotifyAroundSyscall(
    After,
    [&] { return InvalidationTracker->AllocTakesCodeAway(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), Type, Prot); },
    [&](bool CodeLockHeld, bool Queued) {
      // MEM_RESET(_UNDO) ignores the passed permissions.
      // MEM_RESERVE doesn't actually allow anything to use the memory.
      const bool WasSuccess = Status == STATUS_SUCCESS;
      const bool IsNotReset = (Type & (MEM_RESET | MEM_RESET_UNDO)) == 0;
      // (Type & MEM_COMMIT) = Need to track
      // (Type & (MEM_COMMIT | MEM_RESERVE)) = Need to track
      // (TYPE & MEM_RESERVE) = No need to track
      const bool IsNotReserveWithoutCommit = (Type & (MEM_COMMIT | MEM_RESERVE)) != MEM_RESERVE;
      if (WasSuccess && IsNotReset && IsNotReserveWithoutCommit) {
        if (Queued) {
          InvalidationTracker->HandleCrossProcessProtectNotification(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), Prot);
        } else {
          InvalidationTracker->HandleMemoryProtectionNotification(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), Prot,
                                                                  CodeLockHeld);
        }
      }
    });
  if (CodeLockTaken) {
    InvalidationTracker->UntrapForProtect(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size));
  }
}

void NotifyMemoryFree(void* Address, SIZE_T Size, ULONG FreeType, BOOL After, NTSTATUS Status) {
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return;
  }

  NotifyAroundSyscall(
    After, [&] { return InvalidationTracker->FreeTakesCodeAway(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size)); },
    [&](bool CodeLockHeld, bool) {
      if (!Status) {
        InvalidationTracker->HandleMemoryFreeNotification(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), CodeLockHeld);
      }
    });
}

void NotifyMemoryProtect(void* Address, SIZE_T Size, ULONG NewProt, BOOL After, NTSTATUS Status) {
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return;
  }

  const bool CodeLockTaken = NotifyAroundSyscall(
    After,
    [&] { return InvalidationTracker->ProtectTakesCodeAway(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), NewProt); },
    [&](bool CodeLockHeld, bool Queued) {
      if (Status) {
        return;
      }
      if (Queued) {
        InvalidationTracker->HandleCrossProcessProtectNotification(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), NewProt);
      } else {
        InvalidationTracker->HandleMemoryProtectionNotification(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), NewProt,
                                                                CodeLockHeld);
      }
    });
  if (CodeLockTaken) {
    InvalidationTracker->UntrapForProtect(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size));
  }
}

void __wine_fix_memory_info(MEMORY_BASIC_INFORMATION* Info) {
  // Wine calls this once without a query, before ProcessInit, to say that it passes on every query this process makes of
  // its own memory
  if (!Info) {
    WineFixesMemoryInfo = true;
    return;
  }
  FEX::Windows::Reservations::Hide(*Info);
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return;
  }
  InvalidationTracker->FixMemoryInfo(*Info);
}

// Wine calls this around NtWriteVirtualMemory into this process. The wineserver writes the memory, which faults on a page
// FEX trapped, so the pages are made writable for the write, as for an untracked read, see BTCpu64NotifyReadFile. A
// query reports such a page writable, so kernelbase's WriteProcessMemory doesn't protect it first.
void __wine_notify_memory_write(void* Address, SIZE_T Size, BOOL After) {
  auto* ThreadState = GetCPUArea().ThreadState();
  if (!InvalidationTracker || !ThreadState || !Address || !Size) {
    return;
  }

  auto* FrontendData = GetFrontendThreadData(ThreadState);
  if (After) {
    FrontendData->LastNotifiedWriteAddress = reinterpret_cast<uint64_t>(Address);
    FrontendData->LastNotifiedWriteSize = static_cast<uint64_t>(Size);
  }
  if (!After) {
    if (!InvalidationTracker->MayBeTrapped(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size))) {
      return;
    }
    std::scoped_lock Lock(ThreadCreationMutex);
    FrontendData->UntrackedReadAddress = reinterpret_cast<uint64_t>(Address);
    FrontendData->UntrackedReadSize = static_cast<uint64_t>(Size);
    FrontendData->InUntrackedRead = InvalidationTracker->BeginUntrackedWrite(FrontendData->UntrackedReadAddress, FrontendData->UntrackedReadSize);
  } else if (FrontendData->InUntrackedRead) {
    std::scoped_lock Lock(ThreadCreationMutex);
    FrontendData->InUntrackedRead = false;
    InvalidationTracker->EndUntrackedWrite(FrontendData->UntrackedReadAddress, FrontendData->UntrackedReadSize);
  }
}

NTSTATUS NotifyMapViewOfSection(void* Unk1, void* Address, void* Unk2, SIZE_T Size, ULONG AllocType, ULONG Prot) {
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return STATUS_SUCCESS;
  }

  {
    std::scoped_lock Lock(ThreadCreationMutex);
    HandleImageMap(reinterpret_cast<uint64_t>(Address));
  }


  return STATUS_SUCCESS;
}

void NotifyUnmapViewOfSection(void* Address, BOOL After, NTSTATUS Status) {
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return;
  }

  if (!After) {
    ThreadCreationMutex.lock();
    auto [Start, Size] = InvalidationTracker->InvalidateContainingSection(reinterpret_cast<uint64_t>(Address), true);
    if (Size) {
      HandleImageUnmap(Start, Size);
    }
  } else {
    InvalidationTracker->FinishSectionUnmap();
    ThreadCreationMutex.unlock();
  }
}

// Wine calls this with a null range, once it had no room for the work of another process
void FlushInstructionCacheHeavy(const void*, SIZE_T) {
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return;
  }

  std::scoped_lock Lock(ThreadCreationMutex);
  InvalidationTracker->HandleLostWork();
}

// Wine calls this for a flush of this process's own, and in the cross-process work for one another process queued.
// Only an own flush that isn't the one kernelbase's WriteProcessMemory makes after its write, of the range Wine just
// notified, tells that the writer of a view flushes, see InvalidationTracker::HandleWriterFlush. A queued one can be
// the flush of another process's WriteProcessMemory, which doesn't tell anything about the view's writer.
void BTCpu64FlushInstructionCache(const void* Address, SIZE_T Size) {
  auto* Thread = GetCPUArea().ThreadState();
  if (!InvalidationTracker || !Thread) {
    return;
  }

  auto* Data = Thread->FrontendPtr ? GetFrontendThreadData(Thread) : nullptr;
  bool WriterFlush = false;
  if (Data) {
    const bool OfNotifiedWrite =
      Data->LastNotifiedWriteAddress == reinterpret_cast<uint64_t>(Address) && Data->LastNotifiedWriteSize == static_cast<uint64_t>(Size);
    Data->LastNotifiedWriteAddress = 0;
    Data->LastNotifiedWriteSize = 0;
    WriterFlush = !Data->InCrossProcessWork && !OfNotifiedWrite;
  }

  std::scoped_lock Lock(ThreadCreationMutex);
  if (WriterFlush) {
    InvalidationTracker->HandleWriterFlush(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size));
  }
  InvalidationTracker->InvalidateAlignedInterval(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), false);
}

void BTCpu64NotifyMemoryDirty(void* Address, SIZE_T Size) {
  if (!InvalidationTracker || !GetCPUArea().ThreadState()) {
    return;
  }

  std::scoped_lock Lock(ThreadCreationMutex);
  InvalidationTracker->InvalidateAlignedInterval(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), false);
}

void BTCpu64NotifyReadFile(HANDLE Handle, void* Address, SIZE_T Size, BOOL After, NTSTATUS Status) {
  auto* ThreadState = GetCPUArea().ThreadState();
  // A read into a NULL buffer or of no bytes writes no memory
  if (!InvalidationTracker || !ThreadState || !Address || !Size) {
    return;
  }

  // On file read this can cause JIT code invalidations. FEX previously used to hold locks on `CodeInvalidationMutex` and `ThreadCreationMutex` during
  // this. This was a problem that file reads are blocking and may necessarily never return. A simple unit-test that holds a blocking read, then tries
  // to create threads or JIT code would immediately hang.
  //
  // - PhysX msiexec installer (From Dishonored AppID 205100) did exactly this and hung forever.
  //
  // The alternative approach is to let the read progress as normal and only notify invalidation when the read actually returns. This introduces an
  // unavoidable race which by my logic is fine.
  //
  // 1) If a thread is already jitting code from the address range then in a "real" x86 environment it may see old, new, or a combination of both.
  //   - NtReadFile isn't guaranteed to return new data atomically, in order, or anything of the sort.
  // 2) The calling thread only ever sees the before code, and the after code because `NtReadFile` never leaves "kernel" space before invalidation.
  //
  // The only "gotcha" is that FEX could have write-protected the memory region when a JIT executed the code, and once the `NtReadFile` tries
  // returning data, it faults. This requires coordination between Wine and FEX in order to handle this edge case.
  //
  // Additionally, async reads are still completely untracked with invalidation, which never worked before anyway.

  if (AppConfigName == "P5R.exe") {
    // Persona 5 Royal (AppID 1687950) does exactly the problem described above. Make the RWX pages in the buffer writable
    // for the read and keep them so until it returns, without holding a lock across it.
    // Code compiled from the buffer during the read can run with the read half done, as on hardware, and writes into
    // the buffer's pages during the read are only noticed when it ends. ThreadTerm ends the write of a thread that is
    // terminated during the read.
    auto* FrontendData = GetFrontendThreadData(ThreadState);
    std::scoped_lock Lock(ThreadCreationMutex);
    if (!After) {
      FrontendData->UntrackedReadAddress = reinterpret_cast<uint64_t>(Address);
      FrontendData->UntrackedReadSize = static_cast<uint64_t>(Size);
      const bool Begun = InvalidationTracker->BeginUntrackedWrite(FrontendData->UntrackedReadAddress, FrontendData->UntrackedReadSize);
      FrontendData->InUntrackedRead = Begun;
    } else if (FrontendData->InUntrackedRead) {
      FrontendData->InUntrackedRead = false;
      InvalidationTracker->EndUntrackedWrite(FrontendData->UntrackedReadAddress, FrontendData->UntrackedReadSize);
    }

    return;
  }

  if (After && Status == STATUS_SUCCESS &&
      InvalidationTracker->OverlapsExecutableInterval(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size))) {
    std::scoped_lock Lock(ThreadCreationMutex);
    InvalidationTracker->InvalidateAlignedInterval(reinterpret_cast<uint64_t>(Address), static_cast<uint64_t>(Size), false);
  }
}

NTSTATUS ThreadInit() {
  // Wine calls this in a syscall callback, where it suspends a thread cooperatively, but only once the thread has a
  // suspend doorbell, which is set up at the end. A thread suspended at once here could hold ThreadCreationMutex, which
  // threads in the JIT or in other syscall callbacks may need before they can suspend. So until then the thread uses a
  // doorbell on the stack, followed by a hardware TSO state that the hooks in Module.S leave alone, and the real doorbell
  // takes over a suspend requested through it.
  struct {
    ULONG Doorbell;
    uint32_t HardwareTSOState;
  } InitDoorbell {0, FEXCore::ToUnderlying(FEX::Windows::HardwareTSO::State::NotUsed)};
  GetCPUArea().Area->SuspendDoorbell = &InitDoorbell.Doorbell;

  // A thread that starts while another thread terminates the process waits to be killed instead of entering the JIT
  while (true) {
    ThreadCreationMutex.lock();
    const auto Terminating = TerminatingThread.load(std::memory_order_acquire);
    if (!Terminating || Terminating == GetCurrentThreadId()) {
      break;
    }
    ThreadCreationMutex.unlock();
    WaitForTermination();
  }
  std::scoped_lock Lock(std::adopt_lock, ThreadCreationMutex);
  FEX::Windows::InitCRTThread();
  // An ended thread with this one's ID can have left the lock behind
  CTX->AbandonSplitLock();
  const auto CPUArea = GetCPUArea();

  FEXUnixLib_SuspendThreadState* SuspendState {};
  if (CTX->IsSuspendWithoutPollActive()) {
    SuspendState = FEX::Windows::UnixLib::RegisterSuspendThread(reinterpret_cast<const uint8_t*>(CPUArea.Area));
    if (!SuspendState) {
      ERROR_AND_DIE_FMT("FEX: SuspendWithoutPoll failed to register thread with FEXUnixLib");
    }
  }

  static constexpr size_t EmulatorStackSize = 0x40000;
  const uint64_t EmulatorStack =
    reinterpret_cast<uint64_t>(::VirtualAlloc(nullptr, EmulatorStackSize, MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE));
  CPUArea.EmulatorStackLimit() = EmulatorStack;
  CPUArea.EmulatorStackBase() = EmulatorStack + EmulatorStackSize;

  auto* Thread = CTX->CreateThread();

  // Default segment setup.
  auto Frame = Thread->CurrentFrame;
  auto NewSegments = new FEXCore::Core::CPUState::gdt_segment[32]();

  // Setup initial code-segment GDT
  auto& GDT = NewSegments[FEXCore::Core::CPUState::DEFAULT_USER_CS];
  FEXCore::Core::CPUState::SetGDTBase(&GDT, 0);
  FEXCore::Core::CPUState::SetGDTLimit(&GDT, 0xF'FFFFU);
  GDT.L = 1; // L = Long Mode = 64-bit
  GDT.D = 0; // D = Default Operand SIze = Reserved
  // A present user code segment: execute/read and accessed, not a system descriptor
  GDT.Type = 0xB;
  GDT.S = 1;
  GDT.DPL = 3;
  GDT.P = 1;

  // The data segments Windows gives user code, 0x2b (whose base the context sets to the TEB's for GS) and 0x53 (the
  // 32-bit TEB's): present read/write data of DPL 3, which SS takes. An SS load of an entry left zero faults, as of the
  // ones Windows has there, the 32-bit code segment at 0x23 among them.
  for (const size_t Index : {5, 10}) {
    auto& Data = NewSegments[Index];
    Data.Type = 0x3;
    Data.S = 1;
    Data.DPL = 3;
    Data.P = 1;
  }

  Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = &NewSegments[0];
  // TODO: LDTs are currently unsupported, mirror them to GDT.
  Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = &NewSegments[0];
  // No LDT, so an LDT selector raises #GP.
  Frame->State.segment_array_entries[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = 0;

  Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
  Frame->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(GDT);

  FEX::Windows::CallRetStack::InitializeThread(Thread);
  Thread->CurrentFrame->Pointers.ExitFunctionEC = reinterpret_cast<uintptr_t>(ExitFunction);
  Thread->CurrentFrame->Pointers.SynchronousExceptionHandler = reinterpret_cast<uintptr_t>(&Exception::SynchronousExceptionHandler);
  CPUArea.StateFrame() = Thread->CurrentFrame;

  uint64_t EnterEC = Thread->CurrentFrame->Pointers.DispatcherLoopTopEnterEC;
  CPUArea.DispatcherLoopTopEnterEC() = EnterEC;

  uint64_t EnterECFillSRA = Thread->CurrentFrame->Pointers.DispatcherLoopTopEnterECFillSRA;
  CPUArea.DispatcherLoopTopEnterECFillSRA() = EnterECFillSRA;

  CPUArea.ContextAmd64() = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_SEGMENTS | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT | CONTEXT_DEBUG_REGISTERS,
                            .AMD64_SegCs = (FEXCore::Core::CPUState::DEFAULT_USER_CS << 3) | 3,
                            .AMD64_SegDs = 0x2b,
                            .AMD64_SegEs = 0x2b,
                            .AMD64_SegFs = 0x53,
                            .AMD64_SegGs = 0x2b,
                            .AMD64_SegSs = 0x2b,
                            .AMD64_EFlags = 0x202,
                            .AMD64_MxCsr = 0x1f80,
                            .AMD64_MxCsr_copy = 0x1f80,
                            .AMD64_ControlWord = 0x27f};
  Exception::LoadStateFromECContext(Thread, CPUArea.ContextAmd64().AMD64_Context, false);

  auto* FrontendData = new FrontendThreadData();
  FrontendData->SuspendState = SuspendState;
  Thread->FrontendPtr = FrontendData;

  // Wine creates the list after ProcessInit, before the first ThreadInit
  if (const auto* Info = reinterpret_cast<__TEB*>(NtCurrentTeb())->Peb->ChpeV2ProcessInfo; Info && Info->CrossProcessWorkList) {
    CrossProcessWorkFirst = &Info->CrossProcessWorkList->WorkList.First;
  }

  {
    auto ThreadTID = GetCurrentThreadId();
    // Replaces the state of a thread another process terminated, whose TID this one can get
    Threads.insert_or_assign(ThreadTID, Thread);
    if (StatAllocHandler) {
      Thread->ThreadStats = StatAllocHandler->AllocateSlot(ThreadTID);
      // Module.S reads this copy, set before SuspendDoorbell below
      Thread->CurrentFrame->ThreadStats = Thread->ThreadStats;
      if (Thread->ThreadStats) {
        // Counts this thread's exits into native code; other threads keep the plain exit
        Thread->CurrentFrame->Pointers.ExitFunctionEC = reinterpret_cast<uintptr_t>(ExitFunctionCounted);
      }
    }
  }

  // Set before SuspendDoorbell below, through which Module.S reads the state.
  FEX::Windows::HardwareTSO::InitThread(Thread->CurrentFrame);

  CPUArea.ThreadState() = Thread;
  std::atomic_signal_fence(std::memory_order_seq_cst);
  CPUArea.Area->SuspendDoorbell = reinterpret_cast<ULONG*>(&Thread->CurrentFrame->SuspendDoorbell);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  if (*static_cast<volatile ULONG*>(&InitDoorbell.Doorbell)) {
    *CPUArea.Area->SuspendDoorbell = InitDoorbell.Doorbell;
  }
  return STATUS_SUCCESS;
}

NTSTATUS ThreadTerm(HANDLE Thread, LONG ExitCode) {
  if (!FEX::Windows::ValidateHandleAccess(Thread, THREAD_TERMINATE)) {
    return STATUS_ACCESS_DENIED;
  }

  auto ThreadDup = FEX::Windows::DupHandle(Thread, THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT);

  THREAD_BASIC_INFORMATION Info;
  if (auto Err = NtQueryInformationThread(*ThreadDup, ThreadBasicInformation, &Info, sizeof(Info), nullptr); Err) {
    return Err;
  }

  // A thread of another process has no state in this one to tear down.
  if (reinterpret_cast<uint64_t>(Info.ClientId.UniqueProcess) != GetCurrentProcessId()) {
    return STATUS_SUCCESS;
  }

  const auto ThreadTID = reinterpret_cast<uint64_t>(Info.ClientId.UniqueThread);
  bool Self = ThreadTID == GetCurrentThreadId();
  // Set for a thread that another process has terminated. It can still be ending, or its CPU area can be freed by now and
  // its TEB belong to a new thread.
  bool Ended = false;
  // Set for another thread that is stopped until it is killed
  bool Stopped = false;
  if (!Self) {
    CONTEXT TmpContext;
    // Outside of the syscall callback state Wine runs this in, as the wait below goes to the server without msync, and
    // the server holds every wait of a thread it has marked suspended, see ProcessTerm.
    const auto Prev = LeaveSyscallCallback();
    // If we are suspending a thread that isn't ourselves, try to suspend it first so we know internal JIT locks aren't being held.
    const NTSTATUS SuspendStatus = NtSuspendThread(*ThreadDup, NULL);
    Ended = SuspendStatus == STATUS_ACCESS_DENIED;
    // This will wait for the thread to be suspended
    TmpContext.ContextFlags = CONTEXT_CONTROL;
    Stopped = NT_SUCCESS(NtGetContextThread(*ThreadDup, &TmpContext)) && NT_SUCCESS(SuspendStatus);
    GetCPUArea().Area->InSyscallCallback = Prev;

    // The target may be terminating the process, which it claimed before taking any FEX lock. It kills this thread, so
    // let it go on and wait for that, and try again if the termination fails.
    if (TerminatingThread.load(std::memory_order_acquire) == ThreadTID) {
      NtResumeThread(*ThreadDup, nullptr);
      WaitForTermination();
      return ThreadTerm(Thread, ExitCode);
    }
  }

  const auto [Err, CPUArea] = GetThreadCPUArea(*ThreadDup);
  if (Err) {
    return Err;
  }

  FEXCore::Core::InternalThreadState* ThreadState;
  void* EmulatorStack {};
  {
    std::scoped_lock Lock(ThreadCreationMutex);
    auto it = Threads.find(ThreadTID);
    if (it == Threads.end()) {
      // Thread already terminated
      return STATUS_SUCCESS;
    }

    ThreadState = it->second;
    Threads.erase(it);
    if (StatAllocHandler) {
      StatAllocHandler->DeallocateSlot(ThreadState->ThreadStats);
      // The slot can go to a new thread from here on, so nothing of this one may count in it any more
      ThreadState->ThreadStats = nullptr;
      ThreadState->CurrentFrame->ThreadStats = nullptr;
      ThreadState->CurrentFrame->Pointers.ExitFunctionEC = reinterpret_cast<uintptr_t>(ExitFunction);
    }

    // Terminated in the middle of an untracked read or memory write, see BTCpu64NotifyReadFile
    const auto* FrontendData = GetFrontendThreadData(ThreadState);
    if (FrontendData->InUntrackedRead) {
      InvalidationTracker->EndUntrackedWrite(FrontendData->UntrackedReadAddress, FrontendData->UntrackedReadSize);
    }

    // Under the lock, as another thread that terminates the same one finds no state any more, returns and has it killed.
    // Its CPU area can then be freed.
    if (!Ended) {
      // The readers of the slot take a null one for a thread without FEX state, see ResetToConsistentState
      CPUArea.ThreadState() = nullptr;
      EmulatorStack = reinterpret_cast<void*>(CPUArea.EmulatorStackLimit());
      if (!Self) {
        // Part of the frame freed below
        CPUArea.Area->SuspendDoorbell = nullptr;
      }
    }
  }

  // The doorbell is part of the frame freed below. The hardware TSO hooks in Module.S read through this pointer on
  // the syscalls that follow (NtTerminateThread), so they must not see a stale one. Another thread is suspended here
  // and is killed next; it has lost its doorbell above. The current thread is in the syscall callback state, where Wine
  // suspends it cooperatively only while it has a doorbell, and the teardown below takes FEX locks. So until the teardown
  // is done, its doorbell, and the hardware TSO state that the hooks read after it, live in the CPU area slot of the JIT
  // entry point, which no code uses any more, and that doorbell takes over a suspend requested through the old one.
  if (Self) {
    auto* const TermDoorbell = reinterpret_cast<uint32_t*>(&CPUArea.Area->EmulatorData[2]);
    auto* const OldDoorbell = CPUArea.Area->SuspendDoorbell;
    TermDoorbell[0] = 0;
    TermDoorbell[1] = FEXCore::ToUnderlying(FEX::Windows::HardwareTSO::State::NotUsed);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    CPUArea.Area->SuspendDoorbell = reinterpret_cast<ULONG*>(TermDoorbell);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (OldDoorbell && *static_cast<volatile ULONG*>(OldDoorbell)) {
      TermDoorbell[0] = *OldDoorbell;
    }
  }

  auto* FrontendData = GetFrontendThreadData(ThreadState);
  void* const Heap = FrontendData->Heap;
  if (FrontendData->SuspendState) {
    FEX::Windows::UnixLib::UnregisterSuspendThread(FrontendData->SuspendState, Self);
    FrontendData->SuspendState = nullptr;
  }
  if (FrontendData->SuspendScratchBuf) {
    FEXCore::Allocator::VirtualFree(FrontendData->SuspendScratchBuf, FEX::Windows::SuspendRelocator::kScratchBufferSize);
    FrontendData->SuspendScratchBuf = nullptr;
  }
  delete FrontendData;

  // GDT and LDT are mirrored, only free one.
  delete[] ThreadState->CurrentFrame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT];

  FEX::Windows::CallRetStack::DestroyThread(ThreadState);
  CTX->DestroyThread(ThreadState);
  if (EmulatorStack) {
    ::VirtualFree(EmulatorStack, 0, MEM_RELEASE);
  }
  if (Stopped) {
    FEX::Windows::ReleaseStoppedThreadHeap(Heap);
  }
  if (Self) {
    FEX::Windows::DeinitCRTThread();

    // Holding no FEX locks any more, take a suspend requested meanwhile and drop the doorbell. NtTerminateThread then
    // waits for its end in the server, which never ends a wait of a thread it holds suspended, so the thread must be
    // suspended at once from here on, as it was before.
    const auto Prev = LeaveSyscallCallback();
    CPUArea.Area->SuspendDoorbell = nullptr;
    CPUArea.Area->InSyscallCallback = Prev;
  }

  return STATUS_SUCCESS;
}

BOOLEAN BTCpu64IsProcessorFeaturePresent(UINT Feature) {
  return CPUFeatures->IsFeaturePresent(Feature) ? TRUE : FALSE;
}

void UpdateProcessorInformation(SYSTEM_CPU_INFORMATION* Info) {
  CPUFeatures->UpdateInformation(Info);
}

// Last, so that no line above moves: the offsets my Wine fork's sampler reads (static_asserts only)
#include "Windows/Common/GW2Contract.h"
