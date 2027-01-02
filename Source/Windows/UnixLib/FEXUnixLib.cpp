// SPDX-License-Identifier: MIT
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <type_traits>
#include <errno.h>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ucontext.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifdef __APPLE__
#include <mach/kern_return.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#endif
#include <unistd.h>

#include "FEXUnixLib.h"

// Equivalent to C++23's std::to_underlying.
template<typename Enum>
[[nodiscard]]
constexpr std::underlying_type_t<Enum> ToUnderlying(Enum e) noexcept {
  return static_cast<std::underlying_type_t<Enum>>(e);
}

using NTSTATUS = int32_t;
using unixlib_entry_t = NTSTATUS (*)(void*);

constexpr NTSTATUS STATUS_SUCCESS = 0;
constexpr NTSTATUS STATUS_NOT_SUPPORTED = 0xC00000BB;
constexpr NTSTATUS STATUS_INTERNAL_ERROR = 0xC00000E5;

#ifndef PR_GET_MEM_MODEL
#define PR_GET_MEM_MODEL 0x6d4d444c
#endif
#ifndef PR_SET_MEM_MODEL
#define PR_SET_MEM_MODEL 0x4d4d444c
#endif
#ifndef PR_SET_MEM_MODEL_DEFAULT
#define PR_SET_MEM_MODEL_DEFAULT 0
#endif
#ifndef PR_SET_MEM_MODEL_TSO
#define PR_SET_MEM_MODEL_TSO 1
#endif
#ifndef PR_ARM64_SET_UNALIGN_ATOMIC
#define PR_ARM64_SET_UNALIGN_ATOMIC 0x46455849
#endif
#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#endif
#ifndef PR_SET_VMA_ANON_NAME
#define PR_SET_VMA_ANON_NAME 0
#endif

#ifndef PR_GET_TPIDRRO_CPU
#define PR_GET_TPIDRRO_CPU 0x7F1DBB0
#endif

#ifdef __APPLE__
// macOS has no prctl. Every call fails, so kernel unaligned-atomic control and a CPU index in
// TPIDRRO report as unsupported and FEX falls back to its software implementations, and VMA
// naming does nothing.
static int prctl(int, ...) {
  errno = ENOSYS;
  return -1;
}
#endif

#ifdef __APPLE__
// Apple silicon provides x86 memory ordering (TSO) per thread through the x86_64 compat mode,
// which requires the cross-architecture entitlement. The trap only switches the calling thread,
// so the PE side switches every thread itself around JIT code and issues the trap directly
// instead of through a unix call. This only checks that the trap works and returns its number.
extern "C" kern_return_t thread_set_x86_64_compat(uint32_t enable) __attribute__((weak_import));

// Returns the Mach trap number that the libsystem_kernel stub passes in x16, or 0 if the stub is
// not the expected `movn x16, #imm; svc #0x80; ret`. The PE side issues the trap from its own
// code instead of calling the stub, because Wine takes a suspended ARM64EC thread whose PC is
// outside any PE module for one running x64 code.
static int64_t GetHardwareTSOTrapNumber() {
  const auto Code = reinterpret_cast<const uint32_t*>(&thread_set_x86_64_compat);
  if ((Code[0] & 0xffe0001f) != 0x92800010 || Code[1] != 0xd4001001 || Code[2] != 0xd65f03c0) {
    return 0;
  }
  return ~static_cast<int64_t>((Code[0] >> 5) & 0xffff);
}

static FEXUnixLib_HardwareTSOProbeResult ProbeHardwareTSO() {
  // On by default: FEX_HARDWARE_TSO=0 keeps software TSO, unset or 1 uses hardware TSO.
  const char* Env = getenv("FEX_HARDWARE_TSO");
  if (Env && !strcmp(Env, "0")) {
    return FEXUnixLib_HardwareTSOProbeResult::Disabled;
  }
  if (Env && strcmp(Env, "1")) {
    return FEXUnixLib_HardwareTSOProbeResult::InvalidValue;
  }
  if (!thread_set_x86_64_compat || !GetHardwareTSOTrapNumber()) {
    return FEXUnixLib_HardwareTSOProbeResult::Unavailable;
  }
  // Leave this thread off like every other thread. If switching off fails it stays on, which is
  // still correct, but the process then keeps software TSO.
  if (thread_set_x86_64_compat(1) != KERN_SUCCESS || thread_set_x86_64_compat(0) != KERN_SUCCESS) {
    return FEXUnixLib_HardwareTSOProbeResult::Unavailable;
  }
  return FEXUnixLib_HardwareTSOProbeResult::Available;
}

static NTSTATUS FEXUnixLib_ProbeHardwareTSOHandler(void* _Args) {
  auto Args = reinterpret_cast<FEXUnixLib_ProbeHardwareTSOArgs*>(_Args);
  Args->Result = ProbeHardwareTSO();
  Args->Trap = Args->Result == FEXUnixLib_HardwareTSOProbeResult::Available ? GetHardwareTSOTrapNumber() : 0;
  return STATUS_SUCCESS;
}
#else
static NTSTATUS FEXUnixLib_ProbeHardwareTSOHandler(void* _Args) {
  return STATUS_NOT_SUPPORTED;
}
#endif

static NTSTATUS FEXUnixLib_SetHardwareTSOControlHandler(void* _Args) {
  auto Args = reinterpret_cast<const FEXUnixLib_SetHardwareTSOControlArgs*>(_Args);
  if (Args->Enable) {
    int ret = prctl(PR_GET_MEM_MODEL, 0, 0, 0, 0);
    if (ret == PR_SET_MEM_MODEL_DEFAULT) {
      return prctl(PR_SET_MEM_MODEL, PR_SET_MEM_MODEL_TSO, 0, 0, 0) ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    }
    return ret == PR_SET_MEM_MODEL_TSO ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
  }

  prctl(PR_SET_MEM_MODEL, PR_SET_MEM_MODEL_DEFAULT, 0, 0, 0);
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_SetKernelUnalignedAtomicControlHandler(void* _Args) {
  auto Args = reinterpret_cast<const FEXUnixLib_SetKernelUnalignedAtomicControl*>(_Args);
  return prctl(PR_ARM64_SET_UNALIGN_ATOMIC, Args->Flags, 0, 0, 0) == 0 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static NTSTATUS FEXUnixLib_MadviseHandler(void* _Args) {
  auto Args = reinterpret_cast<const FEXUnixLib_Madvise*>(_Args);
  return madvise(const_cast<void*>(Args->Addr), Args->Size, Args->Advise) == 0 ? STATUS_SUCCESS : STATUS_INTERNAL_ERROR;
}

static NTSTATUS FEXUnixLib_SetVMANameHandler(void* _Args) {
  auto Args = reinterpret_cast<const FEXUnixLib_SetVMAName*>(_Args);
  return prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<unsigned long>(Args->Addr), Args->Size, Args->Name) == 0 ?
           STATUS_SUCCESS :
           STATUS_INTERNAL_ERROR;
}

constexpr static int USER_PERMS = S_IRWXU | S_IRWXG | S_IRWXO;
static inline void* InitializeSHM(uint32_t MapSize, uint32_t MaxSize, uint64_t MinAddress) {
  void* Base {};
  const std::string Name = "fex-" + std::to_string(getpid()) + "-stats";
  int fd = shm_open(Name.c_str(), O_CREAT | O_TRUNC | O_RDWR, USER_PERMS);

  if (fd == -1) {
    return nullptr;
  }

#ifdef __APPLE__
  // macOS sets the size of a shared memory object only once, so it gets the whole reservation now, and all of it is
  // mapped below, once. Its pages take memory only once touched, and the header's Size still says how much is in use.
  // GW2 on Mac (jdrly/gw2-on-mac#117): before, every thread after the first page's worth had no slot.
  // jdrly/gw2-on-mac#139: AllocateMoreSlots maps nothing on macOS, see there.
  if (ftruncate(fd, MaxSize) == -1) {
    goto err;
  }
  MapSize = MaxSize;
#else
  if (ftruncate(fd, MapSize) == -1) {
    goto err;
  }
#endif

  // Reserve a region of MAX_STATS_SIZE so we can grow the allocation buffer.
  // Number of thread slots when ThreadStatsHeader == 64bytes and ThreadStats == 40bytes:
  // 1 page: 99 slots
  // 1 MB: 26211 slots
  // 128 MB: 3355440 slots
  // MinAddress is only a hint, see FEXUnixLib_MapFileHandler. Without a mapping profiling stays off.
  Base = mmap(reinterpret_cast<void*>(MinAddress), MaxSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (Base == MAP_FAILED) {
    Base = nullptr;
    goto err;
  }
  if (reinterpret_cast<uint64_t>(Base) < MinAddress) {
    ::munmap(Base, MaxSize);
    Base = nullptr;
    goto err;
  }

  prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<void*>(Base), MaxSize, "FEXMem_Misc");

  // Allocate a small working shared space for now, grow as necessary.
  {
    auto SharedBase = mmap(Base, MapSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    if (SharedBase == MAP_FAILED) {
      ::munmap(Base, MaxSize);
      Base = nullptr;
      goto err;
    }
  }

err:
  close(fd);
  if (!Base) {
    shm_unlink(Name.c_str());
  }

  return Base;
}

#ifdef __APPLE__
// GW2 on Mac (jdrly/gw2-on-mac#139): InitializeSHM mapped the whole object, so a growth only raises the header's Size.
// Mapping it again with MAP_FIXED would replace the pages that hold the slots, from the base on, while other threads
// count in theirs. A test program's main thread once faulted reading its own slot while its new threads took theirs.
// That this remap caused it isn't proven, but replacing pages under their readers is wrong either way.
static inline bool AllocateMoreSlots(void*, uint32_t) {
  return true;
}
#else
static inline bool AllocateMoreSlots(void* SHMBase, uint32_t NewSize) {
  bool Result {};
  const std::string Name = "fex-" + std::to_string(getpid()) + "-stats";

  // When allocating more slots, open the fd without O_TRUNC | O_CREAT.
  int fd = shm_open(Name.c_str(), O_RDWR, USER_PERMS);
  if (fd == -1) {
    return false;
  }

  if (ftruncate(fd, NewSize) == -1) {
    goto err;
  }

  {
    auto SharedBase = mmap(SHMBase, NewSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    if (SharedBase == MAP_FAILED) {
      goto err;
    }
  }

  Result = true;

err:
  close(fd);
  return Result;
}
#endif

static NTSTATUS FEXUnixLib_GetSHMStatsVMAHandler(void* _Args) {
  auto Args = reinterpret_cast<FEXUnixLib_GetSHMStatsVMA*>(_Args);
  if (Args->SHMBase == nullptr) {
    Args->SHMBase = InitializeSHM(Args->MapSize, Args->MaxSize, Args->MinAddress);
    return Args->SHMBase ? STATUS_SUCCESS : STATUS_INTERNAL_ERROR;
  }

  return AllocateMoreSlots(Args->SHMBase, Args->MapSize) ? STATUS_SUCCESS : STATUS_INTERNAL_ERROR;
}

static NTSTATUS FEXUnixLib_DeleteSHMStatsFileHandler(void* _Args) {
  const std::string Name = "fex-" + std::to_string(getpid()) + "-stats";
  shm_unlink(Name.c_str());
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_MapFileHandler(void* _Args) {
  auto Args = reinterpret_cast<FEXUnixLib_MapFile*>(_Args);
  // could find a way to dedupe with DiskCacheFilemapper in FEXInterpreter but it's barely any code
  // fd was already duped by Wine handle translation
  // Wine doesn't track host mappings, so one placed in the address space the guest relies on would block it there.
  // MinAddress is passed as a hint only, as MAP_FIXED would replace whatever is mapped there. The kernel may place the
  // mapping elsewhere, so a mapping below MinAddress is undone and the cache reads the file instead.
  Args->Result = mmap(reinterpret_cast<void*>(Args->MinAddress), Args->MapSize, PROT_READ, MAP_SHARED | MAP_NORESERVE, Args->FD, 0);
  close(Args->FD);
  if (Args->Result == (void*)-1) {
    Args->Result = nullptr;
    return STATUS_INTERNAL_ERROR;
  }
  if (reinterpret_cast<uint64_t>(Args->Result) < Args->MinAddress) {
    munmap(Args->Result, Args->MapSize);
    Args->Result = nullptr;
    return STATUS_INTERNAL_ERROR;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_GetPIDHandler(void* _Args) {
  auto Args = reinterpret_cast<FEXUnixLib_GetPID*>(_Args);
  Args->Result = ::getpid();
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_CheckSupportsTPIDRRO_CPUHandler(void* _Args) {
  auto Args = reinterpret_cast<FEXUnixLib_CheckSupportsTPIDRRO_CPU*>(_Args);
  Args->Result = prctl(PR_GET_TPIDRRO_CPU, 0, 0, 0, 0);
  return STATUS_SUCCESS;
}

#ifdef __APPLE__
// Wine backs FEX's code buffers with MAP_JIT memory on macOS (MEM_EXTENDED_PARAMETER_WINE_UNIX_JIT),
// which is writable or executable per thread. FEX switches the calling thread around code writes.
// Where pthread_jit_write_protect_supported_np() is false, MAP_JIT memory is writable and executable
// at once and the switch does nothing. It is still the memory to use: Wine raises a program's write
// exceptions (ProcessManageWritesToExecutableMemory) for any other.
static NTSTATUS FEXUnixLib_JITWriteProtectSupportedHandler(void* _Args) {
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_JITWriteProtectHandler(void* _Args) {
  pthread_jit_write_protect_np(reinterpret_cast<const FEXUnixLib_JITWriteProtect*>(_Args)->Protect);
  return STATUS_SUCCESS;
}
#else
static NTSTATUS FEXUnixLib_JITWriteProtectSupportedHandler(void* _Args) {
  return STATUS_NOT_SUPPORTED;
}

static NTSTATUS FEXUnixLib_JITWriteProtectHandler(void* _Args) {
  return STATUS_NOT_SUPPORTED;
}
#endif

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
// FEX_SUSPENDWITHOUTPOLL (jdrly/gw2-on-mac#410): wraps Wine's SIGUSR1 handler so that when Wine marks a thread
// running JIT code for cooperative suspend (*SuspendDoorbell = -1), we immediately redirect its PC to FEX's
// SuspendRedirectStub (or rewind a 2-instruction dispatcher/scratch check window) without polling on the hot path.
static struct sigaction OrigUsr1Act {};
static FEXUnixLib_SuspendProcessConfig* SuspendConfig {};
static pthread_key_t SuspendThreadKey {};
static bool SuspendHandlerInstalled {};

static uint64_t GetSigPC(const ucontext_t* Uctx) {
#ifdef __APPLE__
  return static_cast<uint64_t>(Uctx->uc_mcontext->__ss.__pc);
#else
  return static_cast<uint64_t>(Uctx->uc_mcontext.pc);
#endif
}

static void SetSigPC(ucontext_t* Uctx, uint64_t PC) {
#ifdef __APPLE__
  Uctx->uc_mcontext->__ss.__pc = PC;
#else
  Uctx->uc_mcontext.pc = PC;
#endif
}

static void FEXUnixLib_SIGUSR1Handler(int Sig, siginfo_t* Info, void* _Uctx) {
  // Always let Wine's usr1_handler run first. For a thread outside the emulator it suspends immediately and returns
  // after ResumeThread with *SuspendDoorbell == 0. For a thread in JIT code (InSimulation == 1) it performs the
  // cooperative suspend handshake with wineserver, writes *SuspendDoorbell = -1, and returns with ucontext intact.
  if (OrigUsr1Act.sa_flags & SA_SIGINFO) {
    if (OrigUsr1Act.sa_sigaction) {
      OrigUsr1Act.sa_sigaction(Sig, Info, _Uctx);
    }
  } else if (OrigUsr1Act.sa_handler && OrigUsr1Act.sa_handler != SIG_IGN && OrigUsr1Act.sa_handler != SIG_DFL) {
    OrigUsr1Act.sa_handler(Sig);
  }

  auto* Config = __atomic_load_n(&SuspendConfig, __ATOMIC_ACQUIRE);
  if (!Config || !_Uctx) {
    return;
  }

  auto* ThreadState = static_cast<FEXUnixLib_SuspendThreadState*>(pthread_getspecific(SuspendThreadKey));
  if (!ThreadState) {
    return;
  }

  // Only act when the thread is in JIT simulation (InSimulation != 0), outside syscall callbacks (InSyscallCallback == 0),
  // and Wine actually rang the suspend doorbell.
  const uint8_t* CpuArea = __atomic_load_n(&ThreadState->CpuArea, __ATOMIC_ACQUIRE);
  if (!CpuArea || !CpuArea[0] || CpuArea[1]) {
    return;
  }
  const uint32_t* Doorbell = *reinterpret_cast<const uint32_t* const*>(CpuArea + 0x20);
  if (!Doorbell || !__atomic_load_n(Doorbell, __ATOMIC_RELAXED)) {
    return;
  }

  auto* Uctx = static_cast<ucontext_t*>(_Uctx);
  const uint64_t PC = GetSigPC(Uctx);

  // Rewind the 2-instruction dispatcher check windows so a SIGUSR1 arriving right after ldr and before br/ret cannot
  // slip into a poll-free loop.
  const uint64_t JumpBegin = __atomic_load_n(&Config->DispatcherJumpCheckBegin, __ATOMIC_ACQUIRE);
  const uint64_t JumpEnd = __atomic_load_n(&Config->DispatcherJumpCheckEnd, __ATOMIC_ACQUIRE);
  if (JumpBegin && PC > JumpBegin && PC < JumpEnd) {
    SetSigPC(Uctx, JumpBegin);
    return;
  }
  const uint64_t RetBegin = __atomic_load_n(&Config->DispatcherRetCheckBegin, __ATOMIC_ACQUIRE);
  const uint64_t RetEnd = __atomic_load_n(&Config->DispatcherRetCheckEnd, __ATOMIC_ACQUIRE);
  if (RetBegin && PC > RetBegin && PC < RetEnd) {
    SetSigPC(Uctx, RetBegin);
    return;
  }

  // Rewind the per-thread scratch continue-check window if active.
  const uint64_t ScratchBegin = __atomic_load_n(&ThreadState->ScratchCheckBegin, __ATOMIC_ACQUIRE);
  const uint64_t ScratchEnd = __atomic_load_n(&ThreadState->ScratchCheckEnd, __ATOMIC_ACQUIRE);
  if (ScratchBegin && PC > ScratchBegin && PC < ScratchEnd) {
    SetSigPC(Uctx, ScratchBegin);
    return;
  }

  // If PC is inside any active JIT CodeBuffer, redirect to SuspendRedirectStub (`brk #0xCAF0`) without clobbering
  // any register or flag. Re-read Begin to guard against concurrent slot reuse on buffer free.
  const uint64_t RedirectStub = __atomic_load_n(&Config->SuspendRedirectStub, __ATOMIC_ACQUIRE);
  if (!RedirectStub) {
    return;
  }
  for (uint32_t i = 0; i < FEXUnixLib_SuspendProcessConfig::MaxCodeRanges; ++i) {
    const uint64_t Begin = __atomic_load_n(&Config->CodeRanges[i].Begin, __ATOMIC_ACQUIRE);
    if (!Begin) {
      continue;
    }
    const uint64_t End = __atomic_load_n(&Config->CodeRanges[i].End, __ATOMIC_ACQUIRE);
    if (PC >= Begin && PC < End && __atomic_load_n(&Config->CodeRanges[i].Begin, __ATOMIC_ACQUIRE) == Begin) {
      __atomic_store_n(&ThreadState->InterruptedPC, PC, __ATOMIC_RELEASE);
      SetSigPC(Uctx, RedirectStub);
      return;
    }
  }
}

static void ReleaseSuspendThreadState(FEXUnixLib_SuspendThreadState* State, uint32_t Count) {
  if (!State) {
    return;
  }
  if (__atomic_sub_fetch(&State->RefCount, Count, __ATOMIC_ACQ_REL) == 0) {
    free(State);
  }
}

static void SuspendThreadKeyDestructor(void* Ptr) {
  ReleaseSuspendThreadState(static_cast<FEXUnixLib_SuspendThreadState*>(Ptr), 1);
}

static NTSTATUS FEXUnixLib_InstallSuspendHandler(void* _Args) {
  auto* Args = reinterpret_cast<const FEXUnixLib_InstallSuspendHandlerArgs*>(_Args);
  if (!Args || !Args->Config) {
    return STATUS_INTERNAL_ERROR;
  }
  if (SuspendHandlerInstalled) {
    __atomic_store_n(&SuspendConfig, Args->Config, __ATOMIC_RELEASE);
    return STATUS_SUCCESS;
  }
  if (pthread_key_create(&SuspendThreadKey, SuspendThreadKeyDestructor) != 0) {
    return STATUS_INTERNAL_ERROR;
  }
  struct sigaction Prev {};
  if (sigaction(SIGUSR1, nullptr, &Prev) != 0) {
    pthread_key_delete(SuspendThreadKey);
    return STATUS_INTERNAL_ERROR;
  }
  // Only wrap a real Wine SIGUSR1 handler (installed by signal_init_process before ProcessInit).
  if (!(Prev.sa_flags & SA_SIGINFO) || !Prev.sa_sigaction) {
    pthread_key_delete(SuspendThreadKey);
    return STATUS_NOT_SUPPORTED;
  }
  OrigUsr1Act = Prev;
  __atomic_store_n(&SuspendConfig, Args->Config, __ATOMIC_RELEASE);

  struct sigaction NewAct = Prev;
  NewAct.sa_sigaction = FEXUnixLib_SIGUSR1Handler;
  if (sigaction(SIGUSR1, &NewAct, nullptr) != 0) {
    __atomic_store_n(&SuspendConfig, static_cast<FEXUnixLib_SuspendProcessConfig*>(nullptr), __ATOMIC_RELEASE);
    pthread_key_delete(SuspendThreadKey);
    return STATUS_INTERNAL_ERROR;
  }
  SuspendHandlerInstalled = true;
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_RegisterSuspendThreadHandler(void* _Args) {
  if (!SuspendHandlerInstalled) {
    return STATUS_NOT_SUPPORTED;
  }
  auto* Args = reinterpret_cast<FEXUnixLib_RegisterSuspendThreadArgs*>(_Args);
  if (!Args) {
    return STATUS_INTERNAL_ERROR;
  }
  if (Args->Unregister) {
    auto* State = Args->State;
    if (State) {
      __atomic_store_n(&State->CpuArea, static_cast<const uint8_t*>(nullptr), __ATOMIC_RELEASE);
      __atomic_store_n(&State->ScratchCheckBegin, uint64_t {0}, __ATOMIC_RELEASE);
      __atomic_store_n(&State->ScratchCheckEnd, uint64_t {0}, __ATOMIC_RELEASE);
      __atomic_store_n(&State->InterruptedPC, uint64_t {0}, __ATOMIC_RELEASE);
    }
    if (Args->IsSelf) {
      auto* KeyState = static_cast<FEXUnixLib_SuspendThreadState*>(pthread_getspecific(SuspendThreadKey));
      pthread_setspecific(SuspendThreadKey, nullptr);
      if (KeyState == State) {
        ReleaseSuspendThreadState(State, 2);
      } else {
        ReleaseSuspendThreadState(KeyState, 1);
        ReleaseSuspendThreadState(State, 1);
      }
    } else {
      ReleaseSuspendThreadState(State, 1);
    }
    return STATUS_SUCCESS;
  }

  auto* State = static_cast<FEXUnixLib_SuspendThreadState*>(calloc(1, sizeof(FEXUnixLib_SuspendThreadState)));
  if (!State) {
    return STATUS_INTERNAL_ERROR;
  }
  State->CpuArea = Args->CpuArea;
  State->RefCount = 2;
  if (pthread_setspecific(SuspendThreadKey, State) != 0) {
    free(State);
    return STATUS_INTERNAL_ERROR;
  }
  Args->State = State;
  return STATUS_SUCCESS;
}
#else
static NTSTATUS FEXUnixLib_InstallSuspendHandler(void*) {
  return STATUS_NOT_SUPPORTED;
}

static NTSTATUS FEXUnixLib_RegisterSuspendThreadHandler(void*) {
  return STATUS_NOT_SUPPORTED;
}
#endif

static NTSTATUS FEXUnixLib_CheckAPFLGHostHandler(void* _Args) {
  auto* Args = reinterpret_cast<FEXUnixLib_CheckAPFLGHostArgs*>(_Args);
  if (!Args) {
    return STATUS_INTERNAL_ERROR;
  }
  Args->InVM = 0;
  Args->AllowInVM = 0;
#ifdef __APPLE__
  int VMM = 0;
  size_t Size = sizeof(VMM);
  if (sysctlbyname("kern.hv_vmm_present", &VMM, &Size, nullptr, 0) != 0 || Size != sizeof(VMM) || VMM != 0) {
    Args->InVM = 1;
    const char* Override = getenv("FEX_GW2_TEST_APFLG_IN_VM");
    if (Override && !strcmp(Override, "1")) {
      Args->AllowInVM = 1;
    }
  }
#endif
  return STATUS_SUCCESS;
}

static uint64_t GetBlockMapTicks() {
#ifdef __APPLE__
  return mach_continuous_time();
#else
  timespec Time {};
  clock_gettime(CLOCK_MONOTONIC, &Time);
  return static_cast<uint64_t>(Time.tv_sec) * 1'000'000'000 + static_cast<uint64_t>(Time.tv_nsec);
#endif
}

static void* MapBlockMapFile(int FD, uint64_t Capacity, uint64_t MinAddress) {
  // The file is sparse, and a store to a page the disk has no room for raises SIGBUS. So leave the map off when space is
  // short, with as much again to spare for what else is written meanwhile.
  struct statvfs FS {};
  if (fstatvfs(FD, &FS) != 0 || static_cast<uint64_t>(FS.f_bavail) * FS.f_frsize < Capacity * 2) {
    return nullptr;
  }
  if (ftruncate(FD, static_cast<off_t>(Capacity)) != 0) {
    return nullptr;
  }
  // MinAddress is only a hint, see FEXUnixLib_MapFileHandler
  void* Base = mmap(reinterpret_cast<void*>(MinAddress), Capacity, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Base == MAP_FAILED) {
    return nullptr;
  }
  if (reinterpret_cast<uint64_t>(Base) < MinAddress) {
    munmap(Base, Capacity);
    return nullptr;
  }
  return Base;
}

static NTSTATUS FEXUnixLib_OpenBlockMapHandler(void* _Args) {
  auto Args = reinterpret_cast<FEXUnixLib_OpenBlockMapArgs*>(_Args);
  Args->Base = nullptr;

  // With a slash at its end, O_NOFOLLOW would follow a link
  std::string Directory = Args->Directory;
  while (!Directory.empty() && Directory.back() == '/') {
    Directory.pop_back();
  }
  if (Directory.empty() || Directory.front() != '/') {
    return STATUS_INTERNAL_ERROR;
  }

  const int DirFD = open(Directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (DirFD == -1) {
    return STATUS_INTERNAL_ERROR;
  }

  struct stat Stat {};
  if (fstat(DirFD, &Stat) == 0 && Stat.st_uid == geteuid() && !(Stat.st_mode & (S_IWGRP | S_IWOTH))) {
    const std::string Name = "fex-blockmap-" + std::to_string(getpid()) + ".bin";
    const int FD = openat(DirFD, Name.c_str(), O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (FD != -1) {
      Args->Base = MapBlockMapFile(FD, Args->Capacity, Args->MinAddress);
      if (!Args->Base) {
        unlinkat(DirFD, Name.c_str(), 0);
      }
      close(FD);
    }
  }
  close(DirFD);
  if (!Args->Base) {
    return STATUS_INTERNAL_ERROR;
  }

  Args->PID = static_cast<uint32_t>(getpid());
  Args->TimebaseNumer = 1;
  Args->TimebaseDenom = 1;
#ifdef __APPLE__
  mach_timebase_info_data_t Timebase {};
  if (mach_timebase_info(&Timebase) == KERN_SUCCESS) {
    Args->TimebaseNumer = Timebase.numer;
    Args->TimebaseDenom = Timebase.denom;
  }
#endif
  Args->StartTicks = GetBlockMapTicks();
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_GetBlockMapTicksHandler(void* _Args) {
  reinterpret_cast<FEXUnixLib_GetBlockMapTicksArgs*>(_Args)->Ticks = GetBlockMapTicks();
  return STATUS_SUCCESS;
}

static NTSTATUS FEXUnixLib_CheckSupportsTPIDR_CPUHandler(void* _Args) {
  auto Args = reinterpret_cast<FEXUnixLib_CheckSupportsTPIDR_CPU*>(_Args);
  Args->Result = 0;
#ifdef __APPLE__
  // No public interface says where the index is, so a register that doesn't hold one leaves it unsupported
  uint64_t TPIDR {};
  uint64_t TPIDRRO {};
  __asm("mrs %[Res], TPIDR_EL0" : [Res] "=r"(TPIDR));
  __asm("mrs %[Res], TPIDRRO_EL0" : [Res] "=r"(TPIDRRO));
  int CPUs = 0;
  size_t Size = sizeof(CPUs);
  if (sysctlbyname("hw.logicalcpu", &CPUs, &Size, nullptr, 0) == 0 && Size == sizeof(CPUs) && CPUs > 0) {
    Args->Result = TPIDR != TPIDRRO && (TPIDR & 0xfff) < static_cast<uint64_t>(CPUs);
  }
#endif
  return STATUS_SUCCESS;
}

extern "C" const unixlib_entry_t __wine_unix_call_funcs[] = {
  FEXUnixLib_SetHardwareTSOControlHandler,
  FEXUnixLib_SetKernelUnalignedAtomicControlHandler,
  FEXUnixLib_MadviseHandler,
  FEXUnixLib_SetVMANameHandler,
  FEXUnixLib_GetSHMStatsVMAHandler,
  FEXUnixLib_DeleteSHMStatsFileHandler,
  FEXUnixLib_MapFileHandler,
  FEXUnixLib_GetPIDHandler,
  FEXUnixLib_CheckSupportsTPIDRRO_CPUHandler,
  FEXUnixLib_JITWriteProtectSupportedHandler,
  FEXUnixLib_JITWriteProtectHandler,
  FEXUnixLib_ProbeHardwareTSOHandler,
  FEXUnixLib_InstallSuspendHandler,
  FEXUnixLib_RegisterSuspendThreadHandler,
  FEXUnixLib_CheckAPFLGHostHandler,
  FEXUnixLib_OpenBlockMapHandler,
  FEXUnixLib_GetBlockMapTicksHandler,
  FEXUnixLib_CheckSupportsTPIDR_CPUHandler,
};

static_assert(sizeof(__wine_unix_call_funcs) / sizeof(__wine_unix_call_funcs[0]) == ToUnderlying(FEXUnixLibFunctions::MAX));
