// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#406, after aurora-silicon/fex pull request 58: a lookup cache's overcommit range has to be unmarked
// while the range is still reserved, or a lookup cache that another thread creates meanwhile can get the same range and
// lose its mark.
#include <catch2/catch_test_macros.hpp>

#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/IR/IREmitter.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/MathUtils.h>
#include <FEXCore/Utils/SHMStats.h>
#include <FEXCore/Utils/ThreadPoolAllocator.h>
#include <FEXCore/Utils/Threads.h>

#include <array>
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
    FEXCore::Config::Set(FEXCore::Config::CONFIG_HOTCOLDSLAB, "1");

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
    // A blob has the unit in one piece
    CHECK(!static_cast<FEXCore::Context::ContextImpl*>(CTX.get())->GetLatest()->Slab);
    Thread->ThreadStats = &Stats;

    auto& State = Thread->CurrentFrame->State;
    Init64BitGDT(State, Gdt);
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
  DummySyscallHandler Syscall;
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

namespace {
class L1LookupFixture final {
public:
  explicit L1LookupFixture(bool DynamicL1) {
    FEXCore::Config::Initialize();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_DYNAMICL1CACHE, DynamicL1 ? "1" : "0");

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
  }

  ~L1LookupFixture() {
    CTX->DestroyThread(Thread);
    CTX.reset();
    FEXCore::Config::Shutdown();
  }

  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;
  FEXCore::SHMStats::ThreadStats Stats {};
  fextl::unique_ptr<FEXCore::Context::Context> CTX;
  FEXCore::Core::InternalThreadState* Thread {};
};
} // namespace

TEST_CASE("LookupCache - 2-way L1 set holds two colliding addresses without eviction") {
  L1LookupFixture Fix {true};
  auto* Cache = Fix.Thread->LookupCache.get();

  constexpr size_t SetShift = FEXCore::ilog2(sizeof(FEXCore::LookupCache::LookupCacheSet));
  const uint64_t SetMask = Cache->GetScaledL1PointerMask() >> SetShift;
  const uint64_t Stride = (SetMask + 1) << FEXCore::LookupCache::L1_INDEX_SHIFT;

  const uint64_t GuestA = 0x100040ULL;
  const uint64_t GuestB = GuestA + Stride;
  REQUIRE(((GuestA >> FEXCore::LookupCache::L1_INDEX_SHIFT) & SetMask) ==
          ((GuestB >> FEXCore::LookupCache::L1_INDEX_SHIFT) & SetMask));

  auto* const HostA = reinterpret_cast<void*>(0x20001000ULL);
  auto* const HostB = reinterpret_cast<void*>(0x20002000ULL);
  const std::array<uint64_t, 1> PagesA {GuestA};
  const std::array<uint64_t, 1> PagesB {GuestB};

  Cache->AddBlockMapping(Fix.Thread, GuestA, PagesA, HostA);
  Cache->AddBlockMapping(Fix.Thread, GuestB, PagesB, HostB);

  const auto SetIdx = (GuestA >> FEXCore::LookupCache::L1_INDEX_SHIFT) & SetMask;
  const auto& Set = reinterpret_cast<const FEXCore::LookupCache::LookupCacheSet*>(Cache->GetL1Pointer())[SetIdx];
  CHECK(Set.Entries[0].GuestCode == GuestB);
  CHECK(Set.Entries[0].HostCode == reinterpret_cast<uintptr_t>(HostB));
  CHECK(Set.Entries[1].GuestCode == GuestA);
  CHECK(Set.Entries[1].HostCode == reinterpret_cast<uintptr_t>(HostA));

  CHECK(Cache->FindBlock(Fix.Thread, GuestA) == reinterpret_cast<uintptr_t>(HostA));
  CHECK(Cache->FindBlock(Fix.Thread, GuestB) == reinterpret_cast<uintptr_t>(HostB));
  CHECK(Fix.Stats.AccumulatedL1LookupHitCount == 2);
  CHECK(Fix.Stats.AccumulatedCacheMissCount == 0);

  // Re-adding the Way 0 entry must keep Way 1 intact.
  Cache->AddBlockMapping(Fix.Thread, GuestB, PagesB, HostB);
  CHECK(Set.Entries[1].GuestCode == GuestA);

  // Invalidating Way 1 leaves Way 0 intact and writes a non-matching sentinel instead of 0.
  {
    auto lk = Cache->AcquireWriteLock();
    Cache->InvalidateCache(GuestA, lk);
  }
  CHECK(Set.Entries[0].GuestCode == GuestB);
  CHECK(Set.Entries[1].GuestCode == (GuestA ^ (1ULL << FEXCore::LookupCache::L1_INDEX_SHIFT)));
  CHECK(Cache->FindBlock(Fix.Thread, GuestB) == reinterpret_cast<uintptr_t>(HostB));
}

TEST_CASE("LookupCache - jump to guest address 0 never matches L1 after init, invalidation, or clear") {
  L1LookupFixture Fix {true};
  auto* Cache = Fix.Thread->LookupCache.get();

  const auto& Set0 = reinterpret_cast<const FEXCore::LookupCache::LookupCacheSet*>(Cache->GetL1Pointer())[0];
  constexpr uint64_t ZeroSentinel = 1ULL << FEXCore::LookupCache::L1_INDEX_SHIFT;

  CHECK(Set0.Entries[0].GuestCode == ZeroSentinel);
  CHECK(Set0.Entries[1].GuestCode == ZeroSentinel);
  CHECK(Cache->FindBlock(Fix.Thread, 0) == 0);

  constexpr size_t SetShift = FEXCore::ilog2(sizeof(FEXCore::LookupCache::LookupCacheSet));
  const uint64_t Stride = ((Cache->GetScaledL1PointerMask() >> SetShift) + 1) << FEXCore::LookupCache::L1_INDEX_SHIFT;
  const std::array<uint64_t, 1> Pages {Stride};
  Cache->AddBlockMapping(Fix.Thread, Stride, Pages, reinterpret_cast<void*>(0x20003000ULL));
  {
    auto lk = Cache->AcquireWriteLock();
    Cache->InvalidateCache(Stride, lk);
  }
  CHECK(Set0.Entries[0].GuestCode != 0);
  CHECK(Set0.Entries[1].GuestCode != 0);
  CHECK(Cache->FindBlock(Fix.Thread, 0) == 0);

  {
    auto lk = Cache->AcquireWriteLock();
    Cache->ClearThreadLocalCaches(lk);
  }
  CHECK(Set0.Entries[0].GuestCode == ZeroSentinel);
  CHECK(Set0.Entries[1].GuestCode == ZeroSentinel);
  CHECK(Cache->FindBlock(Fix.Thread, 0) == 0);
}

TEST_CASE("LookupCache - FEX_DYNAMICL1CACHE=0 stays strictly within L1 allocation bounds") {
  L1LookupFixture Fix {false};
  auto* Cache = Fix.Thread->LookupCache.get();

  constexpr size_t MaxL1Entries = 1 * 1024 * 1024;
  constexpr size_t MaxL1Bytes = MaxL1Entries * sizeof(FEXCore::LookupCache::LookupCacheEntry);
  constexpr size_t SetSize = sizeof(FEXCore::LookupCache::LookupCacheSet);
  constexpr uintptr_t ExpectedScaledMask = (MaxL1Entries / 2 - 1) << FEXCore::ilog2(SetSize);

  CHECK(Cache->GetScaledL1PointerMask() == ExpectedScaledMask);
  CHECK(Fix.Thread->CurrentFrame->State.L1Mask == ExpectedScaledMask);
  CHECK(Cache->GetScaledL1PointerMask() + SetSize == MaxL1Bytes);

  const uint64_t MaxSetGuest = (MaxL1Entries / 2 - 1) << FEXCore::LookupCache::L1_INDEX_SHIFT;
  auto* const HostPtr = reinterpret_cast<void*>(0x20004000ULL);
  const std::array<uint64_t, 1> Pages {MaxSetGuest};
  Cache->AddBlockMapping(Fix.Thread, MaxSetGuest, Pages, HostPtr);
  CHECK(Cache->FindBlock(Fix.Thread, MaxSetGuest) == reinterpret_cast<uintptr_t>(HostPtr));
}

TEST_CASE("IREmitter - ReplaceAllUsesWithRange returns immediately when a node has zero uses") {
  FEXCore::Utils::PooledAllocatorVirtualWithGuard Alloc {"FEXMem_TestIR", 2};
  FEXCore::IR::IREmitter Emitter {Alloc, false};
  Emitter.ReownOrClaimBuffer();

  auto IRHeader = Emitter._IRHeader(Emitter.Invalid(), 0, 0, 1, 0, 0);
  auto Block = Emitter.CreateCodeNode();
  IRHeader.first->Blocks = Emitter.WrapNode(Block.Node);
  Emitter.SetCurrentCodeBlock(Block.Node);

  auto OldNode = Emitter._LoadContextGPR(FEXCore::IR::OpSize::i64Bit, 0);
  auto NewNode = Emitter._LoadContextGPR(FEXCore::IR::OpSize::i64Bit, 8);
  auto User = Emitter._Add(FEXCore::IR::OpSize::i64Bit, OldNode, NewNode);

  REQUIRE(OldNode.Node->GetUses() == 1);
  REQUIRE(NewNode.Node->GetUses() == 1);

  auto View = Emitter.ViewIR();
  auto AllCode = View.GetAllCode();

  OldNode.Node->RemoveUse();
  REQUIRE(OldNode.Node->GetUses() == 0);
  Emitter.ReplaceAllUsesWithRange(OldNode, NewNode, AllCode.begin(), AllCode.end());
  CHECK(OldNode.Node->GetUses() == 0);
  CHECK(NewNode.Node->GetUses() == 1);
  CHECK(Emitter.UnwrapNode(User.first->Header.Args[0]) == OldNode.Node);

  OldNode.Node->AddUse();
  Emitter.ReplaceAllUsesWithRange(OldNode, NewNode, AllCode.begin(), AllCode.end());
  CHECK(OldNode.Node->GetUses() == 0);
  CHECK(NewNode.Node->GetUses() == 2);
  CHECK(Emitter.UnwrapNode(User.first->Header.Args[0]) == NewNode.Node);

  Emitter.DelayedDisownBuffer();
}
