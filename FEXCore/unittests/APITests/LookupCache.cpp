// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#406, after aurora-silicon/fex pull request 58: a lookup cache's overcommit range has to be unmarked
// while the range is still reserved, or a lookup cache that another thread creates meanwhile can get the same range and
// lose its mark.
#include <catch2/catch_test_macros.hpp>

#include "Interface/Context/Context.h"
#include "Interface/Core/LookupCache.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/SHMStats.h>
#include <FEXCore/Utils/Threads.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <vector>

namespace {
enum class RangeAtUnmark { NotSeen, Reserved, Free, Other };

// At the unmark it maps the range itself with MAP_FIXED_NOREPLACE, as a new thread's lookup cache would get it.
class UnmarkProbe final : public FEXCore::HLE::SyscallHandler {
public:
  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return {};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }

  void UnmarkOvercommitRange(uint64_t Start, uint64_t Length) override {
    if (Seen != RangeAtUnmark::NotSeen) {
      return;
    }
    auto* const Want = reinterpret_cast<void*>(Start);
    auto* const Got = mmap(Want, Length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (Got == MAP_FAILED) {
      Seen = errno == EEXIST ? RangeAtUnmark::Reserved : RangeAtUnmark::Other;
      return;
    }
    Seen = Got == Want ? RangeAtUnmark::Free : RangeAtUnmark::Other;
    munmap(Got, Length);
  }

  RangeAtUnmark Seen {RangeAtUnmark::NotSeen};
};

class FlatSyscallHandler final : public FEXCore::HLE::SyscallHandler {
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

// The disk cache's writer needs a thread, which FEXCore leaves to the frontend.
class HostThread final : public FEXCore::Threads::Thread {
public:
  HostThread(FEXCore::Threads::ThreadFunc Func, void* Arg)
    : Host {Func, Arg} {}
  bool joinable() override {
    return Host.joinable();
  }
  bool join(void**) override {
    Host.join();
    return true;
  }
  bool detach() override {
    Host.detach();
    return true;
  }
  bool IsSelf() override {
    return Host.get_id() == std::this_thread::get_id();
  }

  static fextl::unique_ptr<FEXCore::Threads::Thread>
  Create(FEXCore::Threads::ThreadFunc Func, void* Arg, FEXCore::Threads::Flags, const char*) {
    return fextl::make_unique<HostThread>(Func, Arg);
  }

private:
  std::thread Host;
};

struct TempDirectory {
  TempDirectory() {
    std::string Template = (std::filesystem::temp_directory_path() / "fex-diskcache-XXXXXX").string();
    REQUIRE(mkdtemp(Template.data()) != nullptr);
    Path = Template;
  }
  ~TempDirectory() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
  std::filesystem::path Path;
};

// add eax, edx; ret
alignas(16) constexpr uint8_t GuestCode[] = {0x01, 0xD0, 0xC3};

// One process of a guest that runs GuestCode with the disk cache in Path.
class DiskCacheProcess final {
public:
  DiskCacheProcess(const std::filesystem::path& Path, const char* MemorySize) {
    FEXCore::Threads::Thread::SetInternalPointers({.CreateThread = HostThread::Create, .CleanupAfterFork = [] {}});
    FEXCore::Config::Initialize();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_DISKCACHE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_DISKCACHEPATH, (Path.string() + "/").c_str());
    FEXCore::Config::Set(FEXCore::Config::CONFIG_DISKCACHEMEMORYSIZE, MemorySize);

    FEXCore::HostFeatures Features {};
    Features.DCacheLineLog2 = 4;
    Features.SupportsAtomics = true;
    Features.ProcessFeatures.Is64BitMode = true;
    CTX = FEXCore::Context::Context::CreateNewContext(Features);
    CTX->SetSyscallHandler(&Syscall);
    CTX->SetSignalDelegator(&Signal);
    REQUIRE(CTX->InitCore());
    Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    Thread->ThreadStats = &Stats;

    auto& State = Thread->CurrentFrame->State;
    State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = &Gdt[0];
    State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = &Gdt[0];
    State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    auto* GDT = FEXCore::Core::CPUState::GetSegmentFromIndex(State, State.cs_idx);
    FEXCore::Core::CPUState::SetGDTBase(GDT, 0);
    FEXCore::Core::CPUState::SetGDTLimit(GDT, 0xF'FFFFU);
    GDT->L = 1;
  }

  // Ends the disk cache's writer, which finishes its queue first.
  ~DiskCacheProcess() {
    CTX->DestroyThread(Thread);
    CTX.reset();
    FEXCore::Config::Shutdown();
  }

  void Translate() {
    const auto GuestRIP = reinterpret_cast<uint64_t>(GuestCode);
    REQUIRE(static_cast<FEXCore::Context::ContextImpl*>(CTX.get())->CompileBlock(Thread->CurrentFrame, GuestRIP, 0) != 0);
  }

  void DropTranslation() {
    const auto GuestRIP = reinterpret_cast<uint64_t>(GuestCode);
    std::scoped_lock Lock(CTX->GetCodeInvalidationMutex());
    CTX->InvalidateCodeBuffersCodeRange(GuestRIP, sizeof(GuestCode));
    CTX->InvalidateThreadCachedCodeRange(Thread, GuestRIP, sizeof(GuestCode));
  }

  void CheckCounts(uint64_t Hits, uint64_t Compiles) const {
    CHECK(Stats.AccumulatedDiskCacheHitCount == Hits);
    CHECK(Stats.AccumulatedJITCount == Compiles);
  }

private:
  FlatSyscallHandler Syscall;
  DummySignalDelegator Signal;
  FEXCore::SHMStats::ThreadStats Stats {};
  FEXCore::Core::CPUState::gdt_segment Gdt[32] {};
  fextl::unique_ptr<FEXCore::Context::Context> CTX;
  FEXCore::Core::InternalThreadState* Thread {};
};

// Zeroes the blobs under an open cache and leaves its index, so from then on only the copies in memory can hit.
void WipeBlobs(const std::filesystem::path& Path) {
  size_t Wiped = 0;
  for (const auto& Entry : std::filesystem::recursive_directory_iterator(Path)) {
    const auto Name = Entry.path().filename().string();
    if (!Name.ends_with(".foz") || Name.ends_with("_idx.foz")) {
      continue;
    }
    const std::vector<char> Zeroes(Entry.file_size());
    std::fstream File(Entry.path(), std::ios::in | std::ios::out | std::ios::binary);
    File.write(Zeroes.data(), Zeroes.size());
    File.close();
    REQUIRE(File.good());
    ++Wiped;
  }
  REQUIRE(Wiped == 1);
}
} // namespace

TEST_CASE("LookupCache - FEX_LOOKUPCACHEUNMARKFIRST unmarks the overcommit range while it is still reserved") {
  FEXCore::Config::Initialize();
  FEXCore::Config::Load();
  auto CTX = FEXCore::Context::Context::CreateNewContext(FEXCore::HostFeatures {});
  auto* const Impl = static_cast<FEXCore::Context::ContextImpl*>(CTX.get());
  UnmarkProbe Probe;
  CTX->SetSyscallHandler(&Probe);

  // Unset: the engine's order, free then unmark. This is the window the option closes.
  delete new FEXCore::LookupCache(Impl);
  CHECK(Probe.Seen == RangeAtUnmark::Free);

  // The option is read when a lookup cache is created.
  Probe.Seen = RangeAtUnmark::NotSeen;
  FEXCore::Config::Set(FEXCore::Config::CONFIG_LOOKUPCACHEUNMARKFIRST, "1");
  delete new FEXCore::LookupCache(Impl);
  CHECK(Probe.Seen == RangeAtUnmark::Reserved);

  CTX.reset();
  FEXCore::Config::Shutdown();
}

TEST_CASE("DiskCache - FEX_DISKCACHEMEMORYSIZE serves a block again from the copy a disk hit left in memory") {
  TempDirectory Directory;
  {
    DiskCacheProcess First(Directory.Path, "1048576");
    First.Translate();
    First.CheckCounts(0, 1);
  }

  DiskCacheProcess Second(Directory.Path, "1048576");
  Second.Translate();
  Second.CheckCounts(1, 0);

  WipeBlobs(Directory.Path);
  Second.DropTranslation();
  Second.Translate();
  Second.CheckCounts(2, 0);
}

TEST_CASE("DiskCache - without FEX_DISKCACHEMEMORYSIZE every hit reads the disk") {
  TempDirectory Directory;
  {
    DiskCacheProcess First(Directory.Path, "0");
    First.Translate();
    First.CheckCounts(0, 1);
  }

  DiskCacheProcess Second(Directory.Path, "0");
  Second.Translate();
  Second.DropTranslation();
  Second.Translate();
  Second.CheckCounts(2, 0);

  // Nothing went into memory, so without the blobs it has to compile.
  WipeBlobs(Directory.Path);
  Second.DropTranslation();
  Second.Translate();
  Second.CheckCounts(2, 1);
}
