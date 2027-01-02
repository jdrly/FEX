// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#731: what can still lead to a block after a write dropped it. A return by the call-return stack, a
// call that was being linked when the write came, and the block itself, which may be mapped again.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Dispatcher/Dispatcher.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <array>
#include <csetjmp>
#include <csignal>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <sys/mman.h>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace FEXCore;
using namespace FEXCore::Config;
constexpr uint64_t PAGE = Utils::FEX_PAGE_SIZE;

// The guest's code, by offset
constexpr uint64_t CALLER = 0;
constexpr uint64_t LEAF = CALLER + 0x80;
constexpr uint64_t CALLEE = PAGE;
constexpr uint64_t ENTRY = CALLEE + 0x80;
constexpr uint64_t CALLBACK_RETURN = 2 * PAGE;
constexpr uint64_t MAPPED_SIZE = 3 * PAGE;

using Options = std::vector<std::pair<ConfigOption, const char*>>;

class Guest final : public HLE::SyscallHandler {
public:
  explicit Guest(const Options& Set) {
    Memory = static_cast<uint8_t*>(mmap(nullptr, MAPPED_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    REQUIRE(Memory != MAP_FAILED);
    Put(CALLBACK_RETURN, {0x0F, 0x3E}); // FEX's CALLBACKRET

    Initialize();
    FEXCore::Config::Set(CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(CONFIG_MAXINST, "500");
    EnableSimulatorRuntimeCalls();
    bool SuspendWithoutPoll = false;
    for (const auto& [Option, Value] : Set) {
      FEXCore::Config::Set(Option, Value);
      SuspendWithoutPoll |= Option == CONFIG_SUSPENDWITHOUTPOLL && Value[0] == '1';
    }

    FEXCore::HostFeatures Features {};
    Features.DCacheLineLog2 = 6;
    Features.SupportsAtomics = true;
    Features.ProcessFeatures.Is64BitMode = true;
    CTX = Context::Context::CreateNewContext(Features);
    CTX->SetSyscallHandler(this);
    CTX->SetSignalDelegator(&Signal);
    CTX->SetSuspendWithoutPollActive(SuspendWithoutPoll);
    REQUIRE(CTX->InitCore());
    Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    Init64BitGDT(State(), Gdt);
    constexpr auto CallRetSize = Core::InternalThreadState::CALLRET_STACK_SIZE;
    Thread->CallRetStackBase = mmap(nullptr, CallRetSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(Thread->CallRetStackBase != MAP_FAILED);
    Thread->CurrentFrame->Pointers.ThunkCallbackRet = Address(CALLBACK_RETURN);
  }

  ~Guest() override {
    void* const CallRetStack = Thread->CallRetStackBase;
    CTX->DestroyThread(Thread);
    CTX.reset();
    Shutdown();
    munmap(CallRetStack, Core::InternalThreadState::CALLRET_STACK_SIZE);
    munmap(Memory, MAPPED_SIZE);
  }

  void HandleSyscall(Core::CpuStateFrame* Frame) override {
    Frame->State.rip += 2;
    OnSyscall();
  }
  HLE::ExecutableRangeInfo QueryGuestExecutableRange(Core::InternalThreadState*, uint64_t GuestAddr) override {
    const uint64_t Page = GuestAddr & Utils::FEX_PAGE_MASK;
    if (GuestAddr - Address(0) >= MAPPED_SIZE) {
      return {};
    }
    OnQuery(Page - Address(0));
    return {Page, PAGE, false};
  }
  std::optional<ExecutableFileSectionInfo> LookupExecutableFileSection(Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }

  uint64_t Address(uint64_t Offset) const {
    return reinterpret_cast<uint64_t>(Memory) + Offset;
  }
  Core::CPUState& State() {
    return Thread->CurrentFrame->State;
  }
  void Put(uint64_t Offset, std::initializer_list<uint8_t> Code) {
    memcpy(Memory + Offset, Code.begin(), Code.size());
  }
  // A call (0xE8) or jump (0xE9) with a 32-bit displacement
  void PutBranch(uint64_t Offset, uint8_t Opcode, uint64_t Target) {
    const auto Displacement = static_cast<int32_t>(Target - (Offset + 5));
    Put(Offset, {Opcode});
    memcpy(Memory + Offset + 1, &Displacement, sizeof(Displacement));
  }

  // What a write to the page does, for a caller that holds the code invalidation mutex
  void DropLocked(uint64_t Page) {
    CTX->InvalidateCodeBuffersCodeRange(Address(Page), PAGE);
    CTX->InvalidateThreadCachedCodeRange(Thread, Address(Page), PAGE);
  }
  void Drop(uint64_t Page) {
    std::scoped_lock Lock(CTX->GetCodeInvalidationMutex());
    DropLocked(Page);
  }

  // Runs the function at Offset and gives its eax
  uint32_t Run(uint64_t Offset, uint64_t RDX = 0) {
    Prepare(RDX);
    CTX->HandleCallback(Thread, Address(Offset));
    return State().gregs[X86State::REG_RAX];
  }

#ifdef FEX_RETURN_TARGETS
  // As if the thread had looked up no block itself yet
  void ForgetLookups() {
    Thread->LookupCache->ClearThreadLocalCaches(Thread->LookupCache->AcquireWriteLock());
  }

  // Runs the function at Offset until a return goes to a dropped block. Gives whether one did.
  bool RunUntilDroppedReturn(uint64_t Offset, uint64_t RDX) {
    Prepare(RDX);
    struct sigaction Action {}, Old {};
    // What the simulator does for a BRK
    Action.sa_handler = [](int) { siglongjmp(BreakpointJump, 1); };
    sigaction(SIGINT, &Action, &Old);
    const bool Stopped = sigsetjmp(BreakpointJump, 1) != 0;
    if (!Stopped) {
      CTX->HandleCallback(Thread, Address(Offset));
    }
    sigaction(SIGINT, &Old, nullptr);
    return Stopped;
  }

  uint64_t HostPC() {
    return reinterpret_cast<uint64_t>(Simulator().ReadPc());
  }

  // What the Windows frontends do for the exception of a dropped return. Gives the offset the guest went on at.
  uint64_t GoOn() {
    const uint64_t PC = HostPC();
    REQUIRE(CTX->IsAddressInCodeBuffer(Thread, PC));
    REQUIRE(*reinterpret_cast<const uint32_t*>(PC) == ArchHelpers::Arm64::DROPPED_RETURN_TARGET_INST);
    if (!Thread->CPUBackend->EntryHeaderLookup) {
      // What HandleDroppedReturnTarget does, which is only built for ARM64 hosts
      const auto* EntryPoint = reinterpret_cast<const vixl::aarch64::Instruction*>(PC + 4);
      State().InlineJITBlockHeader = reinterpret_cast<uint64_t>(EntryPoint->GetImmPCOffsetTarget());
    }
    const uint64_t RIP = CTX->RestoreRIPFromHostPC(Thread, PC);

    std::array<uint64_t, 31> GPRs;
    for (size_t i = 0; i < GPRs.size(); ++i) {
      GPRs[i] = Simulator().ReadXRegister(i);
    }
    const auto& Config = Signal.GetConfig();
    for (size_t i = 0; i < Config.SRAGPRCount; ++i) {
      State().gregs[i] = GPRs[Config.SRAGPRMapping[i]];
    }
    CTX->SetFlagsFromCompactedEFLAGS(Thread, CTX->ReconstructCompactedEFLAGS(Thread, true, GPRs.data(), Simulator().ReadNzcv().GetRawValue()));
    // It is still in the middle of the run that stopped
    Simulator().WriteLr(vixl::aarch64::Simulator::kEndOfSimAddress);
    CTX->HandleCallback(Thread, RIP);
    return RIP - Address(0);
  }
#endif

  Context::Context& Context() {
    return *CTX;
  }
  Core::InternalThreadState* ThreadState() {
    return Thread;
  }

  std::function<void()> OnSyscall = [] {
  };
  // Called with the offset of the page, for a compile with the code invalidation mutex held shared
  std::function<void(uint64_t)> OnQuery = [](uint64_t) {
  };

private:
  void Prepare(uint64_t RDX) {
    State().gregs[X86State::REG_RAX] = Address(CALLEE);
    State().gregs[X86State::REG_RDX] = RDX;
    State().gregs[X86State::REG_RSP] = reinterpret_cast<uint64_t>(&Stack[256]);
    State().callret_sp = reinterpret_cast<uint64_t>(Thread->CallRetStackBase) + Core::InternalThreadState::CALLRET_STACK_SIZE / 4;
  }

#ifdef FEX_RETURN_TARGETS
  vixl::aarch64::Simulator& Simulator() {
    struct Access : CPU::Arm64Emitter {
      static vixl::aarch64::Simulator& Of(CPU::Arm64Emitter& Emitter) {
        return Emitter.*&Access::Simulator;
      }
    };
    return Access::Of(*static_cast<Context::ContextImpl*>(CTX.get())->Dispatcher);
  }

  static inline sigjmp_buf BreakpointJump;
#endif

  uint8_t* Memory {};
  alignas(16) std::array<uint64_t, 512> Stack {};
  DummySignalDelegator Signal;
  Core::CPUState::gdt_segment Gdt[32] {};
  fextl::unique_ptr<Context::Context> CTX;
  Core::InternalThreadState* Thread {};
};
} // namespace

#ifdef FEX_RETURN_TARGETS
TEST_CASE("DroppedBlocks - a return into a dropped block goes on right after the call, in the new code") {
  const auto EntryHeaderLookup = GENERATE("0", "1");
  const auto SuspendWithoutPoll = GENERATE("0", "1");
  const auto InlineRetElide = GENERATE("0", "1");
  const auto ReturnLookupOutOfLine = GENERATE("0", "1");
  const auto IndirectCallCache = GENERATE("0", "1");
  const bool IndirectCall = GENERATE(false, true);
  CAPTURE(EntryHeaderLookup, SuspendWithoutPoll, InlineRetElide, ReturnLookupOutOfLine, IndirectCallCache, IndirectCall);
  Guest G {{{CONFIG_ENTRYHEADERLOOKUP, EntryHeaderLookup},
            {CONFIG_SUSPENDWITHOUTPOLL, SuspendWithoutPoll},
            {CONFIG_INLINECALLS, InlineRetElide[0] == '1' ? "2" : "0"}, // The leaf, and not the caller
            {CONFIG_INLINERETELIDE, InlineRetElide},
            {CONFIG_RETURNLOOKUPOUTOFLINE, ReturnLookupOutOfLine},
            {CONFIG_INDIRECTCALLCACHE, IndirectCallCache},
            {CONFIG_FOLDBRANCHPASTMARKERS, "1"}}};

  constexpr uint64_t ReturnSite = CALLER + 0x0A;
  G.PutBranch(CALLER, 0xE8, LEAF);
  if (IndirectCall) {
    G.Put(CALLER + 0x05, {0x0F, 0x1F, 0x00, 0xFF, 0xD0}); // nop; call rax
  } else {
    G.PutBranch(CALLER + 0x05, 0xE8, CALLEE);
  }
  // The test folds into the branch, so the entry point of the return site has no code of its own before the je's
  G.Put(ReturnSite, {0x48, 0x85, 0xD2,             // 0a: test rdx, rdx
                     0x74, 0x09,                   // 0d: je 18
                     0xB8, 0x01, 0x00, 0x00, 0x00, // 0f: mov eax, 1
                     0x83, 0xC1, 0x01, 0xC3,       // 14: add ecx, 1; ret
                     0xB8, 0x02, 0x00, 0x00, 0x00, // 18: mov eax, 2
                     0x83, 0xC1, 0x01, 0xC3});     // 1d: add ecx, 1; ret
  G.Put(LEAF, {0x89, 0xD6, 0xC3});                 // mov esi, edx; ret
  G.Put(CALLEE, {0x0F, 0x05, 0xC3});               // syscall; ret
  G.PutBranch(ENTRY, 0xE8, CALLER);
  G.Put(ENTRY + 5, {0xC3}); // ret

  for (const uint64_t RDX : {0, 5}) {
    for (const uint32_t ZF : {0, 1}) {
      CAPTURE(RDX, ZF);
      // The thread gets into the caller by links alone. The drop clears the call-return stack of one that looked it up.
      G.OnSyscall = [] {
      };
      G.Run(ENTRY, RDX);
      G.ForgetLookups();
      G.OnSyscall = [&] {
        G.Put(CALLER + 0x10, {3});
        G.Put(CALLER + 0x19, {4});
        G.Drop(CALLER);
      };
      G.Context().SetFlagsFromCompactedEFLAGS(G.ThreadState(), ZF << X86State::RFLAG_ZF_RAW_LOC);
      REQUIRE(G.RunUntilDroppedReturn(ENTRY, RDX));
      Context::Context::SuspendBlockInfo Info;
      CHECK(G.Context().LookupSuspendBlockInfo(G.ThreadState(), G.HostPC(), Info) == (SuspendWithoutPoll[0] == '1'));
      if (SuspendWithoutPoll[0] == '1') {
        CHECK(Info.IsAtSafePoint);
        CHECK(Info.SafePointRIP == G.Address(ReturnSite));
      }
      CHECK(G.GoOn() == ReturnSite);
      CHECK(G.State().gregs[X86State::REG_RAX] == (RDX ? 3 : 4));
    }
  }
}

TEST_CASE("DroppedBlocks - a loop with two calls of a cloned leaf goes on in the new code") {
  const auto SuspendWithoutPoll = GENERATE("0", "1");
  const auto Fallthrough = GENERATE("0", "1");
  CAPTURE(SuspendWithoutPoll, Fallthrough);
  Guest G {{{CONFIG_SUSPENDWITHOUTPOLL, SuspendWithoutPoll},
            {CONFIG_INLINECALLS, "2"}, // The leaf, and not the caller
            {CONFIG_INLINECALLS_FALLTHROUGH, Fallthrough},
            {CONFIG_INLINECALLS_CLONELEAF, "1"}}};

  constexpr uint64_t ReturnSite = CALLER + 0x0A;
  G.PutBranch(CALLER, 0xE8, LEAF);
  G.PutBranch(CALLER + 0x05, 0xE8, CALLEE);
  G.PutBranch(ReturnSite, 0xE8, LEAF);
  G.Put(CALLER + 0x0F, {0xFF, 0xCA,            // 0f: dec edx
                        0x75, 0xED,            // 11: jne 00
                        0x89, 0xD8, 0xC3});    // 13: mov eax, ebx; ret
  G.Put(LEAF, {0x8D, 0x5C, 0x1B, 0x01, 0xC3}); // lea ebx, [rbx + rbx + 1]; ret
  G.Put(CALLEE, {0x0F, 0x05, 0xC3});           // syscall; ret
  G.PutBranch(ENTRY, 0xE8, CALLER);
  G.Put(ENTRY + 5, {0xC3}); // ret

  static_cast<Context::ContextImpl*>(&G.Context())->CompileBlock(G.ThreadState()->CurrentFrame, G.Address(CALLER), 0);
  CHECK(G.ThreadState()->FrontendDecoder->GetDecodedBlockInfo()->ClonedCallees.contains(G.Address(LEAF)));

  // The thread gets into the caller by links alone, and the leaf changes while the second iteration is in the callee
  G.State().gregs[X86State::REG_RBX] = 0;
  CHECK(G.Run(ENTRY, 3) == 63);
  G.ForgetLookups();
  int Syscalls = 0;
  G.OnSyscall = [&] {
    if (++Syscalls == 2) {
      G.Put(LEAF + 3, {3});
      G.Drop(CALLER);
    }
  };
  G.State().gregs[X86State::REG_RBX] = 0;
  REQUIRE(G.RunUntilDroppedReturn(ENTRY, 3));
  Context::Context::SuspendBlockInfo Info;
  CHECK(G.Context().LookupSuspendBlockInfo(G.ThreadState(), G.HostPC(), Info) == (SuspendWithoutPoll[0] == '1'));
  if (SuspendWithoutPoll[0] == '1') {
    CHECK(Info.IsAtSafePoint);
    CHECK(Info.SafePointRIP == G.Address(ReturnSite));
  }
  CHECK(G.GoOn() == ReturnSite);
  CHECK(G.State().gregs[X86State::REG_RAX] == ((7 * 2 + 3) * 2 + 3) * 2 + 3);
}
#endif

TEST_CASE("DroppedBlocks - a call that is linked while its target is written goes to the new code from then on") {
  const bool IndirectCall = GENERATE(false, true);
  CAPTURE(IndirectCall);
  Guest G {{{CONFIG_INDIRECTCALLCACHE, IndirectCall ? "1" : "0"}}};
  if (IndirectCall) {
    G.Put(CALLER, {0xFF, 0xD0, 0xC3}); // call rax; ret
  } else {
    G.PutBranch(CALLER, 0xE8, CALLEE);
    G.Put(CALLER + 5, {0xC3}); // ret
  }
  G.Put(CALLEE, {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3}); // mov eax, 1; ret
  if (IndirectCall) {
    // The first call arms the site, and the next one that gets there links it
    CHECK(G.Run(CALLER) == 1);
    G.Drop(CALLEE);
  }

  // The other thread waits for the lock from before the compile of the target reads it. It comes before every later
  // reader then, so the block is dropped between its compile and the link.
  std::thread Writer;
  auto& Mutex = G.Context().GetCodeInvalidationMutex();
  G.OnQuery = [&](uint64_t Page) {
    if (Page != CALLEE || Writer.joinable()) {
      return;
    }
    Writer = std::thread([&] {
      std::scoped_lock Lock(Mutex);
      G.Put(CALLEE + 1, {2});
      G.DropLocked(CALLEE);
    });
    while (Mutex.try_lock_shared()) {
      Mutex.unlock_shared();
      std::this_thread::yield();
    }
  };
  // It may still run the code it found
  const auto Result = G.Run(CALLER);
  CHECK((Result == 1 || Result == 2));
  REQUIRE(Writer.joinable());
  Writer.join();
  G.OnQuery = [](uint64_t) {
  };
  CHECK(G.Run(CALLER) == 2);
  CHECK(G.Run(CALLER) == 2);
}

TEST_CASE("DroppedBlocks - a block that was decoded twice is only mapped again with the same code") {
  Guest G {{{CONFIG_INLINECALLS, "64"}}};
  // The jump makes the decoder start over without the leaf
  G.PutBranch(CALLER, 0xE8, LEAF);
  G.Put(CALLER + 5, {0x83, 0xC1, 0x01}); // add ecx, 1
  G.PutBranch(CALLER + 8, 0xE9, LEAF);
  G.Put(LEAF, {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3}); // mov eax, 1; ret
  CHECK(G.Run(CALLER) == 1);

  // A block that was dropped before is kept for the next drop
  G.Drop(CALLER);
  auto* const Impl = static_cast<Context::ContextImpl*>(&G.Context());
  const auto Kept = Impl->CompileBlock(G.ThreadState()->CurrentFrame, G.Address(CALLER), 0);
  CHECK(G.ThreadState()->FrontendDecoder->GetInlineRetries() > 0);
  G.Drop(CALLER);
  CHECK(Impl->CompileBlock(G.ThreadState()->CurrentFrame, G.Address(CALLER), 0) == Kept);

  G.Put(LEAF + 1, {2});
  G.Drop(CALLER);
  CHECK(Impl->CompileBlock(G.ThreadState()->CurrentFrame, G.Address(CALLER), 0) != Kept);
  CHECK(G.Run(CALLER) == 2);
}
