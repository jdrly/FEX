// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#406, after aurora-silicon/fex pull request 58: a lookup cache's overcommit range has to be unmarked
// while the range is still reserved, or a lookup cache that another thread creates meanwhile can get the same range and
// lose its mark.
#include <catch2/catch_test_macros.hpp>

#include "Interface/Context/Context.h"
#include "Interface/Core/LookupCache.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/HLE/SyscallHandler.h>

#include <cerrno>
#include <sys/mman.h>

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
