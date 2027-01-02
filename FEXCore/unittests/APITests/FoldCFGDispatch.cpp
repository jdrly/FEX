// SPDX-License-Identifier: MIT
// FEX_FOLDCFGDISPATCH: guest calls and jumps through a PE64 image's Control Flow Guard dispatch slot, run with the
// switch off and on. FEX_TRUSTREADONLYDATA on top of it, with the Windows build's own InvalidationTracker over FakeNT.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "FakeNT/winternl.h"
#include "../../../Source/Windows/Common/InvalidationTracker.cpp"
#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <array>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <sys/mman.h>
#include <unordered_map>
#include <utility>

namespace {
constexpr uint64_t PAGE = FEXCore::Utils::FEX_PAGE_SIZE;

// The image, by offset from its base
constexpr uint64_t NT_HEADERS = 0x80;
constexpr uint64_t LOAD_CONFIG = 1 * PAGE;
constexpr uint64_t SLOT = LOAD_CONFIG + 0x800;
constexpr uint64_t OTHER_SLOT = SLOT + 8;
constexpr uint64_t TEXT = 2 * PAGE;
constexpr uint64_t CALL = TEXT;
constexpr uint64_t CALL_RETURN = TEXT + 14;
constexpr uint64_t JUMP = TEXT + 0x40;
constexpr uint64_t CALL_OTHER = TEXT + 0x80;
constexpr uint64_t TARGET_A = TEXT + 0x100;
constexpr uint64_t TARGET_B = TEXT + 0x180;
constexpr uint64_t COUNT_THEN_JUMP = TEXT + 0x200;
constexpr uint64_t CALLBACK_RETURN = TEXT + 0x240;
constexpr uint64_t THUNK = 3 * PAGE;
constexpr uint64_t THUNK_COUNT = THUNK + 0x10;
constexpr uint64_t UNMAPPED = 4 * PAGE;
constexpr uint64_t IMAGE_SIZE = 5 * PAGE;
constexpr uint64_t OUTSIDE = IMAGE_SIZE;
constexpr uint64_t MAPPED_SIZE = 6 * PAGE;

// What a target sees when it is entered
struct Entry {
  uint64_t RAX, RSP, Flags, StackTop, Counter;
  bool operator==(const Entry&) const = default;
};

// The guest state when the thread got to code it can't execute
struct Fault {
  uint64_t RIP, RAX, RSP, StackTop;
};

using Options = std::initializer_list<std::pair<FEXCore::Config::ConfigOption, const char*>>;

class Guest final : public FEXCore::HLE::SyscallHandler {
public:
  explicit Guest(Options Set) {
    Image = static_cast<uint8_t*>(mmap(nullptr, MAPPED_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    REQUIRE(Image != MAP_FAILED);
    BuildImage();

    FEXCore::Config::Initialize();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MAXINST, "500");
    // The guest code runs, in the simulator on an x86 host
    EnableSimulatorRuntimeCalls();
    for (const auto& [Option, Value] : Set) {
      FEXCore::Config::Set(Option, Value);
    }

    FEXCore::HostFeatures Features {};
    Features.DCacheLineLog2 = 4;
    Features.SupportsAtomics = true;
    Features.ProcessFeatures.Is64BitMode = true;
    CTX = FEXCore::Context::Context::CreateNewContext(Features);
    CTX->SetSyscallHandler(this);
    CTX->SetSignalDelegator(&Signal);
    REQUIRE(CTX->InitCore());
    Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    Init64BitGDT(State(), Gdt);

    constexpr auto CallRetSize = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;
    Thread->CallRetStackBase = mmap(nullptr, CallRetSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(Thread->CallRetStackBase != MAP_FAILED);
    Thread->CurrentFrame->Pointers.ThunkCallbackRet = Address(CALLBACK_RETURN);

    FakeNT::Memory = {.Base = Address(0), .Size = IMAGE_SIZE};
    for (uint64_t Page = 0; Page < IMAGE_SIZE; Page += PAGE) {
      FakeNT::Memory.Protect[Address(Page)] = Executable[Page / PAGE] ? PAGE_EXECUTE_READ : PAGE_READONLY;
    }
    Threads = {{1, Thread}};
    Tracker.emplace(*CTX, Threads);
  }

  ~Guest() override {
    void* const CallRetStack = Thread->CallRetStackBase;
    Tracker.reset();
    CTX->DestroyThread(Thread);
    CTX.reset();
    FEXCore::Config::Shutdown();
    munmap(CallRetStack, FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE);
    munmap(Image, MAPPED_SIZE);
  }

  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}

  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t GuestAddr) override {
    if (GuestAddr < Address(0) || GuestAddr >= Address(IMAGE_SIZE)) {
      return std::nullopt;
    }
    return FEXCore::ExecutableFileSectionInfo {FileInfo, Address(0), Address(0), Address(IMAGE_SIZE)};
  }

  // A thread that gets to code it can't execute compiles that address. This keeps the state its fault would report,
  // and then lets it run what is there, as if a handler had made the page executable.
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t GuestAddr) override {
    if (ThunkChangesInQuery && GuestAddr == Address(THUNK)) {
      Put<uint16_t>(THUNK, 0x0EEB); // jmp THUNK_COUNT
    }
    const uint64_t Page = (GuestAddr - Address(0)) / PAGE;
    if (GuestAddr < Address(0) || Page >= Executable.size()) {
      return {};
    }
    if (!Executable[Page] && GuestAddr == State().rip) {
      const uint64_t RSP = State().gregs[FEXCore::X86State::REG_RSP];
      LastFault = Fault {GuestAddr, State().gregs[FEXCore::X86State::REG_RAX], RSP, Load<uint64_t>(RSP)};
      Executable[Page] = true;
    }
    if (!Executable[Page]) {
      return {};
    }
    uint64_t End = Page + 1;
    if (Page != WritablePage && Page != ValidatedPage) {
      while (End < Executable.size() && Executable[End] && End != WritablePage && End != ValidatedPage) {
        ++End;
      }
    }
    return {Address(Page * PAGE), (End - Page) * PAGE, Page == WritablePage, Page == ValidatedPage};
  }

  bool TrackReadOnlyData(FEXCore::Core::InternalThreadState*, uint64_t GuestAddr) override {
    return Tracker->TrackReadOnlyData(GuestAddr);
  }

  // This process's VirtualProtect of the slot's page, with the locks of NotifyMemoryProtect in the ARM64EC Module.cpp.
  // Gives whether the block at Site is gone by the time the system call runs.
  bool ProtectSlot(ULONG Prot, uint64_t Site) {
    const bool TakesCodeAway = Tracker->ProtectTakesCodeAway(Address(LOAD_CONFIG), PAGE, Prot);
    std::unique_lock Lock(CTX->GetCodeInvalidationMutex(), std::defer_lock);
    if (TakesCodeAway) {
      Lock.lock();
      Tracker->UntrapForProtect(Address(LOAD_CONFIG), PAGE);
    }
    const bool Dropped = !HasBlock(Site);
    FakeNT::Memory.Protect[Address(LOAD_CONFIG)] = Prot;
    Tracker->HandleMemoryProtectionNotification(Address(LOAD_CONFIG), PAGE, Prot, TakesCodeAway);
    return Dropped;
  }

  uint64_t Address(uint64_t Offset) const {
    return reinterpret_cast<uint64_t>(Image) + Offset;
  }

  FEXCore::Core::CPUState& State() {
    return Thread->CurrentFrame->State;
  }

  template<typename T>
  void Put(uint64_t Offset, T Value) {
    memcpy(Image + Offset, &Value, sizeof(Value));
  }

  // Runs the guest function at Offset with rdi = the record and rsi = Target, and gives what it returned in rax
  uint64_t Run(uint64_t Offset, uint64_t Target) {
    auto& Regs = State().gregs;
    Regs[FEXCore::X86State::REG_RSP] = EntryRSP() + 16;
    Regs[FEXCore::X86State::REG_RDI] = reinterpret_cast<uint64_t>(&Record);
    Regs[FEXCore::X86State::REG_RSI] = Target;
    State().callret_sp = reinterpret_cast<uint64_t>(Thread->CallRetStackBase) + FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE / 4;
    CTX->HandleCallback(Thread, Address(Offset));
    return Regs[FEXCore::X86State::REG_RAX];
  }

  // rsp at the first instruction Run runs, where its return address is
  uint64_t EntryRSP() const {
    return reinterpret_cast<uint64_t>(Stack.data() + Stack.size() - 8);
  }

  // What a change of the page's protection does
  void InvalidatePage(uint64_t Offset) {
    std::scoped_lock Lock(CTX->GetCodeInvalidationMutex());
    CTX->InvalidateCodeBuffersCodeRange(Address(Offset), PAGE);
    CTX->InvalidateThreadCachedCodeRange(Thread, Address(Offset), PAGE);
  }

  bool HasBlock(uint64_t Offset) {
    return Thread->LookupCache->FindBlock(Thread, Address(Offset)) != 0;
  }

  // Whether an armed site links straight to the block at Offset
  bool HasLinkTo(uint64_t Offset) {
    const auto Lock = Thread->LookupCache->AcquireWriteLock();
    const auto* Links = Thread->LookupCache->Shared->BlockLinks;
    const auto It = Links->lower_bound({Address(Offset), nullptr});
    return It != Links->end() && It->first.GuestDestination == Address(Offset);
  }

  // Compiles the function at Offset and gives whether it folded, which is when it tracks the thunk's page
  bool Folds(uint64_t Offset, uint64_t ThunkOffset = THUNK) {
    auto* const Impl = static_cast<FEXCore::Context::ContextImpl*>(CTX.get());
    REQUIRE(Impl->CompileBlock(Thread->CurrentFrame, Address(Offset), 0) != 0);
    // A block that was compiled before isn't decoded again
    REQUIRE(Thread->FrontendDecoder->GetDecodedBlockInfo()->EntryPoints.contains(Address(Offset)));
    return Thread->FrontendDecoder->GetDecodedBlockInfo()->CodePages.contains(Address(ThunkOffset) & FEXCore::Utils::FEX_PAGE_MASK);
  }

  // Compiles the function at Offset and gives whether it relies on the slot, whose page it then tracks
  bool TrustsSlot(uint64_t Offset) {
    return Folds(Offset, LOAD_CONFIG);
  }

  bool FoldsSingleStep(uint64_t Offset) {
    auto* const Impl = static_cast<FEXCore::Context::ContextImpl*>(CTX.get());
    REQUIRE(Impl->CompileSingleStep(Thread->CurrentFrame, Address(Offset)) != 0);
    return Thread->FrontendDecoder->GetDecodedBlockInfo()->CodePages.contains(Address(THUNK));
  }

  std::optional<FEX::Windows::InvalidationTracker> Tracker;
  Entry Record {};
  std::optional<Fault> LastFault;
  std::array<bool, MAPPED_SIZE / PAGE> Executable {false, false, true, true, false, true};
  uint64_t WritablePage {~0ULL};
  uint64_t ValidatedPage {~0ULL};
  // As if another thread wrote the thunk and made its page executable just before the query
  bool ThunkChangesInQuery {};

private:
  template<typename T>
  static T Load(uint64_t Address) {
    T Value;
    memcpy(&Value, reinterpret_cast<const void*>(Address), sizeof(Value));
    return Value;
  }

  void PutCode(uint64_t Offset, std::initializer_list<uint8_t> Code) {
    memcpy(Image + Offset, Code.begin(), Code.size());
  }

  // An FF /2 or FF /4 with a rip-relative operand
  void PutBranch(uint64_t Offset, uint8_t ModRM, uint64_t Slot) {
    PutCode(Offset, {0xFF, ModRM});
    Put(Offset + 2, static_cast<int32_t>(Slot - (Offset + 6)));
  }

  void PutTarget(uint64_t Offset, uint32_t Result) {
    PutCode(Offset, {
                      0x48, 0x89, 0x07,       // mov [rdi], rax
                      0x48, 0x89, 0x67, 0x08, // mov [rdi + 8], rsp
                      0x9C,                   // pushfq
                      0x8F, 0x47, 0x10,       // pop qword [rdi + 16]
                      0x48, 0x8B, 0x14, 0x24, // mov rdx, [rsp]
                      0x48, 0x89, 0x57, 0x18, // mov [rdi + 24], rdx
                      0xB8,                   // mov eax, Result
                    });
    Put(Offset + 20, Result);
    PutCode(Offset + 24, {0xC3}); // ret
  }

  void BuildImage() {
    Put<uint16_t>(0, 0x5A4D);
    Put<uint32_t>(0x3C, NT_HEADERS);
    Put<uint32_t>(NT_HEADERS, 0x4550);
    Put<uint16_t>(NT_HEADERS + 0x04, 0x8664);
    Put<uint16_t>(NT_HEADERS + 0x18, 0x20B);
    Put<uint32_t>(NT_HEADERS + 0x50, IMAGE_SIZE);
    Put<uint32_t>(NT_HEADERS + 0x84, 16);
    Put<uint32_t>(NT_HEADERS + 0xD8, LOAD_CONFIG);
    Put<uint32_t>(LOAD_CONFIG, 0x140);
    Put<uint64_t>(LOAD_CONFIG + 0x78, Address(SLOT));
    Put<uint64_t>(SLOT, Address(THUNK));
    Put<uint64_t>(OTHER_SLOT, Address(THUNK));

    PutCode(CALL, {
                    0x48, 0x89, 0xF0,       // mov rax, rsi
                    0x48, 0x83, 0xEC, 0x08, // sub rsp, 8
                    0xF9,                   // stc
                  });
    PutBranch(CALL + 8, 0x15, SLOT);
    PutCode(CALL_RETURN, {0x48, 0x83, 0xC4, 0x08, 0xC3}); // add rsp, 8; ret
    PutCode(JUMP, {0x48, 0x89, 0xF0, 0xF9});              // mov rax, rsi; stc
    PutBranch(JUMP + 4, 0x25, SLOT);
    PutCode(CALL_OTHER, {0x48, 0x89, 0xF0, 0x48, 0x83, 0xEC, 0x08, 0xF9});
    PutBranch(CALL_OTHER + 8, 0x15, OTHER_SLOT);
    PutCode(CALL_OTHER + 14, {0x48, 0x83, 0xC4, 0x08, 0xC3});

    PutTarget(TARGET_A, 0xA);
    PutTarget(TARGET_B, 0xB);
    PutTarget(UNMAPPED, 0xC);
    PutCode(COUNT_THEN_JUMP, {0x48, 0xFF, 0x47, 0x20, 0xFF, 0xE0}); // inc qword [rdi + 32]; jmp rax
    PutCode(CALLBACK_RETURN, {0x0F, 0x3E});                         // FEX's CALLBACKRET
    PutCode(THUNK, {0xFF, 0xE0});                                   // jmp rax
    PutCode(THUNK_COUNT, {0x48, 0xFF, 0x47, 0x20, 0xFF, 0xE0});
    PutCode(OUTSIDE, {0xFF, 0xE0});
  }

  uint8_t* Image {};
  // The low byte of rsp decides PF after the guest's sub, so it has to be the same in every Guest
  alignas(PAGE) std::array<uint8_t, 0x4000> Stack {};
  FEXCore::ExecutableFileInfo FileInfo {};
  DummySignalDelegator Signal;
  FEXCore::Core::CPUState::gdt_segment Gdt[32] {};
  fextl::unique_ptr<FEXCore::Context::Context> CTX;
  FEXCore::Core::InternalThreadState* Thread {};
  std::unordered_map<DWORD, FEXCore::Core::InternalThreadState*> Threads;
};

using namespace FEXCore::Config;
} // namespace

TEST_CASE("FoldCFGDispatch - a call and a tail jump enter rax as through the thunk, without the thunk's block") {
  const char* Cache = GENERATE("0", "1");
  CAPTURE(Cache);
  Guest Off {{CONFIG_INDIRECTCALLCACHE, Cache}};
  Guest On {{CONFIG_INDIRECTCALLCACHE, Cache}, {CONFIG_FOLDCFGDISPATCH, "1"}};

  for (auto* G : {&Off, &On}) {
    const bool Folded = G == &On;
    CAPTURE(Folded);
    // The second time through an armed site
    for (int i = 0; i < 2; ++i) {
      G->Record = {};
      CHECK(G->Run(CALL, G->Address(TARGET_A)) == 0xA);
      CHECK(G->Record.RAX == G->Address(TARGET_A));
      CHECK(G->Record.RSP == G->EntryRSP() - 16);
      CHECK(G->Record.StackTop == G->Address(CALL_RETURN));
      CHECK((G->Record.Flags & 1) == 1);
      const auto CallFlags = G->Record.Flags;

      G->Record = {};
      CHECK(G->Run(JUMP, G->Address(TARGET_B)) == 0xB);
      CHECK(G->Record.RAX == G->Address(TARGET_B));
      CHECK(G->Record.RSP == G->EntryRSP());
      CHECK(G->Record.StackTop == G->Address(CALLBACK_RETURN));
      CHECK((G->Record.Flags & 1) == 1);

      if (Folded) {
        Off.Record = {};
        Off.Run(CALL, Off.Address(TARGET_A));
        CHECK(Off.Record.Flags == CallFlags);
      }
    }
    CHECK(G->HasBlock(THUNK) == !Folded);
    CHECK(G->HasLinkTo(THUNK) == (!Folded && Cache[0] == '1'));
    CHECK(G->HasLinkTo(TARGET_A) == (Folded && Cache[0] == '1'));
    CHECK(G->HasLinkTo(TARGET_B) == (Folded && Cache[0] == '1'));
  }
}

TEST_CASE("FoldCFGDispatch - a slot rewritten between two calls takes effect with nothing invalidated") {
  const char* Cache = GENERATE("0", "1");
  const uint64_t Site = GENERATE(CALL, JUMP);
  CAPTURE(Cache, Site);
  Guest G {{CONFIG_INDIRECTCALLCACHE, Cache}, {CONFIG_FOLDCFGDISPATCH, "1"}};

  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  REQUIRE_FALSE(G.HasBlock(THUNK));
  CHECK(G.Record.Counter == 0);

  G.Put(SLOT, G.Address(COUNT_THEN_JUMP));
  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  CHECK(G.Run(Site, G.Address(TARGET_B)) == 0xB);
  CHECK(G.Record.Counter == 2);

  G.Put(SLOT, G.Address(THUNK));
  CHECK(G.Run(Site, G.Address(TARGET_B)) == 0xB);
  CHECK(G.Record.Counter == 2);
  CHECK_FALSE(G.HasBlock(THUNK));
}

TEST_CASE("FoldCFGDispatch - a change of the thunk's page drops the callers that folded it") {
  const char* Cache = GENERATE("0", "1");
  const uint64_t Site = GENERATE(CALL, JUMP);
  // FEX keeps a block it compiles again, to map it once more while the code is the same
  const bool DroppedBefore = GENERATE(false, true);
  CAPTURE(Cache, Site, DroppedBefore);
  Guest G {{CONFIG_INDIRECTCALLCACHE, Cache}, {CONFIG_FOLDCFGDISPATCH, "1"}};

  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  if (DroppedBefore) {
    G.InvalidatePage(THUNK);
    CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  }
  REQUIRE_FALSE(G.HasBlock(THUNK));

  SECTION("patched") {
    G.WritablePage = THUNK / PAGE;
    G.InvalidatePage(THUNK);
    G.Put<uint16_t>(THUNK, 0x0EEB); // jmp THUNK_COUNT
    CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
    CHECK(G.Record.Counter == 1);
  }

  SECTION("no longer executable") {
    G.Executable[THUNK / PAGE] = false;
    G.InvalidatePage(THUNK);
    CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
    REQUIRE(G.LastFault);
    CHECK(G.LastFault->RIP == G.Address(THUNK));
  }
}

TEST_CASE("FoldCFGDispatch - targets that alternate and a target that can't execute") {
  const char* Cache = GENERATE("0", "1");
  const char* Fold = GENERATE("0", "1");
  CAPTURE(Cache, Fold);
  Guest G {{CONFIG_INDIRECTCALLCACHE, Cache}, {CONFIG_FOLDCFGDISPATCH, Fold}};

  for (int i = 0; i < 16; ++i) {
    CHECK(G.Run(CALL, G.Address(i & 1 ? TARGET_B : TARGET_A)) == (i & 1 ? 0xB : 0xA));
    CHECK(G.Run(JUMP, G.Address(i & 1 ? TARGET_A : TARGET_B)) == (i & 1 ? 0xA : 0xB));
  }

  const bool IsCall = GENERATE(true, false);
  CAPTURE(IsCall);
  CHECK(G.Run(IsCall ? CALL : JUMP, G.Address(UNMAPPED)) == 0xC);
  REQUIRE(G.LastFault);
  CHECK(G.LastFault->RIP == G.Address(UNMAPPED));
  CHECK(G.LastFault->RAX == G.Address(UNMAPPED));
  CHECK(G.LastFault->RSP == (IsCall ? G.EntryRSP() - 16 : G.EntryRSP()));
  CHECK(G.LastFault->StackTop == G.Address(IsCall ? CALL_RETURN : CALLBACK_RETURN));
}

TEST_CASE("FoldCFGDispatch - only the image's own dispatch slot and thunk fold") {
  const auto On = Options {{CONFIG_FOLDCFGDISPATCH, "1"}};
  {
    Guest G {On};
    CHECK(G.Folds(CALL));
    CHECK(G.Folds(JUMP));
    CHECK_FALSE(G.Folds(CALL_OTHER));
    CHECK_FALSE(G.FoldsSingleStep(CALL + 8));
  }
  {
    Guest G {};
    CHECK_FALSE(G.Folds(CALL));
    CHECK_FALSE(G.Folds(JUMP));
  }
  {
    // CONFIG_SMC_FULL, whose name only the config loaders convert
    Guest G {{CONFIG_FOLDCFGDISPATCH, "1"}, {CONFIG_SMCCHECKS, "2"}};
    CHECK_FALSE(G.Folds(CALL));
  }
  {
    // A thunk over a page boundary tracks both pages
    Guest G {On};
    G.Put<uint16_t>(THUNK - 1, 0xE0FF);
    G.Put(SLOT, G.Address(THUNK - 1));
    CHECK(G.Folds(CALL));
  }

  const std::pair<const char*, std::function<void(Guest&)>> Cases[] = {
    {"no MZ", [](Guest& G) { G.Put<uint16_t>(0, 0); }},
    {"NT headers past the image", [](Guest& G) { G.Put<uint32_t>(0x3C, 0xFFFF'FFF0); }},
    {"NT headers at the image's end", [](Guest& G) { G.Put<uint32_t>(0x3C, IMAGE_SIZE - 2); }},
    {"no PE signature", [](Guest& G) { G.Put<uint32_t>(NT_HEADERS, 0); }},
    {"ARM64", [](Guest& G) { G.Put<uint16_t>(NT_HEADERS + 0x04, 0xAA64); }},
    {"PE32", [](Guest& G) { G.Put<uint16_t>(NT_HEADERS + 0x18, 0x10B); }},
    {"SizeOfImage before the load config", [](Guest& G) { G.Put<uint32_t>(NT_HEADERS + 0x50, PAGE); }},
    {"too few directories", [](Guest& G) { G.Put<uint32_t>(NT_HEADERS + 0x84, 10); }},
    {"no load config", [](Guest& G) { G.Put<uint32_t>(NT_HEADERS + 0xD8, 0); }},
    {"load config past the image", [](Guest& G) { G.Put<uint32_t>(NT_HEADERS + 0xD8, 0xFFFF'FFFC); }},
    {"load config without the field", [](Guest& G) { G.Put<uint32_t>(LOAD_CONFIG, 0x78); }},
    {"another dispatch slot", [](Guest& G) { G.Put(LOAD_CONFIG + 0x78, G.Address(OTHER_SLOT)); }},
    {"ARM64EC", [](Guest& G) { G.Put<uint64_t>(LOAD_CONFIG + 0xC8, G.Address(LOAD_CONFIG)); }},
    {"thunk outside the image", [](Guest& G) { G.Put(SLOT, G.Address(OUTSIDE)); }},
    {"thunk below the image", [](Guest& G) { G.Put<uint64_t>(SLOT, 0x1000); }},
    {"another thunk", [](Guest& G) { G.Put<uint16_t>(THUNK, 0xE1FF); }},
    {"thunk not executable", [](Guest& G) { G.Executable[THUNK / PAGE] = false; }},
    {"thunk writable", [](Guest& G) { G.WritablePage = THUNK / PAGE; }},
    {"thunk changed before its range is known", [](Guest& G) { G.ThunkChangesInQuery = true; }},
    {"thunk validated", [](Guest& G) { G.ValidatedPage = THUNK / PAGE; }},
    {"trap flag", [](Guest& G) { G.State().flags[FEXCore::X86State::RFLAG_TF_RAW_LOC] = 1; }},
    {"debug registers", [](Guest& G) { G.State().Dr7 = 1; }},
  };
  for (const auto& [Name, Change] : Cases) {
    CAPTURE(Name);
    Guest G {On};
    Change(G);
    CHECK_FALSE(G.Folds(CALL));
    CHECK_FALSE(G.Folds(CALL, OUTSIDE));
  }
}

TEST_CASE("TrustReadOnlyData - the slot isn't read again, and a protect of its page drops the callers first") {
  const char* Cache = GENERATE("0", "1");
  const uint64_t Site = GENERATE(CALL, JUMP);
  CAPTURE(Cache, Site);
  Guest G {{CONFIG_INDIRECTCALLCACHE, Cache}, {CONFIG_FOLDCFGDISPATCH, "1"}, {CONFIG_TRUSTREADONLYDATA, "1"}};

  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  CHECK(G.Record.RAX == G.Address(TARGET_A));
  CHECK(G.Record.StackTop == G.Address(Site == CALL ? CALL_RETURN : CALLBACK_RETURN));
  CHECK_FALSE(G.HasBlock(THUNK));

  // No guest can write to the page. This only shows that the block doesn't read it.
  G.Put(SLOT, G.Address(COUNT_THEN_JUMP));
  CHECK(G.Run(Site, G.Address(TARGET_B)) == 0xB);
  CHECK(G.Record.Counter == 0);
  G.Put(SLOT, G.Address(THUNK));

  // The same protection again changes nothing
  CHECK_FALSE(G.ProtectSlot(PAGE_READONLY, Site));
  CHECK(G.HasBlock(Site));

  CHECK(G.ProtectSlot(PAGE_READWRITE, Site));
  G.Put(SLOT, G.Address(COUNT_THEN_JUMP));
  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  CHECK(G.Record.Counter == 1);

  // Compiled while the page is writable, so a write takes effect with nothing invalidated
  G.Put(SLOT, G.Address(THUNK));
  G.InvalidatePage(TEXT);
  CHECK_FALSE(G.TrustsSlot(Site));
  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  G.Put(SLOT, G.Address(COUNT_THEN_JUMP));
  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  CHECK(G.Record.Counter == 2);

  // Read-only once more, with the new value
  G.ProtectSlot(PAGE_READONLY, Site);
  G.InvalidatePage(TEXT);
  CHECK(G.Run(Site, G.Address(TARGET_B)) == 0xB);
  CHECK(G.Record.Counter == 3);
}

TEST_CASE("TrustReadOnlyData - another process's protect, lost work and an unmap drop the callers") {
  const uint64_t Site = GENERATE(CALL, JUMP);
  CAPTURE(Site);
  Guest G {{CONFIG_FOLDCFGDISPATCH, "1"}, {CONFIG_TRUSTREADONLYDATA, "1"}};
  REQUIRE(G.TrustsSlot(Site));
  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  const uint64_t Page = G.Address(LOAD_CONFIG);

  SECTION("protect") {
    // It is queued after the other process's write, which may have made the page read-only again since
    G.Put(SLOT, G.Address(COUNT_THEN_JUMP));
    G.Tracker->HandleCrossProcessProtectNotification(Page, PAGE, PAGE_READWRITE);
  }
  SECTION("lost work") {
    FakeNT::Memory.Protect[Page] = PAGE_READWRITE;
    G.Tracker->HandleLostWork();
    CHECK_FALSE(G.TrustsSlot(Site));
    G.Put(SLOT, G.Address(COUNT_THEN_JUMP));
  }
  SECTION("unmap") {
    G.Tracker->InvalidateContainingSection(G.Address(0), true);
    CHECK_FALSE(G.HasBlock(Site));
    // Up to the system call the page is still there
    CHECK_FALSE(G.TrustsSlot(Site));
    G.InvalidatePage(TEXT);
    G.Put(SLOT, G.Address(COUNT_THEN_JUMP));
    G.Tracker->FinishSectionUnmap();
  }

  CHECK(G.Run(Site, G.Address(TARGET_A)) == 0xA);
  CHECK(G.Record.Counter == 1);
}

TEST_CASE("TrustReadOnlyData - only a read-only page of an image is trusted") {
  const auto On = Options {{CONFIG_FOLDCFGDISPATCH, "1"}, {CONFIG_TRUSTREADONLYDATA, "1"}};
  {
    Guest G {On};
    CHECK(G.TrustsSlot(CALL));
    CHECK(G.TrustsSlot(JUMP));
    CHECK_FALSE(G.TrustsSlot(CALL_OTHER));
  }
  {
    Guest G {{CONFIG_FOLDCFGDISPATCH, "1"}};
    CHECK(G.Folds(CALL));
    CHECK_FALSE(G.TrustsSlot(CALL));
  }
  {
    Guest G {{CONFIG_TRUSTREADONLYDATA, "1"}};
    CHECK_FALSE(G.TrustsSlot(CALL));
  }

  const std::pair<const char*, std::function<void(Guest&)>> Cases[] = {
    {"writable", [](Guest& G) { FakeNT::Memory.Protect[G.Address(LOAD_CONFIG)] = PAGE_READWRITE; }},
    {"copy-on-write", [](Guest& G) { FakeNT::Memory.Protect[G.Address(LOAD_CONFIG)] = PAGE_WRITECOPY; }},
    {"guard page", [](Guest& G) { FakeNT::Memory.Protect[G.Address(LOAD_CONFIG)] = PAGE_READONLY | PAGE_GUARD; }},
    {"private memory", [](Guest&) { FakeNT::Memory.Type = MEM_PRIVATE; }},
    {"a mapped file", [](Guest&) { FakeNT::Memory.Type = MEM_MAPPED; }},
    {"DEP off", [](Guest& G) { G.Tracker->HandleProcessExecuteFlagsChange(MEM_EXECUTE_OPTION_ENABLE); }},
  };
  for (const auto& [Name, Change] : Cases) {
    CAPTURE(Name);
    Guest G {On};
    Change(G);
    CHECK(G.Folds(CALL));
    CHECK_FALSE(G.TrustsSlot(CALL));
  }
}
